// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// input.source_analysis/face, package P6-FACE (residue; spec p3-audit\p6-face-spec.md "Red contract"):
//   - FaceMaskRetireTests (FS #3): FaceMask::Retire never joins the worker on the calling (Reconcile / Teardown) thread. A detector
//     injected through the Producer's detector factory blocks in Open (on a test latch) or in Detect (until released or terminated).
//     Retire returns within a derived bound, the producer stays alive on the reaper until the worker can finish, then it is
//     destroyed (weak_ptr expires, the detector is destroyed, no retire pending, no reaper thread left). A Retire during Detect cuts
//     the run short (RequestTerminate) without the latch ever being released. While a retire is pending the face status says
//     "Faces: stopping (detector busy)". Negative controls: the old blocking Producer::Stop() on the same setup takes at least the
//     latch time; the injected Detect really blocks when nobody terminates it.
//   - FaceMaskResetTelemetryTests (S01 C5 + FS #4): Producer::Reset() clears LastRunError, lastRunAbsence and lastAbsence, so a
//     stale failure no longer keeps product.face_mask engaged after a resync (until the next run says otherwise); a superseded
//     in-flight run that finishes after Reset() does not write them. Negative controls: before Reset the status is engaged; the
//     same blocked run without Reset does set them.
//   - FaceMaskEvictionTests: a frame that had a result and left the 16-entry result ring before it was read is reported
//     Absence::Evicted, not NotRun. Negative control: one frame earlier (ring exactly full) the same frame is still present.
//   - FaceMaskAdapterChangeRetireTests (X2 / A-2, Category "GpuWarp": a WARP D3D11 device, no hardware GPU): the real
//     SkeletonModule::ApplyFace, with the gated detector injected through SkeletonModule::SetFaceDetectorFactoryForTesting. The
//     render adapter's LUID changes (GpuCreated with a WARP device after a first apply with no device) while the old producer's
//     detector is blocked in Open: the reconcile must return within kRetireBound (the old producer is retired, not joined).
//     Control: the off path (face_detect = off) on the same blocked detector also returns within the bound.
// Pure CPU apart from FaceMaskAdapterChangeRetireTests; the ORT CPU EP is used only by the reset / eviction tests (runtime from
// 3rdparty, programmatic stub models).

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "CppUnitTest.h"
using namespace Microsoft::VisualStudio::CppUnitTestFramework;

#include <ConfigFile.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/face/FaceMaskFill.h>
#include <VP-V/modules/input/source_analysis/face/tests/FaceFixture.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		std::wstring ResidueWide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		FaceMask::DetectorConfig ResidueCpuConfig(const std::wstring& modelPath, int maxModelWidth)
		{
			FaceMask::DetectorConfig c;
			c.backend = FaceMask::Backend::Cpu;
			c.runtimeDir = FaceFixture::RuntimeDir();
			c.modelPath = modelPath;
			c.maxModelWidth = maxModelWidth;
			return c;
		}

		// ---- timing bars (derived) -----------------------------------------------------------------------------------------
		// kLatch: how long the blocking negative control holds the injected Open. kRetireBound: the most Retire may take on the
		// calling thread. A blocking retire takes >= kLatch (shown by the negative control); a non-blocking one is a mutex
		// hand-off plus at most one thread creation. kLatch / 10 keeps an order of magnitude between the two outcomes and is
		// still ~12 Windows scheduler quanta (15.6 ms) of slack for a loaded train runner.
		constexpr std::chrono::milliseconds kLatch(2000);
		constexpr std::chrono::milliseconds kRetireBound(kLatch.count() / 10);
		// Liveness cap for waits that are not the property under test (worker start-up, reaper drain after the latch opens):
		// a stuck wait fails the test instead of hanging the runner. Not a performance bar.
		constexpr std::chrono::milliseconds kLiveness(10000);

		bool WaitUntil(const std::function<bool()>& pred, std::chrono::milliseconds cap)
		{
			const Clock::time_point end = Clock::now() + cap;
			while (!pred())
			{
				if (Clock::now() >= end)
					return pred();
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			return true;
		}

		// ---- the injected detector -----------------------------------------------------------------------------------------
		// One Gate is shared by the test and every detector its factory makes. Open blocks on the latch when blockOpen (the
		// real Open cannot be interrupted either, so RequestTerminate does not end it); Detect blocks on the latch or until
		// RequestTerminate when blockDetect, and fails with kFakeRunError when failDetect.
		const char* const kFakeRunError = "injected detector run failure";
		const char* const kFakeTerminated = "injected detector run terminated";

		struct Gate {
			bool blockOpen = false;
			bool blockDetect = false;
			bool failDetect = false;

			std::mutex mu;
			std::condition_variable cv;
			bool released = false;     // under mu
			bool terminated = false;   // under mu
			std::atomic<int> made{ 0 };
			std::atomic<int> alive{ 0 };
			std::atomic<int> openEntered{ 0 };
			std::atomic<int> detectEntered{ 0 };
			std::atomic<int> detectReturned{ 0 };
			std::atomic<int> terminateCalls{ 0 };

			void Release()
			{
				{
					std::lock_guard<std::mutex> lk(mu);
					released = true;
				}
				cv.notify_all();
			}
			bool Released()
			{
				std::lock_guard<std::mutex> lk(mu);
				return released;
			}
		};

		// Releases the latch when a test leaves early (declared AFTER any producer it guards, so it runs first on unwinding).
		struct ReleaseOnExit {
			std::shared_ptr<Gate> gate;
			~ReleaseOnExit() { gate->Release(); }
		};

		class GatedDetector final : public FaceMask::DetectorInterface
		{
		public:
			explicit GatedDetector(std::shared_ptr<Gate> g) : g_(std::move(g))
			{
				++g_->made;
				++g_->alive;
			}
			~GatedDetector() override { --g_->alive; }

			bool Open(const FaceMask::DetectorConfig&) override
			{
				++g_->openEntered;
				if (g_->blockOpen)
				{
					std::unique_lock<std::mutex> lk(g_->mu);
					g_->cv.wait(lk, [this]() { return g_->released; });
				}
				open_ = true;
				return true;
			}
			bool IsOpen() const override { return open_; }
			FaceMask::Absence State() const override { return state_; }
			std::string LastError() const override { return error_; }
			std::string DeviceName() const override { return "injected"; }

			bool Detect(const FaceMask::ModelInput&, int, int, std::vector<FaceMask::Box>& faces, bool* truncated) override
			{
				++g_->detectEntered;
				bool cut = false;
				{
					std::unique_lock<std::mutex> lk(g_->mu);
					if (g_->blockDetect)
						g_->cv.wait(lk, [this]() { return g_->released || g_->terminated; });
					cut = g_->terminated && !g_->released;
				}
				faces.clear();
				if (truncated) *truncated = false;
				const bool ok = !cut && !g_->failDetect;
				error_ = cut ? kFakeTerminated : ok ? std::string() : kFakeRunError;
				state_ = ok ? FaceMask::Absence::None : FaceMask::Absence::InferenceFailed;
				++g_->detectReturned;
				return ok;
			}

			void RequestTerminate() override
			{
				++g_->terminateCalls;
				{
					std::lock_guard<std::mutex> lk(g_->mu);
					g_->terminated = true;
				}
				g_->cv.notify_all();
			}

		private:
			std::shared_ptr<Gate> g_;
			bool open_ = false;
			FaceMask::Absence state_ = FaceMask::Absence::None;
			std::string error_;
		};

		FaceMask::DetectorFactory GatedFactory(const std::shared_ptr<Gate>& g)
		{
			return [g]() { return std::unique_ptr<FaceMask::DetectorInterface>(new GatedDetector(g)); };
		}

		std::shared_ptr<FaceMask::Producer> GatedProducer(const std::shared_ptr<Gate>& g)
		{
			FaceMask::DetectorConfig cfg;
			cfg.backend = FaceMask::Backend::Cpu;   // never used: the injected detector replaces the runtime
			return std::make_shared<FaceMask::Producer>(cfg, true, GatedFactory(g));
		}

		const FaceFixture::Plane& Valid64()
		{
			static const FaceFixture::Plane p = FaceFixture::UniformPlane(64, 64, 502u);
			return p;
		}
	}

	TEST_CLASS(FaceMaskRetireTests)
	{
	public:
		TEST_METHOD(RetireReturnsAtOnceWhileTheWorkerIsBlockedInOpenAndTheReaperDestroysItAfterwards)
		{
			const FaceMask::RetireState before = FaceMask::RetireStatus();
			const std::shared_ptr<Gate> gate = std::make_shared<Gate>();
			gate->blockOpen = true;
			std::shared_ptr<FaceMask::Producer> prod = GatedProducer(gate);
			const ReleaseOnExit release{ gate };
			Assert::AreEqual(1, gate->made.load(), L"the factory seam made the injected detector (not the real one)");
			const std::weak_ptr<FaceMask::Producer> weak = prod;

			prod->Offer(Valid64().View(1));
			Assert::IsTrue(WaitUntil([&]() { return gate->openEntered.load() == 1; }, kLiveness), L"the worker entered Open");

			const Clock::time_point t0 = Clock::now();
			FaceMask::Retire(std::move(prod));
			const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0);
			Logger::WriteMessage(("Retire with the worker blocked in Open took " + std::to_string(took.count()) + " ms").c_str());
			Assert::IsTrue(took < kRetireBound, ResidueWide("Retire must not join the worker: took " + std::to_string(took.count()) +
				" ms, bound " + std::to_string(kRetireBound.count()) + " ms").c_str());

			// Still blocked: the producer is alive on the reaper (not destroyed on the caller's thread, not leaked).
			Assert::IsFalse(weak.expired(), L"the reaper keeps the producer alive while its worker is inside Open");
			Assert::AreEqual(1, gate->alive.load());
			Assert::IsTrue(FaceMask::RetireStatus().pending >= before.pending + 1, L"the retire is pending");

			// "Faces: stopping (detector busy)" while pending, even with face_detect already off (the state Retire is called in).
			const FallbackCatalog::Decision busy = FaceMask::StatusDecision(false, nullptr, false, false);
			Assert::IsTrue(busy.engaged, L"a pending retire is visible in the Fallbacks line");
			Assert::IsTrue(busy.reason.find("Faces: stopping (detector busy)") == 0, ResidueWide(busy.reason).c_str());

			gate->Release();
			Assert::IsTrue(WaitUntil([&]() { return weak.expired(); }, kLiveness), L"after the latch opens the reaper destroys the producer");
			Assert::AreEqual(0, gate->alive.load(), L"the injected detector is destroyed with the producer");
			Assert::IsTrue(WaitUntil([&]() { return FaceMask::RetireStatus().pending == before.pending; }, kLiveness),
				L"no retire left pending");
			if (before.pending == 0)
			{
				Assert::IsTrue(WaitUntil([&]() { return FaceMask::RetireStatus().threads == 0; }, kLiveness), L"no reaper thread left");
				// Negative control of the status: the same call is released once nothing is pending.
				Assert::IsFalse(FaceMask::StatusDecision(false, nullptr, false, false).engaged,
					L"with no retire pending and face_detect off, product.face_mask is released");
			}
		}

		TEST_METHOD(OldBlockingStopWaitsOutTheWorkerBlockedInOpenNegativeControl)
		{
			// Negative control for the Retire bound: the same setup stopped with the blocking Stop() takes at least the latch time,
			// so a Retire that joined on the caller's thread could not meet kRetireBound.
			const std::shared_ptr<Gate> gate = std::make_shared<Gate>();
			gate->blockOpen = true;
			std::shared_ptr<FaceMask::Producer> prod = GatedProducer(gate);
			const ReleaseOnExit release{ gate };
			prod->Offer(Valid64().View(1));
			Assert::IsTrue(WaitUntil([&]() { return gate->openEntered.load() == 1; }, kLiveness), L"the worker entered Open");

			const Clock::time_point t0 = Clock::now();
			std::thread releaser([gate]() {
				std::this_thread::sleep_for(kLatch);
				gate->Release();
			});
			prod->Stop();
			const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0);
			releaser.join();
			Logger::WriteMessage(("blocking Stop with the worker in Open took " + std::to_string(took.count()) + " ms").c_str());
			Assert::IsTrue(took >= kLatch, L"the blocking Stop waits for the latch (the stall Retire removes)");
			Assert::IsTrue(took >= kRetireBound * 10, L"an order of magnitude above the Retire bound");
		}

		TEST_METHOD(RetireDuringDetectCutsTheRunShortWithoutTheLatch)
		{
			const FaceMask::RetireState before = FaceMask::RetireStatus();
			const std::shared_ptr<Gate> gate = std::make_shared<Gate>();
			gate->blockDetect = true;
			std::shared_ptr<FaceMask::Producer> prod = GatedProducer(gate);
			const ReleaseOnExit release{ gate };
			const std::weak_ptr<FaceMask::Producer> weak = prod;
			prod->Offer(Valid64().View(1));
			Assert::IsTrue(WaitUntil([&]() { return gate->detectEntered.load() == 1; }, kLiveness), L"the worker entered Detect");

			const Clock::time_point t0 = Clock::now();
			FaceMask::Retire(std::move(prod));
			const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0);
			Assert::IsTrue(took < kRetireBound, ResidueWide("Retire must not join the worker: took " + std::to_string(took.count()) +
				" ms").c_str());

			Assert::IsTrue(WaitUntil([&]() { return weak.expired(); }, kLiveness),
				L"a Retire during Detect cuts the run short: the producer is destroyed without the latch");
			Assert::IsFalse(gate->Released(), L"the latch was never released: the run ended by RequestTerminate");
			Assert::IsTrue(gate->terminateCalls.load() >= 1, L"Retire reached the detector's RequestTerminate");
			Assert::AreEqual(0, gate->alive.load());
			Assert::IsTrue(WaitUntil([&]() { return FaceMask::RetireStatus().pending == before.pending; }, kLiveness));
		}

		TEST_METHOD(InjectedDetectStaysBlockedWithoutTerminateNegativeControl)
		{
			// Negative control for RetireDuringDetectCutsTheRunShortWithoutTheLatch: nobody terminates and nobody releases, so the
			// injected Detect is still inside after the whole Retire bound. The early end there came from Retire, not the fake.
			const std::shared_ptr<Gate> gate = std::make_shared<Gate>();
			gate->blockDetect = true;
			std::shared_ptr<FaceMask::Producer> prod = GatedProducer(gate);
			const ReleaseOnExit release{ gate };
			prod->Offer(Valid64().View(1));
			Assert::IsTrue(WaitUntil([&]() { return gate->detectEntered.load() == 1; }, kLiveness), L"the worker entered Detect");
			std::this_thread::sleep_for(kRetireBound);
			Assert::AreEqual(0, gate->detectReturned.load(), L"the injected Detect blocks until released or terminated");
			Assert::AreEqual(0, gate->terminateCalls.load());
			gate->Release();
			prod->Stop();
			Assert::AreEqual(1, gate->detectReturned.load());
		}
	};

	TEST_CLASS(FaceMaskResetTelemetryTests)
	{
	public:
		TEST_METHOD(ResetClearsTheLastRunFailureAndReleasesTheStatusUntilTheNextRun)
		{
			using namespace VpSkeleton;
			// A real CPU-EP session whose run fails (head sizes do not match the input): InferenceFailed with a message.
			const FaceFixture::TempStubModel badHeads(64, 64, FaceFixture::StubKind::MismatchedHeadSize);
			auto prod = std::make_shared<FaceMask::Producer>(ResidueCpuConfig(badHeads.path, 64), false);
			SkeletonMemo memo;
			Assert::IsTrue(memo.RegisterOwnerFill(kFaceMask, AcquireForm::Cpu, FaceMask::kUnitPath, FaceMask::MakeOwnerFill(prod)) ==
				SkeletonMemo::Registration::Registered);

			prod->Offer(Valid64().View(1));
			Assert::IsTrue(prod->DetectorState() == FaceMask::Absence::None, L"the session opened; only the run failed");
			Assert::IsFalse(memo.Acquire(kFaceMask, 1u, AcquireForm::Cpu).Ok());   // a reader's decline sets lastAbsence too

			// Negative control (before Reset): the failure is held and engages product.face_mask.
			Assert::IsFalse(prod->LastRunError().empty(), L"the failed run left its message");
			Assert::IsTrue(FaceMask::Absence(prod->Stats()->lastRunAbsence.load()) == FaceMask::Absence::InferenceFailed);
			Assert::IsTrue(FaceMask::Absence(prod->Stats()->lastAbsence.load()) == FaceMask::Absence::InferenceFailed);
			Assert::IsTrue(FaceMask::StatusDecision(true, prod.get(), true, false).engaged);

			prod->Reset();
			Assert::IsTrue(prod->LastRunError().empty(), ResidueWide("Reset clears LastRunError: '" + prod->LastRunError() + "'").c_str());
			Assert::IsTrue(FaceMask::Absence(prod->Stats()->lastRunAbsence.load()) == FaceMask::Absence::None,
				L"Reset clears lastRunAbsence");
			Assert::IsTrue(FaceMask::Absence(prod->Stats()->lastAbsence.load()) == FaceMask::Absence::None, L"Reset clears lastAbsence");
			const FallbackCatalog::Decision afterReset = FaceMask::StatusDecision(true, prod.get(), true, false);
			Assert::IsFalse(afterReset.engaged, ResidueWide("a stale failure must not keep product.face_mask engaged after a resync: " +
				afterReset.reason).c_str());
			const std::string line = FaceMask::StatusLine(true, prod.get());
			Assert::IsTrue(line.find("last run failed") == std::string::npos, ResidueWide(line).c_str());
			Assert::IsTrue(line.find("last asked frame not detected") == std::string::npos, ResidueWide(line).c_str());

			// ... until the next run: a new failure engages it again (Reset hides nothing that is still true).
			prod->Offer(Valid64().View(2));
			Assert::IsTrue(FaceMask::StatusDecision(true, prod.get(), true, false).engaged, L"the next failing run engages again");
			Assert::IsFalse(prod->LastRunError().empty());
		}

		TEST_METHOD(SupersededRunFinishingAfterResetDoesNotSetTheRunTelemetry)
		{
			const std::shared_ptr<Gate> gate = std::make_shared<Gate>();
			gate->blockDetect = true;
			gate->failDetect = true;
			std::shared_ptr<FaceMask::Producer> prod = GatedProducer(gate);
			const ReleaseOnExit release{ gate };
			prod->Offer(Valid64().View(1));
			Assert::IsTrue(WaitUntil([&]() { return gate->detectEntered.load() == 1; }, kLiveness), L"the run is in flight");

			prod->Reset();   // resync while the run is in flight: that run is now superseded
			gate->Release();
			Assert::IsTrue(WaitUntil([&]() { return gate->detectReturned.load() == 1; }, kLiveness), L"the superseded run finished");
			prod->Stop();    // joins the worker: everything the superseded run would write is written

			Assert::IsTrue(prod->LastRunError().empty(), ResidueWide("superseded run wrote LastRunError '" + prod->LastRunError() + "'").c_str());
			Assert::IsTrue(FaceMask::Absence(prod->Stats()->lastRunAbsence.load()) == FaceMask::Absence::None,
				L"a superseded run does not write lastRunAbsence");
			Assert::IsFalse(FaceMask::StatusDecision(true, prod.get(), true, false).engaged,
				L"a superseded failure does not engage product.face_mask");
		}

		TEST_METHOD(SameBlockedFailingRunWithoutResetSetsTheRunTelemetryNegativeControl)
		{
			// Negative control for SupersededRunFinishingAfterResetDoesNotSetTheRunTelemetry: without the Reset the same injected
			// failing run does write the telemetry, so its absence there is the Reset's doing.
			const std::shared_ptr<Gate> gate = std::make_shared<Gate>();
			gate->blockDetect = true;
			gate->failDetect = true;
			std::shared_ptr<FaceMask::Producer> prod = GatedProducer(gate);
			const ReleaseOnExit release{ gate };
			prod->Offer(Valid64().View(1));
			Assert::IsTrue(WaitUntil([&]() { return gate->detectEntered.load() == 1; }, kLiveness), L"the run is in flight");

			gate->Release();
			Assert::IsTrue(WaitUntil([&]() { return gate->detectReturned.load() == 1; }, kLiveness), L"the run finished");
			prod->Stop();

			Assert::AreEqual(std::string(kFakeRunError), prod->LastRunError());
			Assert::IsTrue(FaceMask::Absence(prod->Stats()->lastRunAbsence.load()) == FaceMask::Absence::InferenceFailed);
			const FallbackCatalog::Decision d = FaceMask::StatusDecision(true, prod.get(), true, false);
			Assert::IsTrue(d.engaged);
			Assert::IsTrue(d.reason.find(kFakeRunError) != std::string::npos, ResidueWide(d.reason).c_str());
		}
	};

	TEST_CLASS(FaceMaskEvictionTests)
	{
	public:
		TEST_METHOD(FrameEvictedFromTheResultRingReportsEvictedNotNotRun)
		{
			using namespace VpSkeleton;
			const FaceFixture::TempStubModel okModel(128, 128, FaceFixture::StubKind::ValidTwoFaces);
			auto prod = std::make_shared<FaceMask::Producer>(ResidueCpuConfig(okModel.path, 128), false);
			const FaceFixture::Plane plane = FaceFixture::UniformPlane(128, 128, 502u);

			// Fill the ring exactly (kRingFrames results): frame 1 is still there (negative control: no eviction yet).
			for (uint64_t s = 1; s <= FaceMask::kRingFrames; ++s)
				prod->Offer(plane.View(s));
			FaceMask::Producer::Result r1;
			Assert::IsTrue(prod->Lookup(1, r1) && r1.absence == FaceMask::Absence::None, L"ring full: frame 1 still has its product");

			// One more served frame pushes frame 1 out before anyone read it.
			prod->Offer(plane.View(FaceMask::kRingFrames + 1));
			FaceMask::Producer::Result evicted;
			Assert::IsTrue(prod->Lookup(1, evicted), L"an evicted frame is a definite answer, not pending");
			Assert::IsTrue(evicted.absence == FaceMask::Absence::Evicted,
				ResidueWide(std::string("frame 1 left the ring: Evicted, got '") + FaceMask::Token(evicted.absence) + "'").c_str());
			Assert::IsTrue(evicted.absence != FaceMask::Absence::NotRun, L"NotRun keeps its meaning (the detector never reached it)");
			FaceMask::Producer::Result r2;
			Assert::IsTrue(prod->Lookup(2, r2) && r2.absence == FaceMask::Absence::None, L"frame 2 is still in the ring");

			// The reader's decline names the reason.
			SkeletonMemo memo;
			Assert::IsTrue(memo.RegisterOwnerFill(kFaceMask, AcquireForm::Cpu, FaceMask::kUnitPath, FaceMask::MakeOwnerFill(prod)) ==
				SkeletonMemo::Registration::Registered);
			const AcquireResult a = memo.Acquire(kFaceMask, 1u, AcquireForm::Cpu);
			Assert::IsFalse(a.Ok());
			Assert::IsTrue(a.cause == AcquireCause::OwnerDeclined);
			const std::string expected = std::string("Faces: not detected (") + FaceMask::Token(FaceMask::Absence::Evicted) + ")";
			Assert::IsTrue(memo.LastCause(kFaceMask).find(expected) != std::string::npos, ResidueWide(memo.LastCause(kFaceMask)).c_str());
			Assert::AreNotEqual(std::string(FaceMask::Token(FaceMask::Absence::Evicted)), std::string(FaceMask::Token(FaceMask::Absence::NotRun)),
				L"Evicted has its own status token");
		}
	};

	namespace
	{
		namespace RE = RendererExtension;
		namespace Tap = VpFrameAnalysis::SourceFrameTap;

		// The real SkeletonModule for one renderer identity (no resync binding: ApplyFace does not need a seal), settings read from a
		// temporary file. Lane worker threads are not started; the face producer's own worker is (that is the unit under test).
		struct AdapterChangeHarness
		{
			struct HostStub { int unused = 0; };

			std::string cfgPath;
			std::atomic<uint64_t> clockUs{ 1000 };
			Vpv::Skeleton::SkeletonModule sk;
			HostStub hostObj;

			explicit AdapterChangeHarness(const std::string& initialCfg)
				: cfgPath(MakeCfgPath()),
				  sk([this](ConfigFile& c) { return c.Load(cfgPath, ConfigFile::ReadPolicy::Fresh); },
				     [this]() { return clockUs.fetch_add(100) + 100u; })
			{
				sk.SetWorkerThreadsForTesting(false);
				WriteCfg(initialCfg);
			}

			~AdapterChangeHarness()
			{
				RE::LifecycleFacts f;
				f.host = &hostObj;
				f.kind = RE::Lifecycle::GpuReleased;
				sk.OnLifecycle(f);
				Tap::UnregisterAll(&hostObj);
				std::remove(cfgPath.c_str());
			}

			static std::string MakeCfgPath()
			{
				static std::atomic<uint32_t> n{ 0 };
				char dir[MAX_PATH] = {};
				GetTempPathA(MAX_PATH, dir);
				return std::string(dir) + "vp-face-a2-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++n) + ".cfg";
			}

			void WriteCfg(const std::string& text)
			{
				std::ofstream out(cfgPath, std::ios::binary | std::ios::trunc);
				out << text;
			}

			const void* Host() const { return &hostObj; }

			// SettingsApplied without sections: the file is re-read (the standalone fallback) and Reconcile runs ApplyFace.
			void ApplySettings()
			{
				RE::LifecycleFacts f;
				f.host = &hostObj;
				f.kind = RE::Lifecycle::SettingsApplied;
				f.code = 0;
				sk.OnLifecycle(f);
			}

			// GpuCreated with a render device: the host record takes the device, then Reconcile(-1) -> ApplyFace reads its LUID.
			void GpuCreated(ID3D11Device* device)
			{
				RE::LifecycleFacts f;
				f.host = &hostObj;
				f.kind = RE::Lifecycle::GpuCreated;
				f.device = device;
				sk.OnLifecycle(f);
			}
		};

		const char* const kFaceOnCfg = "[vpv.skeleton]\nanalysis_lane = on\nface_detect = on\n";
		const char* const kFaceOffCfg = "[vpv.skeleton]\nanalysis_lane = on\nface_detect = off\n";

		// A WARP D3D11 device (software rasteriser: no hardware GPU) and its adapter LUID packed as SkeletonModule's RenderAdapterLuid
		// packs it (HighPart << 32 | LowPart). Null device / 0 on failure (the caller asserts).
		Microsoft::WRL::ComPtr<ID3D11Device> WarpDevice(uint64_t* luid)
		{
			*luid = 0;
			Microsoft::WRL::ComPtr<ID3D11Device> dev;
			if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, nullptr)))
				return nullptr;
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC desc = {};
			if (SUCCEEDED(dev.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc)))
			{
				*luid = (static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32) |
					static_cast<uint64_t>(desc.AdapterLuid.LowPart);
			}
			return dev;
		}

		// Runs `reconcile` on a helper thread (standing in for the render thread) and waits at most `bound` for it. The wait result is
		// returned; the caller then releases the gate and calls Join() before any Assert, so a reconcile that is stuck in a join can
		// never hang the run or leave a joinable thread behind (std::terminate).
		class BoundedReconcile
		{
		public:
			explicit BoundedReconcile(std::function<void()> reconcile)
			{
				t0_ = Clock::now();
				thread_ = std::thread([this, reconcile]() {
					reconcile();
					end_ = Clock::now();
					done_.store(true, std::memory_order_release);
				});
			}
			~BoundedReconcile() { Join(); }
			bool ReturnedWithin(std::chrono::milliseconds bound)
			{
				return WaitUntil([this]() { return done_.load(std::memory_order_acquire); }, bound);
			}
			void Join()
			{
				if (thread_.joinable())
					thread_.join();
			}
			// Valid after Join().
			long long TookMs() const { return std::chrono::duration_cast<std::chrono::milliseconds>(end_ - t0_).count(); }

		private:
			Clock::time_point t0_, end_;
			std::atomic<bool> done_{ false };
			std::thread thread_;
		};

		// Common setup: face_detect on, the gated factory installed, one apply with no render device (LUID 0, producer A), one
		// deliverable frame so A's worker enters the injected Open and blocks there. Returns the apply's own duration (the premise
		// that an unstalled reconcile fits kRetireBound).
		std::chrono::milliseconds StartBlockedInOpen(AdapterChangeHarness& h, const std::shared_ptr<Gate>& gate)
		{
			gate->blockOpen = true;
			h.sk.SetFaceDetectorFactoryForTesting(GatedFactory(gate));
			const Clock::time_point t0 = Clock::now();
			h.ApplySettings();
			const auto applyMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0);
			Assert::IsTrue(h.sk.Active(h.Host()), L"premise: analysis_lane = on makes the lane active");
			Assert::IsTrue(Tap::Registered(h.Host(), FaceMask::kTapSinkName), L"premise: face_detect = on registers the 'face' sink");
			Assert::AreEqual(1, gate->made.load(), L"premise: ApplyFace built its producer through the injected factory");
			Assert::IsTrue(Tap::Deliver(h.Host(), Valid64().View(1)), L"premise: the frame reaches the 'face' sink");
			Assert::IsTrue(WaitUntil([&]() { return gate->openEntered.load() == 1; }, kLiveness), L"premise: the worker is inside Open");
			return applyMs;
		}
	}

	// X2 / A-2: SkeletonModule::ApplyFace's adapter-LUID-change path. Bound: kRetireBound (kLatch / 10 = 200 ms, derived above for
	// Retire). The stalled outcome cannot finish before the gate opens, and the gate opens only after the bounded wait, so a joining
	// reconcile misses any bound by construction; kRetireBound is the bar already shown (FaceMaskRetireTests negative control) to
	// separate Retire from a join by 10x. The rest of the reconcile (settings re-read, lane / memo bookkeeping, one DXGI adapter
	// query) is measured as a premise: the first apply, which also builds the lane, the memo and producer A, must fit the bound.
	TEST_CLASS(FaceMaskAdapterChangeRetireTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(AdapterLuidChangeWhileTheOldDetectorIsInOpenReturnsWithinTheRetireBound)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AdapterLuidChangeWhileTheOldDetectorIsInOpenReturnsWithinTheRetireBound)
		{
			const FaceMask::RetireState before = FaceMask::RetireStatus();
			const std::shared_ptr<Gate> gate = std::make_shared<Gate>();
			uint64_t warpLuid = 0;
			const Microsoft::WRL::ComPtr<ID3D11Device> warp = WarpDevice(&warpLuid);
			Assert::IsNotNull(warp.Get(), L"premise: a WARP D3D11 device (GpuWarp lane)");
			Assert::AreNotEqual(uint64_t(0), warpLuid, L"premise: the WARP adapter has a LUID that differs from the first apply's 0");
			bool inBound = false;
			long long tookMs = -1;
			int madeAfter = 0;
			bool tapAfter = false;
			std::chrono::milliseconds applyMs(0);
			{
				AdapterChangeHarness h(kFaceOnCfg);
				const ReleaseOnExit release{ gate };   // declared after the harness: the latch opens before the harness tears down
				applyMs = StartBlockedInOpen(h, gate);
				{
					BoundedReconcile r([&]() { h.GpuCreated(warp.Get()); });
					inBound = r.ReturnedWithin(kRetireBound);
					gate->Release();   // a joining reconcile finishes only now; joined before any Assert
					r.Join();
					tookMs = r.TookMs();
				}
				madeAfter = gate->made.load();
				tapAfter = Tap::Registered(h.Host(), FaceMask::kTapSinkName);
			}
			Logger::WriteMessage(("first apply " + std::to_string(applyMs.count()) + " ms; LUID-change reconcile " +
				std::to_string(tookMs) + " ms, bound " + std::to_string(kRetireBound.count()) + " ms").c_str());
			Assert::IsTrue(applyMs < kRetireBound, L"premise: an unstalled reconcile fits the bound");
			Assert::AreEqual(2, madeAfter, L"the LUID change made a replacement producer (the change path ran)");
			Assert::IsTrue(tapAfter, L"the replacement's 'face' sink is registered");
			Assert::IsTrue(inBound, ResidueWide("the LUID-change reconcile joined the old worker blocked in Open: took " +
				std::to_string(tookMs) + " ms, bound " + std::to_string(kRetireBound.count()) + " ms (retire it, do not Stop it)").c_str());
			Assert::IsTrue(WaitUntil([&]() { return FaceMask::RetireStatus().pending == before.pending; }, kLiveness),
				L"the reaper drained every retired producer");
			Assert::AreEqual(0, gate->alive.load(), L"both injected detectors are destroyed");
		}

		// Control: the off path (face_detect on -> off) on the same blocked detector. It already retires (FaceMask::Retire), so it
		// returns within the same bound at the tip; a failure here would mean the bound, not the LUID path, is wrong.
		BEGIN_TEST_METHOD_ATTRIBUTE(FaceDetectOffWhileTheDetectorIsInOpenReturnsWithinTheRetireBoundControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FaceDetectOffWhileTheDetectorIsInOpenReturnsWithinTheRetireBoundControl)
		{
			const FaceMask::RetireState before = FaceMask::RetireStatus();
			const std::shared_ptr<Gate> gate = std::make_shared<Gate>();
			bool inBound = false;
			long long tookMs = -1;
			bool tapAfter = true;
			{
				AdapterChangeHarness h(kFaceOnCfg);
				const ReleaseOnExit release{ gate };
				StartBlockedInOpen(h, gate);
				h.WriteCfg(kFaceOffCfg);
				{
					BoundedReconcile r([&]() { h.ApplySettings(); });
					inBound = r.ReturnedWithin(kRetireBound);
					gate->Release();
					r.Join();
					tookMs = r.TookMs();
				}
				tapAfter = Tap::Registered(h.Host(), FaceMask::kTapSinkName);
			}
			Logger::WriteMessage(("face_detect off reconcile " + std::to_string(tookMs) + " ms").c_str());
			Assert::IsFalse(tapAfter, L"premise: the off path ran (the 'face' sink is gone)");
			Assert::AreEqual(1, gate->made.load(), L"the off path makes no producer");
			Assert::IsTrue(inBound, ResidueWide("the off-path reconcile took " + std::to_string(tookMs) + " ms").c_str());
			Assert::IsTrue(WaitUntil([&]() { return FaceMask::RetireStatus().pending == before.pending; }, kLiveness),
				L"the reaper drained the retired producer");
			Assert::AreEqual(0, gate->alive.load());
		}
	};
}
