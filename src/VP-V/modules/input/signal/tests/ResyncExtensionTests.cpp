// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Resync Q1: the ResyncExtension behind the generic renderer hooks. CPU only; the extension is
// driven directly (no global registry), with the renderer's Shadow / Drive owned by the test.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "CppUnitTest.h"

#include <DebugLog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/FramesInFlight.h>
#include <VP-V/core/StatusText.h>
#include <VP-V/modules/input/queue_timing/PulldownDetector.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <vprenderer/AlphaQueuePolicy.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace ResyncExtensionQ1
	{
		namespace RE = RendererExtension;
		using Vpv::Resync::ResyncExtension;

		struct FakeRenderer
		{
			VpResync::Shadow resync;
			VpResync::Drive resyncDrive;
			Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
		};

		void Apply(ResyncExtension& ext, const void* host, const char* mode, bool original = false, int motionAhead = 0)
		{
			RE::LifecycleFacts f;
			f.host = host; f.kind = RE::Lifecycle::SettingsApplied; f.subject = mode; f.code = original ? 1 : 0;
			f.value = static_cast<double>(motionAhead);
			ext.OnLifecycle(f);
		}

		RE::IngressContext Frame(const void* host, int64_t seq, bool gap = false)
		{
			RE::IngressContext c;
			c.host = host; c.seq = seq; c.queueGeneration = 1; c.stateKey = 0x1000; c.formatKey = 7;
			c.frameCounter = seq; c.timestamp = seq * 1000; c.ticksPerSecond = 24000;
			c.gapBefore = gap; c.gapFrames = gap ? 2 : 0; c.gapCause = gap ? "missed frames" : nullptr;
			c.measuredRateHz = 24.0;
			return c;
		}

		VpResync::EnqueueFacts FactsOf(const RE::IngressContext& c)
		{
			VpResync::EnqueueFacts f;
			f.sequence = static_cast<uint64_t>(c.seq); f.queueGeneration = static_cast<uint64_t>(c.queueGeneration);
			f.stateKey = c.stateKey; f.formatKey = c.formatKey; f.frameCounter = static_cast<uint64_t>(c.frameCounter);
			f.timestampTicks = c.timestamp; f.ticksPerSecond = c.ticksPerSecond; f.gapBefore = c.gapBefore;
			f.gapFrames = c.gapFrames; f.gapCause = c.gapCause; f.sourceDiscontinuity = c.discontinuity;
			f.fileFrame = c.fromFile; f.measuredRateHz = c.measuredRateHz;
			f.overflowSuccessorSeq = static_cast<uint64_t>(c.overflowSuccessor);
			return f;
		}

		void Begin(ResyncExtension& ext, const void* host, int64_t seq)
		{
			RE::FrameContext c; c.host = host; c.phase = RE::FramePhase::Begin; c.seq = seq;
			Assert::IsFalse(ext.OnFrame(c), L"the seal never takes the frame over");
		}

		std::vector<std::string> StatusLines(ResyncExtension& ext, const void* host, RE::StatusKind kind)
		{
			std::vector<std::string> lines;
			RE::Context c; c.host = host;
			ext.OnStatus(c, kind, lines, nullptr, nullptr);
			return lines;
		}

		// P6-PULLDOWN: the fixture's frame rate, read from Frame()'s own timestamps (ticks per second over the
		// tick step between two frames), so no rate is restated here.
		double FixtureHz()
		{
			const RE::IngressContext a = Frame(nullptr, 1);
			const RE::IngressContext b = Frame(nullptr, 2);
			return static_cast<double>(a.ticksPerSecond) / static_cast<double>(b.timestamp - a.timestamp);
		}

		// P6-PULLDOWN: the production pulldown step.
		Vpv::Resync::PulldownStep Step(const void* host, bool resetRequest)
		{
			return Vpv::Resync::PulldownResyncStep(host, resetRequest);
		}

		TEST_CLASS(ResyncExtensionTests)
		{
		public:
			TEST_METHOD(OffBuildsNothing)
			{
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "off");
				for (int64_t s = 1; s <= 4; ++s) { RE::IngressContext c = Frame(&r, s); ext.OnIngress(c); Begin(ext, &r, s); }
				Assert::IsFalse(r.resync.Active());
				Assert::IsTrue(StatusLines(ext, &r, RE::StatusKind::Lines).empty(), L"no row anywhere in Off");
				Assert::AreEqual<uint64_t>(0, ResyncExtension::SealFor(&r)->Seals());
				Assert::AreEqual<uint64_t>(0, r.resync.PulldownCursorSeq());
			}

			TEST_METHOD(OriginalForcesOff)
			{
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "on", true);
				Assert::IsTrue(r.resync.GetMode() == VpResync::Shadow::Mode::Off);
				Apply(ext, &r, "on", false);
				Assert::IsTrue(r.resync.Driving());
			}

			TEST_METHOD(IngressMapsEveryEnqueueFact)
			{
				// The extension path and a direct Shadow fed the same facts (including sourceSeconds) record the same events.
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "shadow", false, 3);
				r.resync.SetStormSourceTime(true);
				VpResync::Shadow direct;
				direct.Configure(VpResync::Shadow::Mode::Shadow,
					FramesInFlight(AlphaQueuePolicy::HardCapacity(AlphaQueuePolicy::DEFAULT_DESIRED_DEPTH), 3, 0, 2, 0));
				direct.SetStormSourceTime(true);
				for (int64_t s = 1; s <= 12; ++s)
				{
					RE::IngressContext c = Frame(&r, s, s == 6);
					if (s == 9) { c.discontinuity = true; c.overflowSuccessor = 8; }
					const double srcSec = static_cast<double>(c.timestamp) / static_cast<double>(c.ticksPerSecond);
					ext.OnIngress(c);
					direct.OnEnqueue(FactsOf(c), 1.0, srcSec);
				}
				std::string viaExtension, viaDirect;
				Assert::IsTrue(r.resync.EventLines(viaExtension));
				Assert::IsTrue(direct.EventLines(viaDirect));
				// The era number is process-global (each Indicator gets the next one); everything after it must match.
				Assert::AreEqual(viaDirect.substr(viaDirect.find(' ')), viaExtension.substr(viaExtension.find(' ')));
				Assert::AreEqual<uint64_t>(12, r.resync.PulldownCursorSeq(), L"B2: the pulldown cursor follows the ingress");
				Assert::AreEqual<uint64_t>(0, r.resync.StormClockMissing(), L"valid source timestamps must not trigger StormClockMissing");
				Assert::AreEqual<uint64_t>(0, direct.StormClockMissing(), L"direct Shadow fed matching sourceSeconds must not trigger StormClockMissing");

				// Negative control: timestamp == 0 maps to sourceSeconds = -1.0 and increments StormClockMissing on event emission.
				RE::IngressContext missingTs = Frame(&r, 13);
				missingTs.timestamp = 0;
				missingTs.discontinuity = true;
				ext.OnIngress(missingTs);
				Assert::AreEqual<uint64_t>(1, r.resync.StormClockMissing(), L"timestamp == 0 must increment StormClockMissing");
			}

			TEST_METHOD(OneSealPerFrameInOnOnly)
			{
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "shadow");
				for (int64_t s = 1; s <= 3; ++s) { RE::IngressContext c = Frame(&r, s); ext.OnIngress(c); Begin(ext, &r, s); }
				Assert::AreEqual<uint64_t>(0, ResyncExtension::SealFor(&r)->Seals(), L"shadow never seals");
				Apply(ext, &r, "on");
				for (int64_t s = 4; s <= 8; ++s) { RE::IngressContext c = Frame(&r, s); ext.OnIngress(c); Begin(ext, &r, s); }
				Assert::AreEqual<uint64_t>(5, ResyncExtension::SealFor(&r)->Seals());
				Assert::AreEqual<uint64_t>(8, r.resyncDrive.LastSealed());
				Assert::IsTrue(r.resyncDrive.Registered() == r.resync.GetIndicator(), L"the Drive is registered by the seal's provider");
				Assert::IsFalse(ResyncExtension::StormHeld(&r));
			}

			TEST_METHOD(QueueCapacityResizesTheRingOnTheRenderThread)
			{
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "on");
				RE::QueueFacts q; q.host = &r; q.kind = RE::QueueEvent::Flush; q.generation = 2; q.frames = 64; q.text = "live queue reset";
				ext.OnQueue(q);
				RE::IngressContext c = Frame(&r, 1); c.queueGeneration = 2; ext.OnIngress(c);
				Begin(ext, &r, 1);
				Assert::IsTrue(r.resync.GetIndicator()->Capacity() >= VpIndicator::Indicator::RequiredCapacity(FramesInFlight(64, 0, 0, 2, 0)));
			}

			// P5a-rest: Reset / LiveQueueReset are now raised (the motion invalidation requests, before the generation
			// exists) and must not arm the generation: only the Flush that BeginQueueGeneration raises right after does.
			TEST_METHOD(ResetAndLiveQueueResetDoNotArmOnlyTheFlushDoes)
			{
				ResyncExtension ext;
				FakeRenderer baseline, resets;
				Apply(ext, &baseline, "on");
				Apply(ext, &resets, "on");
				RE::QueueFacts q; q.host = &resets; q.generation = 2; q.frames = 64; q.text = "renderer reset";
				q.kind = RE::QueueEvent::Reset;
				ext.OnQueue(q);
				q.kind = RE::QueueEvent::LiveQueueReset; q.text = "live queue reset";
				ext.OnQueue(q);
				for (FakeRenderer* r : { &baseline, &resets })
				{
					RE::IngressContext c = Frame(r, 1); c.queueGeneration = 2; ext.OnIngress(c);
					Begin(ext, r, 1);
				}
				Assert::AreEqual(baseline.resync.GetIndicator()->Capacity(), resets.resync.GetIndicator()->Capacity(),
					L"Reset / LiveQueueReset keep no capacity and arm nothing");
				q.kind = RE::QueueEvent::Flush; q.text = "renderer reset";
				ext.OnQueue(q);
				RE::IngressContext c = Frame(&resets, 2); c.queueGeneration = 2; ext.OnIngress(c);
				Begin(ext, &resets, 2);
				Assert::IsTrue(resets.resync.GetIndicator()->Capacity() >= VpIndicator::Indicator::RequiredCapacity(FramesInFlight(64, 0, 0, 2, 0)),
					L"the Flush keeps the queue's capacity, as before");
			}

			// M2 P5b-5 (audit F3): the backlog flush's own event (BacklogFlush, the de-judder timeline's steering) is not the
			// queue generation's Flush: it arms nothing and keeps no capacity.
			TEST_METHOD(BacklogFlushDoesNotArm)
			{
				ResyncExtension ext;
				FakeRenderer baseline, flushed;
				Apply(ext, &baseline, "on");
				Apply(ext, &flushed, "on");
				RE::QueueFacts q; q.host = &flushed; q.kind = RE::QueueEvent::BacklogFlush; q.generation = 2; q.frames = 64;
				ext.OnQueue(q);
				for (FakeRenderer* r : { &baseline, &flushed })
				{
					RE::IngressContext c = Frame(r, 1); c.queueGeneration = 2; ext.OnIngress(c);
					Begin(ext, r, 1);
				}
				Assert::AreEqual(baseline.resync.GetIndicator()->Capacity(), flushed.resync.GetIndicator()->Capacity(),
					L"BacklogFlush keeps no capacity and arms nothing");
			}

			TEST_METHOD(LateSlipsReachTheShadow)
			{
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "shadow");
				for (int64_t s = 1; s <= 4; ++s) { RE::IngressContext c = Frame(&r, s); ext.OnIngress(c); }
				std::string before; r.resync.EventLines(before);
				RE::QueueFacts d; d.host = &r; d.kind = RE::QueueEvent::Drop; d.seq = 3; d.frames = 1; d.cause = Vpv::Resync::kDropDriftDrop;
				ext.OnQueue(d);
				std::string after; r.resync.EventLines(after);
				Assert::AreNotEqual(before, after);
			}

			TEST_METHOD(InjectUnarmedIsInert)
			{
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "shadow");
				RE::Context c; c.host = &r;
				std::string reply;
				Assert::IsTrue(ext.OnCommand(c, "resync", "inject full", reply));
				Assert::AreEqual(std::string("not armed"), reply);
				Assert::IsTrue(ext.OnCommand(c, "resync.inject", "seek", reply));
				Assert::AreEqual(std::string("not armed"), reply);
				Assert::IsFalse(ext.OnCommand(c, "dejudder", "inject full", reply), L"other modules are not answered");
				Assert::IsFalse(ext.OnCommand(c, "resync", "injection", reply));
			}

			TEST_METHOD(HostsAreKeyedAndReleasedWithTheirRenderer)
			{
				ResyncExtension ext;
				const size_t before = ResyncExtension::BoundHosts();
				const void* gone = nullptr;
				{
					FakeRenderer a, b;
					gone = &a;
					Assert::AreEqual(before + 2, ResyncExtension::BoundHosts());
					Assert::IsTrue(ResyncExtension::For(&a) != ResyncExtension::For(&b));
					Apply(ext, &a, "on");
					Assert::IsTrue(a.resync.Driving());
					Assert::IsFalse(b.resync.Active(), L"settings for one renderer never reach another");
				}
				Assert::AreEqual(before, ResyncExtension::BoundHosts());
				Assert::IsNull(ResyncExtension::For(gone));
				RE::IngressContext c = Frame(gone, 1);
				ext.OnIngress(c);   // a retired host: nothing happens
			}

			// LS-IN-CAP item 5 (IN-A-10). Contract (ls-in-cap-spec.md 5, as built after the train review): the slot table holds
			// weak_ptr; off-thread readers use the state only inside a scoped Section (HostResync::inSection raised); teardown
			// unregisters, marks the state not alive, waits for inSection == 0 (unbounded: a section is a short, legitimate use),
			// then counts a STORED copy (use_count > 1 outside any section) in ResyncExtension::LeakedSnapshotsAtTeardown(), shows a
			// Fallbacks line beginning "resync_leaked_snapshot" and parks the state (never freed) so the copy stays memory-safe.
			// Asserted here:
			//   - a stored copy (LookupFor's shared_ptr, kept past the teardown) does NOT delay the destructor: it returns
			//     within kTeardownLimit, the counter rises by 1, the line shows, and the copy is inert: HostAlive() false,
			//     Sealing() false (no Shadow access), inSection 0; LookupFor(host) is null after the teardown;
			//   - negative control: no stored copy -> the destructor returns, nothing counted, no line.
			// The destructor runs on a teardown thread; if it has not returned within kTeardownLimit the test drops the copy itself
			// (so a spinning destructor ends and the thread joins) and FAILS rather than hangs.
			// kTeardownLimit (derived): with no section open the teardown is an unregister plus a count, microseconds; one frame
			// at the lowest capture rate the renderer runs is 1 / 23.976 Hz = 41.7 ms; 5 s is over 100 times that and short of the
			// test host's timeout. The base never returns while the copy is held (it spins on use_count() > 1).
			// ResetLeakedSnapshotsForTest() clears the count before (a clean start) and after (no pollution of later tests).
			// RED on the base: LeakedSnapshotsAtTeardown / ResetLeakedSnapshotsForTest / HostAlive do not exist; behaviourally the
			// destructor spins on the stored copy.
			TEST_METHOD(HostBindingTeardownWithAStoredSnapshotReturnsAndIsCountedAndTheCopyIsInert)
			{
				constexpr std::chrono::milliseconds kTeardownLimit(5000);
				ResyncExtension ext;
				FakeRenderer live;
				auto leakLineShown = [&]()
				{
					const std::string prefix = "resync_leaked_snapshot";
					for (const std::string& line : StatusLines(ext, &live, RE::StatusKind::Fallbacks))
						if (line.compare(0, prefix.size(), prefix) == 0)
							return true;
					return false;
				};
				ResyncExtension::ResetLeakedSnapshotsForTest();
				Assert::IsFalse(leakLineShown(), L"clean start: no leaked-snapshot line");
				struct ResetAtExit { ~ResetAtExit() { ResyncExtension::ResetLeakedSnapshotsForTest(); } } resetAtExit;   // also when an assert throws
				// Runs `teardown` on its own thread; true when it returned within the limit. Otherwise `unstick` runs
				// first (so the thread can finish) and the result is false.
				auto boundedTeardown = [&kTeardownLimit](const std::function<void()>& teardown, const std::function<void()>& unstick)
				{
					std::atomic<bool> returned{ false };
					std::thread worker([&]() { teardown(); returned.store(true, std::memory_order_release); });
					struct ScopedWorkerJoin
					{
						std::thread& th;
						const std::function<void()>& unstuck;
						std::atomic<bool>& done;
						~ScopedWorkerJoin() { if (th.joinable()) { if (!done.load(std::memory_order_acquire)) unstuck(); th.join(); } }
					} workerGuard{ worker, unstick, returned };
					const auto deadline = std::chrono::steady_clock::now() + kTeardownLimit;
					while (!returned.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					const bool inTime = returned.load(std::memory_order_acquire);
					if (!inTime)
						unstick();
					worker.join();
					return inTime;
				};

				// Negative control: no outstanding copy.
				{
					VpResync::Shadow shadow;
					VpResync::Drive drive;
					int key = 0;
					std::unique_ptr<Vpv::Resync::HostBinding> binding(new Vpv::Resync::HostBinding(&key, shadow, drive));
					Assert::IsTrue(binding->Registered());
					const uint64_t before = ResyncExtension::LeakedSnapshotsAtTeardown();
					Assert::IsTrue(boundedTeardown([&]() { binding.reset(); }, []() {}), L"no copy: the destructor returns");
					Assert::AreEqual<uint64_t>(before, ResyncExtension::LeakedSnapshotsAtTeardown(),
						L"negative control: no outstanding copy, nothing counted");
					Assert::IsFalse(leakLineShown(), L"negative control: no leak, no Fallbacks line");
				}

				// A snapshot copy that is never released before the teardown.
				VpResync::Shadow shadow;
				VpResync::Drive drive;
				int key = 0;
				std::unique_ptr<Vpv::Resync::HostBinding> binding(new Vpv::Resync::HostBinding(&key, shadow, drive));
				Assert::IsTrue(binding->Registered());
				std::shared_ptr<Vpv::Resync::HostResync> leaked = ResyncExtension::LookupFor(&key);
				Assert::IsTrue(leaked != nullptr, L"the stored snapshot copy");
				Assert::IsTrue(leaked->HostAlive(), L"alive while the binding lives");
				const uint64_t before = ResyncExtension::LeakedSnapshotsAtTeardown();
				const bool inTime = boundedTeardown([&]() { binding.reset(); }, [&]() { leaked.reset(); });
				Assert::IsTrue(inTime, L"a stored snapshot copy must not hold up the HostBinding destructor");
				Assert::AreEqual<uint64_t>(before + 1, ResyncExtension::LeakedSnapshotsAtTeardown(),
					L"the destructor that met an outstanding copy is counted once");
				Assert::IsNull(ResyncExtension::For(&key), L"the host is unregistered all the same");
				Assert::IsTrue(ResyncExtension::LookupFor(&key) == nullptr, L"LookupFor finds nothing after the teardown");
				Assert::IsFalse(leaked->HostAlive(), L"the stored copy is inert: not alive");
				Assert::IsFalse(leaked->Sealing(), L"the stored copy is inert: not sealing (no Shadow access)");
				Assert::AreEqual(0, static_cast<int>(leaked->inSection.load()), L"the stored copy holds no section");
				Assert::IsTrue(leakLineShown(), L"the leak is a visible Fallbacks line (resync_leaked_snapshot ...)");
				leaked.reset();
				ResyncExtension::ResetLeakedSnapshotsForTest();
				Assert::IsFalse(leakLineShown(), L"reset for the following tests");
			}

			// LS-IN-CAP item 5 (IN-A-10), the other half of the contract: teardown waits for an OPEN reader section to end.
			// A live Section is internal to ResyncExtension.cpp (made only by SnapshotFor), so a helper thread stands in for one by
			// raising HostResync::inSection on a stored copy - exactly the counter a Section raises - and lowering it on command.
			// Bars (derived): with no section open the destructor returns in microseconds (the negative control of the method
			// above); kHeld = 300 ms is over 7 frames at 23.976 Hz, so a destructor still running after kHeld is waiting on the
			// section, not slow. After the section ends it must return within kTeardownLimit (5 s, as above); otherwise the test
			// lowers the counter and drops the copy itself so the thread can join, and FAILS rather than hangs.
			// After the wait the stored copy counts once (+1, line shown) and is inert; ResetLeakedSnapshotsForTest clears it.
			// RED on the base: inSection / HostAlive / LeakedSnapshotsAtTeardown do not exist.
			TEST_METHOD(HostBindingTeardownWaitsForAnOpenSectionThenCountsTheStoredCopy)
			{
				constexpr std::chrono::milliseconds kHeld(300);
				constexpr std::chrono::milliseconds kTeardownLimit(5000);
				ResyncExtension ext;
				FakeRenderer live;
				auto leakLineShown = [&]()
				{
					const std::string prefix = "resync_leaked_snapshot";
					for (const std::string& line : StatusLines(ext, &live, RE::StatusKind::Fallbacks))
						if (line.compare(0, prefix.size(), prefix) == 0)
							return true;
					return false;
				};
				ResyncExtension::ResetLeakedSnapshotsForTest();
				struct ResetAtExit { ~ResetAtExit() { ResyncExtension::ResetLeakedSnapshotsForTest(); } } resetAtExit;   // also when an assert throws

				VpResync::Shadow shadow;
				VpResync::Drive drive;
				int key = 0;
				std::unique_ptr<Vpv::Resync::HostBinding> binding(new Vpv::Resync::HostBinding(&key, shadow, drive));
				Assert::IsTrue(binding->Registered());
				std::shared_ptr<Vpv::Resync::HostResync> copy = ResyncExtension::LookupFor(&key);
				Assert::IsTrue(copy != nullptr, L"the stored copy the stand-in section is raised on");

				// The stand-in reader section on a helper thread: raise, hold until told, lower.
				std::atomic<bool> raised{ false }, endSection{ false }, lowered{ false };
				std::thread reader([copy, &raised, &endSection, &lowered]()
				{
					copy->inSection.fetch_add(1, std::memory_order_acq_rel);
					raised.store(true, std::memory_order_release);
					while (!endSection.load(std::memory_order_acquire))
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					copy->inSection.fetch_sub(1, std::memory_order_acq_rel);
					lowered.store(true, std::memory_order_release);
				});
				struct ScopedReaderJoin
				{
					std::atomic<bool>& stopFlag;
					std::thread& th;
					~ScopedReaderJoin() { stopFlag.store(true, std::memory_order_release); if (th.joinable()) th.join(); }
				} readerGuard{ endSection, reader };
				while (!raised.load(std::memory_order_acquire))
					std::this_thread::sleep_for(std::chrono::milliseconds(1));

				const uint64_t before = ResyncExtension::LeakedSnapshotsAtTeardown();
				std::atomic<bool> returned{ false };
				std::thread teardown([&]() { binding.reset(); returned.store(true, std::memory_order_release); });
				struct ScopedTeardownJoin
				{
					std::atomic<bool>& stopFlag;
					std::shared_ptr<Vpv::Resync::HostResync>& held;
					std::thread& th;
					~ScopedTeardownJoin() { stopFlag.store(true, std::memory_order_release); if (th.joinable()) { held.reset(); th.join(); } }
				} teardownGuard{ endSection, copy, teardown };
				std::this_thread::sleep_for(kHeld);
				const bool returnedWhileHeld = returned.load(std::memory_order_acquire);
				endSection.store(true, std::memory_order_release);
				const auto deadline = std::chrono::steady_clock::now() + kTeardownLimit;
				while (!returned.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				const bool returnedAfter = returned.load(std::memory_order_acquire);
				reader.join();
				if (!returnedAfter)
					copy.reset();   // unstick a destructor still waiting on the copy, so the join cannot hang
				teardown.join();
				Assert::IsFalse(returnedWhileHeld, L"the destructor must wait while a reader section is open");
				Assert::IsTrue(lowered.load(), L"the stand-in section ended");
				Assert::IsTrue(returnedAfter, L"once the section ended the destructor returns");
				Assert::AreEqual<uint64_t>(before + 1, ResyncExtension::LeakedSnapshotsAtTeardown(),
					L"after the wait the stored copy is counted once");
				Assert::IsTrue(leakLineShown(), L"and shown (resync_leaked_snapshot ...)");
				Assert::IsTrue(ResyncExtension::LookupFor(&key) == nullptr, L"unregistered");
				Assert::IsFalse(copy->HostAlive(), L"the stored copy is inert: not alive");
				Assert::IsFalse(copy->Sealing(), L"the stored copy is inert: not sealing");
				Assert::AreEqual(0, copy->inSection.load(), L"no section left open");
				copy.reset();
				ResyncExtension::ResetLeakedSnapshotsForTest();
				Assert::IsFalse(leakLineShown(), L"reset for the following tests");
			}

			// LS-IN-CAP item 5, R7 M1 (a): a HostBinding torn down FROM INSIDE a reader section on the same thread. The section
			// cannot finish before the teardown returns, so the destructor waits only for OTHER threads' sections and parks the
			// state; ResyncExtension::TeardownsInsideSection() counts it and the Fallbacks status shows a line beginning
			// "resync_teardown_in_section"; LeakedSnapshotsAtTeardown is unchanged (it is not a stored copy).
			// The section is a real one, not a stand-in: the thread-local record is private to ResyncExtension.cpp, so raising
			// inSection by hand would not be on that record. ResyncExtension::OnFrame (Begin) takes the host's state through
			// SnapshotFor (a Section) and calls the FrameSeal subscribers inside it, so a subscriber that destroys the binding is
			// a teardown inside a section on the render thread.
			// Fail, never hang: the frame runs on a worker thread; if it has not returned within kTeardownLimit (5 s, derived as in
			// the methods above) the worker is detached - everything it touches is owned by a shared_ptr it holds - and the test
			// FAILS. ResetLeakedSnapshotsForTest clears both counters before and after.
			// RED on the base: TeardownsInsideSection / ResetLeakedSnapshotsForTest do not exist (and the base destructor would
			// spin forever on the frame's own copy).
			TEST_METHOD(HostBindingTeardownInsideItsOwnSectionReturnsAndIsCountedNotLeaked)
			{
				constexpr std::chrono::milliseconds kTeardownLimit(5000);
				ResyncExtension statusExt;
				FakeRenderer live;
				auto lineShown = [&](const std::string& prefix)
				{
					for (const std::string& line : StatusLines(statusExt, &live, RE::StatusKind::Fallbacks))
						if (line.compare(0, prefix.size(), prefix) == 0)
							return true;
					return false;
				};
				ResyncExtension::ResetLeakedSnapshotsForTest();
				struct ResetAtExit { ~ResetAtExit() { ResyncExtension::ResetLeakedSnapshotsForTest(); } } resetAtExit;   // also when an assert throws
				Assert::IsFalse(lineShown("resync_teardown_in_section"), L"clean start: no teardown-in-section line");

				struct Rig
				{
					ResyncExtension ext;
					VpResync::Shadow shadow;
					VpResync::Drive drive;
					int key = 0;
					std::unique_ptr<Vpv::Resync::HostBinding> binding;
					std::atomic<int> tornInCallback{ 0 };
					std::atomic<bool> returned{ false };
				};
				std::shared_ptr<Rig> rig = std::make_shared<Rig>();
				rig->binding.reset(new Vpv::Resync::HostBinding(&rig->key, rig->shadow, rig->drive));
				Assert::IsTrue(rig->binding->Registered());
				Apply(rig->ext, &rig->key, "on");
				VpSeal::FrameSeal* seal = ResyncExtension::SealFor(&rig->key);
				Assert::IsNotNull(seal, L"the host's FrameSeal");
				Rig* raw = rig.get();
				seal->Subscribe("ls-in-cap teardown inside section", [raw](const std::shared_ptr<VpIndicator::Indicator>&, uint64_t, VpSeal::FrameSeal::Changed)
				{
					if (raw->tornInCallback.fetch_add(1) == 0)
						raw->binding.reset();   // the teardown, inside OnFrame's section, on this thread
				});
				for (int64_t s = 1; s <= 2; ++s)
				{
					RE::IngressContext c = Frame(&rig->key, s);
					rig->ext.OnIngress(c);
				}
				const uint64_t leakedBefore = ResyncExtension::LeakedSnapshotsAtTeardown();
				const uint64_t insideBefore = ResyncExtension::TeardownsInsideSection();
				std::thread frame([rig]()
				{
					RE::FrameContext c;
					c.host = &rig->key;
					c.phase = RE::FramePhase::Begin;
					c.seq = 1;
					rig->ext.OnFrame(c);
					rig->returned.store(true, std::memory_order_release);
				});
				const auto deadline = std::chrono::steady_clock::now() + kTeardownLimit;
				while (!rig->returned.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				const bool inTime = rig->returned.load(std::memory_order_acquire);
				if (inTime)
					frame.join();
				else
					frame.detach();   // it owns `rig`; the test fails below instead of hanging
				Assert::IsTrue(inTime, L"a teardown from inside its own section must return (it cannot wait for itself)");
				Assert::AreEqual(1, rig->tornInCallback.load(), L"the subscriber ran inside the frame's section and tore the binding down");
				Assert::IsTrue(rig->binding == nullptr, L"the binding is gone");
				Assert::AreEqual<uint64_t>(insideBefore + 1, ResyncExtension::TeardownsInsideSection(), L"counted as a teardown inside a section");
				Assert::IsTrue(lineShown("resync_teardown_in_section"), L"and shown (resync_teardown_in_section ...)");
				Assert::AreEqual<uint64_t>(leakedBefore, ResyncExtension::LeakedSnapshotsAtTeardown(), L"not counted as a leaked stored copy");
				Assert::IsTrue(ResyncExtension::LookupFor(&rig->key) == nullptr, L"unregistered");
				ResyncExtension::ResetLeakedSnapshotsForTest();
				Assert::IsFalse(lineShown("resync_teardown_in_section"), L"reset for the following tests");
			}

			// LS-IN-CAP item 5, R7 M1 (b): sections that END just before or while the teardown runs leave no stored copy, so
			// nothing is counted. ~Section releases its strong reference BEFORE it lowers inSection; the reverse order lets the
			// destructor see inSection == 0 while the section's reference is still alive and count a false leak.
			// Deterministic part: one public call (StormHeld, a section) on another thread, joined, then the teardown.
			// Race part: kRounds bindings, each torn down while a reader thread keeps entering and leaving sections through
			// StormHeld(host); every round's leak delta must be 0 (a wrong order shows as a count > 0 in a round where the race hits;
			// a stress check: it can pass on a wrong order when the race never hits, never fail on a right one).
			// kRounds = 200: each round is a few microseconds of teardown against a reader looping without sleeps.
			// Negative control: the same rounds count nothing for teardowns inside a section either.
			// RED on the base: ResetLeakedSnapshotsForTest / TeardownsInsideSection do not exist.
			TEST_METHOD(SectionsEndedBeforeOrDuringTeardownCountNoLeak)
			{
				constexpr int kRounds = 200;
				ResyncExtension::ResetLeakedSnapshotsForTest();
				struct ResetAtExit { ~ResetAtExit() { ResyncExtension::ResetLeakedSnapshotsForTest(); } } resetAtExit;   // also when an assert throws
				const uint64_t leakedBefore = ResyncExtension::LeakedSnapshotsAtTeardown();
				const uint64_t insideBefore = ResyncExtension::TeardownsInsideSection();
				{
					VpResync::Shadow shadow;
					VpResync::Drive drive;
					int key = 0;
					std::unique_ptr<Vpv::Resync::HostBinding> binding(new Vpv::Resync::HostBinding(&key, shadow, drive));
					std::thread reader([&key]() { (void)ResyncExtension::StormHeld(&key); });
					reader.join();
					binding.reset();
					Assert::AreEqual<uint64_t>(leakedBefore, ResyncExtension::LeakedSnapshotsAtTeardown(),
						L"a section that ended before the teardown is no leak");
				}
				int leakyRounds = 0;
				for (int round = 0; round < kRounds; ++round)
				{
					VpResync::Shadow shadow;
					VpResync::Drive drive;
					int key = 0;
					std::unique_ptr<Vpv::Resync::HostBinding> binding(new Vpv::Resync::HostBinding(&key, shadow, drive));
					std::atomic<bool> stop{ false }, started{ false };
					std::thread reader([&]()
					{
						while (!stop.load(std::memory_order_acquire))
						{
							(void)ResyncExtension::StormHeld(&key);
							started.store(true, std::memory_order_release);
						}
					});
					struct ScopedStopJoin
					{
						std::atomic<bool>& flag;
						std::thread& th;
						~ScopedStopJoin() { flag.store(true, std::memory_order_release); if (th.joinable()) th.join(); }
					} readerGuard{ stop, reader };
					while (!started.load(std::memory_order_acquire))
						std::this_thread::yield();
					const uint64_t before = ResyncExtension::LeakedSnapshotsAtTeardown();
					binding.reset();
					stop.store(true, std::memory_order_release);
					reader.join();
					if (ResyncExtension::LeakedSnapshotsAtTeardown() != before)
						++leakyRounds;
				}
				Assert::AreEqual(0, leakyRounds, L"sections ending during the teardown never count a stored-copy leak");
				Assert::AreEqual<uint64_t>(leakedBefore, ResyncExtension::LeakedSnapshotsAtTeardown());
				Assert::AreEqual<uint64_t>(insideBefore, ResyncExtension::TeardownsInsideSection(),
					L"negative control: no teardown ran inside a section of its own thread");
			}

			TEST_METHOD(SignalRateIsBillsValueUnlessDriving)
			{
				ResyncExtension ext;
				FakeRenderer r;
				RE::Context c; c.host = &r;
				Apply(ext, &r, "off");
				Assert::AreEqual(29.97, ext.OnResolve(RE::Resolve::SourceSignalRate, c, 29.97));
				Apply(ext, &r, "shadow");
				Assert::AreEqual(29.97, ext.OnResolve(RE::Resolve::SourceSignalRate, c, 29.97));
				Assert::AreEqual(60.0, ext.OnResolve(RE::Resolve::DisplayRefreshRate, c, 60.0));
				RE::Context none;
				Assert::AreEqual(25.0, ext.OnResolve(RE::Resolve::SourceSignalRate, none, 25.0));

				// Drive ingress at 59.94 Hz (60000/1001) across >10 s to fill the windowed rate.
				for (int64_t s = 1; s <= 620; ++s)
				{
					RE::IngressContext ic = Frame(&r, s);
					ic.ticksPerSecond = 60000;
					ic.timestamp = s * 1001;
					ic.measuredRateHz = 59.94;
					ext.OnIngress(ic);
				}
				constexpr double kExactNtscHz = 60000.0 / 1001.0;
				Assert::AreEqual(kExactNtscHz, r.resync.WindowedRateHz(), 1e-9, L"windowed rate populated at exact 60000/1001 Hz");
				Assert::AreEqual(29.97, ext.OnResolve(RE::Resolve::SourceSignalRate, c, 29.97), 1e-12,
					L"shadow still returns Bill's fallback rate when window is populated");
				Apply(ext, &r, "on");
				Assert::AreEqual(kExactNtscHz, ext.OnResolve(RE::Resolve::SourceSignalRate, c, 29.97), 1e-9,
					L"driving returns the populated exact 60000/1001 Hz windowed rate");
			}

			TEST_METHOD(PulldownStepKeepsTodaysRules)
			{
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "shadow");
				Vpv::Resync::PulldownStep step = Vpv::Resync::PulldownResyncStep(&r, true);
				Assert::IsTrue(step.reset && !step.driving && !step.relatchTiming);
				step = Vpv::Resync::PulldownResyncStep(&r, false);
				Assert::IsFalse(step.reset || step.driving || step.relatchTiming);
				step = Vpv::Resync::PulldownResyncStep(nullptr, true);
				Assert::IsTrue(step.reset, L"no renderer: the request still resets, as before");
				Apply(ext, &r, "on");
				RE::IngressContext c = Frame(&r, 1); ext.OnIngress(c);
				step = Vpv::Resync::PulldownResyncStep(&r, false);
				Assert::IsTrue(step.driving);
				Assert::IsFalse(step.reset, L"entering on only latches");
				// A ring resize (new era) between two pulldown steps only re-latches: no reset from the restart.
				RE::QueueFacts q; q.host = &r; q.kind = RE::QueueEvent::Flush; q.generation = 1; q.frames = 64; q.text = "renderer reset";
				ext.OnQueue(q);
				Begin(ext, &r, 1);
				RE::IngressContext c2 = Frame(&r, 2); ext.OnIngress(c2);
				step = Vpv::Resync::PulldownResyncStep(&r, false);
				Assert::IsFalse(step.reset, L"an era change is a latch, not a reset");
			}

			TEST_METHOD(StatusLinesRoundTripIntoTheRendererLines)
			{
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "shadow");
				RE::IngressContext c = Frame(&r, 1); ext.OnIngress(c);
				const std::vector<std::string> lines = StatusLines(ext, &r, RE::StatusKind::Lines);
				Assert::AreEqual<size_t>(2, lines.size());
				VpStatusText::RendererLines<char> out;
				VpStatusText::SetExtensionLines(out, lines, [](const std::string& s) { return s; });
				std::string events;
				r.resync.EventLines(events);
				Assert::IsTrue(out.resync.known && out.resyncEvents.known);
				Assert::AreEqual(events, out.resyncEvents.text, L"shadow: the events line is unchanged");
				Assert::IsTrue(StatusLines(ext, &r, RE::StatusKind::Fallbacks).empty(), L"no fallback in shadow");
			}

			TEST_METHOD(RefusalCodesAreAccepted)
			{
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "shadow");
				(void)VpResync::RefusalNote::Take();   // clear any prior process-global note
				RE::LifecycleFacts f; f.host = &r; f.kind = RE::Lifecycle::StateRefused;
				f.code = Vpv::Resync::kRefusalInitRace; ext.OnLifecycle(f);
				Assert::IsTrue(VpResync::RefusalNote::Take() == VpResync::RefusalReason::InitRace,
					L"kRefusalInitRace must set RefusalReason::InitRace");
				f.code = Vpv::Resync::kRefusalSettingsRebuild; ext.OnLifecycle(f);
				Assert::IsTrue(VpResync::RefusalNote::Take() == VpResync::RefusalReason::SettingsRebuild,
					L"kRefusalSettingsRebuild must set RefusalReason::SettingsRebuild");
				f.code = Vpv::Resync::kRefusalClassify; ext.OnLifecycle(f);   // no states given: ignored
				Assert::IsTrue(VpResync::RefusalNote::Take() == VpResync::RefusalReason::None,
					L"kRefusalClassify without states must not set a refusal note");
				RE::LifecycleFacts a; a.host = &r; a.kind = RE::Lifecycle::StateAccepted; a.subject = &r;
				ext.OnLifecycle(a);
				Assert::AreEqual(reinterpret_cast<uint64_t>(&r), r.resync.Arms().Read(VpResync::ArmBox::State).key,
					L"StateAccepted must arm ArmBox::State with subject key");
				Assert::AreEqual(0ull, ResyncExtension::ContainedFaults(&r));
			}

			TEST_METHOD(ContainedFaultsAreVisible)
			{
				ResyncExtension ext;
				FakeRenderer r;
				const unsigned long long before = ResyncExtension::ContainedFaults(&r);
				std::vector<std::string> none;
				RE::Context c; c.host = &r;
				ext.OnStatus(c, RE::StatusKind::WorkerFault, none, "resync", "exception");
				Assert::AreEqual(before + 1, ResyncExtension::ContainedFaults(&r));
				const std::vector<std::string> fb = StatusLines(ext, &r, RE::StatusKind::Fallbacks);
				Assert::IsTrue(!fb.empty() && fb[0].compare(0, 14, "resync_fault (") == 0);
				// W1-C2a A5: the reason's "; " is inside the parentheses, so the heading parser sees ONE id.
				const std::vector<std::string> ids = FallbackStatus::Ids(std::string(FallbackStatus::kHeading) + fb[0]);
				Assert::AreEqual(size_t(1), ids.size());
				Assert::AreEqual(std::string("resync_fault"), ids[0]);
				std::string reply;
				Apply(ext, &r, "off");
				Assert::IsTrue(ext.OnCommand(c, "resync", "inject full", reply));
			}

			// Slice 6 BLK-01: Sealing() separates FrameSeal demand from Driving() across off/shadow/on,
			// keeping PulldownResyncStep / StormHold / Driving strictly OFF until configuredMode == On and
			// disclosing "(seal raised by analysis_lane)" on status lines.
			TEST_METHOD(SealDemandSeparatesSealingFromDrivingAcrossOffShadowOn)
			{
				ResyncExtension ext;
				FakeRenderer r;
				auto sealing = [&]() { auto h = ResyncExtension::LookupFor(&r); return h && h->Sealing(); };
				Apply(ext, &r, "off");
				Assert::IsFalse(sealing());
				Assert::IsFalse(r.resync.Driving());

				ResyncExtension::SetSealDemand(&r, true);
				Begin(ext, &r, 1);
				Assert::IsTrue(sealing(), L"seal demand enables Sealing under resync_event=off");
				Assert::IsFalse(r.resync.Driving(), L"BLK-01: seal demand must NOT promote Driving under resync_event=off");
				Assert::IsFalse(r.resync.Active(), L"B10 M-1: seal demand must NOT activate Shadow under resync_event=off");
				Assert::IsFalse(Vpv::Resync::PulldownResyncStep(&r, false).driving);
				const std::vector<std::string> offLines = StatusLines(ext, &r, RE::StatusKind::Lines);
				Assert::AreEqual<size_t>(1u, offLines.size(), L"B10 M-1: seal-only mode emits status disclosure only, no resync_events");
				Assert::IsTrue(offLines[0].find("off (seal raised by analysis_lane)") != std::string::npos,
					L"BLK-01 / B10 M-1: status must disclose off (seal raised by analysis_lane)");

				Apply(ext, &r, "shadow");
				Begin(ext, &r, 2);
				Assert::IsTrue(sealing(), L"BLK-01: resync_event=shadow keeps Sealing active");
				Assert::IsTrue(r.resync.Active(), L"explicit resync_event=shadow activates Shadow");
				Assert::IsFalse(r.resync.Driving(), L"BLK-01: resync_event=shadow must NOT drive");
				Assert::IsNull(r.resyncDrive.Registered().get(), L"shadow seal-only must not register ResyncDrive");
				Assert::AreEqual<uint64_t>(0u, r.resync.GetIndicator()->LastSealed(),
					L"shadow seal-only uses dedicated seal-only Indicator so Shadow Indicator stays unobserved for later -> on");
				const std::vector<std::string> shadowLines = StatusLines(ext, &r, RE::StatusKind::Lines);
				Assert::IsFalse(shadowLines.empty());
				Assert::IsTrue(shadowLines[0].find("(seal raised by analysis_lane)") != std::string::npos);

				Apply(ext, &r, "on");
				Begin(ext, &r, 3);
				Assert::IsTrue(sealing());
				Assert::IsTrue(r.resync.Driving(), L"explicit resync_event=on drives resync readers");
				Assert::IsTrue(Vpv::Resync::PulldownResyncStep(&r, false).driving);
				Assert::IsTrue(r.resyncDrive.Registered() == r.resync.GetIndicator(), L"shadow -> on binds ResyncDrive");
				Assert::IsTrue(r.resyncDrive.ReaderIndex(VpResync::Reader::LedDrive) >= 0,
					L"shadow (with seal demand) -> on must register ResyncDrive readers without rejection");
				Assert::AreEqual<uint32_t>(0u, r.resync.GetIndicator()->RejectedReaders(),
					L"zero rejected readers on shadow -> on transition");

				// Trigger a live FULL while Driving(): RenderAhead consumes it, LedDrive leaves it pending.
				RE::IngressContext cOn = Frame(&r, 4);
				cOn.queueGeneration = 2;
				ext.OnIngress(cOn);
				Begin(ext, &r, 4);
				Assert::IsTrue((r.resyncDrive.Take(VpResync::Reader::RenderAhead) & VpIndicator::Bit(VpIndicator::kFull)) != 0u,
					L"Driving() delivers live kFull to ResyncDrive");

				// Live transition on -> shadow detaches ResyncDrive (drops pending masks & stops delivery) while keeping Sealing().
				Apply(ext, &r, "shadow");
				Assert::IsFalse(r.resync.Driving(), L"on -> shadow stops Driving");
				Assert::IsTrue(r.resync.Active(), L"on -> shadow keeps Shadow active");
				Assert::IsFalse(Vpv::Resync::PulldownResyncStep(&r, false).driving);
				Assert::AreEqual<VpIndicator::CounterMask>(0u, r.resyncDrive.Take(VpResync::Reader::LedDrive),
					L"on -> shadow Detach() must drop unconsumed pending resync masks");

				// NEW-02: returning on -> shadow -> on must NOT resurrect unconsumed DV pending mask from seq 4.
				Apply(ext, &r, "on");
				const VpDvResync::Reader::Pending afterShadowReturn = ResyncExtension::TakeDvPending(&r);
				Assert::IsFalse(afterShadowReturn.relatch || afterShadowReturn.hold,
					L"NEW-02: on -> shadow -> on must drop unconsumed DV pending mask from before leaving Driving()");
				Apply(ext, &r, "shadow");

				// Another live FULL during shadow must NOT be delivered to ResyncDrive even though FrameSeal keeps sealing.
				RE::IngressContext cSh = Frame(&r, 5);
				cSh.queueGeneration = 3;
				ext.OnIngress(cSh);
				Begin(ext, &r, 5);
				Assert::IsTrue(sealing(), L"shadow with seal demand keeps sealing");
				Assert::AreEqual<VpIndicator::CounterMask>(0u, r.resyncDrive.Take(VpResync::Reader::RenderAhead),
					L"shadow must NOT deliver live kFull to ResyncDrive");
				const VpDvResync::Reader::Pending duringShadow = ResyncExtension::TakeDvPending(&r);
				Assert::IsFalse(duringShadow.relatch || duringShadow.hold,
					L"shadow must NOT deliver live kFull to TakeDvPending");

				// Negative control: returning to `on` and sealing a fresh FULL DOES deliver TakeDvPending.
				Apply(ext, &r, "on");
				ResyncExtension::SetDvRelatchWired(&r, true);
				RE::IngressContext cReturn = Frame(&r, 6);
				cReturn.queueGeneration = 4;
				ext.OnIngress(cReturn);
				Begin(ext, &r, 6);
				const VpDvResync::Reader::Pending freshOn = ResyncExtension::TakeDvPending(&r);
				Assert::IsTrue(freshOn.relatch && (freshOn.counters & VpIndicator::Bit(VpIndicator::kFull)) != 0u,
					L"negative control: fresh kFull sealed after returning to on must still be delivered");

				ResyncExtension::SetSealDemand(&r, false);
				Apply(ext, &r, "off");
				Begin(ext, &r, 7);
				Assert::IsFalse(sealing());
				Assert::IsFalse(r.resync.Active());
				Assert::IsFalse(r.resync.Driving());
			}

			// B10 M-1: resync_event=off with analysis_lane seal demand seals FrameSeal on a dedicated Indicator
			// with ZERO Shadow::OnEnqueue activity and ZERO shadow log lines; same-input negative control with
			// resync_event=shadow DOES enqueue and emit shadow log lines.
			TEST_METHOD(OffWithSealDemandSealsWithoutShadowEnqueueOrLogs)
			{
				struct LogCapture
				{
					static std::mutex& Mutex() { static std::mutex m; return m; }
					static std::vector<std::string>& Lines() { static std::vector<std::string> v; return v; }
					static void __cdecl Sink(const char* msg)
					{
						if (!msg) return;
						std::lock_guard<std::mutex> lock(Mutex());
						Lines().emplace_back(msg);
					}
					LogCapture()
					{
						{ std::lock_guard<std::mutex> lock(Mutex()); Lines().clear(); }
						DebugLog::SetExternalSink(&Sink);
					}
					~LogCapture()
					{
						DebugLog::SetExternalSink(nullptr);
					}
					size_t CountContaining(const char* needle) const
					{
						std::lock_guard<std::mutex> lock(Mutex());
						size_t n = 0;
						for (const std::string& s : Lines())
							if (s.find(needle) != std::string::npos)
								++n;
						return n;
					}
					void Clear()
					{
						std::lock_guard<std::mutex> lock(Mutex());
						Lines().clear();
					}
				};

				LogCapture capture;
				ResyncExtension ext;
				FakeRenderer r;
				int laneProviderCalls = 0;
				uint64_t laneSubscriberSeals = 0;
				VpSeal::FrameSeal* seal = ResyncExtension::SealFor(&r);
				Assert::IsNotNull(seal);
				seal->AddProvider("test-lane", [&](const std::shared_ptr<VpIndicator::Indicator>& ind) {
					if (ind) ++laneProviderCalls;
				});
				seal->Subscribe("test-lane", [&](const std::shared_ptr<VpIndicator::Indicator>&, uint64_t, VpIndicator::CounterMask) {
					++laneSubscriberSeals;
				});

				// Under resync_event=off + sealDemanded=true: FrameSeal runs, Shadow stays Off (0 OnEnqueue, 0 logs).
				Apply(ext, &r, "off");
				ResyncExtension::SetSealDemand(&r, true, true);
				for (int64_t s = 1; s <= 6; ++s)
				{
					RE::IngressContext ic = Frame(&r, s, s == 4);
					ext.OnIngress(ic);
					Begin(ext, &r, s);
				}
				Assert::IsTrue(ResyncExtension::For(&r)->Sealing(), L"seal-only mode must seal");
				Assert::IsFalse(r.resync.Active(), L"B10 M-1: resync_event=off must keep Shadow inactive");
				Assert::IsFalse(r.resync.Driving(), L"B10 M-1: resync_event=off must not drive");
				Assert::AreEqual<uint64_t>(0ull, r.resync.PulldownCursorSeq(), L"B10 M-1: Off must not run OnIngress/NoteEnqueued");
				std::string offEvents;
				Assert::IsFalse(r.resync.EventLines(offEvents), L"B10 M-1: Off must record zero shadow events");
				Assert::AreEqual<size_t>(0u, capture.CountContaining("Resync"), L"B10 M-1: Off with seal demand must emit 0 Resync log lines");
				Assert::AreEqual<uint64_t>(6ull, seal->Seals(), L"FrameSeal must seal every frame in seal-only mode");
				Assert::AreEqual(1, laneProviderCalls, L"lane provider must be registered on seal-only Indicator");
				Assert::AreEqual<uint64_t>(6ull, laneSubscriberSeals, L"lane subscriber must receive every seal");

				// Same-input negative control (Rule 3): switching ONLY to resync_event=shadow activates Shadow & logs.
				capture.Clear();
				Apply(ext, &r, "shadow");
				for (int64_t s = 7; s <= 12; ++s)
				{
					RE::IngressContext ic = Frame(&r, s, s == 10);
					ext.OnIngress(ic);
					Begin(ext, &r, s);
				}
				Assert::IsTrue(r.resync.Active(), L"negative control: shadow mode activates Shadow");
				Assert::IsTrue(r.resync.PulldownCursorSeq() >= 12ull, L"negative control: shadow runs OnIngress");
				std::string shadowEvents;
				Assert::IsTrue(r.resync.EventLines(shadowEvents) && !shadowEvents.empty(), L"negative control: shadow records events");
				Assert::IsTrue(capture.CountContaining("Resync") > 0u, L"negative control: shadow emits Resync log lines");
				Assert::AreEqual<uint64_t>(12ull, seal->Seals(), L"FrameSeal continues across off -> shadow");
				Assert::AreEqual(1, laneProviderCalls, L"off -> shadow stays on dedicated seal-only Indicator (no premature Shadow observe)");
				Assert::AreEqual<uint64_t>(0ull, r.resync.GetIndicator()->LastSealed(), L"Shadow Indicator stays unobserved during shadow");

				// Transitioning shadow -> on swaps FrameSeal onto Shadow's unobserved Indicator and re-registers lane provider cleanly.
				Apply(ext, &r, "on");
				Begin(ext, &r, 13);
				Assert::AreEqual<uint64_t>(13ull, seal->Seals(), L"FrameSeal continues across shadow -> on era swap");
				Assert::AreEqual(2, laneProviderCalls, L"shadow -> on era swap re-registers lane provider cleanly");
				Assert::AreEqual<uint32_t>(0u, r.resync.GetIndicator()->RejectedReaders(), L"shadow -> on registers readers with 0 rejections");
			}

			// Slice 6 MED-01 / IN-12 (Rule 3): 10x quiet + 10x under-load concurrent SetSealDemand vs render-thread
			// OnFrame(Begin) + OnIngress + Take must never race or fault and must hold exact post-join invariants.
			TEST_METHOD(ConcurrentSetSealDemandAndFrameBeginRaceFreeQuietAndUnderLoad)
			{
				const unsigned long long faultsBefore = ResyncExtension::ContainedFaults(nullptr);
				for (int pass = 0; pass < 20; ++pass)
				{
					const bool underLoad = pass >= 10;
					const bool driveMode = (pass % 2) == 1;
					ResyncExtension ext;
					FakeRenderer r;
					Apply(ext, &r, driveMode ? "on" : "off");
					std::atomic<bool> stop{ false };
					std::atomic<uint64_t> sink{ 0 };
					std::vector<std::thread> loadThreads;
					struct ScopedPoolJoin
					{
						std::atomic<bool>& stopFlag;
						std::vector<std::thread>& threads;
						~ScopedPoolJoin() { stopFlag.store(true, std::memory_order_release); for (std::thread& t : threads) if (t.joinable()) t.join(); }
					} loadGuard{ stop, loadThreads };
					if (underLoad)
					{
						for (int t = 0; t < 2; ++t)
							loadThreads.emplace_back([&]() {
								uint64_t x = 1;
								while (!stop.load(std::memory_order_acquire))
									x = x * 6364136223846793005ull + 1ull;
								sink.fetch_add(x, std::memory_order_relaxed);
							});
					}
					struct ScopedThreadJoin { std::thread& th; ~ScopedThreadJoin() { if (th.joinable()) th.join(); } };
					std::thread demandThread([&]() {
						for (int i = 0; i < 200; ++i)
							ResyncExtension::SetSealDemand(&r, (i & 1) == 0);
					});
					ScopedThreadJoin demandGuard{ demandThread };
					std::thread ingressThread([&]() {
						for (int64_t s = 1; s <= 200; ++s)
						{
							RE::IngressContext ic = Frame(&r, s);
							ext.OnIngress(ic);
						}
					});
					ScopedThreadJoin ingressGuard{ ingressThread };
					uint64_t driveTakes = 0;
					for (int64_t s = 1; s <= 200; ++s)
					{
						Begin(ext, &r, s);
						if (r.resync.Driving())
						{
							(void)r.resyncDrive.Take(VpResync::Reader::SceneDetector);
							++driveTakes;
						}
					}
					demandThread.join();
					ingressThread.join();
					stop.store(true, std::memory_order_release);
					for (std::thread& lt : loadThreads) lt.join();
					Assert::AreEqual(0ull, ResyncExtension::ContainedFaults(&r));

					// Post-join deterministic invariants on every pass (quiet and under load).
					if (driveMode)
					{
						Assert::AreEqual<uint64_t>(200ull, driveTakes, L"on leg must exercise Driving() + Take() every frame");
						Assert::IsTrue(r.resync.Driving());
						Assert::IsTrue(ResyncExtension::SealFor(&r)->Seals() >= 200ull);
						Assert::AreEqual<uint32_t>(0u, ResyncExtension::SealFor(&r)->LateProviders());
					}
					else
					{
						Assert::AreEqual<uint64_t>(0ull, driveTakes, L"off leg must never enter Driving()");
						ResyncExtension::SetSealDemand(&r, true);
						Begin(ext, &r, 201);
						Assert::IsTrue(ResyncExtension::For(&r)->Sealing(), L"post-join SetSealDemand(true) must engage Sealing()");
						Assert::IsFalse(r.resync.Driving(), L"post-join off mode must not drive");
						Assert::IsFalse(r.resync.Active(), L"post-join off mode must keep Shadow inactive");
						Assert::IsTrue(ResyncExtension::SealFor(&r)->Seals() > 0ull, L"post-join FrameSeal must have sealed");
						Assert::AreEqual<uint32_t>(0u, ResyncExtension::SealFor(&r)->LateProviders());
						ResyncExtension::SetSealDemand(&r, false);
						Begin(ext, &r, 202);
						Assert::IsFalse(ResyncExtension::For(&r)->Sealing(), L"post-join SetSealDemand(false) must release Sealing()");
					}
				}
				Assert::AreEqual(faultsBefore, ResyncExtension::ContainedFaults(nullptr));
			}

			// R7-s10-L1: destroying HostBinding AND freeing/poisoning (PAGE_NOACCESS) heap-allocated Shadow and Drive
			// inside a FrameSeal subscriber during OnFrame(Begin) on the same thread must return cleanly without touching
			// freed Shadow/Drive across repeated iterations, and every hook called during/after teardown stays inert.
			BEGIN_TEST_METHOD_ATTRIBUTE(SameThreadTeardownInsideFrameSealNeverTouchesFreedShadowOrDrive)
				TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
			END_TEST_METHOD_ATTRIBUTE()
			TEST_METHOD(SameThreadTeardownInsideFrameSealNeverTouchesFreedShadowOrDrive)
			{
				struct ShadowDrivePair
				{
					VpResync::Shadow resync;
					VpResync::Drive resyncDrive;
				};
				struct ResetAtExit
				{
					~ResetAtExit() { ResyncExtension::ResetLeakedSnapshotsForTest(); }
				} resetAtExit;

				struct ProtectedHostPage
				{
					void* page = nullptr;
					size_t bytes = 0;
					ShadowDrivePair* pair = nullptr;
					bool constructed = false;
					std::unique_ptr<Vpv::Resync::HostBinding> binding;

					ProtectedHostPage()
					{
						SYSTEM_INFO si{};
						GetSystemInfo(&si);
						const size_t pageSize = si.dwPageSize > 0 ? static_cast<size_t>(si.dwPageSize) : 4096u;
						bytes = ((sizeof(ShadowDrivePair) + pageSize - 1u) / pageSize) * pageSize;
						page = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
						Assert::IsNotNull(page, L"VirtualAlloc for Shadow/Drive test page");
						pair = new (page) ShadowDrivePair();
						constructed = true;
						binding.reset(new Vpv::Resync::HostBinding(page, pair->resync, pair->resyncDrive));
						Assert::IsTrue(binding->Registered(), L"HostBinding registered");
					}

					void TearDownAndProtectNoAccess()
					{
						binding.reset();
						if (constructed)
						{
							pair->~ShadowDrivePair();
							constructed = false;
						}
						std::memset(page, 0xDD, bytes);
						DWORD oldProt = 0;
						Assert::IsTrue(VirtualProtect(page, bytes, PAGE_NOACCESS, &oldProt) != 0,
							L"VirtualProtect(PAGE_NOACCESS) arms hardware UAF trap");
					}

					~ProtectedHostPage()
					{
						binding.reset();
						if (constructed && page)
						{
							pair->~ShadowDrivePair();
							constructed = false;
						}
						if (page)
						{
							VirtualFree(page, 0, MEM_RELEASE);
							page = nullptr;
						}
					}

					ProtectedHostPage(const ProtectedHostPage&) = delete;
					ProtectedHostPage& operator=(const ProtectedHostPage&) = delete;
				};

				ResyncExtension::ResetLeakedSnapshotsForTest();
				ResyncExtension ext;
				FakeRenderer live;

				auto invokeAllHooksDead = [&](const void* hostKey, int64_t nextSeq) {
					const std::vector<std::string> lines = StatusLines(ext, hostKey, RE::StatusKind::Lines);
					Assert::IsTrue(lines.empty(), L"dead host emits no status lines");
					(void)StatusLines(ext, hostKey, RE::StatusKind::Fallbacks);
					RE::IngressContext ic = Frame(hostKey, nextSeq);
					ext.OnIngress(ic);
					RE::Context ctx;
					ctx.host = hostKey;
					Assert::AreEqual(24.0, ext.OnResolve(RE::Resolve::SourceSignalRate, ctx, 24.0), 1e-12,
						L"OnResolve returns billValue on dead host");
					const VpDvResync::Reader::Pending pend = ResyncExtension::TakeDvPending(hostKey);
					Assert::IsFalse(pend.relatch || pend.hold, L"TakeDvPending is neutral on dead host");
					std::string reply;
					Assert::IsTrue(ext.OnCommand(ctx, "resync", "inject full", reply), L"OnCommand handles resync");
					Assert::AreEqual(std::string("error: no renderer"), reply, L"OnCommand reports dead renderer");
					const Vpv::Resync::PulldownStep step = Step(hostKey, false);
					Assert::IsFalse(step.driving || step.reset || step.absorb, L"PulldownResyncStep is neutral on dead host");
				};

				// Negative control: exact same protected page + subscriber WITHOUT tearing down inside Seal.
				{
					ProtectedHostPage ctrl;
					const void* hostKey = ctrl.page;
					Apply(ext, hostKey, "on");
					bool subRan = false;
					ResyncExtension::SealFor(hostKey)->Subscribe("test-ctrl-keep-alive",
						[&](const std::shared_ptr<VpIndicator::Indicator>&, uint64_t, VpSeal::FrameSeal::Changed) {
							subRan = true;
						});
					RE::IngressContext c = Frame(hostKey, 1);
					ext.OnIngress(c);
					Begin(ext, hostKey, 1);
					Assert::IsTrue(subRan, L"negative control: FrameSeal subscriber ran");
					Assert::AreEqual<uint64_t>(0, ResyncExtension::TeardownsInsideSection(),
						L"negative control: live host teardown count stays 0");
					Assert::AreEqual<uint64_t>(1, ctrl.pair->resyncDrive.LastSealed(),
						L"negative control: live host finishes seal bookkeeping");
					Assert::IsFalse(StatusLines(ext, hostKey, RE::StatusKind::Lines).empty(),
						L"negative control: live host reports status lines");
					RE::Context ctx;
					ctx.host = hostKey;
					std::string reply;
					Assert::IsTrue(ext.OnCommand(ctx, "resync", "inject full", reply));
					Assert::AreEqual(std::string("not armed"), reply, L"negative control: live host answers not armed");
					Assert::IsTrue(Step(hostKey, false).driving, L"negative control: live host drives pulldown");
				}

				// Repeated same-thread teardown + PAGE_NOACCESS poisoning inside FrameSeal subscriber.
				constexpr int kIterations = 5;
				for (int iter = 0; iter < kIterations; ++iter)
				{
					ProtectedHostPage host;
					const void* hostKey = host.page;
					Apply(ext, hostKey, "on");
					bool subRan = false;
					ResyncExtension::SealFor(hostKey)->Subscribe("test-same-thread-teardown",
						[&](const std::shared_ptr<VpIndicator::Indicator>&, uint64_t, VpSeal::FrameSeal::Changed) {
							subRan = true;
							host.TearDownAndProtectNoAccess();
							invokeAllHooksDead(hostKey, 2);
						});
					RE::IngressContext c = Frame(hostKey, 1);
					ext.OnIngress(c);
					// R7-s10-L1: must return cleanly without reading or writing the PAGE_NOACCESS Shadow/Drive page.
					Begin(ext, hostKey, 1);
					Assert::IsTrue(subRan, L"teardown subscriber executed inside FrameSeal::Seal");
					Assert::AreEqual<uint64_t>(static_cast<uint64_t>(iter + 1), ResyncExtension::TeardownsInsideSection(),
						L"same-thread teardown inside section counted visibly");
					invokeAllHooksDead(hostKey, 3);
				}

				bool sawSectionLine = false;
				const std::string prefix = "resync_teardown_in_section";
				for (const std::string& line : StatusLines(ext, &live, RE::StatusKind::Fallbacks))
					if (line.compare(0, prefix.size(), prefix) == 0)
						sawSectionLine = true;
				Assert::IsTrue(sawSectionLine, L"Fallbacks shows resync_teardown_in_section");
				ResyncExtension::ResetLeakedSnapshotsForTest();
				Assert::AreEqual<uint64_t>(0, ResyncExtension::TeardownsInsideSection());
			}

			// RA1-I1: holding a reader section open on thread B across the 2 s diagnostic threshold while thread A
			// destroys HostBinding increments SlowTeardowns() by 1, emits "resync_slow_teardown" in OnStatus(Fallbacks),
			// and ResetLeakedSnapshotsForTest() clears both. Negative control: fast teardown leaves both clear.
			BEGIN_TEST_METHOD_ATTRIBUTE(SlowTeardownOverTwoSecondsIsCountedAndShownInFallbacks)
				TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
			END_TEST_METHOD_ATTRIBUTE()
			TEST_METHOD(SlowTeardownOverTwoSecondsIsCountedAndShownInFallbacks)
			{
				struct ResetAtExit
				{
					~ResetAtExit() { ResyncExtension::ResetLeakedSnapshotsForTest(); }
				} resetAtExit;

				ResyncExtension::ResetLeakedSnapshotsForTest();
				ResyncExtension ext;
				FakeRenderer live;

				auto slowLineShown = [&]() {
					const std::string prefix = "resync_slow_teardown";
					for (const std::string& line : StatusLines(ext, &live, RE::StatusKind::Fallbacks))
						if (line.compare(0, prefix.size(), prefix) == 0)
							return true;
					return false;
				};

				Assert::AreEqual<uint64_t>(0, ResyncExtension::SlowTeardowns(), L"clean start: zero slow teardowns");
				Assert::IsFalse(slowLineShown(), L"clean start: no resync_slow_teardown line");

				// Negative control: fast teardown with no held reader section leaves SlowTeardowns unchanged and emits no line.
				{
					VpResync::Shadow fastShadow;
					VpResync::Drive fastDrive;
					int fastKey = 0;
					std::unique_ptr<Vpv::Resync::HostBinding> fastBinding(
						new Vpv::Resync::HostBinding(&fastKey, fastShadow, fastDrive));
					Assert::IsTrue(fastBinding->Registered());
					Apply(ext, &fastKey, "on");
					RE::IngressContext fc = Frame(&fastKey, 1);
					ext.OnIngress(fc);
					Begin(ext, &fastKey, 1);
					fastBinding.reset();
					Assert::AreEqual<uint64_t>(0, ResyncExtension::SlowTeardowns(),
						L"negative control: fast teardown leaves SlowTeardowns at 0");
					Assert::IsFalse(slowLineShown(), L"negative control: fast teardown emits no resync_slow_teardown line");
				}

				// Hold a real reader section open on thread B inside a FrameSeal subscriber while thread A destroys HostBinding.
				VpResync::Shadow shadow;
				VpResync::Drive drive;
				int key = 0;
				std::unique_ptr<Vpv::Resync::HostBinding> binding(new Vpv::Resync::HostBinding(&key, shadow, drive));
				Assert::IsTrue(binding->Registered());
				Apply(ext, &key, "on");
				RE::IngressContext c = Frame(&key, 1);
				ext.OnIngress(c);

				std::mutex gateMutex;
				std::condition_variable gateCv;
				bool inSubscriber = false;
				bool releaseSubscriber = false;
				std::atomic<bool> teardownStarted{ false };
				std::atomic<bool> teardownDone{ false };

				ResyncExtension::SealFor(&key)->Subscribe("test-slow-teardown-gate",
					[&](const std::shared_ptr<VpIndicator::Indicator>&, uint64_t, VpSeal::FrameSeal::Changed) {
						{
							std::lock_guard<std::mutex> lk(gateMutex);
							inSubscriber = true;
						}
						gateCv.notify_all();
						std::unique_lock<std::mutex> lk(gateMutex);
						gateCv.wait_for(lk, std::chrono::seconds(10), [&] {
							return releaseSubscriber;
						});
					});

				std::thread readerThread;
				std::thread teardownThread;
				struct ThreadGateGuard
				{
					std::mutex& m;
					std::condition_variable& cv;
					bool& release;
					std::thread& tA;
					std::thread& tB;
					ThreadGateGuard(std::mutex& mtx, std::condition_variable& cond, bool& rel,
						std::thread& a, std::thread& b)
						: m(mtx), cv(cond), release(rel), tA(a), tB(b) {}
					~ThreadGateGuard()
					{
						{
							std::lock_guard<std::mutex> lk(m);
							release = true;
						}
						cv.notify_all();
						if (tB.joinable())
							tB.join();
						if (tA.joinable())
							tA.join();
					}
					ThreadGateGuard(const ThreadGateGuard&) = delete;
					ThreadGateGuard& operator=(const ThreadGateGuard&) = delete;
				} threadGuard(gateMutex, gateCv, releaseSubscriber, teardownThread, readerThread);

				readerThread = std::thread([&]() {
					Begin(ext, &key, 1);
				});

				{
					std::unique_lock<std::mutex> lk(gateMutex);
					Assert::IsTrue(gateCv.wait_for(lk, std::chrono::seconds(5), [&] { return inSubscriber; }),
						L"reader thread B entered FrameSeal subscriber section");
				}

				teardownThread = std::thread([&]() {
					teardownStarted.store(true, std::memory_order_release);
					binding.reset();
					teardownDone.store(true, std::memory_order_release);
				});

				while (!teardownStarted.load(std::memory_order_acquire))
					std::this_thread::yield();

				// Hold reader section across the 2 s threshold (~2.15 s minimum, bounded wait up to 4 s for scheduler jitter).
				const auto holdUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(2150);
				const auto maxWait = std::chrono::steady_clock::now() + std::chrono::milliseconds(4000);
				while (std::chrono::steady_clock::now() < holdUntil)
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
				while (ResyncExtension::SlowTeardowns() == 0 && std::chrono::steady_clock::now() < maxWait)
					std::this_thread::sleep_for(std::chrono::milliseconds(10));

				const bool stillWaitingAtMark = !teardownDone.load(std::memory_order_acquire);
				{
					std::lock_guard<std::mutex> lk(gateMutex);
					releaseSubscriber = true;
				}
				gateCv.notify_all();
				readerThread.join();
				teardownThread.join();

				Assert::IsTrue(stillWaitingAtMark, L"teardown waited while reader section B remained open");
				Assert::IsTrue(teardownDone.load(std::memory_order_acquire), L"teardown completed once reader section exited");
				Assert::AreEqual<uint64_t>(1, ResyncExtension::SlowTeardowns(),
					L"RA1-I1: slow teardown over 2 s increments SlowTeardowns by 1");
				Assert::IsTrue(slowLineShown(), L"RA1-I1: OnStatus(Fallbacks) emits resync_slow_teardown line");

				ResyncExtension::ResetLeakedSnapshotsForTest();
				Assert::AreEqual<uint64_t>(0, ResyncExtension::SlowTeardowns(),
					L"RA1-I1: ResetLeakedSnapshotsForTest resets SlowTeardowns to 0");
				Assert::IsFalse(slowLineShown(),
					L"RA1-I1: ResetLeakedSnapshotsForTest clears resync_slow_teardown line");
			}
		};

		// ---- P6-PULLDOWN (S01 M6 / CP-4): the written pulldown resync policy wired into production ----------------
		// Every test drives the REAL Vpv::Resync::PulldownResyncStep through the extension (real ingress, real queue
		// arming, the real Indicator). The pure policy keeps its unit tests (PulldownResyncTests, ResyncAuditTests).

		void ArmQueue(ResyncExtension& ext, const void* host, int64_t generation, const char* reason)
		{
			RE::QueueFacts q;
			q.host = host; q.kind = RE::QueueEvent::Flush;
			q.generation = generation; q.text = reason;
			q.frames = 0;   // 0: the ring keeps its size (no new era)
			ext.OnQueue(q);
		}

		void Ingress(ResyncExtension& ext, const void* host, int64_t seq, int64_t generation)
		{
			RE::IngressContext c = Frame(host, seq);
			c.queueGeneration = generation;
			ext.OnIngress(c);
		}

		// Fixture check: the FULL the test means to inject is the one the Indicator holds over (from, to].
		void AssertLatestFullCause(FakeRenderer& r, uint64_t from, uint64_t to, VpResync::Cause want, const wchar_t* what)
		{
			VpResync::Cause got = VpResync::Cause::None;
			Assert::IsTrue(r.resync.GetIndicator()->LastCauseIn(VpIndicator::kFull, from, to, got), what);
			Assert::IsTrue(got == want, what);
		}

		void AssertNoAction(const Vpv::Resync::PulldownStep& step, const wchar_t* what)
		{
			Assert::IsFalse(step.reset, what);
			Assert::IsFalse(step.absorb, what);
		}

		void AssertReset(const Vpv::Resync::PulldownStep& step, const wchar_t* what)
		{
			Assert::IsTrue(step.driving, what);
			Assert::IsTrue(step.reset, what);
			Assert::IsFalse(step.absorb, what);
		}

		// A detector locked on `cycle` frames of which `unique` are new pictures, spread as evenly as the cycle allows
		// (the carrier's pulldown), at `signalHz`, fed until it locks (bounded by the detector's own lock length).
		void LockOn(Pulldown::Detector& d, int unique, int cycle, double signalHz)
		{
			const int limit = 4 * Pulldown::Detector::FramesToLock(cycle, signalHz);
			for (int i = 0; i < limit && !d.Locked(); ++i)
			{
				const bool isNew = (i * unique) / cycle != ((i + 1) * unique) / cycle;
				(void)d.Next(!isNew, false, signalHz);
			}
		}

		TEST_CLASS(PulldownResyncWiringTests)
		{
		public:
			// Spec rows 1, 2, 5. Red at c9a7: the seek's FULL resets the detector (any FULL reset); P6 absorbs it.
			TEST_METHOD(SeekIsAbsorbedOnlyWhenEveryFullBetweenTheStampsIsALiveQueueReset)
			{
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "on");
				Ingress(ext, &r, 1, 1);
				Vpv::Resync::PulldownStep step = Step(&r, false);
				Assert::IsTrue(step.driving, L"resync_event = on drives the pulldown step");
				AssertNoAction(step, L"entering on only latches");
				Ingress(ext, &r, 2, 1);
				AssertNoAction(Step(&r, false), L"no event, no action");

				// 1. A seek: one FULL, cause LiveQueueReset (the renderer's live queue reset after a skip).
				ArmQueue(ext, &r, 2, "live queue reset");
				Ingress(ext, &r, 3, 2);
				AssertLatestFullCause(r, 2, 3, VpResync::Cause::LiveQueueReset, L"fixture: frame 3 carries a LiveQueueReset FULL");
				step = Step(&r, false);
				Assert::IsTrue(step.driving);
				Assert::IsFalse(step.reset, L"P6: a seek keeps the pulldown lock (c9a7 reset on every FULL)");
				Assert::IsTrue(step.absorb, L"P6: a seek is absorbed (MarkDiscontinuity, re-phase in place)");
				Ingress(ext, &r, 4, 2);
				AssertNoAction(Step(&r, false), L"the seek is absorbed once, not again on the next frame");

				// 2a. NEGATIVE CONTROL: a mixed interval (RendererReset, then LiveQueueReset) resets.
				ArmQueue(ext, &r, 3, "renderer reset");
				Ingress(ext, &r, 5, 3);
				ArmQueue(ext, &r, 4, "live queue reset");
				Ingress(ext, &r, 6, 4);
				AssertLatestFullCause(r, 4, 6, VpResync::Cause::LiveQueueReset, L"fixture: the LATEST FULL of the interval is the seek");
				Assert::IsTrue(r.resync.GetIndicator()->AnyCauseOtherThanIn(VpIndicator::kFull, VpResync::Cause::LiveQueueReset, 4, 6),
					L"fixture: the interval also holds a FULL of another cause");
				AssertReset(Step(&r, false), L"a mixed interval (RendererReset + LiveQueueReset) resets");

				// 2b. NEGATIVE CONTROL: a FULL of any other cause resets (an un-armed generation change).
				Ingress(ext, &r, 7, 5);
				AssertLatestFullCause(r, 6, 7, VpResync::Cause::QueueGenerationOther, L"fixture: frame 7 carries a non-seek FULL");
				AssertReset(Step(&r, false), L"a FULL other than a seek resets");

				// 2c. NEGATIVE CONTROL: a seek whose interval left the ring (cause unknown) resets.
				ArmQueue(ext, &r, 6, "live queue reset");
				Ingress(ext, &r, 8, 6);
				const std::shared_ptr<VpIndicator::Indicator> ind = r.resync.GetIndicator();
				const size_t flood = ind->Capacity() + 1;
				for (size_t i = 0; i < flood; ++i)
					ind->Advance(VpIndicator::kContinuity, VpResync::Cause::DriftDrop, 8);
				Assert::IsTrue(ind->AncientBelow() > 7, L"fixture: the interval (7, 8] is older than the ring");
				AssertReset(Step(&r, false), L"an interval out of the ring (cause unknown) resets");

				// 5. NEGATIVE CONTROL: the renderer's reset request always resets (unchanged), even with nothing new.
				Ingress(ext, &r, 9, 6);
				AssertReset(Step(&r, true), L"the renderer's reset request resets");
				Ingress(ext, &r, 10, 6);
				AssertNoAction(Step(&r, false), L"after a request the next read only latches");
			}

			// Spec row 3 (addendum 1). The step: a timing event re-derives the rate, never resets or absorbs. The
			// class reset is the detector's own lock-resolution law (RelatchSignalHz), green at c9a7 by design.
			TEST_METHOD(TimingEventRederivesAtTheStepAndTheDetectorDropsTheLockOnACarrierChange)
			{
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "on");
				for (int64_t s = 1; s <= 3; ++s)
				{
					Ingress(ext, &r, s, 1);
					AssertNoAction(Step(&r, false), L"steady: latch, then nothing");
				}
				Ingress(ext, &r, 4, 1);
				r.resync.GetIndicator()->Advance(VpIndicator::kTiming, VpResync::Cause::RateStep, 4);
				const Vpv::Resync::PulldownStep step = Step(&r, false);
				Assert::IsTrue(step.driving);
				Assert::IsTrue(step.relatchTiming, L"a timing event re-derives the signal rate");
				AssertNoAction(step, L"a timing event alone neither resets nor absorbs at the step");
				Ingress(ext, &r, 5, 1);
				const Vpv::Resync::PulldownStep after = Step(&r, false);
				AssertNoAction(after, L"nothing new: nothing");
				Assert::IsFalse(after.relatchTiming, L"the timing event is taken once");

				// NEGATIVE CONTROL (detector level): rates from the film law (signal = film x cycle / new) on the
				// fixture's film rate; the lock resolution is 1 / FramesToLock(cycle, signal).
				const double filmHz = FixtureHz();
				const int cycle = 5;
				const int unique = 2;
				const double carrier = filmHz * cycle / unique;
				const double sameCarrier = carrier * 1000.0 / 1001.0;
				const double otherCarrier = filmHz * 2.0 / 1.0;   // the same film, 1 new of 2
				const double resolution = 1.0 / Pulldown::Detector::FramesToLock(cycle, carrier);
				Assert::IsTrue(std::fabs(sameCarrier - carrier) <= carrier * resolution, L"fixture: a 1000/1001 step is within the lock");
				Assert::IsTrue(std::fabs(otherCarrier - carrier) > carrier * resolution, L"fixture: the other carrier is beyond it");
				{
					Pulldown::Detector d;
					LockOn(d, unique, cycle, carrier);
					Assert::IsTrue(d.Locked(), L"fixture: the detector locks on the carrier");
					Assert::IsFalse(d.RelatchSignalHz(sameCarrier), L"a 1000/1001 step keeps the lock");
					Assert::IsTrue(d.Locked());
				}
				{
					Pulldown::Detector d;
					LockOn(d, unique, cycle, carrier);
					Assert::IsTrue(d.Locked(), L"fixture: the detector locks on the carrier");
					Assert::IsTrue(d.RelatchSignalHz(otherCarrier), L"a carrier change drops the lock (the class reset)");
					Assert::IsFalse(d.Locked());
				}
			}

			// Spec row 4. Red at c9a7: leaving on only clears the cursor; P6 resets the pulldown once on the edge.
			TEST_METHOD(LeavingOnResetsThePulldownExactlyOnceAndOffOrShadowNeverDrive)
			{
				const char* const leaveTo[] = { "off", "shadow" };
				for (const char* mode : leaveTo)
				{
					ResyncExtension ext;
					FakeRenderer r;
					Apply(ext, &r, "on");
					Ingress(ext, &r, 1, 1);
					AssertNoAction(Step(&r, false), L"entering on only latches");
					Ingress(ext, &r, 2, 1);
					AssertNoAction(Step(&r, false), L"no event, no action");
					Apply(ext, &r, mode);
					Vpv::Resync::PulldownStep step = Step(&r, false);
					Assert::IsFalse(step.driving, L"left on: no longer driving");
					Assert::IsTrue(step.reset, L"P6: leaving on resets the pulldown (c9a7: no action)");
					Assert::IsFalse(step.absorb);
					Ingress(ext, &r, 3, 1);
					AssertNoAction(Step(&r, false), L"the on -> not-on edge resets exactly once");
					AssertNoAction(Step(&r, false), L"and never again while not on");
				}

				// NEGATIVE CONTROL: off and shadow (never on) never drive and never reset; shadow -> off is no edge.
				ResyncExtension ext;
				FakeRenderer r;
				Apply(ext, &r, "off");
				for (int64_t s = 1; s <= 3; ++s)
				{
					Ingress(ext, &r, s, 1);
					const Vpv::Resync::PulldownStep step = Step(&r, false);
					Assert::IsFalse(step.driving, L"off never drives");
					AssertNoAction(step, L"off never acts");
				}
				Apply(ext, &r, "shadow");
				for (int64_t s = 4; s <= 6; ++s)
				{
					Ingress(ext, &r, s, s == 5 ? 2 : 1);   // a FULL at 5 (generation change) and back at 6
					const Vpv::Resync::PulldownStep step = Step(&r, false);
					Assert::IsFalse(step.driving, L"shadow never drives");
					AssertNoAction(step, L"shadow never acts, even on a FULL");
				}
				Apply(ext, &r, "off");
				AssertNoAction(Step(&r, false), L"shadow -> off is not leaving on");
			}

			// CF-1132 #6: HostResync::Sealing() reads strictly atomic state (never dereferencing host-owned
			// Shadow outside a Section), so LookupFor(host)->Sealing() is race-free and UAF-free concurrently
			// with SettingsApplied toggles and HostBinding + Shadow destruction (10x repeated stress).
			BEGIN_TEST_METHOD_ATTRIBUTE(SealingIsConcurrentTeardownSafeAcrossRepeatedStressRuns)
				TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
			END_TEST_METHOD_ATTRIBUTE()
			TEST_METHOD(SealingIsConcurrentTeardownSafeAcrossRepeatedStressRuns)
			{
				ResyncExtension::ResetLeakedSnapshotsForTest();
				struct ResetAtExit
				{
					~ResetAtExit() { ResyncExtension::ResetLeakedSnapshotsForTest(); }
				} resetAtExit;

				// Negative control on a live host: Sealing() genuinely tracks Driving and sealDemanded/originalPathway.
				{
					ResyncExtension ext;
					FakeRenderer live;
					const std::shared_ptr<Vpv::Resync::HostResync> h = ResyncExtension::LookupFor(&live);
					Assert::IsTrue(h != nullptr, L"control: LookupFor returns live HostResync");
					Apply(ext, &live, "off", false);
					Assert::IsFalse(h->Sealing(), L"control: off without seal demand is not sealing");
					Apply(ext, &live, "on", false);
					Assert::IsTrue(h->Sealing(), L"control: mode on outside Original is sealing");
					Apply(ext, &live, "on", true);
					Assert::IsFalse(h->Sealing(), L"control: Original pathway suppresses Sealing()");
					Apply(ext, &live, "off", false);
					h->sealDemanded.store(true, std::memory_order_release);
					Assert::IsTrue(h->Sealing(), L"control: sealDemanded outside Original enables Sealing()");
					Apply(ext, &live, "off", true);
					Assert::IsFalse(h->Sealing(), L"control: Original pathway suppresses sealDemanded Sealing()");
				}

				// 10x repeated concurrent stress: reader hammers LookupFor()->Sealing() while writer
				// toggles SettingsApplied and frees HostBinding + Shadow + Drive on the heap.
				for (int iter = 0; iter < 10; ++iter)
				{
					ResyncExtension ext;
					struct HeapHost
					{
						VpResync::Shadow shadow;
						VpResync::Drive drive;
						std::unique_ptr<Vpv::Resync::HostBinding> binding;
					};
					std::unique_ptr<HeapHost> host(new HeapHost());
					const void* const hostKey = host.get();
					host->binding.reset(new Vpv::Resync::HostBinding(hostKey, host->shadow, host->drive));
					Assert::IsTrue(host->binding->Registered(), L"heap host binding registered");

					Apply(ext, hostKey, "on", false);
					std::shared_ptr<Vpv::Resync::HostResync> snap = ResyncExtension::LookupFor(hostKey);
					Assert::IsTrue(snap != nullptr && snap->Sealing(),
						L"setup: snapshot observes Sealing() == true before concurrent teardown");

					std::atomic<bool> go{ false };
					std::atomic<bool> tornDown{ false };
					std::atomic<bool> stop{ false };
					std::atomic<uint64_t> reads{ 0 };
					std::atomic<uint64_t> postTeardownTrue{ 0 };

					std::thread reader([&]() {
						while (!go.load(std::memory_order_acquire))
							std::this_thread::yield();
						while (!stop.load(std::memory_order_acquire))
						{
							const bool after = tornDown.load(std::memory_order_acquire);
							const bool s = snap->Sealing();
							reads.fetch_add(1u, std::memory_order_relaxed);
							if (after && s)
								postTeardownTrue.fetch_add(1u, std::memory_order_relaxed);
						}
					});
					struct ScopedReaderJoin
					{
						std::atomic<bool>& goFlag;
						std::atomic<bool>& stopFlag;
						std::thread& th;
						~ScopedReaderJoin()
						{
							goFlag.store(true, std::memory_order_release);
							stopFlag.store(true, std::memory_order_release);
							if (th.joinable()) th.join();
						}
					} readerGuard{ go, stop, reader };

					go.store(true, std::memory_order_release);
					for (int step = 0; step < 32; ++step)
					{
						Apply(ext, hostKey, (step & 1) ? "off" : "on", (step & 2) != 0);
						snap->sealDemanded.store((step & 4) != 0, std::memory_order_release);
					}
					// Destroy HostBinding AND free Shadow / Drive while reader is actively hammering Sealing().
					host->binding.reset();
					host.reset();
					tornDown.store(true, std::memory_order_release);

					const uint64_t readsAtTeardown = reads.load(std::memory_order_relaxed);
					const auto postDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
					while (reads.load(std::memory_order_relaxed) < readsAtTeardown + 64u
						&& std::chrono::steady_clock::now() < postDeadline)
						std::this_thread::yield();

					stop.store(true, std::memory_order_release);
					reader.join();

					Assert::IsTrue(reads.load() > 0u, L"reader exercised Sealing() concurrently");
					Assert::AreEqual(uint64_t(0), postTeardownTrue.load(),
						L"CF-1132 #6: Sealing() must always return false after teardown");
					Assert::IsFalse(snap->HostAlive(), L"HostAlive() is false after teardown");
					Assert::IsFalse(snap->Sealing(), L"Sealing() is false after teardown");
					Assert::IsTrue(ResyncExtension::LookupFor(hostKey) == nullptr,
						L"LookupFor returns null after teardown");
					snap.reset();
				}
			}

			// AUD02-G06: 4-arg PulldownResyncStep liveResetRequest pre-absorbs once, suppresses duplicate FULL,
			// still resets on intervening non-seek renderer reset, and resets under shadow/off negative controls.
			BEGIN_TEST_METHOD_ATTRIBUTE(PulldownResyncStepFourArgLiveResetPreAbsorbsOnceAndSuppressesDuplicate)
				TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
			END_TEST_METHOD_ATTRIBUTE()
			TEST_METHOD(PulldownResyncStepFourArgLiveResetPreAbsorbsOnceAndSuppressesDuplicate)
			{
				// Positive path under resync_event = on.
				{
					ResyncExtension ext;
					FakeRenderer r;
					Apply(ext, &r, "on");
					Ingress(ext, &r, 1, 1);
					const Vpv::Resync::PulldownStep latch = Vpv::Resync::PulldownResyncStep(&r, false, false, 1);
					Assert::IsTrue(latch.driving, L"resync_event = on drives PulldownResyncStep");
					AssertNoAction(latch, L"first step latches cursor on gen = 1");

					const Vpv::Resync::PulldownStep preAbsorb = Vpv::Resync::PulldownResyncStep(&r, false, true, 2);
					Assert::IsTrue(preAbsorb.driving, L"pre-absorb stays driving");
					Assert::IsTrue(preAbsorb.absorb, L"liveResetRequest = true pre-absorbs before Indicator catches up");
					Assert::IsFalse(preAbsorb.reset, L"pre-absorb must not reset pulldown");
					Assert::AreEqual(1ULL, ResyncExtension::For(&r)->pulldownAbsorbs.load(),
						L"pre-absorb increments pulldownAbsorbs once");

					// Enqueue gen = 2 live queue reset frame; duplicate absorb must be suppressed.
					ArmQueue(ext, &r, 2, "live queue reset");
					Ingress(ext, &r, 2, 2);
					const Vpv::Resync::PulldownStep dup = Vpv::Resync::PulldownResyncStep(&r, false, false, 2);
					Assert::IsTrue(dup.driving);
					Assert::IsFalse(dup.absorb, L"duplicate absorb for gen = 2 live queue reset must be suppressed");
					Assert::IsFalse(dup.reset, L"suppressed duplicate must not reset");
					Assert::AreEqual(1ULL, ResyncExtension::For(&r)->pulldownAbsorbs.load(),
						L"pulldownAbsorbs remains 1 after suppressed duplicate");

					// Intervening non-seek renderer reset on gen = 4 still triggers reset == true.
					ArmQueue(ext, &r, 4, "renderer reset");
					Ingress(ext, &r, 3, 4);
					const Vpv::Resync::PulldownStep nonSeek = Vpv::Resync::PulldownResyncStep(&r, false, false, 4);
					Assert::IsTrue(nonSeek.driving);
					Assert::IsTrue(nonSeek.reset, L"non-seek renderer reset on gen = 4 must trigger reset");
					Assert::IsFalse(nonSeek.absorb, L"non-seek renderer reset must not absorb");
					Assert::AreEqual(1ULL, ResyncExtension::For(&r)->pulldownAbsorbs.load(),
						L"pulldownAbsorbs unchanged on non-seek reset");
				}

				// Same-input negative controls: shadow and off modes yield !driving && reset && !absorb.
				const char* modes[2] = { "shadow", "off" };
				for (int i = 0; i < 2; ++i)
				{
					ResyncExtension ext;
					FakeRenderer r;
					Apply(ext, &r, modes[i]);
					Ingress(ext, &r, 1, 1);
					const Vpv::Resync::PulldownStep init = Vpv::Resync::PulldownResyncStep(&r, false, false, 1);
					Assert::IsFalse(init.driving, L"shadow/off never drives");

					const Vpv::Resync::PulldownStep neg = Vpv::Resync::PulldownResyncStep(&r, false, true, 2);
					Assert::IsFalse(neg.driving, L"negative control: shadow/off must not drive");
					Assert::IsTrue(neg.reset, L"negative control: liveResetRequest folds into reset when !driving");
					Assert::IsFalse(neg.absorb, L"negative control: shadow/off must not absorb");
					Assert::AreEqual(0ULL, ResyncExtension::For(&r)->pulldownAbsorbs.load(),
						L"negative control: shadow/off records zero pulldownAbsorbs");
				}
			}
		};
	}
}
