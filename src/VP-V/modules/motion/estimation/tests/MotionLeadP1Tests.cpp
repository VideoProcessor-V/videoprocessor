// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P6-MOTION-LEAD red tests (spec D:\codex\vp-handover\p3-audit\p6-motion-lead-spec.md section C).
//   MOA-1: a P1 miss with the lane bound (P1AcquireSource's Unread path) is SKIPPED like Released: no private U3 decode,
//          counted in RequestStats::p1MissSkipped and named in VectorEngine::ProducerStatusSegment. A missing source and a
//          refused tap depth keep the own decode; Released and a successful read are unchanged (negative controls).
//   MOA-2: the P1 ahead demand VectorEngine::PlanProducer declares is the walk's lead, MotionAhead::LeadFor(depth, queued),
//          not the configured depth; nothing ahead (or depth 0) clears it.
// Every bar is derived: depths from MotionAhead::DepthAt, queued counts from the standard queue time
// (DelayBudget::Inputs::budgetMs) at the source rate, the lead from MotionAhead::LeadFor, counts from the frames submitted.
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/motion/estimation/P2CpuForm.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/input/source_analysis/P1AcquireSource.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/modules/input/source_analysis/lane/P1EngineHalf.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/P1SourceInterface.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/lib/GeneralRate.h>

#include "CppUnitTest.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace MotionLeadP1Test
{
	namespace
	{
		using VpSkeleton::AcquireCause;
		using VpSkeleton::AcquireResult;
		using VpSkeleton::AcquireStatus;
		using VpSkeleton::P1ReadKind;

		// The synthetic frame's size; its engine half is HalfDim of each (16 x 8), not MotionAhead's kBlockPx fallback size.
		constexpr int kFrameW = 32;
		constexpr int kFrameH = 16;
		constexpr int kFramesPerRun = 3;

		struct ComputeOnceScope
		{
			bool before;
			ComputeOnceScope() : before(::ComputeOnce::Enabled())
			{
				::ComputeOnce::SetEnabled(true);
				::ComputeOnce::Global().Reset();
			}
			~ComputeOnceScope()
			{
				::ComputeOnce::Global().Reset();
				::ComputeOnce::SetEnabled(before);
			}
			ComputeOnceScope(const ComputeOnceScope&) = delete;
			ComputeOnceScope& operator=(const ComputeOnceScope&) = delete;
		};

		VpvAnalysisLumaSource MakeP010Frame(int w, int h, uint16_t code10)
		{
			const size_t rowBytes = static_cast<size_t>(w) * 2;
			const size_t lumaBytes = rowBytes * static_cast<size_t>(h);
			const size_t chromaBytes = rowBytes * static_cast<size_t>(h / 2);
			auto buf = std::make_shared<std::vector<uint8_t>>(lumaBytes + chromaBytes, uint8_t(0));
			uint16_t* p16 = reinterpret_cast<uint16_t*>(buf->data());
			for (int i = 0; i < w * h; ++i)
				p16[i] = static_cast<uint16_t>((code10 & 1023u) << 6);
			VpvAnalysisLumaSource src;
			src.data = buf->data();
			src.dataBytes = buf->size();
			src.width = w;
			src.height = h;
			src.rowBytes = rowBytes;
			src.chromaRowBytes = rowBytes;
			src.format = AnalysisLumaFormat::P010;
			src.encoding = VideoFrameEncoding::P010;
			src.backingOwner = buf;
			return src;
		}

		VpSkeleton::Dims FrameDims()
		{
			return VpSkeleton::Dims{ static_cast<uint32_t>(kFrameW), static_cast<uint32_t>(kFrameH) };
		}

		// The lane-bound misses the spec names (Acquire not Ok, neither FrameReleased nor WrongThread): the Unread path.
		std::vector<AcquireCause> LaneBoundMissCauses()
		{
			return { AcquireCause::LanePending, AcquireCause::NotQueued, AcquireCause::NotPlannedAhead,
				AcquireCause::ReadbackPending, AcquireCause::OverBudget };
		}

		AcquireResult Unavailable(AcquireCause cause)
		{
			AcquireResult r;
			r.status = AcquireStatus::Unavailable;
			r.cause = cause;
			return r;
		}

		// A P1 reader over the REAL P1AcquireSource whose Acquire answers every frame with `cause` (round robin over `causes`).
		std::shared_ptr<VpFrameAnalysis::P1AcquireSource> MissingSource(std::vector<AcquireCause> causes,
			std::shared_ptr<std::atomic<int>> calls = nullptr,
			uint8_t tapShift = VpFrameAnalysis::P1AcquireSource::kExactP1TapMsbShift)
		{
			return std::make_shared<VpFrameAnalysis::P1AcquireSource>(
				[causes, calls](uint64_t seq) {
					if (calls)
						calls->fetch_add(1, std::memory_order_relaxed);
					return Unavailable(causes[static_cast<size_t>(seq % causes.size())]);
				},
				tapShift);
		}

		// A P1 reader over the REAL P1AcquireSource whose Acquire serves a lane-slot P1 of exactly this frame geometry.
		std::shared_ptr<VpFrameAnalysis::P1AcquireSource> ServingSource()
		{
			auto bytes = std::make_shared<std::vector<uint8_t>>(VpLaneProducts::HalfLumaBytes(FrameDims()), uint8_t(0));
			return std::make_shared<VpFrameAnalysis::P1AcquireSource>([bytes](uint64_t) {
				AcquireResult r;
				r.status = AcquireStatus::Reused;
				r.source = VpSkeleton::AcquireSource::LaneSlot;
				r.cpu = bytes->data();
				r.cpuBytes = bytes->size();
				r.pin = bytes;
				return r;
			});
		}

		uint64_t CountU3Private()
		{
			uint64_t total = 0;
			for (const auto& row : ::ComputeOnce::Global().Rows())
				if (row.unit == "U3" && row.variant == "private:motion_ahead")
					total += row.calls;
			return total;
		}

		// Every U3 (half-luma) compute recorded, owner or private (P1Reader's live fill records the owner variant).
		uint64_t CountU3All()
		{
			uint64_t total = 0;
			for (const auto& row : ::ComputeOnce::Global().Rows())
				if (row.unit == "U3")
					total += row.calls;
			return total;
		}

		// The frame's engine half by the shared law (no compute-once record): what a live fill would return.
		std::vector<uint8_t> EngineHalfOf(const VpvAnalysisLumaSource& frame)
		{
			std::vector<uint8_t> half;
			int hw = 0;
			int hh = 0;
			Assert::IsTrue(VpLaneProducts::ComputeEngine8Half(frame, half, hw, hh), L"premise: the frame has an engine half");
			return half;
		}

		// A bound published reader (section E) answering every copy with `answer`; Copied writes `bytes` into the caller's out.
		VpSkeleton::PublishedEngine8Fn PublishedAnswering(VpSkeleton::PublishedRead answer, std::vector<uint8_t> bytes,
			std::shared_ptr<std::atomic<int>> calls)
		{
			return [answer, bytes, calls](uint64_t, uint32_t, uint32_t, uint8_t* out) {
				calls->fetch_add(1, std::memory_order_relaxed);
				if (answer == VpSkeleton::PublishedRead::Copied)
					std::memcpy(out, bytes.data(), bytes.size());
				return answer;
			};
		}

		struct RunOutcome
		{
			MotionAhead::Producer::RequestStats rs;
			uint64_t u3Private = 0;
			// The engine width each adjacent pair (seq - 1, seq) was built at (0 = no pair in the slot).
			std::vector<int> pairHalfW;
		};

		// Submits kFramesPerRun frames (seq 1..N) one at a time through the real producer's CPU seam (StartForTest), each after the
		// previous one ran, so none is dropped; the producer's LumaAtTarget reads each frame through `p1` (null = no source bound).
		RunOutcome RunFrames(std::shared_ptr<VpSkeleton::IP1Source> p1)
		{
			RunOutcome outcome;
			ComputeOnceScope coScope;
			std::atomic<int> jobsDone{ 0 };
			auto engine = std::make_shared<MotionAhead::Producer::TestEngine>();
			engine->job = [&jobsDone](uint64_t, uint64_t) {
				jobsDone.fetch_add(1, std::memory_order_release);
				return true;
			};
			MotionAhead::Producer producer;
			if (p1)
				producer.SetP1Source(p1);
			Assert::IsTrue(producer.StartForTest(engine), L"premise: StartForTest");
			const VpvAnalysisLumaSource frame = MakeP010Frame(kFrameW, kFrameH, 400);
			Assert::IsTrue(frame.IsValid(), L"premise: the synthetic P010 frame is a valid analysis source");
			for (int i = 1; i <= kFramesPerRun; ++i)
			{
				producer.Submit(static_cast<uint64_t>(i), 1, frame);
				for (int t = 0; t < 400 && jobsDone.load(std::memory_order_acquire) < i; ++t)
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				Assert::AreEqual(i, jobsDone.load(std::memory_order_acquire), L"premise: the producer ran each submitted frame");
			}
			// The last pair is published after its job returned: wait for it (absent after the wait = no pair).
			const uint64_t last = static_cast<uint64_t>(kFramesPerRun);
			for (int t = 0; t < 400 && !producer.Take(last - 1, last); ++t)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			for (uint64_t seq = 2; seq <= last; ++seq)
			{
				const auto flow = producer.Take(seq - 1, seq);
				outcome.pairHalfW.push_back(flow ? flow->halfW : 0);
			}
			outcome.rs = producer.GetRequestStats();
			producer.Stop();
			outcome.u3Private = CountU3Private();
			return outcome;
		}

		int FrameHalfW()
		{
			return static_cast<int>(VpLaneProducts::HalfDim(static_cast<uint32_t>(kFrameW)));
		}

		// ---- MOA-2 rig -------------------------------------------------------------------------------------------------
		// The skeleton's demand entry, recording what the vector engine declares for its host.
		struct RecordingDemand : Vpv::Skeleton::IExternalDemand
		{
			int sets = 0;
			int clears = 0;
			bool declared = false;
			int aheadDepth = 0;
			void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>& decls,
				const std::vector<VpSkeleton::ProductId>&) override
			{
				++sets;
				declared = !decls.empty();
				aheadDepth = decls.empty() ? 0 : static_cast<int>(decls.front().aheadDepth);
			}
			void ClearExternalDemand(const void*, const void*) override
			{
				++clears;
				declared = false;
				aheadDepth = 0;
			}
		};

		struct DemandModule : Vpv::Hub::ISkeletonModule
		{
			RecordingDemand demand;
			const char* Name() const override { return "test.motion_lead_p1.demand"; }
			void* Query(const char* id) override
			{
				return id != nullptr && std::strcmp(id, Vpv::Skeleton::kExternalDemandQueryId) == 0
					? static_cast<Vpv::Skeleton::IExternalDemand*>(&demand) : nullptr;
			}
		};

		struct HubReset
		{
			HubReset() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
			~HubReset() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
			HubReset(const HubReset&) = delete;
			HubReset& operator=(const HubReset&) = delete;
		};

		// A real VectorEngine for a host, a running producer (CPU seam) published into it, and the demand recorder in the hub.
		struct DemandRig
		{
			HubReset hub;   // first member: outlives the engine (its destructor clears its demand through the hub)
			int host = 0;
			RecordingDemand* demand = nullptr;
			std::atomic<bool> lowLatency{ false };
			std::atomic<size_t> queued{ 0 };
			std::shared_ptr<MotionAhead::Producer> producer;
			std::unique_ptr<VpMotion::VectorEngine> engine;

			DemandRig()
			{
				std::unique_ptr<DemandModule> module(new DemandModule());
				demand = &module->demand;
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(module));
				producer = std::make_shared<MotionAhead::Producer>();
				Assert::IsTrue(producer->StartForTest(std::make_shared<MotionAhead::Producer::TestEngine>()), L"premise: StartForTest");
				engine.reset(new VpMotion::VectorEngine(&host));
				engine->PublishProducer(producer);
			}
			~DemandRig()
			{
				engine->PublishProducer(nullptr);
				producer->Stop();
				engine.reset();
			}
			DemandRig(const DemandRig&) = delete;
			DemandRig& operator=(const DemandRig&) = delete;

			// One render frame of the de-judder estimating with optical flow on, outside low latency, optical_flow_on_demand off.
			void Plan(double sourceHz, int motionAheadFrames, size_t queuedAhead)
			{
				queued.store(queuedAhead, std::memory_order_release);
				VpMotion::VectorEngine::ProducerInputs pin;
				pin.lowLatency = &lowLatency;
				pin.queuedFutureFrames = &queued;
				pin.opticalFlow = true;
				pin.motionAheadFrames = motionAheadFrames;
				pin.dejudderPresent = true;
				pin.dejudderEstimating = true;
				pin.dejudderCanEngage = true;
				pin.sourceHz = sourceHz;
				pin.onDemand = VpMotion::OnDemand::Setting::Off;
				engine->PlanProducer(pin);
			}
		};

		// The film rate the spec's scenario names (24p as delivered: 24000/1001).
		double FilmHz() { return 24000.0 / 1001.0; }

		// The standard queue: the default total delay (DelayBudget::Inputs::budgetMs, 250 ms).
		double StandardQueueMs() { return DelayBudget::Inputs().budgetMs; }

		// The whole source frames queued ahead within `queueMs` at `hz` (rounded down, exact fits kept).
		size_t QueuedAheadIn(double queueMs, double hz)
		{
			return static_cast<size_t>(std::floor(queueMs * hz / 1000.0 + DelayBudget::kExactFitTolerance));
		}
	}

	TEST_CLASS(MotionLeadP1Tests)
	{
	public:
		// ---- MOA-1 ---------------------------------------------------------------------------------------------------

		// The real P1AcquireSource tells a lane-bound miss (Unread) from a refused tap depth (None) and a released frame.
		TEST_METHOD(ReadEngine8ReportsUnreadForLaneBoundMiss)
		{
			const VpvAnalysisLumaSource frame = MakeP010Frame(kFrameW, kFrameH, 400);
			const std::vector<AcquireCause> causes = LaneBoundMissCauses();
			for (size_t i = 0; i < causes.size(); ++i)
			{
				auto src = MissingSource(std::vector<AcquireCause>(1, causes[i]));
				std::vector<uint8_t> out;
				int hw = 0;
				int hh = 0;
				P1ReadKind how = P1ReadKind::LanePublished;
				Assert::IsFalse(src->ReadEngine8(i, frame, out, hw, hh, how), L"a lane-bound miss reads nothing");
				Assert::IsTrue(how == P1ReadKind::Unread, L"MOA-1: a lane-bound miss is reported as P1ReadKind::Unread");
				Assert::AreEqual(1ull, static_cast<unsigned long long>(src->Unread()), L"counted on the Unread path");
			}
			// Negative control: a refused tap depth (a 12-bit lane's tap keeps two more bits) stays None and makes no Acquire.
			auto calls = std::make_shared<std::atomic<int>>(0);
			const uint8_t otherTap = static_cast<uint8_t>(VpFrameAnalysis::P1AcquireSource::kExactP1TapMsbShift - 2);
			auto refused = MissingSource(causes, calls, otherTap);
			std::vector<uint8_t> out;
			int hw = 0;
			int hh = 0;
			P1ReadKind how = P1ReadKind::LanePublished;
			Assert::IsFalse(refused->ReadEngine8(1, frame, out, hw, hh, how));
			Assert::IsTrue(how == P1ReadKind::None, L"negative control: tap-depth refusal keeps P1ReadKind::None");
			Assert::AreEqual(1ull, static_cast<unsigned long long>(refused->OwnDecode()), L"negative control: counted OwnDecode");
			Assert::AreEqual(0, calls->load(), L"negative control: a refusal makes no Acquire");
			// Negative control: FrameReleased stays Released.
			auto released = MissingSource(std::vector<AcquireCause>(1, AcquireCause::FrameReleased));
			Assert::IsFalse(released->ReadEngine8(2, frame, out, hw, hh, how));
			Assert::IsTrue(how == P1ReadKind::Released, L"negative control: FrameReleased stays P1ReadKind::Released");
		}

		// MOA-1 law: P1 bound and the frame's P1 not available -> the pair is skipped like Released, counted in p1MissSkipped;
		// no private U3 decode, p1OwnReads unchanged, no pair built from a private engine half.
		TEST_METHOD(LaneBoundMissSkipsWithoutPrivateDecode)
		{
			const int noLumaHalfW = MotionAhead::Flow::kBlockPx;
			Assert::AreNotEqual(noLumaHalfW, FrameHalfW(), L"premise: the frame's engine half differs from the no-luma size");
			auto src = MissingSource(LaneBoundMissCauses());
			const RunOutcome o = RunFrames(src);
			const unsigned long long frames = static_cast<unsigned long long>(kFramesPerRun);
			Assert::AreEqual(frames, static_cast<unsigned long long>(src->Unread()), L"premise: every frame took the real Unread path");
			Assert::AreEqual(frames, o.rs.p1MissSkipped, L"MOA-1: every lane-bound miss is counted in p1MissSkipped");
			Assert::AreEqual(0ull, o.rs.p1OwnReads, L"MOA-1: a lane-bound miss is not an own read");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(o.u3Private), L"MOA-1: no private U3 (VPV_COMPUTE_ONCE_PRIVATE_AT) decode");
			Assert::AreEqual(0ull, o.rs.p1Reads, L"nothing was read from P1");
			Assert::AreEqual(0ull, o.rs.p1Released, L"a miss is not a released frame");
			for (size_t i = 0; i < o.pairHalfW.size(); ++i)
				Assert::AreNotEqual(FrameHalfW(), o.pairHalfW[i], L"MOA-1: no pair built from a privately decoded engine half");
		}

		// Negative control: no P1 source bound (lane off / no memo) -> the producer's own decode as today (the frame's only U3).
		TEST_METHOD(NoP1SourceKeepsOwnDecode)
		{
			const RunOutcome o = RunFrames(nullptr);
			const unsigned long long frames = static_cast<unsigned long long>(kFramesPerRun);
			Assert::AreEqual(frames, static_cast<unsigned long long>(o.u3Private), L"own decode per frame (U3 private recorded)");
			Assert::AreEqual(0ull, o.rs.p1OwnReads, L"no reader wired: not counted as a P1 own read");
			Assert::AreEqual(0ull, o.rs.p1MissSkipped, L"no reader wired: nothing skipped");
			for (size_t i = 0; i < o.pairHalfW.size(); ++i)
				Assert::AreEqual(FrameHalfW(), o.pairHalfW[i], L"pairs built from the own engine half");
		}

		// Negative control: tap-depth refusal -> own decode as today, p1OwnReads +1 per frame, nothing skipped.
		TEST_METHOD(TapDepthRefusalKeepsOwnDecode)
		{
			const uint8_t otherTap = static_cast<uint8_t>(VpFrameAnalysis::P1AcquireSource::kExactP1TapMsbShift - 2);
			auto src = MissingSource(LaneBoundMissCauses(), nullptr, otherTap);
			const RunOutcome o = RunFrames(src);
			const unsigned long long frames = static_cast<unsigned long long>(kFramesPerRun);
			Assert::AreEqual(frames, static_cast<unsigned long long>(src->OwnDecode()), L"premise: every read refused");
			Assert::AreEqual(frames, o.rs.p1OwnReads, L"refused tap depth: own read counted");
			Assert::AreEqual(frames, static_cast<unsigned long long>(o.u3Private), L"refused tap depth: own decode (U3 private)");
			Assert::AreEqual(0ull, o.rs.p1MissSkipped, L"refused tap depth is not a lane-bound miss");
		}

		// Negative control: Released (R22) unchanged -> skipped, p1Released +1 per frame, no own read, no U3, no miss count.
		TEST_METHOD(ReleasedFrameStillSkipped)
		{
			auto src = MissingSource(std::vector<AcquireCause>(1, AcquireCause::FrameReleased));
			const RunOutcome o = RunFrames(src);
			const unsigned long long frames = static_cast<unsigned long long>(kFramesPerRun);
			Assert::AreEqual(frames, o.rs.p1Released, L"released frames counted");
			Assert::AreEqual(0ull, o.rs.p1OwnReads);
			Assert::AreEqual(0ull, static_cast<unsigned long long>(o.u3Private));
			Assert::AreEqual(0ull, o.rs.p1MissSkipped, L"a released frame is not a miss");
		}

		// Negative control: a successful lane-slot read -> p1Reads +1 per frame, pairs at the frame's engine half.
		TEST_METHOD(SuccessfulReadCountsP1Reads)
		{
			auto src = ServingSource();
			const RunOutcome o = RunFrames(src);
			const unsigned long long frames = static_cast<unsigned long long>(kFramesPerRun);
			Assert::AreEqual(frames, static_cast<unsigned long long>(src->Acquired()), L"premise: every read served");
			Assert::AreEqual(frames, o.rs.p1Reads, L"P1 reads counted");
			Assert::AreEqual(0ull, o.rs.p1OwnReads);
			Assert::AreEqual(0ull, o.rs.p1MissSkipped);
			Assert::AreEqual(0ull, static_cast<unsigned long long>(o.u3Private), L"a P1 read is not a private U3");
			for (size_t i = 0; i < o.pairHalfW.size(); ++i)
				Assert::AreEqual(FrameHalfW(), o.pairHalfW[i], L"pairs built from the P1 engine half (the observable works)");
		}

		// MOA-1 visibility: VectorEngine::ProducerStatusSegment names the skip count when it is above 0, and not before.
		TEST_METHOD(ProducerStatusSegmentNamesMissSkips)
		{
			std::atomic<int> jobsDone{ 0 };
			VpMotion::VectorEngine engine;
			auto producer = std::make_shared<MotionAhead::Producer>();
			struct ProducerStopGuard
			{
				MotionAhead::Producer* p = nullptr;
				VpMotion::VectorEngine* e = nullptr;
				~ProducerStopGuard()
				{
					if (p) p->Stop();
					if (e) e->PublishProducer(nullptr);
				}
			} stopGuard{ producer.get(), &engine };
			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->job = [&jobsDone](uint64_t, uint64_t) {
				jobsDone.fetch_add(1, std::memory_order_release);
				return true;
			};
			producer->SetP1Source(MissingSource(LaneBoundMissCauses()));
			Assert::IsTrue(producer->StartForTest(seam), L"premise: StartForTest");
			engine.PublishProducer(producer);
			const std::string missWords = "P1 miss: ";
			Assert::IsTrue(engine.ProducerStatusSegment().find(missWords) == std::string::npos,
				L"negative control: no skip, nothing named");
			const VpvAnalysisLumaSource frame = MakeP010Frame(kFrameW, kFrameH, 400);
			for (int i = 1; i <= kFramesPerRun; ++i)
			{
				producer->Submit(static_cast<uint64_t>(i), 1, frame);
				for (int t = 0; t < 400 && jobsDone.load(std::memory_order_acquire) < i; ++t)
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			const MotionAhead::Producer::RequestStats rs = producer->GetRequestStats();
			const std::string segment = engine.ProducerStatusSegment();
			producer->Stop();
			engine.PublishProducer(nullptr);
			Assert::IsTrue(rs.p1MissSkipped > 0, L"MOA-1: lane-bound misses counted");
			const std::string expected = missWords + std::to_string(rs.p1MissSkipped) + " pair(s) skipped";
			Assert::IsTrue(segment.find(expected) != std::string::npos,
				(L"MOA-1: the status names the skip count; got: " + std::wstring(segment.begin(), segment.end())).c_str());
		}

		// ---- Section E: P1Reader (the second half-size-luma reader) -----------------------------------------------------

		// E law: published reader bound and the frame not published -> Unread, counted, false, NO live fill (no U3 record,
		// no live-filled engine half handed out, hw / hh not written).
		TEST_METHOD(P1ReaderBoundMissIsUnreadWithoutLiveFill)
		{
			ComputeOnceScope coScope;
			const VpvAnalysisLumaSource frame = MakeP010Frame(kFrameW, kFrameH, 400);
			const std::vector<uint8_t> live = EngineHalfOf(frame);
			auto calls = std::make_shared<std::atomic<int>>(0);
			VpFrameAnalysis::P1Reader reader(PublishedAnswering(VpSkeleton::PublishedRead::Absent, live, calls));
			std::vector<uint8_t> out;
			const int untouched = -1;
			int hw = untouched;
			int hh = untouched;
			P1ReadKind how = P1ReadKind::LanePublished;
			Assert::IsFalse(reader.ReadEngine8(7, frame, out, hw, hh, how), L"E: a bound miss returns false (no live fill)");
			Assert::IsTrue(how == P1ReadKind::Unread, L"E: a bound miss is P1ReadKind::Unread");
			Assert::AreEqual(1, calls->load(), L"premise: the published reader was asked once");
			Assert::AreEqual<uint64_t>(1u, reader.Unread(), L"E: counted Unread");
			Assert::AreEqual<uint64_t>(0u, reader.FilledByMotion(), L"E: no live fill counted");
			Assert::AreEqual<uint64_t>(0u, reader.LanePublished());
			Assert::AreEqual(0ull, static_cast<unsigned long long>(CountU3All()), L"E: no U3 record for a bound miss");
			Assert::IsTrue(out != live, L"E: no live-filled engine half handed out");
			Assert::IsTrue(hw == untouched && hh == untouched, L"E: dims not written on a miss");
		}

		// E law: bound and the copy Recycled under the seqlock -> Unread, the retry counted, no live fill.
		TEST_METHOD(P1ReaderBoundRecycledIsUnreadWithRetryCounted)
		{
			ComputeOnceScope coScope;
			const VpvAnalysisLumaSource frame = MakeP010Frame(kFrameW, kFrameH, 400);
			auto calls = std::make_shared<std::atomic<int>>(0);
			VpFrameAnalysis::P1Reader reader(PublishedAnswering(VpSkeleton::PublishedRead::Recycled, EngineHalfOf(frame), calls));
			std::vector<uint8_t> out;
			int hw = 0;
			int hh = 0;
			P1ReadKind how = P1ReadKind::LanePublished;
			Assert::IsFalse(reader.ReadEngine8(7, frame, out, hw, hh, how), L"E: a recycled copy with the lane bound returns false");
			Assert::IsTrue(how == P1ReadKind::Unread, L"E: recycled is P1ReadKind::Unread");
			Assert::AreEqual<uint64_t>(1u, reader.SeqlockRetries(), L"E: the seqlock retry is still counted");
			Assert::AreEqual<uint64_t>(1u, reader.Unread());
			Assert::AreEqual<uint64_t>(0u, reader.FilledByMotion(), L"E: no live fill");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(CountU3All()), L"E: no U3 record");
		}

		// Negative controls: bound + Copied -> LanePublished (no U3 here); unbound -> the live fill with the U3 owner record.
		TEST_METHOD(P1ReaderCopiedAndUnboundControls)
		{
			ComputeOnceScope coScope;
			const VpvAnalysisLumaSource frame = MakeP010Frame(kFrameW, kFrameH, 400);
			const std::vector<uint8_t> live = EngineHalfOf(frame);
			const int halfW = FrameHalfW();
			const int halfH = static_cast<int>(VpLaneProducts::HalfDim(static_cast<uint32_t>(kFrameH)));
			auto calls = std::make_shared<std::atomic<int>>(0);
			VpFrameAnalysis::P1Reader bound(PublishedAnswering(VpSkeleton::PublishedRead::Copied, live, calls));
			std::vector<uint8_t> out;
			int hw = 0;
			int hh = 0;
			P1ReadKind how = P1ReadKind::None;
			Assert::IsTrue(bound.ReadEngine8(7, frame, out, hw, hh, how), L"negative control: a copied read succeeds");
			Assert::IsTrue(how == P1ReadKind::LanePublished, L"negative control: Copied -> LanePublished");
			Assert::IsTrue(out == live && hw == halfW && hh == halfH, L"negative control: the published bytes and dims");
			Assert::AreEqual<uint64_t>(1u, bound.LanePublished());
			Assert::AreEqual(0ull, static_cast<unsigned long long>(CountU3All()), L"negative control: a copy is not a U3 compute");

			VpFrameAnalysis::P1Reader unbound;
			std::vector<uint8_t> filled;
			Assert::IsTrue(unbound.ReadEngine8(8, frame, filled, hw, hh, how), L"negative control: unbound reads by live fill");
			Assert::IsTrue(how == P1ReadKind::LiveFill, L"negative control: unbound -> LiveFill");
			Assert::IsTrue(filled == live, L"negative control: the live fill is the shared law");
			Assert::AreEqual<uint64_t>(1u, unbound.FilledByMotion());
			Assert::AreEqual(1ull, static_cast<unsigned long long>(CountU3All()), L"negative control: the live fill records its U3");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(CountU3Private()), L"negative control: the owner variant, not private");
		}

		// ---- MOA-2 ---------------------------------------------------------------------------------------------------

		// 24p with the standard queue: the declared P1 ahead demand is the walk's lead LeadFor(depth, queued), not the depth.
		TEST_METHOD(P1AheadDemandIsTheWalkLeadAtFilmRate)
		{
			DemandRig rig;
			const double hz = FilmHz();
			const int depth = MotionAhead::DepthAt(MotionAhead::kDefaultDepth, hz, true);
			const size_t queued = QueuedAheadIn(StandardQueueMs(), hz);
			const int lead = MotionAhead::LeadFor(depth, queued);
			Assert::IsTrue(depth > 0 && lead > depth, L"premise: at 24p the queue holds more than the depth (the case MOA-2 is about)");
			Assert::IsTrue(lead <= MotionAhead::kMaxLead, L"premise: below the ceiling");
			rig.Plan(hz, MotionAhead::kDefaultDepth, queued);
			Assert::IsTrue(rig.demand->declared, L"P1 ahead demand declared while the look-ahead runs");
			Assert::AreEqual(lead, rig.demand->aheadDepth, L"MOA-2: the declared demand is LeadFor(depth, queued)");
		}

		// The 60 Hz reference rate with the standard queue: more queued than kMaxLead -> the declared demand is the ceiling.
		TEST_METHOD(P1AheadDemandCappedAtMaxLead)
		{
			DemandRig rig;
			const double hz = GeneralRate::kFrameCountReferenceHz;
			const int depth = MotionAhead::DepthAt(MotionAhead::kDefaultDepth, hz, true);
			const size_t queued = QueuedAheadIn(StandardQueueMs(), hz);
			const int lead = MotionAhead::LeadFor(depth, queued);
			Assert::IsTrue(queued > static_cast<size_t>(MotionAhead::kMaxLead), L"premise: more queued than the ceiling");
			Assert::AreEqual(MotionAhead::kMaxLead, lead, L"premise: the walk's lead is held at the ceiling");
			Assert::IsTrue(depth < lead, L"premise: the depth alone is below the ceiling (the case MOA-2 changes)");
			rig.Plan(hz, MotionAhead::kDefaultDepth, queued);
			Assert::IsTrue(rig.demand->declared);
			Assert::AreEqual(lead, rig.demand->aheadDepth, L"MOA-2: queued above kMaxLead declares kMaxLead");
		}

		// Nothing queued ahead: depth 0 (Decide: NoFramesAhead) -> LeadFor 0 -> the demand is cleared.
		TEST_METHOD(P1AheadDemandClearedWithNothingQueued)
		{
			DemandRig rig;
			const double hz = FilmHz();
			const size_t queued = QueuedAheadIn(StandardQueueMs(), hz);
			rig.Plan(hz, MotionAhead::kDefaultDepth, queued);
			Assert::IsTrue(rig.demand->declared, L"premise: declared while frames are queued");
			Assert::AreEqual(0, MotionAhead::LeadFor(0, 0), L"premise: the walk's lead with nothing queued");
			rig.Plan(hz, MotionAhead::kDefaultDepth, 0);
			Assert::IsFalse(rig.demand->declared, L"MOA-2: nothing queued ahead clears the P1 ahead demand");
			Assert::IsTrue(rig.demand->clears > 0, L"MOA-2: cleared through ClearExternalDemand");
		}

		// Negative controls: a queue holding exactly the depth declares the depth (old and new law agree); depth 0 clears.
		TEST_METHOD(P1AheadDemandControls)
		{
			DemandRig rig;
			const double hz = FilmHz();
			const int depth = MotionAhead::DepthAt(MotionAhead::kDefaultDepth, hz, true);
			const size_t queuedAtDepth = static_cast<size_t>(depth);
			Assert::AreEqual(depth, MotionAhead::LeadFor(depth, queuedAtDepth), L"premise: lead == depth when the queue holds the depth");
			rig.Plan(hz, MotionAhead::kDefaultDepth, queuedAtDepth);
			Assert::IsTrue(rig.demand->declared, L"negative control: declared");
			Assert::AreEqual(depth, rig.demand->aheadDepth, L"negative control: queue == depth declares the depth");
			rig.Plan(hz, 0, QueuedAheadIn(StandardQueueMs(), hz));
			Assert::IsFalse(rig.demand->declared, L"negative control: motion_ahead_frames 0 clears the demand");
		}
	};
}
