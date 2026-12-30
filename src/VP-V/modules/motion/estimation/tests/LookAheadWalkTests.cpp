// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Plan 58 T1 (call-site group B, B3/B4): the look-ahead walks and the vector-engine fallback sync,
// run against a fake host. Pure CPU, no GPU.
// P5a-rest hardening: ProducerRaceTests, two threads (publish / reset vs the loop's hand-off); LookAheadCopyTests (item h).
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/AnalysisLaneInternal.h>
#include <VP-V/core/SkeletonAcquireLane.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/input/source_analysis/SourceAheadWalk.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/MotionAheadWalk.h>
#include <VP-V/modules/motion/estimation/MotionFeed.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/VectorEngineFallbackSync.h>
#include <VP-V/modules/motion/estimation/VectorEngineState.h>

#include <VideoFrameEncoding.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace LookAheadWalkTest
{
	namespace
	{
		struct FakeMode { double RefreshRateHz() const { return 24.0; } };
		struct FakeState { std::shared_ptr<FakeMode> displayMode; bool dolbyVisionTunnel = false; };
		struct FakeDolby
		{
			bool valid = false, requiresBlackFrame = false, allowSdrFallback = false;
			int rgbBitAlignment = 0;
			float nonlinear[9] = {};
			float nonlinearOffset[3] = {};
			float linear[9] = {};
		};
		struct FakeConverted { FakeDolby dolby; VideoFrameEncoding captureEncoding = VideoFrameEncoding::UNKNOWN; };
		struct FakeFrame
		{
			std::shared_ptr<int> addRefs = std::make_shared<int>(0);   // shared by the copies of one queued frame
			long long GetTimingTimestamp() const { return 0; }
			void SourceBufferAddRef() { ++*addRefs; }
		};
		struct FakeIdentity { int sourceFormatGeneration = 0; };
		struct FakeQueued
		{
			FakeFrame frame;
			std::shared_ptr<FakeState> state;
			std::shared_ptr<const FakeConverted> converted;
			std::shared_ptr<int> analysis;
			FakeIdentity activePictureIdentity;
			double filmHz = 0.0;
			long long arrivalQpc = 0;
			bool gapBefore = false, filmUpdate = false, cadenceRepeat = false;
			unsigned long long sourceSequence = 0;
		};
		struct FakeClock { long long TimingClockTicksPerSecond() const { return 1000; } };
		struct FakeValidity
		{
			bool fail = false;
			unsigned long long StreamGeneration() const { if (fail) throw std::runtime_error("injected"); return 1; }
		};
		struct FakeProducer
		{
			MotionAhead::Producer::Health health;
			std::atomic<unsigned long long> submitted{ 0 };
			std::atomic<unsigned long long> lastSubmittedSeq{ 0 };
			unsigned long long last = 0;
			MotionAhead::Producer::Health GetHealth() const { return health; }
			int lead = -1;   // B1: the last lead the walk handed over (SetLead), -1 = never
			unsigned long long LastSubmitted() const { return last; }
			void SetLead(int l) { lead = l; }
			void Submit(unsigned long long seq, unsigned long long, const AnalysisLumaSource&, bool, int = 0)
			{
				submitted.fetch_add(1, std::memory_order_relaxed);
				lastSubmittedSeq.store(seq, std::memory_order_relaxed);
			}
		};
		struct FakeMonitor
		{
			unsigned long long LookAheadEra() const { return 0; }
			template <class F> void LookAheadFrame(unsigned long long, int, int, F&&, int, int, int, int) {}
		};
		struct Prepared { AnalysisLumaSource source; };
		struct FakeImpl
		{
			FallbackStatus::Registry fallbacks;
			void SyncFallback(const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(fallbacks, d); }
			FallbackCatalog::LookAheadFailures motionAheadFailures = FallbackCatalog::MotionAheadWorker();
			FallbackCatalog::LookAheadFailures sourceAheadFailures = FallbackCatalog::SourceResolutionWorker();
			FakeValidity motionValidity;
			std::atomic<size_t> queuedFutureFrames{ 0 };
			struct { bool vectorDemand = false, timingContinuityFixes = false, motionHistoryFixes = false; } activeSettings;
			std::atomic<int> queueAheadCapacity{ 0 };
			VectorDemand::Decision vectorDemand;
			// P11b: the walk reads these through impl.vectorEngine; the flat names below are references so the test bodies read unchanged.
			struct
			{
				std::atomic<int> motionAheadConfigured{ 4 }, motionAheadDepth{ 0 };
				bool motionAheadEngaged = false;   // batch B fold: motionAheadBackward is retired with the backward pairs
				unsigned long long motionAheadEngagedGeneration = 0;
				std::shared_ptr<FakeProducer> motionProducer;   // the walk loads it with std::atomic_load (hardening)
				bool motionAheadPrevKnown = false;
				unsigned long long motionAheadPrevGeneration = 0;
				DejudderPolicy::MotionAheadFrame motionAheadPrev;
			} vectorEngine;
			std::atomic<int>& motionAheadConfigured = vectorEngine.motionAheadConfigured;
			std::atomic<int>& motionAheadDepth = vectorEngine.motionAheadDepth;
			bool& motionAheadEngaged = vectorEngine.motionAheadEngaged;
			unsigned long long& motionAheadEngagedGeneration = vectorEngine.motionAheadEngagedGeneration;
			std::shared_ptr<FakeProducer>& motionProducer = vectorEngine.motionProducer;
			bool& motionAheadPrevKnown = vectorEngine.motionAheadPrevKnown;
			unsigned long long& motionAheadPrevGeneration = vectorEngine.motionAheadPrevGeneration;
			DejudderPolicy::MotionAheadFrame& motionAheadPrev = vectorEngine.motionAheadPrev;
			struct { struct { FakeMonitor sourceMonitor; } sourceAnalysis; } vpv;   // P11a-f: the monitor now lives at vpv.sourceAnalysis
			// The walks' PrepareFrameAnalysis always throws: reached with one queued frame.
			template <class... A> static Prepared PrepareFrameAnalysis(A&&...) { throw std::runtime_error("injected prepare"); }
		};
		FakeQueued OneFrame()
		{
			FakeQueued q;
			q.state = std::make_shared<FakeState>();
			q.state->displayMode = std::make_shared<FakeMode>();
			return q;
		}

		// A valid 4x4 luma source (packed RGB, 4 bytes a pixel), so the walk reaches the producer's Submit.
		AnalysisLumaSource ValidLuma()
		{
			static uint8_t pixels[4 * 4 * 4] = {};
			AnalysisLumaSource s;
			s.data = pixels;
			s.dataBytes = sizeof(pixels);
			s.width = 4;
			s.height = 4;
			s.rowBytes = 16;
			s.format = AnalysisLumaFormat::NativeRgb;
			return s;
		}

		// The walk's host with a preparation that succeeds (the base one throws).
		struct RaceImpl : FakeImpl
		{
			template <class... A> static Prepared PrepareFrameAnalysis(A&&...) { Prepared p; p.source = ValidLuma(); return p; }
		};

		// Host carrying P1 deferral counters + per-sequence wait cap state (PROD-H-02).
		struct P1WalkImpl
		{
			FallbackStatus::Registry fallbacks;
			void SyncFallback(const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(fallbacks, d); }
			FallbackCatalog::LookAheadFailures motionAheadFailures = FallbackCatalog::MotionAheadWorker();
			FakeValidity motionValidity;
			std::atomic<size_t> queuedFutureFrames{ 2 };
			struct { bool vectorDemand = false, timingContinuityFixes = false, motionHistoryFixes = false; } activeSettings;
			std::atomic<int> queueAheadCapacity{ 4 };
			VectorDemand::Decision vectorDemand;
			struct
			{
				std::atomic<int> motionAheadConfigured{ 2 }, motionAheadDepth{ 2 };
				bool motionAheadEngaged = true;
				unsigned long long motionAheadEngagedGeneration = 1;
				std::shared_ptr<FakeProducer> motionProducer;
				bool motionAheadPrevKnown = false;
				unsigned long long motionAheadPrevGeneration = 0;
				DejudderPolicy::MotionAheadFrame motionAheadPrev;
				std::atomic<unsigned long long> motionAheadP1Deferred{ 0 };
				std::atomic<uint64_t> motionAheadP1LastDeferredSeq{ 0 };
				std::atomic<unsigned long long> motionAheadP1DeferStreak{ 0 };
				std::atomic<unsigned long long> motionAheadP1DeferMaxStreak{ 0 };
				uint64_t motionAheadP1WaitSeq = 0;
				unsigned long long motionAheadP1WaitPasses = 0;
				bool motionAheadP1BypassShown = false;
				uint64_t motionAheadLastBypassedSeq = 0;
			} vectorEngine;
			template <class... A> static Prepared PrepareFrameAnalysis(A&&...) { Prepared p; p.source = ValidLuma(); return p; }
		};

		// Hoisted to namespace scope so MSVC allows the member template PrepareFrameAnalysis (no C2892).
		struct FakeNativeState
		{
			std::shared_ptr<FakeMode> displayMode;
			bool dolbyVisionTunnel = false;
			VideoFrameEncoding videoFrameEncoding = VideoFrameEncoding::P010;
		};
		struct FakeNativeFrame
		{
			std::shared_ptr<int> addRefs = std::make_shared<int>(0);
			long long timestamp = 0;
			bool discontinuity = false;
			long long GetTimingTimestamp() const { return timestamp; }
			bool IsSourceDiscontinuity() const { return discontinuity; }
			void SourceBufferAddRef() { ++*addRefs; }
		};
		struct FakeNativeQueued
		{
			FakeNativeFrame frame;
			std::shared_ptr<FakeNativeState> state;
			std::shared_ptr<const FakeConverted> converted;
			std::shared_ptr<int> analysis;
			FakeIdentity activePictureIdentity;
			double filmHz = 0.0;
			long long arrivalQpc = 0;
			bool gapBefore = false, filmUpdate = false, cadenceRepeat = false;
			bool pendingEpochBoundary = false;
			unsigned long long sourceSequence = 0;
		};
		struct RecordingProducer
		{
			MotionAhead::Producer::Health health;
			std::vector<std::pair<unsigned long long, bool>> submitted;
			MotionAhead::Producer::Health GetHealth() const { return health; }
			unsigned long long LastSubmitted() const { return submitted.empty() ? 0ull : submitted.back().first; }
			void SetLead(int) {}
			void Submit(unsigned long long seq, unsigned long long, const AnalysisLumaSource&, bool breakBefore, int = 0)
			{
				submitted.emplace_back(seq, breakBefore);
			}
		};
		struct NativeP1WalkImpl
		{
			FallbackStatus::Registry fallbacks;
			void SyncFallback(const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(fallbacks, d); }
			FallbackCatalog::LookAheadFailures motionAheadFailures = FallbackCatalog::MotionAheadWorker();
			FakeValidity motionValidity;
			std::atomic<size_t> queuedFutureFrames{ 2 };
			struct { bool vectorDemand = false, timingContinuityFixes = true, motionHistoryFixes = false; } activeSettings;
			std::atomic<int> queueAheadCapacity{ 4 };
			VectorDemand::Decision vectorDemand;
			struct
			{
				std::atomic<int> motionAheadConfigured{ 2 }, motionAheadDepth{ 2 };
				bool motionAheadEngaged = true;
				unsigned long long motionAheadEngagedGeneration = 1;
				std::shared_ptr<RecordingProducer> motionProducer;
				bool motionAheadPrevKnown = false;
				unsigned long long motionAheadPrevGeneration = 0;
				DejudderPolicy::MotionAheadFrame motionAheadPrev;
				std::atomic<unsigned long long> motionAheadP1Deferred{ 0 };
				std::atomic<uint64_t> motionAheadP1LastDeferredSeq{ 0 };
				std::atomic<unsigned long long> motionAheadP1DeferStreak{ 0 };
				std::atomic<unsigned long long> motionAheadP1DeferMaxStreak{ 0 };
				uint64_t motionAheadP1WaitSeq = 0;
				unsigned long long motionAheadP1WaitPasses = 0;
				bool motionAheadP1BypassShown = false;
				uint64_t motionAheadLastBypassedSeq = 0;
			} vectorEngine;
			template <class... A> static Prepared PrepareFrameAnalysis(A&&...) { Prepared p; p.source = ValidLuma(); return p; }
		};
		// Minimal native-planar host WITHOUT queueAheadCapacity (QueueAheadCapacityOf returns sentinel -1).
		struct NoCapNativeWalkImpl
		{
			FallbackStatus::Registry fallbacks;
			void SyncFallback(const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(fallbacks, d); }
			FallbackCatalog::LookAheadFailures motionAheadFailures = FallbackCatalog::MotionAheadWorker();
			FakeValidity motionValidity;
			std::atomic<size_t> queuedFutureFrames{ 2 };
			struct { bool vectorDemand = false, timingContinuityFixes = true, motionHistoryFixes = false; } activeSettings;
			VectorDemand::Decision vectorDemand;
			struct
			{
				std::atomic<int> motionAheadConfigured{ 2 }, motionAheadDepth{ 2 };
				bool motionAheadEngaged = true;
				unsigned long long motionAheadEngagedGeneration = 1;
				std::shared_ptr<RecordingProducer> motionProducer;
				bool motionAheadPrevKnown = false;
				unsigned long long motionAheadPrevGeneration = 0;
				DejudderPolicy::MotionAheadFrame motionAheadPrev;
				std::atomic<unsigned long long> motionAheadP1Deferred{ 0 };
				std::atomic<uint64_t> motionAheadP1LastDeferredSeq{ 0 };
				std::atomic<unsigned long long> motionAheadP1DeferStreak{ 0 };
				std::atomic<unsigned long long> motionAheadP1DeferMaxStreak{ 0 };
				uint64_t motionAheadP1WaitSeq = 0;
				unsigned long long motionAheadP1WaitPasses = 0;
				bool motionAheadP1BypassShown = false;
				uint64_t motionAheadLastBypassedSeq = 0;
			} vectorEngine;
			template <class... A> static Prepared PrepareFrameAnalysis(A&&...) { Prepared p; p.source = ValidLuma(); return p; }
		};
		struct SubRateNativeQueued : FakeNativeQueued
		{
			bool steadySubRateGap = false;
		};
		struct CauseWalkImpl
		{
			FallbackStatus::Registry fallbacks;
			void SyncFallback(const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(fallbacks, d); }
			FallbackCatalog::LookAheadFailures motionAheadFailures = FallbackCatalog::MotionAheadWorker();
			FakeValidity motionValidity;
			std::atomic<size_t> queuedFutureFrames{ 4 };
			std::atomic<int> queueAheadCapacity{ 2 };
			struct { bool vectorDemand = false, timingContinuityFixes = true, motionHistoryFixes = false; } activeSettings;
			VectorDemand::Decision vectorDemand;
			struct
			{
				std::atomic<int> motionAheadConfigured{ 2 }, motionAheadDepth{ 2 };
				bool motionAheadEngaged = true;
				unsigned long long motionAheadEngagedGeneration = 1;
				std::shared_ptr<RecordingProducer> motionProducer;
				bool motionAheadPrevKnown = false;
				unsigned long long motionAheadPrevGeneration = 0;
				DejudderPolicy::MotionAheadFrame motionAheadPrev;
				std::atomic<unsigned long long> motionAheadP1Deferred{ 0 };
				std::atomic<unsigned long long> motionAheadP1DeferredEpoch{ 0 };
				std::atomic<unsigned long long> motionAheadP1DeferredLaneWait{ 0 };
				std::atomic<uint64_t> motionAheadP1LastDeferredSeq{ 0 };
				std::atomic<unsigned long long> motionAheadP1DeferStreak{ 0 };
				std::atomic<unsigned long long> motionAheadP1DeferMaxStreak{ 0 };
				uint64_t motionAheadP1WaitSeq = 0;
				unsigned long long motionAheadP1WaitPasses = 0;
				bool motionAheadP1BypassShown = false;
				uint64_t motionAheadLastBypassedSeq = 0;
			} vectorEngine;
			template <class... A> static Prepared PrepareFrameAnalysis(A&&...) { Prepared p; p.source = ValidLuma(); return p; }
		};
	}

	// P5a-rest item h: the look-ahead copy (render loop, queue lock), moved verbatim into CollectQueueAhead. The rule:
	// the current frame and up to `depth` more non-repeat frames with a state are counted; those after the producer's
	// last submitted sequence are copied and AddRef'd once; nothing without a producer or without a depth (batch B
	// fold: the backward pairs, which took the current frame at depth 0, are retired).
	TEST_CLASS(LookAheadCopyTests)
	{
	public:
		TEST_METHOD(CopiesTheUnsubmittedFramesUpToTheDepth)
		{
			FakeImpl impl;
			std::vector<FakeQueued> queue;
			for (int i = 0; i < 6; ++i)
			{
				queue.push_back(OneFrame());
				queue.back().sourceSequence = static_cast<unsigned long long>(i + 1);
			}
			queue[1].cadenceRepeat = true;   // seq 2: a repeat, not counted
			queue[4].state.reset();          // seq 5: no state, not counted
			std::vector<FakeQueued> out;
			MotionAhead::CollectQueueAhead(&impl, queue, out);
			Assert::AreEqual<size_t>(0, out.size(), L"no producer");
			impl.motionProducer = std::make_shared<FakeProducer>();
			MotionAhead::CollectQueueAhead(&impl, queue, out);
			Assert::AreEqual<size_t>(0, out.size(), L"no depth and no backward pairs");
			MotionAhead::CollectQueueAhead(static_cast<FakeImpl*>(nullptr), queue, out);
			Assert::AreEqual<size_t>(0, out.size(), L"no renderer impl");
			impl.motionAheadDepth.store(2);
			impl.motionProducer->last = 1;   // seq 1 already submitted
			MotionAhead::CollectQueueAhead(&impl, queue, out);
			// counted: seq 1 (taken 1, submitted), seq 3 (2), seq 4 (3 = depth + 1); seq 6 is beyond the depth
			Assert::AreEqual<size_t>(2, out.size());
			Assert::AreEqual<unsigned long long>(3, out[0].sourceSequence);
			Assert::AreEqual<unsigned long long>(4, out[1].sourceSequence);
			Assert::AreEqual(1, *queue[2].frame.addRefs);
			Assert::AreEqual(1, *queue[3].frame.addRefs);
			Assert::AreEqual(0, *queue[0].frame.addRefs);
			out.clear();
			impl.motionAheadDepth.store(0);
			// Batch B fold (WAIVER-B1-ENGINE-06): was motionAheadBackward = true, "backward pairs: the current frame only" (1 copied,
			// seq 1). The backward pairs are retired (competitive low latency is motion-free): at depth 0 no frame reaches the
			// producer, the unsubmitted current frame included.
			impl.motionProducer->last = 0;
			MotionAhead::CollectQueueAhead(&impl, queue, out);
			Assert::AreEqual<size_t>(0, out.size(), L"depth 0: nothing (the backward pairs that took the current frame are retired)");
			Assert::AreEqual(1, *queue[2].frame.addRefs, L"depth 0: no further AddRef");
			Assert::AreEqual(0, *queue[0].frame.addRefs, L"depth 0: the current frame is not taken");
		}
	};

	// B1 (owner 2026-11-10, doc 91 C): the walk's lead is every frame queued ahead, in both queue modes and at every rate; the
	// configured depth (DepthAt of motion_ahead_frames 4) is only its minimum; the ahead-compute ceiling bounds it (kMaxLead =
	// kAheadCeiling, OD 11-14; before: the P2 ring's 13).
	TEST_CLASS(MotionAheadLeadTests)
	{
		// A queue of the current frame plus `ahead` frames, the render loop's count stored as it does, then the copy.
		static size_t Collect(FakeImpl& impl, size_t ahead, int depth, std::vector<FakeQueued>& queue)
		{
			queue.clear();
			for (size_t i = 0; i <= ahead; ++i)
			{
				queue.push_back(OneFrame());
				queue.back().sourceSequence = static_cast<unsigned long long>(i + 1);
			}
			impl.queuedFutureFrames.store(ahead);
			impl.motionAheadDepth.store(depth);
			std::vector<FakeQueued> out;
			MotionAhead::CollectQueueAhead(&impl, queue, out);
			return out.size();
		}

	public:
		TEST_METHOD(LeadEqualsTheQueuedFramesByFramesAndByTimeAt24_30_60)
		{
			const double rates[] = { 24.0, 30.0, 60.0 };
			for (double hz : rates)
			{
				const int depth = MotionAhead::DepthAt(4, hz);
				// By time: a 200 ms queue holds ceil(200 ms / period) frames ahead (24p 5, 30p 6, 60p 12).
				const size_t byTime = static_cast<size_t>(std::ceil(200.0 * hz / 1000.0 - 1e-9));
				// By frames: a 6-frame queue, the current frame plus 5 ahead, at every rate.
				const size_t byFrames = 5;
				const size_t modes[] = { byTime, byFrames };
				for (size_t queued : modes)
				{
					FakeImpl impl;
					impl.motionProducer = std::make_shared<FakeProducer>();
					std::vector<FakeQueued> queue;
					const size_t copied = Collect(impl, queued, depth, queue);
					// OD 11-14: every frame queued ahead up to the ceiling (60p By time: 12 queued, kMaxLead computed).
					const size_t lead = (std::min)(queued, static_cast<size_t>(MotionAhead::kMaxLead));
					Assert::AreEqual(static_cast<int>(lead), impl.motionProducer->lead, L"lead == the queued frames ahead, at most the ceiling");
					Assert::AreEqual(lead + 1, copied, L"the current frame plus every frame ahead within the ceiling");
					Assert::AreEqual(queued > static_cast<size_t>(MotionAhead::kMaxLead), MotionAhead::LeadCapped(depth, queued),
						L"the cap is shown exactly when it binds");
				}
			}
			const size_t expected[] = { 5, 6, 12 };
			for (int i = 0; i < 3; ++i)
				Assert::AreEqual(expected[i], static_cast<size_t>(std::ceil(200.0 * rates[i] / 1000.0 - 1e-9)));
		}

		TEST_METHOD(OneTwentyHzLeadAndTheDecideBound)
		{
			// 120p: DepthAt(4, 120) = 8 (66.7 ms). 12 queued ahead: the lead is the ceiling kMaxLead (OD 11-14; was 12), the depth and
			// the queue both above it. 6 queued ahead: Decide bounds the depth to the 6 there (ShallowQueue) before the walk reads it, and
			// the lead is those 6 (within the ceiling).
			const int depth = MotionAhead::DepthAt(4, 120.0);
			Assert::AreEqual(8, depth);
			const MotionAhead::Decision deep = MotionAhead::Decide(depth, false, true, 12);
			Assert::AreEqual(8, deep.depth);
			FakeImpl impl;
			impl.motionProducer = std::make_shared<FakeProducer>();
			std::vector<FakeQueued> queue;
			Assert::IsTrue(MotionAhead::kMaxLead < 12 && MotionAhead::kMaxLead < deep.depth, L"the ceiling binds here");
			Assert::AreEqual<size_t>(static_cast<size_t>(MotionAhead::kMaxLead) + 1, Collect(impl, 12, deep.depth, queue));
			Assert::AreEqual(MotionAhead::kMaxLead, impl.motionProducer->lead, L"120p: the depth 8 and the 12 queued held to the ceiling");
			const MotionAhead::Decision shallow = MotionAhead::Decide(depth, false, true, 6);
			Assert::AreEqual(6, shallow.depth);
			Assert::IsTrue(shallow.reason == MotionAhead::Reason::ShallowQueue);
			Assert::AreEqual<size_t>(7, Collect(impl, 6, shallow.depth, queue));
			Assert::AreEqual(6, impl.motionProducer->lead);
			// The ceiling: depth 4 with 20 queued -> kMaxLead; 240p depth 16 -> kMaxLead too (WAIVER-B1-01, OD 11-14), kMaxLead + 1 copied.
			Assert::AreEqual<size_t>(static_cast<size_t>(MotionAhead::kMaxLead) + 1, Collect(impl, 20, 4, queue));
			Assert::AreEqual(MotionAhead::kMaxLead, impl.motionProducer->lead);
			Assert::AreEqual<size_t>(static_cast<size_t>(MotionAhead::kMaxLead) + 1, Collect(impl, 20, MotionAhead::DepthAt(4, 240.0), queue));
			Assert::AreEqual(MotionAhead::kMaxLead, impl.motionProducer->lead);
		}

		TEST_METHOD(SixtyHzWithTheDepthQueuedIsUnchanged)
		{
			// 60p, 4 queued ahead (the old fixed depth): lead 4, 5 frames copied, the producer capacity 6 as before.
			FakeImpl impl;
			impl.motionProducer = std::make_shared<FakeProducer>();
			std::vector<FakeQueued> queue;
			Assert::AreEqual(4, MotionAhead::DepthAt(4, 60.0));
			Assert::AreEqual<size_t>(5, Collect(impl, 4, 4, queue));
			Assert::AreEqual(4, impl.motionProducer->lead);
			MotionAhead::Producer producer;
			producer.SetDepth(4);
			producer.SetLead(4);
			Assert::AreEqual<size_t>(6, producer.PendingCapacity());
		}

		// OD 11-14 (BEHAVIOUR-CHANGE OD-11-14-AHEAD-CAP): the cap is the ahead-compute ceiling (core/AheadCeiling.h), was the ring's 13.
		TEST_METHOD(LeadNeverBelowTheDepthAndCappedByTheRing)
		{
			Assert::AreEqual(int(VpSkeleton::kAheadCeiling), MotionAhead::kMaxLead, L"the lead's cap is THE ahead-compute ceiling");
			Assert::AreEqual(13, MotionAhead::kRingMaxLead, L"the P2 ring's structural bound is unchanged");
			Assert::AreEqual(MotionAhead::kP2RingPairs - MotionAhead::kPairsKeptBehind, MotionAhead::kRingMaxLead);
			Assert::IsTrue(MotionAhead::kMaxLead <= MotionAhead::kRingMaxLead, L"the ceiling fits the ring");
			Assert::AreEqual(0, MotionAhead::LeadFor(0, 12), L"look-ahead off: no lead");
			Assert::AreEqual(2, MotionAhead::LeadFor(2, 1), L"a shallow queue keeps the depth (Decide bounds it before)");
			const size_t within = static_cast<size_t>(MotionAhead::kMaxLead) - 1;
			Assert::AreEqual(int(within), MotionAhead::LeadFor(2, within), L"within the ceiling: every queued frame ahead");
			Assert::AreEqual(MotionAhead::kMaxLead, MotionAhead::LeadFor(4, 12), L"12 queued: held to the ceiling (was 12)");
			Assert::AreEqual(MotionAhead::kMaxLead, MotionAhead::LeadFor(2, 40), L"the ceiling");
			Assert::AreEqual(16, MotionAhead::DepthAt(4, 240.0));
			Assert::AreEqual(MotionAhead::kMaxLead, MotionAhead::LeadFor(MotionAhead::DepthAt(4, 240.0), 20), L"240p: the ceiling holds even a larger depth");
			Assert::AreEqual(MotionAhead::kMaxLead, MotionAhead::LeadFor(MotionAhead::DepthAt(4, 240.0), 2), L"240p, short queue: still at most kMaxLead");
			FakeImpl impl;
			impl.motionProducer = std::make_shared<FakeProducer>();
			std::vector<FakeQueued> queue;
			Assert::AreEqual<size_t>(static_cast<size_t>(MotionAhead::kMaxLead) + 1, Collect(impl, 30, 2, queue), L"current + kMaxLead");
			Assert::AreEqual(MotionAhead::kMaxLead, impl.motionProducer->lead);
			// Depth 0 (off, low latency): the lead is handed back as 0 and nothing is copied.
			Assert::AreEqual<size_t>(0, Collect(impl, 30, 0, queue));
			Assert::AreEqual(0, impl.motionProducer->lead);
		}

		TEST_METHOD(ProducerCapacityFollowsTheLargerOfDepthAndLead)
		{
			MotionAhead::Producer producer;
			producer.SetDepth(2);
			Assert::AreEqual<size_t>(6, producer.PendingCapacity());
			producer.SetLead(12);   // 60p, 200 ms By time: 13 frames in one engage pass
			Assert::AreEqual<size_t>(MotionAhead::PendingJobsFor(12), producer.PendingCapacity());
			Assert::AreEqual<size_t>(14, producer.PendingCapacity());
			producer.SetLead(0);    // the look-ahead stopped: back to the depth's
			Assert::AreEqual<size_t>(6, producer.PendingCapacity());
		}
	};

	// Hardening (P5a-rest): in the renderer the producer's writer and the loop are one OS thread (or the writer runs
	// after the join); these two threads exercise the shared_ptr publish / copy pattern itself: a writer creates / stops /
	// resets the producer while a reader
	// null-checks it and submits to it. With the shared_ptr published by std::atomic_store and read by one
	// std::atomic_load copy per use, the loop's copy keeps the object (and the mutex Submit locks) alive.
	// Two threads for a fixed time; no crash, and the hand-off really reached Submit.
	TEST_CLASS(ProducerRaceTests)
	{
	public:
		TEST_METHOD(WalkSubmitsWhileTheProducerIsReplacedAndReset)
		{
			RaceImpl impl;
			// Batch B fold (WAIVER-B1-ENGINE-06): was motionAheadBackward = true ("frames ahead without the engage wait"; retired with
			// the backward pairs). Four frames queued ahead engage the walk on its first pass instead (engageAhead is 4 here: the
			// configured 4 with vector_demand off in the fake), so every later pass hands the producer its frames as before.
			impl.queuedFutureFrames.store(4);
			std::vector<FakeQueued> frames;
			for (int i = 0; i < 4; ++i)
			{
				frames.push_back(OneFrame());
				frames.back().sourceSequence = static_cast<unsigned long long>(i + 1);
			}
			const std::atomic<double> rate{ 24.0 };
			const FakeClock clock;
			struct StopFlagThreadGuard
			{
				std::atomic<bool>& stop;
				std::thread& t;
				~StopFlagThreadGuard()
				{
					stop.store(true, std::memory_order_release);
					if (t.joinable()) t.join();
				}
				StopFlagThreadGuard(const StopFlagThreadGuard&) = delete;
				StopFlagThreadGuard& operator=(const StopFlagThreadGuard&) = delete;
			};
			std::atomic<bool> stop{ false };
			std::thread publisher([&] {
				unsigned long long n = 0;
				while (!stop.load(std::memory_order_acquire))
				{
					if ((++n & 1) != 0)
						std::atomic_store(&impl.motionProducer, std::make_shared<FakeProducer>());
					else
						std::atomic_store(&impl.motionProducer, std::shared_ptr<FakeProducer>());
				}
			});
			StopFlagThreadGuard publisherGuard{ stop, publisher };
			MotionAhead::AheadView<RaceImpl, FakeQueued, FakeClock> view{ impl, frames, &clock, rate };
			const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
			unsigned long long walks = 0;
			while (std::chrono::steady_clock::now() < until)
			{
				MotionAhead::RunQueueWalk(view);
				++walks;
			}
			stop.store(true, std::memory_order_release);
			publisher.join();
			Assert::IsTrue(walks > 0);
			Assert::IsFalse(impl.fallbacks.Engaged("motion look-ahead"), L"no walk threw");
			// One last producer, so the walk's Submit is shown reached even when the timing never overlapped.
			std::atomic_store(&impl.motionProducer, std::make_shared<FakeProducer>());
			MotionAhead::RunQueueWalk(view);
			Assert::AreEqual<unsigned long long>(4, impl.motionProducer->submitted.load(), L"the walk submits every frame ahead");
		}

		// The real producer type through the engine state's publish / loop accessors (not started: no device;
		// Submit returns early, LastSubmitted and GetStats read its atomics and lock its mutex).
		TEST_METHOD(EngineStateLoopCopyOutlivesTheRenderThreadsReset)
		{
			struct StopFlagThreadGuard
			{
				std::atomic<bool>& stop;
				std::thread& t;
				~StopFlagThreadGuard()
				{
					stop.store(true, std::memory_order_release);
					if (t.joinable()) t.join();
				}
				StopFlagThreadGuard(const StopFlagThreadGuard&) = delete;
				StopFlagThreadGuard& operator=(const StopFlagThreadGuard&) = delete;
			};
			VpMotion::VectorEngineState state;
			std::atomic<bool> stop{ false };
			std::thread renderThread([&] {
				unsigned long long n = 0;
				while (!stop.load(std::memory_order_acquire))
				{
					if ((++n & 1) != 0)
						state.PublishProducer(std::make_shared<MotionAhead::Producer>());
					else
					{
						if (state.motionProducer)   // the writer's own thread reads directly (as PlanProducer)
							state.motionProducer->Stop();
						state.PublishProducer(nullptr);
					}
				}
			});
			StopFlagThreadGuard renderThreadGuard{ stop, renderThread };
			const AnalysisLumaSource luma = ValidLuma();
			const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
			unsigned long long seen = 0, seq = 0;
			while (std::chrono::steady_clock::now() < until)
			{
				const std::shared_ptr<MotionAhead::Producer> producer = state.LoopProducer();
				if (!producer)
					continue;
				++seen;
				producer->Submit(++seq, 1, luma, false);
				(void)producer->LastSubmitted();
				(void)producer->GetStats();
				Assert::IsFalse(producer->Running(), L"never started (no device)");
			}
			stop.store(true, std::memory_order_release);
			renderThread.join();
			Assert::IsTrue(seen > 0, L"the loop saw published producers");
		}
	};

	TEST_CLASS(LookAheadWalkTests)
	{
	public:
		// B4: a throw in the motion walk engages the visible entry; eight good batches release it.
		TEST_METHOD(MotionWalkThrowEngagesAndReleasesAfterEightGoodBatches)
		{
			FakeImpl impl;
			std::vector<FakeQueued> frames;
			const std::atomic<double> rate{ 24.0 };
			const FakeClock clock;
			MotionAhead::AheadView<FakeImpl, FakeQueued, FakeClock> view{ impl, frames, &clock, rate };
			MotionAhead::RunQueueWalk(view);
			Assert::IsFalse(impl.fallbacks.Engaged("motion look-ahead"), L"a good batch engages nothing");
			impl.motionValidity.fail = true;
			MotionAhead::RunQueueWalk(view);
			Assert::IsTrue(impl.fallbacks.Engaged("motion look-ahead"));
			Assert::AreEqual<unsigned long long>(1, impl.motionAheadFailures.failures);
			impl.motionValidity.fail = false;
			for (int i = 0; i < 7; ++i)
			{
				MotionAhead::RunQueueWalk(view);
				Assert::IsTrue(impl.fallbacks.Engaged("motion look-ahead"), L"held through seven good batches");
			}
			MotionAhead::RunQueueWalk(view);
			Assert::IsFalse(impl.fallbacks.Engaged("motion look-ahead"), L"released after eight");
		}

		TEST_METHOD(SourceWalkThrowEngagesAndReleases)
		{
			FakeImpl impl;
			std::vector<FakeQueued> frames;
			SourceResolution::SourceAheadView<FakeImpl, FakeQueued> view{ impl, frames };
			SourceResolution::RunAheadWalk(view);
			Assert::IsFalse(impl.fallbacks.Engaged("source resolution look-ahead"));
			frames.push_back(OneFrame());   // PrepareFrameAnalysis throws for it
			SourceResolution::RunAheadWalk(view);
			Assert::IsTrue(impl.fallbacks.Engaged("source resolution look-ahead"));
			frames.clear();
			for (int i = 0; i < 8; ++i)
				SourceResolution::RunAheadWalk(view);
			Assert::IsFalse(impl.fallbacks.Engaged("source resolution look-ahead"));
		}

		// B3: the vector producer entry is synced with the producer's health, with the other three.
		TEST_METHOD(VectorEngineSyncAddsTheProducerEntry)
		{
			struct Host
			{
				FallbackStatus::Registry fallbacks;
				void SyncFallback(const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(fallbacks, d); }
				VectorDemand::Decision vectorDemand;
				bool vectorProducerSkipSustained = false, vectorGlobalMissSustained = false;
				std::unique_ptr<FakeProducer> motionProducer;
				VectorDemand::MotionEngineStatus status;   // W2-C1: the engine state the "motion engine" entry is synced from
				VectorDemand::MotionEngineStatus State() const { return status; }
				FallbackCatalog::MotionEngineEntry motionEngineEntry;   // W2-C1: Sync's cached entry
			} host;
			host.vectorDemand.producer = true;
			VectorEngineFallbackSync::Sync(host, host);
			Assert::IsFalse(host.fallbacks.Engaged("vector producer"), L"no producer object: not recovering");
			host.motionProducer.reset(new FakeProducer());
			host.motionProducer->health.recovering = true;
			host.motionProducer->health.stops = 2;
			host.motionProducer->health.error = "no device";
			VectorEngineFallbackSync::Sync(host, host);
			Assert::IsTrue(host.fallbacks.Engaged("vector producer"));
			host.vectorProducerSkipSustained = true;
			VectorEngineFallbackSync::Sync(host, host);
			Assert::IsTrue(host.fallbacks.Engaged("vector_engine_producer"), L"the old entries are still synced");
			host.motionProducer->health.recovering = false;
			VectorEngineFallbackSync::Sync(host, host);
			Assert::IsFalse(host.fallbacks.Engaged("vector producer"));
			host.motionProducer->health.recovering = true;
			VectorEngineFallbackSync::Sync(host, host);
			Assert::IsTrue(host.fallbacks.Engaged("vector producer"));
			host.vectorDemand.producer = false;   // recovering, but the look-ahead is not wanted: nothing to show
			VectorEngineFallbackSync::Sync(host, host);
			Assert::IsFalse(host.fallbacks.Engaged("vector producer"), L"wanted == false releases a recovering producer");
			host.vectorDemand.producer = true;
			VectorEngineFallbackSync::Sync(host, host);
			Assert::IsTrue(host.fallbacks.Engaged("vector producer"));
			Assert::IsFalse(host.fallbacks.Engaged("motion engine"), L"default status: nothing affected");
			host.status.state = VectorDemand::MotionEngineState::Off;
			host.status.reason = VectorDemand::MotionEngineReason::Interlaced;
			host.status.reasons = 1u << static_cast<int>(VectorDemand::MotionEngineReason::Interlaced);
			host.status.affected = 1u << static_cast<int>(VectorDemand::Consumer::DetailPulse);
			VectorEngineFallbackSync::Sync(host, host);
			Assert::IsTrue(host.fallbacks.Engaged("motion engine"), L"W2-C1: the engine state is synced with the group");
			VectorEngineFallbackSync::Release(host);
			Assert::IsFalse(host.fallbacks.Engaged("vector producer"));
			Assert::IsFalse(host.fallbacks.Engaged("vector_engine_producer"));
			Assert::IsFalse(host.fallbacks.Engaged("motion engine"), L"released with the group");
		}

		// W6-SEAL (PROD-M-03): when queue[0] is a cadenceRepeat, CollectQueueAhead must NOT expand
		// the ahead window by +1 (neither for motionAheadFrames nor for ISourceRingFeed).
		TEST_METHOD(CollectQueueAheadCadenceRepeatAtFrontDoesNotExpandAheadWindow)
		{
			struct FakeFeed : VpSkeleton::ISourceRingFeed
			{
				std::vector<uint64_t> fed;
				bool Wanted() const override { return true; }
				void Feed(const VpSkeleton::AheadFrame* frames, size_t count) override
				{
					fed.clear();
					for (size_t i = 0; i < count; ++i)
						fed.push_back(frames[i].seq);
				}
			};
			FakeImpl impl;
			impl.motionProducer = std::make_shared<FakeProducer>();
			impl.motionAheadDepth.store(2);
			impl.queuedFutureFrames.store(2);
			std::shared_ptr<FakeFeed> feed = std::make_shared<FakeFeed>();
			Assert::IsTrue(VpSkeleton::SourceRingFeeds::Register(&impl, feed));
			struct FeedGuard { const void* h; ~FeedGuard() { VpSkeleton::SourceRingFeeds::Unregister(h); } } feedGuard{ &impl };

			// Case 1: queue[0] is a cadenceRepeat -> collect at most depth (2) future frames, NOT depth + 1 (3).
			std::vector<FakeQueued> repeatQueue;
			FakeQueued rep = OneFrame();
			rep.sourceSequence = 10;
			rep.cadenceRepeat = true;
			repeatQueue.push_back(rep);
			for (unsigned long long seq = 11; seq <= 15; ++seq)
			{
				FakeQueued f = OneFrame();
				f.sourceSequence = seq;
				repeatQueue.push_back(f);
			}
			std::vector<FakeQueued> outRepeat;
			MotionAhead::CollectQueueAhead(&impl, repeatQueue, outRepeat);
			Assert::AreEqual<size_t>(2u, outRepeat.size(), L"cadenceRepeat at queue[0] must collect exactly depth (2) future frames");
			Assert::AreEqual(11ull, outRepeat[0].sourceSequence);
			Assert::AreEqual(12ull, outRepeat[1].sourceSequence);
			Assert::AreEqual<size_t>(2u, feed->fed.size(), L"cadenceRepeat at queue[0] must feed exactly queuedAhead (2) frames");
			Assert::AreEqual(uint64_t(11), feed->fed[0]);
			Assert::AreEqual(uint64_t(12), feed->fed[1]);

			// Negative control: normal non-repeat queue[0] collects current + depth (3 frames: 10, 11, 12).
			repeatQueue[0].cadenceRepeat = false;
			std::vector<FakeQueued> outNormal;
			MotionAhead::CollectQueueAhead(&impl, repeatQueue, outNormal);
			Assert::AreEqual<size_t>(3u, outNormal.size(), L"normal queue[0] collects current + depth (3 frames)");
			Assert::AreEqual(10ull, outNormal[0].sourceSequence);
			Assert::AreEqual(11ull, outNormal[1].sourceSequence);
			Assert::AreEqual(12ull, outNormal[2].sourceSequence);
			Assert::AreEqual<size_t>(3u, feed->fed.size(), L"normal queue[0] feeds current + queuedAhead (3 frames)");
		}

		// W6-SEAL (PROD-H-02): RunQueueWalk P1 deferral gate handles ReadInfo::Live (plus ReadPublishedBytes
		// Live seqlock), !set->LaneGranted(), terminally absent Abandoned slots, and bounded deferral cap
		// with visible FallbackCatalog::MotionAheadP1Deferral engagement & clean release.
		TEST_METHOD(P1DeferralGateHandlesLiveNonLanedTerminalAndBoundedCap)
		{
			struct LeaseDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* host = nullptr;
				VpSkeleton::LaneLease lease;
				const char* Name() const override { return "test.p1_defer_demand"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&, const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				VpSkeleton::LaneLease LeaseFor(const void* h, VpSkeleton::ProductId id) override
				{
					return (h == host && id == VpSkeleton::kP1HalfLuma) ? lease : VpSkeleton::LaneLease();
				}
			};

			VpSkeleton::Graph g;
			VpSkeleton::Node n;
			n.id = VpSkeleton::kP1HalfLuma;
			n.backend = VpSkeleton::Backend::Cpu;
			n.ring = 16;
			n.livePool = 2;
			n.bufferBytes = 16;
			g.nodes.push_back(n);
			g.valid = true;

			auto table = std::make_shared<VpSkeleton::SlotTable>(g);
			auto bufs = std::make_shared<VpSkeleton::CpuBuffers>(n);
			VpSkeleton::SlotSet* set = table->Find(VpSkeleton::kP1HalfLuma);
			Assert::IsNotNull(set);
			set->SeedFrom(10);

			P1WalkImpl impl;
			impl.vectorEngine.motionProducer = std::make_shared<FakeProducer>();
			const std::atomic<double> rate{ 24.0 };
			const FakeClock clock;

			LeaseDemand* mod = new LeaseDemand();
			mod->host = &impl;
			mod->lease.hold = table;
			mod->lease.table = table.get();
			mod->lease.bytes = bufs.get();
			mod->lease.generation = 1;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(mod));
			struct HubResetGuard { ~HubResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); } } hubGuard;

			auto runBatch = [&](std::initializer_list<uint64_t> seqs) {
				std::vector<FakeQueued> frames;
				for (uint64_t seq : seqs)
				{
					FakeQueued q = OneFrame();
					q.sourceSequence = seq;
					frames.push_back(q);
				}
				MotionAhead::AheadView<P1WalkImpl, FakeQueued, FakeClock> view{ impl, frames, &clock, rate };
				MotionAhead::RunQueueWalk(view);
			};
			auto publishSeq = [&](uint64_t seq) {
				VpSkeleton::LaneTicket t;
				Assert::IsTrue(set->Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t) == VpSkeleton::ClaimResult::Claimed);
				Assert::IsTrue(set->StartWriting(t));
				VpSkeleton::Header hdr;
				hdr.seq = seq;
				set->LaneHeader(t) = hdr;
				Assert::IsTrue(set->Publish(t, 0, ~uint64_t(0)) == VpSkeleton::PublishResult::Published);
			};

			// 1. ReadInfo::Live must NOT defer, and ReadPublishedBytes must copy live bytes cleanly.
			const VpSkeleton::SealResult sr10 = set->Seal(10, [](const VpSkeleton::Header&) { return VpSkeleton::SealReason::Accepted; });
			Assert::IsTrue(sr10.outcome == VpSkeleton::SealOutcome::NeedsLive);
			const int liveIdx = set->BeginLive(10);
			Assert::IsTrue(liveIdx >= 0);
			std::memset(bufs->Live(size_t(liveIdx)), 0x5A, bufs->Bytes());
			VpSkeleton::Header liveHdr;
			liveHdr.seq = 10;
			Assert::IsTrue(set->CommitLive(10, liveHdr));
			std::vector<uint8_t> copiedLive;
			const VpSkeleton::PublishedRead livePr = VpSkeleton::ReadPublishedBytes(*set, *bufs, 10,
				[&copiedLive](const uint8_t* p, size_t sz) { copiedLive.assign(p, p + sz); });
			Assert::IsTrue(livePr == VpSkeleton::PublishedRead::Copied && copiedLive.size() == bufs->Bytes() && copiedLive[0] == 0x5A,
				L"ReadPublishedBytes must seqlock-copy ReadInfo::Live P1 bytes cleanly");

			runBatch({ 10 });
			Assert::AreEqual(1ull, impl.vectorEngine.motionProducer->submitted.load(), L"ReadInfo::Live must submit immediately");
			Assert::AreEqual(10ull, impl.vectorEngine.motionProducer->lastSubmittedSeq.load());
			Assert::AreEqual(0ull, impl.vectorEngine.motionAheadP1Deferred.load(), L"ReadInfo::Live must incur 0 deferrals");
			Assert::IsFalse(impl.fallbacks.Engaged("motion ahead P1"));

			// 2. !set->LaneGranted() (OverloadArbiter / Regulator forced P1 off-lane) must submit immediately with 0 deferrals.
			set->SetLaneGranted(false);
			runBatch({ 11 });
			Assert::AreEqual(2ull, impl.vectorEngine.motionProducer->submitted.load(), L"non-laned P1 must submit immediately");
			Assert::AreEqual(11ull, impl.vectorEngine.motionProducer->lastSubmittedSeq.load());
			Assert::AreEqual(0ull, impl.vectorEngine.motionAheadP1Deferred.load(), L"non-laned P1 must incur 0 deferrals");
			set->SetLaneGranted(true);

			// 3. Bounded deferral cap (MotionAhead::LeadCapTracker::kLeadCapRun == 24 passes):
			//    Passes 1..kLeadCapRun defer seq 12; pass kLeadCapRun + 1 skips seq 12 (no private U3 decode),
			//    engages visible "motion ahead P1" fallback, and unblocks head-of-line seq 13 (Published).
			publishSeq(13);
			const unsigned long long cap = static_cast<unsigned long long>(MotionAhead::LeadCapTracker::kLeadCapRun);
			for (unsigned long long pass = 1; pass <= cap; ++pass)
			{
				runBatch({ 12, 13 });
				Assert::AreEqual(2ull, impl.vectorEngine.motionProducer->submitted.load(), L"passes within kLeadCapRun defer missing P1");
				Assert::AreEqual(pass, impl.vectorEngine.motionAheadP1Deferred.load());
				Assert::IsFalse(impl.fallbacks.Engaged("motion ahead P1"));
			}

			runBatch({ 12, 13 });
			Assert::AreEqual(3ull, impl.vectorEngine.motionProducer->submitted.load(), L"pass after kLeadCapRun skips seq 12 and unblocks seq 13");
			Assert::AreEqual(13ull, impl.vectorEngine.motionProducer->lastSubmittedSeq.load(), L"only Published seq 13 is submitted (seq 12 skipped, zero private U3)");
			Assert::IsTrue(impl.fallbacks.Engaged("motion ahead P1"), L"skipping missing P1 must engage visible fallback");

			// 4. Subsequent clean pass with Published seq 14 submits immediately and releases the fallback.
			publishSeq(14);
			runBatch({ 14 });
			Assert::AreEqual(4ull, impl.vectorEngine.motionProducer->submitted.load());
			Assert::AreEqual(14ull, impl.vectorEngine.motionProducer->lastSubmittedSeq.load());
			Assert::IsFalse(impl.fallbacks.Engaged("motion ahead P1"), L"clean P1-ready submit must release fallback");

			// 5. Terminally absent Abandoned slot (seq 15) must skip immediately without extra deferral passes and unblock Published seq 16.
			VpSkeleton::LaneTicket t15;
			Assert::IsTrue(set->Claim(15, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t15) == VpSkeleton::ClaimResult::Claimed);
			Assert::IsTrue(set->StartWriting(t15));
			Assert::IsTrue(set->Abandon(t15, 0, ~uint64_t(0)));
			publishSeq(16);
			const unsigned long long defBefore15 = impl.vectorEngine.motionAheadP1Deferred.load();
			runBatch({ 15, 16 });
			Assert::AreEqual(5ull, impl.vectorEngine.motionProducer->submitted.load(), L"Abandoned seq 15 must skip and unblock Published seq 16");
			Assert::AreEqual(16ull, impl.vectorEngine.motionProducer->lastSubmittedSeq.load(), L"only Published seq 16 is submitted (Abandoned seq 15 skipped)");
			Assert::AreEqual(defBefore15, impl.vectorEngine.motionAheadP1Deferred.load(), L"Abandoned slot must not waste deferral passes");
			Assert::IsTrue(impl.fallbacks.Engaged("motion ahead P1"), L"skipping Abandoned P1 must engage visible fallback");
		}

		// Slice 2 HIGH-01: CollectQueueAhead skips <= max(LastSubmitted, LastBypassedSeq) so a bypassed tail frame
		// is never re-collected in a tight loop, and SkipBypass does NOT reset the P1 deferral streak before Defer.
		TEST_METHOD(CollectQueueAheadSkipsLastBypassedSeqAndSkipBypassPreservesDeferStreak)
		{
			struct LeaseDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* host = nullptr;
				VpSkeleton::LaneLease lease;
				const char* Name() const override { return "test.p1_bypass_loop_demand"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&, const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				VpSkeleton::LaneLease LeaseFor(const void* h, VpSkeleton::ProductId id) override
				{
					return (h == host && id == VpSkeleton::kP1HalfLuma) ? lease : VpSkeleton::LaneLease();
				}
			};

			VpSkeleton::Graph g;
			VpSkeleton::Node n;
			n.id = VpSkeleton::kP1HalfLuma;
			n.backend = VpSkeleton::Backend::Cpu;
			n.ring = 16;
			n.livePool = 2;
			n.bufferBytes = 16;
			g.nodes.push_back(n);
			g.valid = true;

			auto table = std::make_shared<VpSkeleton::SlotTable>(g);
			auto bufs = std::make_shared<VpSkeleton::CpuBuffers>(n);
			VpSkeleton::SlotSet* set = table->Find(VpSkeleton::kP1HalfLuma);
			Assert::IsNotNull(set);
			set->SeedFrom(10);

			P1WalkImpl impl;
			impl.vectorEngine.motionProducer = std::make_shared<FakeProducer>();
			const std::atomic<double> rate{ 24.0 };
			const FakeClock clock;

			LeaseDemand* mod = new LeaseDemand();
			mod->host = &impl;
			mod->lease.hold = table;
			mod->lease.table = table.get();
			mod->lease.bytes = bufs.get();
			mod->lease.generation = 1;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(mod));
			struct HubResetGuard { ~HubResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); } } hubGuard;

			// Case 1: {Abandoned 12, Writing 13} — seq 12 SkipBypass must NOT reset streak/waitPasses while seq 13 defers.
			VpSkeleton::LaneTicket t12, t13;
			Assert::IsTrue(set->Claim(12, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t12) == VpSkeleton::ClaimResult::Claimed);
			Assert::IsTrue(set->StartWriting(t12));
			Assert::IsTrue(set->Abandon(t12, 0, ~uint64_t(0)));
			Assert::IsTrue(set->Claim(13, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t13) == VpSkeleton::ClaimResult::Claimed);
			Assert::IsTrue(set->StartWriting(t13));

			std::vector<FakeQueued> queue;
			for (uint64_t s : { 12ull, 13ull })
			{
				FakeQueued q = OneFrame();
				q.sourceSequence = s;
				queue.push_back(q);
			}
			const unsigned long long cap = static_cast<unsigned long long>(MotionAhead::LeadCapTracker::kLeadCapRun);
			for (unsigned long long pass = 1; pass <= cap + 2; ++pass)
			{
				std::vector<FakeQueued> collected;
				MotionAhead::CollectQueueAhead(&impl, queue, collected);
				if (pass == 1)
					Assert::AreEqual<size_t>(2u, collected.size(), L"first pass collects both 12 and 13");
				else if (pass <= cap + 1)
				{
					Assert::AreEqual<size_t>(1u, collected.size(), L"CollectQueueAhead must not re-collect already bypassed seq 12");
					Assert::AreEqual(13ull, collected[0].sourceSequence);
				}
				else
				{
					Assert::AreEqual<size_t>(0u, collected.size(), L"after seq 13 bypasses at cap+1, tail {Writing 13} is not re-collected");
				}
				MotionAhead::AheadView<P1WalkImpl, FakeQueued, FakeClock> view{ impl, collected, &clock, rate };
				MotionAhead::RunQueueWalk(view);
			}
			Assert::AreEqual(13ull, impl.vectorEngine.motionAheadLastBypassedSeq,
				L"monotonic LastBypassedSeq advances to 13 and stops infinite re-collection of bypassed tail");
			Assert::AreEqual(cap, impl.vectorEngine.motionAheadP1Deferred.load(),
				L"seq 13 defers exactly kLeadCapRun passes (never reset to 0 by prior SkipBypass)");
			Assert::AreEqual(0ull, impl.vectorEngine.motionProducer->submitted.load(),
				L"neither Abandoned 12 nor timed-out Writing 13 submitted private U3 decode");
			Assert::IsTrue(impl.fallbacks.Engaged("motion ahead P1"));
		}

		// W6-CARBON-FIX-C: when the analysis lane is active/starting up (LaneExpected==true) before Frame 1's Begin
		// creates the SlotTable (!LeaseFor().Valid()), EvaluateP1Gate MUST defer (bounded by maxPasses -> SkipBypass)
		// instead of returning SubmitClean prematurely into private U3; negative control: LaneExpected==false submits immediately.
		TEST_METHOD(P1GateDefersBeforeFirstLeaseWhenLaneExpectedAndSubmitsWhenOff)
		{
			struct StartupDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* host = nullptr;
				bool expected = true;
				const char* Name() const override { return "test.p1_startup_lane_expected"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&, const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				bool LaneExpected(const void* h) const override { return h == host && expected; }
			};

			int hostTag = 0;
			StartupDemand* mod = new StartupDemand();
			mod->host = &hostTag;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(mod));
			struct HubResetGuard { ~HubResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); } } hubGuard;

			uint64_t waitSeq = 0;
			unsigned long long waitPasses = 0, outWaited = 0;
			const size_t maxPasses = 3;
			for (size_t p = 1; p <= maxPasses; ++p)
			{
				const auto act = MotionAhead::EvaluateP1Gate(&hostTag, 1ull, false, maxPasses, &waitSeq, &waitPasses, &outWaited);
				Assert::IsTrue(act == MotionAhead::P1GateAction::Defer,
					L"active lane awaiting initial Configure must defer frame 1 instead of premature SubmitClean");
				Assert::AreEqual<unsigned long long>(p, outWaited);
			}
			const auto bypass = MotionAhead::EvaluateP1Gate(&hostTag, 1ull, false, maxPasses, &waitSeq, &waitPasses, &outWaited);
			Assert::IsTrue(bypass == MotionAhead::P1GateAction::SkipBypass,
				L"bounded startup deferral must transition to SkipBypass after maxPasses (never infinite stall)");

			// Negative control: analysis_lane=off / Original pathway (LaneExpected == false) submits immediately.
			mod->expected = false;
			waitSeq = 0; waitPasses = 0; outWaited = 0;
			const auto offAct = MotionAhead::EvaluateP1Gate(&hostTag, 1ull, false, maxPasses, &waitSeq, &waitPasses, &outWaited);
			Assert::IsTrue(offAct == MotionAhead::P1GateAction::SubmitClean,
				L"negative control: LaneExpected==false must return SubmitClean immediately");
		}

		// Bug 4A (A2 hidden U3 copy fix):
		//  1. When a frame's P1 slot has already been overwritten by a newer ring wrap (w.seq > mine), EvaluateP1Gate
		//     immediately returns SkipBypass (never wastes deferral passes or submits a stale frame to private U3).
		//  2. Off-thread SkeletonMemo::Acquire on a pruned SlotState::Live slot (after 2-slot Live pool recycled without
		//     a CarriedCpu entry) returns FrameReleased (NOT WrongThread!) so Producer skips cleanly with 0 private U3.
		//  3. End-to-end AnalysisLane::LiveFillOf populates CarriedCpuCache so an off-thread SkeletonMemo::Acquire still
		//     reads frame 1's live-filled P1 bytes even after frames 2..4 recycle the 2-slot Live pool.
		TEST_METHOD(Bug4AOverwrittenSlotSkipsAndLiveFillCarriesPastPoolRecycle)
		{
			struct LeaseDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* host = nullptr;
				VpSkeleton::LaneLease lease;
				const char* Name() const override { return "test.bug4a_p1_gate"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&, const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				VpSkeleton::LaneLease LeaseFor(const void* h, VpSkeleton::ProductId id) override
				{
					return (h == host && id == VpSkeleton::kP1HalfLuma) ? lease : VpSkeleton::LaneLease();
				}
			};

			// Part 1 & 2: small ring (4) + 2-slot live pool to force ring wrap (w.seq > mine) and Live-pool recycle.
			VpIndicator::Indicator ind(7, 64);
			VpSkeleton::Graph g;
			VpSkeleton::Node n;
			n.id = VpSkeleton::kP1HalfLuma;
			n.backend = VpSkeleton::Backend::Cpu;
			n.ring = 4;
			n.livePool = 2;
			n.bufferBytes = 16;
			g.nodes.push_back(n);
			g.valid = true;

			auto table = std::make_shared<VpSkeleton::SlotTable>(g);
			auto bufs = std::make_shared<VpSkeleton::CpuBuffers>(n);
			VpSkeleton::SlotSet* set = table->Find(VpSkeleton::kP1HalfLuma);
			Assert::IsNotNull(set);
			set->SeedFrom(1);
			set->SetLaneGranted(true);

			// Advance slot 1 cleanly (Claim/Publish/Seal/Release seq 1) then overwrite it with seq 5 (ring=4 -> w.seq > mine for seq 1).
			{
				VpSkeleton::LaneTicket t1;
				Assert::IsTrue(set->Claim(1, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t1) == VpSkeleton::ClaimResult::Claimed);
				Assert::IsTrue(set->StartWriting(t1));
				std::memset(bufs->Ring(t1.slot), 0x11, bufs->Bytes());
				VpSkeleton::Header h1{};
				h1.seq = 1;
				set->LaneHeader(t1) = h1;
				Assert::IsTrue(set->Publish(t1, 0, ~uint64_t(0)) == VpSkeleton::PublishResult::Published);
				const VpSkeleton::SealResult sr1 = set->Seal(1, [](const VpSkeleton::Header&) { return VpSkeleton::SealReason::Accepted; });
				Assert::IsTrue(sr1.outcome == VpSkeleton::SealOutcome::Sealed);
				Assert::IsTrue(set->Release(1, 0));
			}
			VpSkeleton::LaneTicket t5;
			Assert::IsTrue(set->Claim(5, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t5) == VpSkeleton::ClaimResult::Claimed);
			Assert::IsTrue(set->StartWriting(t5));
			std::memset(bufs->Ring(t5.slot), 0x55, bufs->Bytes());
			VpSkeleton::Header h5{};
			h5.seq = 5;
			h5.honoured = ind.StampOf(5);
			set->LaneHeader(t5) = h5;
			Assert::IsTrue(set->Publish(t5, 0, ~uint64_t(0)) == VpSkeleton::PublishResult::Published);

			int hostTag = 0;
			LeaseDemand* mod = new LeaseDemand();
			mod->host = &hostTag;
			mod->lease.hold = table;
			mod->lease.table = table.get();
			mod->lease.bytes = bufs.get();
			mod->lease.generation = 1;
			mod->lease.indicator = &ind;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(mod));
			struct HubResetGuard { ~HubResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); } } hubGuard;

			uint64_t waitSeq = 0;
			unsigned long long waitPasses = 0, outWaited = 0;
			const auto actStale = MotionAhead::EvaluateP1Gate(&hostTag, 1ull, false, 12, &waitSeq, &waitPasses, &outWaited);
			Assert::IsTrue(actStale == MotionAhead::P1GateAction::SkipBypass,
				L"overwritten ring slot (w.seq > mine) must return SkipBypass immediately");
			Assert::AreEqual(0ull, outWaited, L"overwritten ring slot must waste 0 deferral passes");
			const auto actFresh = MotionAhead::EvaluateP1Gate(&hostTag, 5ull, false, 12, &waitSeq, &waitPasses, &outWaited);
			Assert::IsTrue(actFresh == MotionAhead::P1GateAction::SubmitClean,
				L"negative control: published slot (seq 5) returns SubmitClean");

			// Part 2: pruned SlotState::Live (live pool recycled, absent from CarriedCpuCache) -> FrameReleased (NOT WrongThread).
			auto liveSeal = [&](uint64_t seq, uint8_t fillByte) {
				const VpSkeleton::SealResult sr = set->Seal(seq, [](const VpSkeleton::Header&) { return VpSkeleton::SealReason::Accepted; });
				Assert::IsTrue(sr.outcome == VpSkeleton::SealOutcome::NeedsLive);
				const int idx = set->BeginLive(seq);
				Assert::IsTrue(idx >= 0);
				std::memset(bufs->Live(size_t(idx)), fillByte, bufs->Bytes());
				VpSkeleton::Header h{};
				h.seq = seq;
				Assert::IsTrue(set->CommitLive(seq, h));
			};
			liveSeal(2, 0x22);
			Assert::IsTrue(set->Release(2, 0), L"release seq 2 so its live pool slot can recycle");
			liveSeal(3, 0x33);
			liveSeal(4, 0x44);

			VpSkeleton::AnalysisLane emptyLane(&ind, []() -> uint64_t { return 0; });
			VpSkeleton::SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());
			VpSkeleton::LaneLease leaseCopy = mod->lease;
			VpSkeleton::BindLaneToMemo(emptyLane, memo, VpSkeleton::LaneGpuHandleOf(),
				[leaseCopy](VpSkeleton::ProductId id) { return id == VpSkeleton::kP1HalfLuma ? leaseCopy : VpSkeleton::LaneLease(); });

			VpSkeleton::AcquireCause offCausePruned = VpSkeleton::AcquireCause::None;
			bool offOkPruned = true;
			std::thread workerPruned([&] {
				auto r = memo.Acquire(VpSkeleton::kP1HalfLuma, 2, VpSkeleton::AcquireForm::Cpu);
				offOkPruned = r.Ok();
				offCausePruned = r.cause;
			});
			workerPruned.join();
			Assert::IsFalse(offOkPruned, L"released Live slot without carried copy cannot be served");
			Assert::IsTrue(offCausePruned == VpSkeleton::AcquireCause::FrameReleased,
				L"Bug 4A: released/pruned Live slot must map to FrameReleased (never WrongThread -> private U3)");
			VpSkeleton::UnbindLaneFromMemo(emptyLane, memo);

			// Part 3: real AnalysisLane::LiveFillOf populates CarriedCpuCache so off-thread Acquire hits Present
			// for frame 1 even after frame 1 retires (SlotState::Released) and frame 2 overwrites Live[0]!
			VpIndicator::Indicator liveInd(9, 64);
			std::atomic<uint64_t> clk{ 0 };
			uint64_t activeSeq = 0;
			VpSkeleton::AnalysisLane liveLane(&liveInd, [&clk]() { return clk.fetch_add(3) + 3; });
			liveLane.RegisterCpuLiveCompute(VpSkeleton::kP1HalfLuma,
				[&activeSeq](const VpSkeleton::Node&, const VpSkeleton::SourceFrameView*,
				   const std::array<const uint8_t*, VpSkeleton::kMaxInputs>&, uint8_t* dst, size_t bytes) {
					std::memset(dst, static_cast<int>(0xA0u + activeSeq), bytes);
					return true;
				});
			VpSkeleton::LaneSettings ls;
			ls.mode = VpSkeleton::LaneSettings::Mode::On;
			VpSkeleton::GraphSettings gs;
			gs.dims.width = 64; gs.dims.height = 48;
			gs.renderAhead = 0; gs.laneLead = 1; gs.queueDepth = 4; gs.lookAheadWalk = 0; gs.ofaPresent = true;
			VpSkeleton::CardProfile card;
			card.vramBudgetBytes = 1ull << 30; card.systemRamFreeBytes = 1ull << 30;
			card.uploadGBps = 10.0; card.computeScale = 1.0; card.ofaPresent = true; card.ofaMsPerPairRef = 2.0;
			VpSkeleton::TierInput tier;
			tier.framePeriodMs = 40.0;
			VpSkeleton::ConsumerDecl c;
			c.id = 1;
			c.name = "motion";
			VpSkeleton::AddConsume(c, VpSkeleton::kP1HalfLuma);
			liveLane.Configure(ls, VpSkeleton::FirstProducts(), { c }, gs, card, tier, 1, false);

			VpSkeleton::SkeletonMemo liveMemo;
			liveMemo.SetRenderThread(std::this_thread::get_id());
			VpSkeleton::BindLaneToMemo(liveLane, liveMemo);
			activeSeq = 1;
			liveLane.OnRenderStart(1, 0);
			liveLane.OnFrameRetired(1, 0);
			activeSeq = 2;
			liveLane.OnRenderStart(2, 0);
			liveLane.OnFrameRetired(2, 0);   // kP1HalfLuma has history=1: retiring seq 2 runs ReleaseThrough(1) -> SlotState::Released

			// Verify frame 1's slot itself is Released (ReadPublishedBytes returns Absent), so only CarriedCpuCache can serve it.
			const VpSkeleton::LaneLease liveLease = liveLane.Lease(VpSkeleton::kP1HalfLuma);
			Assert::IsTrue(liveLease.Valid());
			Assert::IsTrue(liveLease.table->Find(VpSkeleton::kP1HalfLuma)->StateOf(1) == VpSkeleton::SlotState::Released,
				L"premise: frame 1 slot is Released after OnFrameRetired(2) (kP1HalfLuma history=1)");

			bool offOkCarried = false;
			uint8_t firstByte = 0;
			std::thread workerCarried([&] {
				auto r = liveMemo.Acquire(VpSkeleton::kP1HalfLuma, 1, VpSkeleton::AcquireForm::Cpu);
				offOkCarried = r.Ok() && r.cpu != nullptr && r.cpuBytes > 0;
				if (offOkCarried)
					firstByte = r.cpu[0];
			});
			workerCarried.join();
			Assert::IsTrue(offOkCarried && firstByte == 0xA1,
				L"Bug 4A: AnalysisLane::LiveFillOf CarriedCpuCache must serve frame 1 (0xA1) off-thread after slot Release & Live[0] reuse");
			VpSkeleton::UnbindLaneFromMemo(liveLane, liveMemo);
		}

		// Bug 4A (!LaneGranted() visible fallback + fail-closed negative control):
		//  1. When P1 has !LaneGranted() and a wired SkeletonMemo owner fill succeeds, EvaluateP1Gate returns
		//     SubmitDecodedInPlace and MotionAhead::RunQueueWalk submits the frame while visibly raising
		//     "motion ahead: P1 decoded in place" in FallbackStatus (never silently clearing the fallback).
		//  2. Negative control: when the wired owner fill declines/fails on !LaneGranted(), EvaluateP1Gate
		//     returns SkipBypass (fail-closed), RunQueueWalk skips Submit (0 private U3 decode), advances
		//     motionAheadLastBypassedSeq, and keeps "motion ahead P1" fallback engaged.
		TEST_METHOD(Bug4ANonLanedP1InPlaceDecodeRaisesVisibleFallbackAndFailureSkips)
		{
			struct LeaseMemoDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* host = nullptr;
				VpSkeleton::LaneLease lease;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				const char* Name() const override { return "test.bug4a_non_laned_p1_in_place"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&, const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				VpSkeleton::LaneLease LeaseFor(const void* h, VpSkeleton::ProductId id) override
				{
					return (h == host && id == VpSkeleton::kP1HalfLuma) ? lease : VpSkeleton::LaneLease();
				}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					if (h != host || !memo)
						return Vpv::Skeleton::FrameMemo();
					Vpv::Skeleton::FrameMemo fm;
					fm.memo = memo;
					fm.host = h;
					fm.seq = seq;
					return fm;
				}
			};

			VpIndicator::Indicator ind(11, 64);
			VpSkeleton::Graph g;
			VpSkeleton::Node n;
			n.id = VpSkeleton::kP1HalfLuma;
			n.backend = VpSkeleton::Backend::Cpu;
			n.ring = 8;
			n.livePool = 2;
			n.bufferBytes = 16;
			g.nodes.push_back(n);
			g.valid = true;

			auto table = std::make_shared<VpSkeleton::SlotTable>(g);
			auto bufs = std::make_shared<VpSkeleton::CpuBuffers>(n);
			VpSkeleton::SlotSet* set = table->Find(VpSkeleton::kP1HalfLuma);
			Assert::IsNotNull(set);
			set->SeedFrom(9);
			set->SetLaneGranted(false);

			auto memo = std::make_shared<VpSkeleton::SkeletonMemo>();
			memo->SetRenderThread(std::this_thread::get_id());
			bool allowFill = true;
			int fillCalls = 0;
			VpSkeleton::OwnerFill fill;
			fill.fill = [&allowFill, &fillCalls](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				++fillCalls;
				if (!allowFill)
				{
					out.declineReason = "injected owner fill failure";
					return false;
				}
				out.bytes.assign(16, 0x5Au);
				return true;
			};
			const std::string ownerUnit = VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP1HalfLuma);
			Assert::IsFalse(ownerUnit.empty(), L"premise: kP1HalfLuma has a catalog owner unit");
			Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Cpu, ownerUnit, std::move(fill))
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			P1WalkImpl impl;
			impl.vectorEngine.motionProducer = std::make_shared<FakeProducer>();
			const std::atomic<double> rate{ 24.0 };
			const FakeClock clock;

			LeaseMemoDemand* mod = new LeaseMemoDemand();
			mod->host = &impl;
			mod->lease.hold = table;
			mod->lease.table = table.get();
			mod->lease.bytes = bufs.get();
			mod->lease.generation = 1;
			mod->lease.indicator = &ind;
			mod->memo = memo;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(mod));
			struct HubResetGuard { ~HubResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); } } hubGuard;

			// Case 1: !LaneGranted() + owner fill succeeds -> SubmitDecodedInPlace + visible in-place decode fallback.
			uint64_t waitSeq = 0;
			unsigned long long waitPasses = 0, outWaited = 0;
			const auto actDecoded = MotionAhead::EvaluateP1Gate(&impl, 9ull, false, 12, &waitSeq, &waitPasses, &outWaited);
			Assert::IsTrue(actDecoded == MotionAhead::P1GateAction::SubmitDecodedInPlace,
				L"non-laned P1 whose in-place owner fill succeeds must return SubmitDecodedInPlace");

			std::vector<FakeQueued> queue1;
			FakeQueued q10 = OneFrame();
			q10.sourceSequence = 10;
			queue1.push_back(q10);
			MotionAhead::AheadView<P1WalkImpl, FakeQueued, FakeClock> view1{ impl, queue1, &clock, rate };
			MotionAhead::RunQueueWalk(view1);
			Assert::AreEqual(1ull, impl.vectorEngine.motionProducer->submitted.load(),
				L"non-laned P1 decoded in place submits the frame through the shared memo");
			Assert::AreEqual(10ull, impl.vectorEngine.motionProducer->lastSubmittedSeq.load());
			Assert::IsTrue(fillCalls >= 2, L"premise: owner fill actually executed for seq 9 and seq 10");
			Assert::IsTrue(impl.fallbacks.Engaged("motion ahead P1"),
				L"in-place P1 decode must keep the 'motion ahead P1' fallback visibly engaged");
			Assert::IsTrue(impl.fallbacks.Heading().find("motion ahead: P1 decoded in place") != std::string::npos,
				L"in-place P1 decode must surface 'motion ahead: P1 decoded in place' in FallbackStatus");

			// Case 2 (negative control): !LaneGranted() + owner fill fails -> SkipBypass (fail-closed, 0 Submit).
			allowFill = false;
			waitSeq = 0; waitPasses = 0; outWaited = 0;
			const auto actFailed = MotionAhead::EvaluateP1Gate(&impl, 11ull, false, 12, &waitSeq, &waitPasses, &outWaited);
			Assert::IsTrue(actFailed == MotionAhead::P1GateAction::SkipBypass,
				L"negative control: non-laned P1 whose owner fill fails must fail closed with SkipBypass");

			std::vector<FakeQueued> queue2;
			FakeQueued q12 = OneFrame();
			q12.sourceSequence = 12;
			queue2.push_back(q12);
			const int fillCallsBeforeSeq12 = fillCalls;
			MotionAhead::AheadView<P1WalkImpl, FakeQueued, FakeClock> view2{ impl, queue2, &clock, rate };
			MotionAhead::RunQueueWalk(view2);
			Assert::AreEqual(1ull, impl.vectorEngine.motionProducer->submitted.load(),
				L"negative control: failed in-place P1 decode must NOT submit seq 12 into private U3");
			Assert::AreEqual(fillCallsBeforeSeq12 + 1, fillCalls,
				L"NEW-05(b): failed !LaneGranted() owner fill must be attempted once per frame (never retried on SkipBypass)");
			Assert::AreEqual(12ull, impl.vectorEngine.motionAheadLastBypassedSeq,
				L"negative control: bypassed seq 12 must advance motionAheadLastBypassedSeq");
			Assert::IsTrue(impl.fallbacks.Engaged("motion ahead P1"),
				L"negative control: bypassed P1 must keep 'motion ahead P1' fallback engaged");
		}

		// Red-green: on a native planar unconverted (P010, converted == nullptr, !dolbyVisionTunnel) frame whose
		// EvaluateP1Gate returns Defer, when breakBefore == true (non-adjacent timestamp vs motionAheadPrev) and
		// pendingEpochBoundary == false, MotionAhead::RunQueueWalk still calls OfferNativePlanarAheadP1IfUnfed,
		// submits with breakBefore == true, resets the P1 defer streak, and advances motionAheadPrev so the next
		// contiguous frame submits with breakBefore == false.
		// Negative controls:
		//   Case 2: pendingEpochBoundary == true with gapBefore == false must NOT offer P1 or submit, and must increment
		//           motionAheadP1Deferred / motionAheadP1DeferStreak (preserving the cross-epoch boundary guard).
		//   Case 3 (MED-1): ahead.gapBefore == true with pendingEpochBoundary == false must still NOT offer P1
		//           or submit on an un-dequeued gapBefore frame (epochClear blocks OfferNativePlanarAheadP1IfUnfed
		//           even without pendingEpochBoundary), and must not advance motionAheadPrev.
		// Note (LOW-1): P1CpuFill.h exposes only RegisterP1CpuModule/NoteP1CpuDemand/OfferP1CpuSource (no
		// HasP1CpuSource query), so this test verifies submission/deferral behavior without altering prod headers.
		BEGIN_TEST_METHOD_ATTRIBUTE(NativePlanarBreakBeforeStillOffersAheadP1AndAdvancesPrevAfterGap)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NativePlanarBreakBeforeStillOffersAheadP1AndAdvancesPrevAfterGap)
		{
			struct NativeLeaseMemoDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* host = nullptr;
				VpSkeleton::LaneLease lease;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				const char* Name() const override { return "test.native_planar_break_before_p1"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&, const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				bool HasSourceFrame(const void*, uint64_t) const override { return false; }
				VpSkeleton::LaneLease LeaseFor(const void* h, VpSkeleton::ProductId id) override
				{
					return (h == host && id == VpSkeleton::kP1HalfLuma) ? lease : VpSkeleton::LaneLease();
				}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					if (h != host || !memo)
						return Vpv::Skeleton::FrameMemo();
					Vpv::Skeleton::FrameMemo fm;
					fm.memo = memo;
					fm.host = h;
					fm.seq = seq;
					return fm;
				}
			};

			auto makeNativeFrame = [](unsigned long long seq, long long timestampMs, bool gapBefore, bool pendingEpochBoundary) {
				FakeNativeQueued q;
				q.state = std::make_shared<FakeNativeState>();
				q.state->displayMode = std::make_shared<FakeMode>();
				q.state->dolbyVisionTunnel = false;
				q.state->videoFrameEncoding = VideoFrameEncoding::P010;
				q.frame.timestamp = timestampMs;
				q.frame.discontinuity = false;
				q.gapBefore = gapBefore;
				q.pendingEpochBoundary = pendingEpochBoundary;
				q.sourceSequence = seq;
				return q;
			};

			VpIndicator::Indicator ind(13, 64);
			VpSkeleton::Graph g;
			VpSkeleton::Node n;
			n.id = VpSkeleton::kP1HalfLuma;
			n.backend = VpSkeleton::Backend::Cpu;
			n.ring = 16;
			n.livePool = 2;
			n.bufferBytes = 16;
			g.nodes.push_back(n);
			g.valid = true;

			auto table = std::make_shared<VpSkeleton::SlotTable>(g);
			auto bufs = std::make_shared<VpSkeleton::CpuBuffers>(n);
			VpSkeleton::SlotSet* set = table->Find(VpSkeleton::kP1HalfLuma);
			Assert::IsNotNull(set);
			set->SeedFrom(10);
			set->SetLaneGranted(true);

			int laneToken = 0;
			VpSkeleton::LaneSlotSource laneSrc;
			laneSrc.token = &laneToken;
			laneSrc.copyPublished = [](VpSkeleton::ProductId, uint64_t, std::vector<uint8_t>*) {
				return VpSkeleton::LaneSlotSource::State::Absent;
			};
			auto memo = std::make_shared<VpSkeleton::SkeletonMemo>();
			memo->SetRenderThread(std::this_thread::get_id());
			memo->BindLane(laneSrc, {});
			VpSkeleton::QueueWindow win;
			win.ahead = 4;
			win.aheadCompute = 4;
			memo->SetWindow(win);
			memo->OnSeal(10);
			Assert::IsTrue(memo->LaneBound(), L"precondition: SkeletonMemo must be lane-bound");
			Assert::IsTrue(memo->AheadOfSeal(11), L"precondition: seq 11 must be ahead of seal 10");

			NativeP1WalkImpl impl;
			impl.vectorEngine.motionProducer = std::make_shared<RecordingProducer>();
			// Seed a prior positive timestamp (0.100 s) so seq 11 (0.500 s) trips AdjacentPairTimes -> breakBefore == true,
			// while seq 12 (0.542 s) is adjacent to seq 11 (delta 0.042 s <= 1.5/24 s) and NOT adjacent to 0.100 s.
			impl.vectorEngine.motionAheadPrevKnown = true;
			impl.vectorEngine.motionAheadPrevGeneration = 1;
			impl.vectorEngine.motionAheadPrev.time = 0.100;
			impl.vectorEngine.motionAheadPrev.filmClock = false;
			impl.vectorEngine.motionAheadP1DeferStreak.store(2ull, std::memory_order_relaxed);
			const std::atomic<double> rate{ 24.0 };
			const FakeClock clock;

			NativeLeaseMemoDemand* mod = new NativeLeaseMemoDemand();
			mod->host = &impl;
			mod->lease.hold = table;
			mod->lease.table = table.get();
			mod->lease.bytes = bufs.get();
			mod->lease.generation = 1;
			mod->lease.indicator = &ind;
			mod->memo = memo;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(mod));
			struct HubResetGuard { ~HubResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); } } hubGuard;

			// Case 1: breakBefore == true with pendingEpochBoundary == false still offers ahead P1 on native planar P010,
			// resets the defer streak, submits seq 11 (breakBefore=true), and advances motionAheadPrev so seq 12 submits
			// contiguously (breakBefore=false).
			std::vector<FakeNativeQueued> batch1;
			batch1.push_back(makeNativeFrame(11ull, 500, false, false));
			batch1.push_back(makeNativeFrame(12ull, 542, false, false));
			MotionAhead::AheadView<NativeP1WalkImpl, FakeNativeQueued, FakeClock> view1{ impl, batch1, &clock, rate };
			MotionAhead::RunQueueWalk(view1);

			Assert::AreEqual<size_t>(2u, impl.vectorEngine.motionProducer->submitted.size(),
				L"native planar P010 with breakBefore==true and !pendingEpochBoundary must offer ahead P1 and submit both seq 11 and seq 12");
			Assert::AreEqual(11ull, impl.vectorEngine.motionProducer->submitted[0].first);
			Assert::IsTrue(impl.vectorEngine.motionProducer->submitted[0].second,
				L"seq 11 (non-adjacent timestamp 0.500 s vs 0.100 s) must submit with breakBefore == true");
			Assert::AreEqual(12ull, impl.vectorEngine.motionProducer->submitted[1].first);
			Assert::IsFalse(impl.vectorEngine.motionProducer->submitted[1].second,
				L"seq 12 (0.542 s, contiguous after seq 11 at 0.500 s) must submit with breakBefore == false once motionAheadPrev advances");
			Assert::AreEqual(0ull, impl.vectorEngine.motionAheadP1Deferred.load(),
				L"offered native planar frames must incur 0 deferrals");
			Assert::AreEqual(0ull, impl.vectorEngine.motionAheadP1DeferStreak.load(),
				L"offering and submitting across breakBefore must reset the P1 defer streak to 0");
			Assert::IsTrue(impl.vectorEngine.motionAheadPrevKnown);
			Assert::AreEqual(0.542, impl.vectorEngine.motionAheadPrev.time, 1e-6,
				L"motionAheadPrev.time must advance to seq 12 (0.542 s)");

			// Case 2 (negative control): pendingEpochBoundary == true with gapBefore == false must NOT offer P1 or submit across the epoch boundary.
			std::vector<FakeNativeQueued> batch2;
			batch2.push_back(makeNativeFrame(13ull, 1000, false, true));
			MotionAhead::AheadView<NativeP1WalkImpl, FakeNativeQueued, FakeClock> view2{ impl, batch2, &clock, rate };
			MotionAhead::RunQueueWalk(view2);

			Assert::AreEqual<size_t>(2u, impl.vectorEngine.motionProducer->submitted.size(),
				L"negative control: pendingEpochBoundary == true must not offer P1 or submit seq 13");
			Assert::AreEqual(1ull, impl.vectorEngine.motionAheadP1Deferred.load(),
				L"negative control: pendingEpochBoundary == true must increment motionAheadP1Deferred");
			Assert::AreEqual(1ull, impl.vectorEngine.motionAheadP1DeferStreak.load(),
				L"negative control: pendingEpochBoundary == true must increment motionAheadP1DeferStreak");
			Assert::AreEqual(13ull, impl.vectorEngine.motionAheadP1LastDeferredSeq.load(),
				L"negative control: deferred seq must record 13");
			Assert::AreEqual(0.542, impl.vectorEngine.motionAheadPrev.time, 1e-6,
				L"negative control: motionAheadPrev.time must not advance past deferred pendingEpochBoundary frame");

			// Case 3 (MED-1 negative control): ahead.gapBefore == true with pendingEpochBoundary == false must still
			// block OfferNativePlanarAheadP1IfUnfed via epochClear on an un-dequeued gapBefore frame.
			std::vector<FakeNativeQueued> batch3;
			batch3.push_back(makeNativeFrame(14ull, 1500, true, false));
			MotionAhead::AheadView<NativeP1WalkImpl, FakeNativeQueued, FakeClock> view3{ impl, batch3, &clock, rate };
			MotionAhead::RunQueueWalk(view3);

			Assert::AreEqual<size_t>(2u, impl.vectorEngine.motionProducer->submitted.size(),
				L"MED-1 negative control: gapBefore == true with pendingEpochBoundary == false must not offer P1 or submit seq 14");
			Assert::AreEqual(2ull, impl.vectorEngine.motionAheadP1Deferred.load(),
				L"MED-1 negative control: gapBefore == true must increment motionAheadP1Deferred");
			Assert::AreEqual(2ull, impl.vectorEngine.motionAheadP1DeferStreak.load(),
				L"MED-1 negative control: gapBefore == true must increment motionAheadP1DeferStreak");
			Assert::AreEqual(14ull, impl.vectorEngine.motionAheadP1LastDeferredSeq.load(),
				L"MED-1 negative control: deferred seq must record 14");
			Assert::AreEqual(0.542, impl.vectorEngine.motionAheadPrev.time, 1e-6,
				L"MED-1 negative control: motionAheadPrev.time must not advance past deferred gapBefore frame");
		}

		// Team 5 #4 (supersedes Team 2 Hunk 2.3): QueueAheadCapacityOf sentinel handling on NativePlanarEarly.
		// Verifies exact mutual exclusion between deep offer (aheadCap > 1 or sentinel -1 / omitted member)
		// and shallow ready (aheadCap == 1), with aheadCap == 0 invoking neither.
		BEGIN_TEST_METHOD_ATTRIBUTE(QueueAheadCapacityOf_NativePlanarEarly_HandlesSentinels)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(QueueAheadCapacityOf_NativePlanarEarly_HandlesSentinels)
		{
			struct SpyDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* host = nullptr;
				VpSkeleton::LaneLease lease;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				int hasSourceCalls = 0;
				const char* Name() const override { return "test.queue_ahead_cap_sentinels"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&, const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				bool HasSourceFrame(const void*, uint64_t) const override
				{
					const_cast<SpyDemand*>(this)->hasSourceCalls += 1;
					return false;
				}
				VpSkeleton::LaneLease LeaseFor(const void* h, VpSkeleton::ProductId id) override
				{
					return (h == host && id == VpSkeleton::kP1HalfLuma) ? lease : VpSkeleton::LaneLease();
				}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					if (h != host || !memo)
						return Vpv::Skeleton::FrameMemo();
					Vpv::Skeleton::FrameMemo fm;
					fm.memo = memo;
					fm.host = h;
					fm.seq = seq;
					return fm;
				}
			};

			auto runWith = [&](auto& impl, int& offerCalls, int& shallowOwnerCalls,
				size_t& submittedCount, unsigned long long& deferredCount) {
				VpIndicator::Indicator ind(17, 64);
				VpSkeleton::Graph g;
				VpSkeleton::Node n;
				n.id = VpSkeleton::kP1HalfLuma;
				n.backend = VpSkeleton::Backend::Cpu;
				n.ring = 16;
				n.livePool = 2;
				n.bufferBytes = 16;
				g.nodes.push_back(n);
				g.valid = true;

				auto table = std::make_shared<VpSkeleton::SlotTable>(g);
				auto bufs = std::make_shared<VpSkeleton::CpuBuffers>(n);
				VpSkeleton::SlotSet* set = table->Find(VpSkeleton::kP1HalfLuma);
				Assert::IsNotNull(set);
				set->SeedFrom(10);
				set->SetLaneGranted(true);

				int laneToken = 0;
				VpSkeleton::LaneSlotSource laneSrc;
				laneSrc.token = &laneToken;
				laneSrc.copyPublished = [](VpSkeleton::ProductId, uint64_t, std::vector<uint8_t>*) {
					return VpSkeleton::LaneSlotSource::State::Absent;
				};
				auto memo = std::make_shared<VpSkeleton::SkeletonMemo>();
				memo->SetRenderThread(std::this_thread::get_id());
				memo->BindLane(laneSrc, {});
				VpSkeleton::QueueWindow win;
				win.ahead = 4;
				win.aheadCompute = 4;
				memo->SetWindow(win);
				memo->OnSeal(10);
				shallowOwnerCalls = 0;
				VpSkeleton::OwnerFill p1Owner;
				p1Owner.fill = [&shallowOwnerCalls](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput&) {
					++shallowOwnerCalls;
					return false;
				};
				const std::string ownerUnit = VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP1HalfLuma);
				Assert::IsFalse(ownerUnit.empty(), L"premise: kP1HalfLuma has a catalog owner unit");
				Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Cpu, ownerUnit, p1Owner)
					== VpSkeleton::SkeletonMemo::Registration::Registered);

				impl.vectorEngine.motionProducer = std::make_shared<RecordingProducer>();
				const std::atomic<double> rate{ 24.0 };
				const FakeClock clock;

				SpyDemand* mod = new SpyDemand();
				mod->host = &impl;
				mod->lease.hold = table;
				mod->lease.table = table.get();
				mod->lease.bytes = bufs.get();
				mod->lease.generation = 1;
				mod->lease.indicator = &ind;
				mod->memo = memo;
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(mod));
				struct HubResetGuard { ~HubResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); } } hubGuard;

				FakeNativeQueued q;
				q.state = std::make_shared<FakeNativeState>();
				q.state->displayMode = std::make_shared<FakeMode>();
				q.state->dolbyVisionTunnel = false;
				q.state->videoFrameEncoding = VideoFrameEncoding::P010;
				q.frame.timestamp = 500;
				q.sourceSequence = 11ull;
				std::vector<FakeNativeQueued> batch{ q };
				MotionAhead::AheadView<std::decay_t<decltype(impl)>, FakeNativeQueued, FakeClock> view{ impl, batch, &clock, rate };
				MotionAhead::RunQueueWalk(view);

				offerCalls = mod->hasSourceCalls;
				submittedCount = impl.vectorEngine.motionProducer->submitted.size();
				deferredCount = impl.vectorEngine.motionAheadP1Deferred.load();
			};

			// Explicit queueAheadCapacity cases: 0, 1, 2, -1.
			for (const int cap : { 0, 1, 2, -1 })
			{
				NativeP1WalkImpl impl;
				impl.queueAheadCapacity.store(cap, std::memory_order_release);
				int offer = 0, shallow = 0;
				size_t submitted = 0;
				unsigned long long deferred = 0;
				runWith(impl, offer, shallow, submitted, deferred);
				if (cap == 0) {
					Assert::AreEqual(0, offer, L"aheadCap == 0 must not call OfferNativePlanarAheadP1IfUnfed");
					Assert::AreEqual(0, shallow, L"aheadCap == 0 must not call EnsureShallowAheadP1Ready");
					Assert::AreEqual<size_t>(0u, submitted);
					Assert::AreEqual(1ull, deferred);
				} else if (cap == 1) {
					Assert::AreEqual(0, offer, L"aheadCap == 1 must not call OfferNativePlanarAheadP1IfUnfed");
					Assert::AreEqual(1, shallow, L"aheadCap == 1 must call EnsureShallowAheadP1Ready");
					Assert::AreEqual<size_t>(0u, submitted);
					Assert::AreEqual(1ull, deferred);
				} else {
					Assert::AreEqual(1, offer, L"aheadCap == 2 or -1 must call OfferNativePlanarAheadP1IfUnfed");
					Assert::AreEqual(0, shallow, L"aheadCap == 2 or -1 must not call EnsureShallowAheadP1Ready");
					Assert::AreEqual<size_t>(1u, submitted);
					Assert::AreEqual(0ull, deferred);
				}
			}

			// Omitted queueAheadCapacity member (minimal test host sentinel -1).
			{
				NoCapNativeWalkImpl impl;
				int offer = 0, shallow = 0;
				size_t submitted = 0;
				unsigned long long deferred = 0;
				runWith(impl, offer, shallow, submitted, deferred);
				Assert::AreEqual(1, offer, L"omitted queueAheadCapacity (sentinel -1) must call OfferNativePlanarAheadP1IfUnfed");
				Assert::AreEqual(0, shallow);
				Assert::AreEqual<size_t>(1u, submitted);
				Assert::AreEqual(0ull, deferred);
			}
		}

		// Team 5 #6: aheadCap == 0 && allowZeroCap == true && queue[0].cadenceRepeat must call Feed(frames, 0)
		// (never leaking queue[1] past aheadCap == 0). Negative control: aheadCap == 1 feeds exactly [11].
		BEGIN_TEST_METHOD_ATTRIBUTE(CollectQueueAhead_ZeroCapAllowZeroCadenceRepeat_FeedsZeroAndNoLeak)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CollectQueueAhead_ZeroCapAllowZeroCadenceRepeat_FeedsZeroAndNoLeak)
		{
			struct ZeroCapImpl : FakeImpl
			{
				VpSkeleton::Admission::LatencyMode EffectiveLatencyMode() const
				{
					return VpSkeleton::Admission::LatencyMode::Competitive;
				}
			};
			struct CountingFeed : VpSkeleton::ISourceRingFeed
			{
				int callCount = 0;
				size_t lastCount = 999;
				std::vector<uint64_t> fed;
				bool Wanted() const override { return true; }
				void Feed(const VpSkeleton::AheadFrame* frames, size_t count) override
				{
					++callCount;
					lastCount = count;
					fed.clear();
					for (size_t i = 0; i < count; ++i)
						fed.push_back(frames[i].seq);
				}
			};

			ZeroCapImpl impl;
			impl.motionProducer = std::make_shared<FakeProducer>();
			impl.motionAheadDepth.store(0);
			impl.queuedFutureFrames.store(2);
			impl.queueAheadCapacity.store(0);
			std::shared_ptr<CountingFeed> feed = std::make_shared<CountingFeed>();
			Assert::IsTrue(VpSkeleton::SourceRingFeeds::Register(&impl, feed));
			struct FeedGuard { const void* h; ~FeedGuard() { VpSkeleton::SourceRingFeeds::Unregister(h); } } feedGuard{ &impl };

			std::vector<FakeQueued> queue;
			FakeQueued q10 = OneFrame();
			q10.sourceSequence = 10;
			q10.cadenceRepeat = true;
			FakeQueued q11 = OneFrame();
			q11.sourceSequence = 11;
			queue.push_back(q10);
			queue.push_back(q11);

			// Primary: aheadCap == 0 with cadenceRepeat at head feeds 0 items and never leaks seq 11.
			std::vector<FakeQueued> out0;
			MotionAhead::CollectQueueAhead(&impl, queue, out0);
			Assert::AreEqual(1, feed->callCount);
			Assert::AreEqual<size_t>(0u, feed->lastCount);
			Assert::IsTrue(feed->fed.empty(), L"seq 11 must not leak past aheadCap == 0");

			// Negative control: same queue with aheadCap == 1 feeds exactly [11].
			impl.queueAheadCapacity.store(1);
			feed->callCount = 0;
			feed->lastCount = 999;
			std::vector<FakeQueued> out1;
			MotionAhead::CollectQueueAhead(&impl, queue, out1);
			Assert::AreEqual(1, feed->callCount);
			Assert::AreEqual<size_t>(1u, feed->lastCount);
			Assert::AreEqual(uint64_t(11), feed->fed[0]);
		}

		// Arrival walks inside WaitForDequeueLocked pass publishLaneLead=false so transient !CanDequeueLocked()
		// queue sizes (e.g. target-1 while waiting for the next frame) still feed SourceRing & motionAheadFrames
		// WITHOUT firing FramePhase::CollectAhead and tripping false skeleton_queue_starve.
		// Negative control: publishLaneLead=true (dequeue-time CollectPreviewAhead) DOES fire FramePhase::CollectAhead.
		BEGIN_TEST_METHOD_ATTRIBUTE(CollectQueueAhead_ArrivalWalkSuppressesCollectAheadLaneLeadWhileFeeding)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CollectQueueAhead_ArrivalWalkSuppressesCollectAheadLaneLeadWhileFeeding)
		{
			struct RegistryGuard
			{
				RegistryGuard() { RendererExtension::ResetForTesting(); }
				~RegistryGuard() { RendererExtension::ResetForTesting(); }
			} regGuard;

			struct SpyExtension final : RendererExtension::IRendererExtension
			{
				const void* targetHost = nullptr;
				int collectAheadCalls = 0;
				size_t lastViewSize = 999;
				bool OnFrame(RendererExtension::FrameContext& c) override
				{
					if (c.phase == RendererExtension::FramePhase::CollectAhead && c.host == targetHost && c.phaseData != nullptr)
					{
						++collectAheadCalls;
						lastViewSize = static_cast<const RendererExtension::QueueView*>(c.phaseData)->size;
					}
					return false;
				}
			};
			struct CountingFeed final : VpSkeleton::ISourceRingFeed
			{
				int callCount = 0;
				size_t lastCount = 0;
				bool Wanted() const override { return true; }
				void Feed(const VpSkeleton::AheadFrame*, size_t count) override
				{
					++callCount;
					lastCount = count;
				}
			};

			FakeImpl impl;
			impl.motionProducer = std::make_shared<FakeProducer>();
			impl.motionAheadDepth.store(4);
			impl.queuedFutureFrames.store(4); // Last dequeue-time steady lead was 4 (target=5)
			impl.queueAheadCapacity.store(4);

			auto* spy = new SpyExtension();
			spy->targetHost = &impl;
			RendererExtension::Register(std::unique_ptr<RendererExtension::IRendererExtension>(spy));

			std::shared_ptr<CountingFeed> feed = std::make_shared<CountingFeed>();
			Assert::IsTrue(VpSkeleton::SourceRingFeeds::Register(&impl, feed));
			struct FeedGuard { const void* h; ~FeedGuard() { VpSkeleton::SourceRingFeeds::Unregister(h); } } feedGuard{ &impl };

			// Mid-wait queue has 4 frames (target-1 waiting for frame 5 -> 3 future frames).
			std::vector<FakeQueued> queue;
			for (int i = 0; i < 4; ++i)
			{
				queue.push_back(OneFrame());
				queue.back().sourceSequence = static_cast<unsigned long long>(i + 1);
			}

			// Primary (arrival walk, publishLaneLead=false): feeds SourceRing & motionAheadFrames, 0 CollectAhead calls.
			std::vector<FakeQueued> outArrival;
			MotionAhead::CollectQueueAhead(&impl, queue, outArrival, /*publishLaneLead=*/false);
			Assert::AreEqual(0, spy->collectAheadCalls,
				L"Arrival walk (publishLaneLead=false) must NOT emit FramePhase::CollectAhead laneLead dip");
			Assert::AreEqual(1, feed->callCount, L"Arrival walk must still feed SourceRing");
			Assert::AreEqual<size_t>(4u, feed->lastCount, L"Arrival walk feeds all 4 queued frames to SourceRing");
			Assert::AreEqual<size_t>(4u, outArrival.size(), L"Arrival walk still collects motionAheadFrames");
			Assert::AreEqual<size_t>(4u, impl.queuedFutureFrames.load(), L"queuedFutureFrames remains intact");

			// Negative control (dequeue-time sample, publishLaneLead=true): emits FramePhase::CollectAhead with real lead.
			impl.queuedFutureFrames.store(3);
			std::vector<FakeQueued> outDequeue;
			MotionAhead::CollectQueueAhead(&impl, queue, outDequeue, /*publishLaneLead=*/true);
			Assert::AreEqual(1, spy->collectAheadCalls,
				L"Negative control: dequeue-time walk (publishLaneLead=true) must emit FramePhase::CollectAhead");
			Assert::AreEqual<size_t>(3u, spy->lastViewSize,
				L"Negative control: dequeue-time CollectAhead reports true queue lead (3)");
		}

		// Sub-cause deferral counters (epoch vs lane) and steady sub-rate gap anchor:
		// 1) Isolated gapBefore (steadySubRateGap == false) defers with EpochBoundary (epoch++, lane unchanged).
		// 2) Steady sub-rate gapBefore (steadySubRateGap == true) clears blockingGap and submits cleanly.
		// 3) LaneWait deferral (epochClear == true, aheadCap == 0) increments LaneWait (lane++, epoch unchanged).
		BEGIN_TEST_METHOD_ATTRIBUTE(P1DeferSubCauseAndSteadySubRateGap_SplitEpochVsLaneAndUnblockSubRate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P1DeferSubCauseAndSteadySubRateGap_SplitEpochVsLaneAndUnblockSubRate)
		{
			struct StubDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* host = nullptr;
				VpSkeleton::LaneLease lease;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				const char* Name() const override { return "test.p1_defer_subcause_steady_subrate"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&, const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				bool HasSourceFrame(const void*, uint64_t) const override { return false; }
				VpSkeleton::LaneLease LeaseFor(const void* h, VpSkeleton::ProductId id) override
				{
					return (h == host && id == VpSkeleton::kP1HalfLuma) ? lease : VpSkeleton::LaneLease();
				}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					if (h != host || !memo)
						return Vpv::Skeleton::FrameMemo();
					Vpv::Skeleton::FrameMemo fm;
					fm.memo = memo;
					fm.host = h;
					fm.seq = seq;
					return fm;
				}
			};

			VpIndicator::Indicator ind(13, 64);
			VpSkeleton::Graph g;
			VpSkeleton::Node n;
			n.id = VpSkeleton::kP1HalfLuma;
			n.backend = VpSkeleton::Backend::Cpu;
			n.ring = 16;
			n.livePool = 2;
			n.bufferBytes = 16;
			g.nodes.push_back(n);
			g.valid = true;
			auto table = std::make_shared<VpSkeleton::SlotTable>(g);
			auto bufs = std::make_shared<VpSkeleton::CpuBuffers>(n);
			VpSkeleton::SlotSet* set = table->Find(VpSkeleton::kP1HalfLuma);
			Assert::IsNotNull(set);
			set->SeedFrom(20);
			set->SetLaneGranted(true);

			int laneToken = 0;
			VpSkeleton::LaneSlotSource laneSrc;
			laneSrc.token = &laneToken;
			laneSrc.copyPublished = [](VpSkeleton::ProductId, uint64_t, std::vector<uint8_t>*) {
				return VpSkeleton::LaneSlotSource::State::Absent;
			};
			auto memo = std::make_shared<VpSkeleton::SkeletonMemo>();
			memo->SetRenderThread(std::this_thread::get_id());
			memo->BindLane(laneSrc, {});
			VpSkeleton::QueueWindow win;
			win.ahead = 4;
			win.aheadCompute = 4;
			memo->SetWindow(win);
			memo->OnSeal(20);

			CauseWalkImpl impl;
			impl.vectorEngine.motionProducer = std::make_shared<RecordingProducer>();
			const std::atomic<double> rate{ 24.0 };
			const FakeClock clock;

			StubDemand* mod = new StubDemand();
			mod->host = &impl;
			mod->lease.hold = table;
			mod->lease.table = table.get();
			mod->lease.bytes = bufs.get();
			mod->lease.generation = 1;
			mod->lease.indicator = &ind;
			mod->memo = memo;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(mod));
			struct HubResetGuard { ~HubResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); } } hubGuard;

			auto makeFrame = [](uint64_t seq, long long tsMs, bool gapBefore, bool steadySubRate) {
				SubRateNativeQueued q;
				q.state = std::make_shared<FakeNativeState>();
				q.state->displayMode = std::make_shared<FakeMode>();
				q.state->dolbyVisionTunnel = false;
				q.state->videoFrameEncoding = VideoFrameEncoding::P010;
				q.frame.timestamp = tsMs;
				q.frame.discontinuity = false;
				q.gapBefore = gapBefore;
				q.steadySubRateGap = steadySubRate;
				q.pendingEpochBoundary = false;
				q.sourceSequence = seq;
				return q;
			};

			// 1. Negative control: isolated gapBefore (steadySubRateGap == false) defers with EpochBoundary.
			{
				std::vector<SubRateNativeQueued> batch{ makeFrame(21u, 1000, true, false) };
				MotionAhead::AheadView<CauseWalkImpl, SubRateNativeQueued, FakeClock> view{ impl, batch, &clock, rate };
				MotionAhead::RunQueueWalk(view);
				Assert::AreEqual<size_t>(0u, impl.vectorEngine.motionProducer->submitted.size(), L"isolated gapBefore must defer, not submit");
				Assert::AreEqual(1ull, impl.vectorEngine.motionAheadP1Deferred.load());
				Assert::AreEqual(1ull, impl.vectorEngine.motionAheadP1DeferredEpoch.load(), L"isolated gap must increment Epoch counter");
				Assert::AreEqual(0ull, impl.vectorEngine.motionAheadP1DeferredLaneWait.load(), L"isolated gap must not increment LaneWait counter");
			}

			// 2. Positive control: steady sub-rate gapBefore (steadySubRateGap == true) clears blockingGap and submits cleanly.
			{
				std::vector<SubRateNativeQueued> batch{ makeFrame(22u, 1083, true, true) };
				MotionAhead::AheadView<CauseWalkImpl, SubRateNativeQueued, FakeClock> view{ impl, batch, &clock, rate };
				MotionAhead::RunQueueWalk(view);
				Assert::AreEqual<size_t>(1u, impl.vectorEngine.motionProducer->submitted.size(), L"steady sub-rate gap must unblock and submit");
				Assert::AreEqual(22ull, impl.vectorEngine.motionProducer->submitted[0].first);
				Assert::AreEqual(1ull, impl.vectorEngine.motionAheadP1DeferredEpoch.load(), L"steady sub-rate submit must not add Epoch deferrals");
			}

			// 3. LaneWait deferral (epochClear == true, aheadCap == 0 -> cannot offer early P1) increments LaneWait only.
			{
				impl.queueAheadCapacity.store(0, std::memory_order_release);
				std::vector<SubRateNativeQueued> batch{ makeFrame(23u, 1125, false, false) };
				MotionAhead::AheadView<CauseWalkImpl, SubRateNativeQueued, FakeClock> view{ impl, batch, &clock, rate };
				MotionAhead::RunQueueWalk(view);
				Assert::AreEqual<size_t>(1u, impl.vectorEngine.motionProducer->submitted.size(), L"aheadCap == 0 lane wait must defer seq 23");
				Assert::AreEqual(2ull, impl.vectorEngine.motionAheadP1Deferred.load());
				Assert::AreEqual(1ull, impl.vectorEngine.motionAheadP1DeferredEpoch.load(), L"LaneWait must not increment Epoch counter");
				Assert::AreEqual(1ull, impl.vectorEngine.motionAheadP1DeferredLaneWait.load(), L"LaneWait must increment LaneWait counter");
			}
		}

		// S3: MotionAheadWalk keeps "motion ahead P1" engaged when MotionFeed reports noLaneActive or
		// p1LateActive (NOT wiped unconditionally at end of RunQueueWalk), clears on clean shared-lane recovery,
		// and resets cleanly on vector_demand=off, Original/producer-inactive switch, and DecodedInPlace transition.
		BEGIN_TEST_METHOD_ATTRIBUTE(S3_MotionAheadWalkFallbackLifecycle_NoLaneP1LateRecoveryAndResets)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S3_MotionAheadWalkFallbackLifecycle_NoLaneP1LateRecoveryAndResets)
		{
			struct FeedWalkImpl
			{
				FallbackStatus::Registry fallbacks;
				void SyncFallback(const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(fallbacks, d); }
				FallbackCatalog::LookAheadFailures motionAheadFailures = FallbackCatalog::MotionAheadWorker();
				FakeValidity motionValidity;
				std::atomic<size_t> queuedFutureFrames{ 2 };
				struct { bool vectorDemand = true, timingContinuityFixes = false, motionHistoryFixes = false; } activeSettings;
				std::atomic<int> queueAheadCapacity{ 4 };
				VectorDemand::Decision vectorDemand;
				VpMotion::VectorEngine vectorEngine;
				static Prepared PrepareFrameAnalysis(const FakeNativeFrame&, const FakeNativeState&,
					const std::shared_ptr<const FakeConverted>&, const std::shared_ptr<int>&,
					AnalysisSourceProfile, int, bool, bool)
				{
					Prepared p;
					p.source = ValidLuma();
					return p;
				}
			};
			struct FakeEngineHost final : public VpMotion::IVectorEngineHost
			{
				FallbackStatus::Registry& fb;
				explicit FakeEngineHost(FallbackStatus::Registry& r) : fb(r) {}
				void SyncFallback(const FallbackCatalog::Decision& d) override { FallbackCatalog::Sync(fb, d); }
				void PublishStatus(bool) override {}
				bool DitherVectorsSupported() const override { return false; }
				void NoteSourceMonitorMotion(double, uint64_t) override {}
				bool IntentActive() const override { return false; }
				void NoteIntentVectors(const IntentInterpreter::VectorSample&) override {}
			};

			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->job = [](uint64_t, uint64_t) { return true; };
			auto producer = std::make_shared<MotionAhead::Producer>();
			struct StopGuard { std::shared_ptr<MotionAhead::Producer> p; ~StopGuard() { if (p) p->Stop(); } } stopGuard{ producer };
			Assert::IsTrue(producer->StartForTest(seam));

			FeedWalkImpl impl;
			impl.vectorEngine.motionAheadConfigured.store(2);
			impl.vectorEngine.motionAheadDepth.store(2);
			impl.vectorEngine.PublishProducer(producer);

			auto feed = impl.vectorEngine.EnsureMotionFeed();
			std::atomic<int> p1Mode{ -1 };   // -1 = no lane, 0 = lane not ready, 1 = clean lane ready
			feed->SetTestP1Hooks(
				[&](uint64_t) { return p1Mode.load(std::memory_order_acquire); },
				[](uint64_t, const VpvAnalysisLumaSource&) {});
			feed->Attach(nullptr, producer);
			struct FeedCleanup
			{
				VpMotion::VectorEngine& e;
				std::shared_ptr<MotionAhead::MotionFeed> f;
				~FeedCleanup()
				{
					if (f) { f->DetachSignal(); f->Close(); }
					e.PublishProducer(nullptr);
				}
			} feedCleanup{ impl.vectorEngine, feed };

			const std::atomic<double> rate{ 24.0 };
			const FakeClock clock;
			auto makeQ = [](uint64_t seq) {
				FakeNativeQueued q;
				q.state = std::make_shared<FakeNativeState>();
				q.state->displayMode = std::make_shared<FakeMode>();
				q.state->videoFrameEncoding = VideoFrameEncoding::V210;
				q.sourceSequence = seq;
				return q;
			};

			// 1. noLaneActive: "motion ahead P1" stays engaged after RunQueueWalk (NOT wiped at walk end).
			{
				p1Mode.store(-1, std::memory_order_release);
				std::vector<FakeNativeQueued> batch{ makeQ(1u), makeQ(2u) };
				MotionAhead::AheadView<FeedWalkImpl, FakeNativeQueued, FakeClock> view{ impl, batch, &clock, rate };
				MotionAhead::RunQueueWalk(view);
				Assert::IsTrue(feed->GetP1FallbackState().noLaneActive, L"S3 precondition: noLaneActive must be true");
				Assert::IsTrue(impl.fallbacks.Engaged("motion ahead P1"),
					L"S3: 'motion ahead P1' must stay engaged on noLaneActive after RunQueueWalk returns");
				Assert::IsTrue(impl.vectorEngine.motionAheadP1NoLaneShown,
					L"S3: motionAheadP1NoLaneShown must stay true on noLaneActive");
				Assert::IsTrue(impl.fallbacks.Heading().find("shared P1 lane unavailable") != std::string::npos,
					L"S3: engaged fallback reason must name shared P1 lane unavailable");
			}

			// 2. DecodedInPlace transition clears motionAheadP1NoLaneShown and updates reason cleanly.
			MotionAhead::detail::SyncP1DecodedInPlaceFallback(impl);
			Assert::IsTrue(impl.fallbacks.Engaged("motion ahead P1"), L"S3: DecodedInPlace keeps 'motion ahead P1' engaged");
			Assert::IsTrue(impl.vectorEngine.motionAheadP1DecodedInPlaceShown, L"S3: DecodedInPlace flag set");
			Assert::IsFalse(impl.vectorEngine.motionAheadP1NoLaneShown, L"S3: DecodedInPlace clears motionAheadP1NoLaneShown");
			Assert::IsTrue(impl.fallbacks.Heading().find("P1 decoded in place") != std::string::npos);

			// 3. p1LateActive: frame 3 waits for P1 (mode 0), OnTaken(3) drops it late -> RunQueueWalk engages deferral reason.
			{
				p1Mode.store(0, std::memory_order_release);
				std::vector<FakeNativeQueued> b3{ makeQ(3u) };
				MotionAhead::AheadView<FeedWalkImpl, FakeNativeQueued, FakeClock> v3{ impl, b3, &clock, rate };
				MotionAhead::RunQueueWalk(v3);
				feed->OnTaken(3u, 1u);
				Assert::IsTrue(feed->GetP1FallbackState().p1LateActive, L"S3 precondition: p1LateActive must be true");
				std::vector<FakeNativeQueued> b4{ makeQ(4u) };
				MotionAhead::AheadView<FeedWalkImpl, FakeNativeQueued, FakeClock> v4{ impl, b4, &clock, rate };
				MotionAhead::RunQueueWalk(v4);
				Assert::IsTrue(impl.fallbacks.Engaged("motion ahead P1"),
					L"S3: 'motion ahead P1' must stay engaged on p1LateActive after RunQueueWalk returns");
				Assert::IsTrue(impl.vectorEngine.motionAheadP1BypassShown, L"S3: bypass/deferral flag active on p1LateActive");
				Assert::IsFalse(impl.vectorEngine.motionAheadP1DecodedInPlaceShown);
				Assert::IsFalse(impl.vectorEngine.motionAheadP1NoLaneShown);
			}

			// 4. Clean shared-lane recovery (mode 1): submitting through lane clears "motion ahead P1".
			{
				p1Mode.store(1, std::memory_order_release);
				std::vector<FakeNativeQueued> b5{ makeQ(5u) };
				MotionAhead::AheadView<FeedWalkImpl, FakeNativeQueued, FakeClock> v5{ impl, b5, &clock, rate };
				MotionAhead::RunQueueWalk(v5);
				Assert::IsTrue(feed->GetP1FallbackState().cleanLaneActive, L"S3 precondition: cleanLaneActive must be true");
				Assert::IsFalse(impl.fallbacks.Engaged("motion ahead P1"),
					L"S3: clean shared-lane recovery must release 'motion ahead P1'");
				Assert::IsFalse(impl.vectorEngine.motionAheadP1BypassShown);
				Assert::IsFalse(impl.vectorEngine.motionAheadP1NoLaneShown);
			}

			// 5. vector_demand=off reset via real VectorEngine::UpdateVectorEngine releases motionAheadP1NoLaneShown.
			{
				p1Mode.store(-1, std::memory_order_release);
				std::vector<FakeNativeQueued> b6{ makeQ(6u) };
				MotionAhead::AheadView<FeedWalkImpl, FakeNativeQueued, FakeClock> v6{ impl, b6, &clock, rate };
				MotionAhead::RunQueueWalk(v6);
				Assert::IsTrue(impl.fallbacks.Engaged("motion ahead P1") && impl.vectorEngine.motionAheadP1NoLaneShown,
					L"S3 precondition: no-lane fallback engaged before vector_demand=off");

				FakeEngineHost engHost(impl.fallbacks);
				VectorDemand::Input vdi;
				VpMotion::VectorEngine::UpdateFacts facts;
				facts.vectorDemandSetting = false;
				facts.opticalFlow = true;
				impl.vectorEngine.UpdateVectorEngine(vdi, facts, engHost);
				Assert::IsFalse(impl.fallbacks.Engaged("motion ahead P1"),
					L"S3: vector_demand=off must clear 'motion ahead P1'");
				Assert::IsFalse(impl.vectorEngine.motionAheadP1NoLaneShown,
					L"S3: vector_demand=off must clear motionAheadP1NoLaneShown");
			}

			// 6. Original / inactive-producer reset via real VectorEngine::UpdateVectorEngine clears motionAheadP1NoLaneShown.
			{
				p1Mode.store(-1, std::memory_order_release);
				std::vector<FakeNativeQueued> b7{ makeQ(7u) };
				MotionAhead::AheadView<FeedWalkImpl, FakeNativeQueued, FakeClock> v7{ impl, b7, &clock, rate };
				MotionAhead::RunQueueWalk(v7);
				Assert::IsTrue(impl.fallbacks.Engaged("motion ahead P1") && impl.vectorEngine.motionAheadP1NoLaneShown,
					L"S3 precondition: no-lane fallback engaged before producer-inactive / Original reset");

				impl.vectorEngine.PublishProducer(nullptr);   // Original / producer stopped
				FakeEngineHost engHost(impl.fallbacks);
				VectorDemand::Input vdi;
				VpMotion::VectorEngine::UpdateFacts facts;
				facts.vectorDemandSetting = true;
				facts.opticalFlow = true;
				impl.vectorEngine.UpdateVectorEngine(vdi, facts, engHost);
				Assert::IsFalse(impl.fallbacks.Engaged("motion ahead P1"),
					L"S3: Original / inactive producer must clear 'motion ahead P1'");
				Assert::IsFalse(impl.vectorEngine.motionAheadP1NoLaneShown,
					L"S3: Original / inactive producer must clear motionAheadP1NoLaneShown");
			}
		}

		// S4: Games mode (queueAheadCapacity == 1) post-Begin retry.
		// On a 1-frame-ahead shallow queue, pre-Begin(N) RunQueueWalk sees N+1 outside the prior seal window
		// (lastSeal_ == N-1 -> CheckAheadAdmitted(N+1) == false -> EnsureShallowAheadP1Ready returns false).
		// S4 keeps motionAheadP1DeferStreak > 0 (and MotionFeed::HasWaitingAfter(N, gen) == true) so after
		// Begin(N) advances the seal to N, the post-Begin retry executes, EnsureShallowAheadP1Ready publishes P1(N+1)
		// into the real AnalysisLane SlotSet, MotionFeed submits N+1, and Producer builds pair (N, N+1)!
		// Mandatory BEFORE vs AFTER measurement on the exact same 120-frame 1-ahead sequence:
		//   - AFTER S4 (post-Begin retry runs): measures real Producer::Take(N, N+1) pairs used.
		//   - BEFORE S4 (negative control simulating pre-S4 dead retry where streak was wiped before retry): measures pairs used.
		BEGIN_TEST_METHOD_ATTRIBUTE(S4_GamesModeOneAheadPostBeginRetry_RunsAndIncreasesPairsUsedBeforeVsAfter)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S4_GamesModeOneAheadPostBeginRetry_RunsAndIncreasesPairsUsedBeforeVsAfter)
		{
			struct S4StubDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* host = nullptr;
				VpSkeleton::AnalysisLane* lane = nullptr;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				const char* Name() const override { return "test.s4_games_one_ahead_retry"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&, const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				bool LaneExpected(const void* h) const override { return h == host; }
				bool HasSourceFrame(const void* h, uint64_t seq) const override
				{
					return h == host && lane != nullptr && lane->SourceOf(seq, nullptr);
				}
				VpSkeleton::LaneLease LeaseFor(const void* h, VpSkeleton::ProductId id) override
				{
					return (h == host && lane != nullptr) ? lane->Lease(id) : VpSkeleton::LaneLease();
				}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					if (h != host || !memo)
						return Vpv::Skeleton::FrameMemo();
					Vpv::Skeleton::FrameMemo fm;
					fm.memo = memo;
					fm.host = h;
					fm.seq = seq;
					return fm;
				}
			};
			struct S4WalkImpl
			{
				FallbackStatus::Registry fallbacks;
				void SyncFallback(const FallbackCatalog::Decision& d) { FallbackCatalog::Sync(fallbacks, d); }
				FallbackCatalog::LookAheadFailures motionAheadFailures = FallbackCatalog::MotionAheadWorker();
				FakeValidity motionValidity;
				std::atomic<size_t> queuedFutureFrames{ 1 };
				struct { bool vectorDemand = true, timingContinuityFixes = false, motionHistoryFixes = false; } activeSettings;
				std::atomic<int> queueAheadCapacity{ 1 };
				VectorDemand::Decision vectorDemand;
				VpMotion::VectorEngine vectorEngine;
				VpSkeleton::Admission::LatencyMode EffectiveLatencyMode() const { return VpSkeleton::Admission::LatencyMode::Games; }
				static Prepared PrepareFrameAnalysis(const FakeNativeFrame&, const FakeNativeState&,
					const std::shared_ptr<const FakeConverted>&, const std::shared_ptr<int>&,
					AnalysisSourceProfile, int, bool, bool)
				{
					Prepared p;
					p.source = ValidLuma();
					return p;
				}
			};
			struct S4Result
			{
				uint64_t totalExpectedPairs = 0;
				uint64_t pairsUsed = 0;
				uint64_t pairsMissed = 0;
				uint64_t postBeginRetries = 0;
				uint64_t feedSubmits = 0;
				uint64_t p1LateDrops = 0;
			};

			constexpr uint32_t kW = 64u, kH = 48u;
			constexpr uint64_t kFrames = 120u;
			std::vector<uint16_t> luma(size_t(kW) * kH, 512u);

			auto runOneAheadSequence = [&](bool enableS4PostBeginRetry) -> S4Result {
				S4Result out;
				VpIndicator::Indicator ind(VpIndicator::NextEra(), 256);
				std::atomic<uint64_t> clk{ 0 };
				auto nowUs = [&]() { return clk.fetch_add(10) + 10; };
				VpSkeleton::AnalysisLane lane(&ind, nowUs);
				VpLaneProducts::HalfLumaProducer p1Prod(nowUs);
				lane.RegisterProducer(&p1Prod);
				lane.SetWorkersRunning(false);
				lane.RegisterCpuLiveCompute(VpSkeleton::kP1HalfLuma,
					[](const VpSkeleton::Node&, const VpSkeleton::SourceFrameView* v, const std::array<const uint8_t*, VpSkeleton::kMaxInputs>&, uint8_t* dst, size_t n) {
						return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
					});

				VpSkeleton::LaneSettings ls;
				ls.mode = VpSkeleton::LaneSettings::Mode::On;
				VpSkeleton::GraphSettings gs;
				gs.dims = VpSkeleton::Dims{ kW, kH };
				gs.renderAhead = 0;
				gs.laneLead = 1;
				gs.plannedAhead = 1;
				gs.queueDepth = 4;
				VpSkeleton::CardProfile card;
				card.vramBudgetBytes = 4ull << 30;
				card.systemRamFreeBytes = 4ull << 30;
				card.uploadGBps = 10.0;
				card.computeScale = 1.0;
				VpSkeleton::TierInput tier;
				tier.framePeriodMs = 16.67;
				VpSkeleton::ConsumerDecl cons;
				cons.id = 1; cons.name = "s4_games";
				VpSkeleton::AddConsume(cons, VpSkeleton::kP1HalfLuma);
				Assert::AreEqual(uint32_t(VpSkeleton::kRebuildFirst),
					lane.Configure(ls, VpSkeleton::FirstProducts(), { cons }, gs, card, tier, 1, false));

				auto memo = std::make_shared<VpSkeleton::SkeletonMemo>();
				memo->SetRenderThread(std::this_thread::get_id());
				VpSkeleton::BindLaneToMemo(lane, *memo, VpSkeleton::LaneGpuHandleOf(),
					[&lane](VpSkeleton::ProductId id) { return lane.Lease(id); }, { cons });
				VpSkeleton::QueueWindow win;
				win.ahead = 1;
				win.aheadCompute = 1;
				memo->SetWindow(win);

				auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
				seam->job = [](uint64_t, uint64_t) { return true; };
				auto producer = std::make_shared<MotionAhead::Producer>();
				struct StopGuard { std::shared_ptr<MotionAhead::Producer> p; ~StopGuard() { if (p) p->Stop(); } } stopGuard{ producer };
				Assert::IsTrue(producer->StartForTest(seam));
				producer->SetDepth(1);
				producer->SetLead(1);

				S4WalkImpl impl;
				impl.queueAheadCapacity.store(1);
				impl.queuedFutureFrames.store(1);
				impl.vectorEngine.motionAheadConfigured.store(1);
				impl.vectorEngine.motionAheadDepth.store(1);
				impl.vectorEngine.PublishProducer(producer);

				S4StubDemand* mod = new S4StubDemand();
				mod->host = &impl;
				mod->lane = &lane;
				mod->memo = memo;
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(mod));
				struct HubGuard { ~HubGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); } } hubGuard;

				auto feed = impl.vectorEngine.EnsureMotionFeed();
				feed->Attach(&impl, producer);
				struct FeedGuard
				{
					VpMotion::VectorEngine& e;
					std::shared_ptr<MotionAhead::MotionFeed> f;
					~FeedGuard()
					{
						if (f) { f->DetachSignal(); f->Close(); }
						e.PublishProducer(nullptr);
					}
				} feedGuard{ impl.vectorEngine, feed };

				auto makeView = [&](uint64_t seq) {
					VpSkeleton::SourceFrameView v;
					v.seq = seq; v.luma = luma.data(); v.width = kW; v.height = kH; v.strideSamples = kW; v.msbShift = 6;
					return v;
				};
				auto makeQueued = [](uint64_t seq) {
					FakeNativeQueued q;
					q.state = std::make_shared<FakeNativeState>();
					q.state->displayMode = std::make_shared<FakeMode>();
					q.state->videoFrameEncoding = VideoFrameEncoding::V210;
					q.sourceSequence = seq;
					return q;
				};
				const std::atomic<double> rate{ 24.0 };
				const FakeClock clock;

				// Prime frame 1 (sealed) and frame 2 (immediately ahead of seal 1 -> anchor frame).
				lane.OnSourceFrame(makeView(1u));
				(void)lane.OnRenderStart(1u, 4000);
				memo->OnSeal(1u);
				lane.OnSourceFrame(makeView(2u));
				{
					std::vector<FakeNativeQueued> b2{ makeQueued(2u) };
					MotionAhead::AheadView<S4WalkImpl, FakeNativeQueued, FakeClock> v2{ impl, b2, &clock, rate };
					MotionAhead::RunQueueWalk(v2);
				}
				lane.OnFrameRetired(1u, 0);

				// Steady 1-ahead Games loop for N = 2 .. kFrames:
				// Before Begin(N), lastSeal_ == N-1 and N+1 is in the 1-ahead queue (outside lastSeal_ + 1 == N).
				for (uint64_t n = 2u; n <= kFrames; ++n)
				{
					const uint64_t nextSeq = n + 1u;
					lane.OnSourceFrame(makeView(nextSeq));

					// 1. Pre-Begin(N) look-ahead walk: N+1 cannot run EnsureShallowAheadP1Ready yet because lastSeal_ == N-1!
					{
						std::vector<FakeNativeQueued> preBatch{ makeQueued(nextSeq) };
						MotionAhead::AheadView<S4WalkImpl, FakeNativeQueued, FakeClock> preView{ impl, preBatch, &clock, rate };
						MotionAhead::RunQueueWalk(preView);
					}
					Assert::IsTrue(impl.vectorEngine.motionAheadP1DeferStreak.load(std::memory_order_acquire) > 0,
						L"S4: pre-Begin walk in 1-ahead mode must preserve non-zero defer streak when N+1 waits for P1");
					Assert::IsTrue(feed->HasWaitingAfter(n, 1u),
						L"S4: MotionFeed::HasWaitingAfter(N, gen) must report waiting N+1");

					// 2. FramePhase::Begin(N): advances lastSeal_ from N-1 to N, followed by OnMotionFeedTaken(N).
					(void)lane.OnRenderStart(n, 4000);
					memo->OnSeal(n);
					feed->OnTaken(n, 1u);

					// 3. Post-Begin(N) retry step via the real MotionAhead::ShouldRetryOneAheadAfterBegin gate (M11)
					//    and MotionAhead::RunQueueWalk seam (no hand-reset of motionAheadP1DeferStreak).
					//    Negative control (enableS4PostBeginRetry == false): omits the post-Begin retry walk,
					//    observing the exact real unretried behavior without mutating production streak state.
					if (enableS4PostBeginRetry && MotionAhead::ShouldRetryOneAheadAfterBegin(
						impl.queueAheadCapacity.load(std::memory_order_acquire),
						impl.vectorEngine.motionAheadP1DeferStreak.load(std::memory_order_acquire),
						feed->HasWaitingAfter(n, 1u)))
					{
						++out.postBeginRetries;
						std::vector<FakeNativeQueued> retryBatch{ makeQueued(nextSeq) };
						MotionAhead::AheadView<S4WalkImpl, FakeNativeQueued, FakeClock> retryView{ impl, retryBatch, &clock, rate };
						MotionAhead::RunQueueWalk(retryView);
						Assert::AreEqual(uint64_t{ 0u },
							static_cast<uint64_t>(impl.vectorEngine.motionAheadP1DeferStreak.load(std::memory_order_acquire)),
							L"S4: successful post-Begin RunQueueWalk must clear motionAheadP1DeferStreak");
					}

					// 4. Producer builds pair (n -> n+1) after post-Begin retry submits n+1; verify Take(n -> n+1) for render of n!
					if (n >= 2u)
					{
						++out.totalExpectedPairs;
						if (enableS4PostBeginRetry)
						{
							const auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
							while (producer->GetStats().pairs < out.pairsUsed + 1u &&
								std::chrono::steady_clock::now() < waitDeadline)
							{
								std::this_thread::sleep_for(std::chrono::milliseconds(1));
							}
						}
						if (producer->Take(n, nextSeq) != nullptr)
							++out.pairsUsed;
						else
							++out.pairsMissed;
					}

					lane.OnFrameRetired(n, 0);
				}

				const auto st = feed->SnapshotStats();
				out.feedSubmits = st.submits;
				out.p1LateDrops = st.p1LateDrops;
				return out;
			};

			const S4Result beforeS4 = runOneAheadSequence(false);
			const S4Result afterS4 = runOneAheadSequence(true);

			char summary[384];
			std::snprintf(summary, sizeof(summary),
				"S4 Games 1-ahead (%llu expected pairs): BEFORE (dead pre-S4 retry) pairsUsed=%llu/%llu retries=%llu p1Late=%llu | AFTER (S4 retry) pairsUsed=%llu/%llu retries=%llu p1Late=%llu\n",
				static_cast<unsigned long long>(afterS4.totalExpectedPairs),
				static_cast<unsigned long long>(beforeS4.pairsUsed), static_cast<unsigned long long>(beforeS4.totalExpectedPairs),
				static_cast<unsigned long long>(beforeS4.postBeginRetries), static_cast<unsigned long long>(beforeS4.p1LateDrops),
				static_cast<unsigned long long>(afterS4.pairsUsed), static_cast<unsigned long long>(afterS4.totalExpectedPairs),
				static_cast<unsigned long long>(afterS4.postBeginRetries), static_cast<unsigned long long>(afterS4.p1LateDrops));
			Logger::WriteMessage(summary);

			Assert::AreEqual<uint64_t>(0ull, beforeS4.postBeginRetries,
				L"S4 negative control: pre-S4 dead retry executes 0 times");
			Assert::AreEqual<uint64_t>(0ull, beforeS4.pairsUsed,
				L"S4 negative control: without post-Begin retry in 1-ahead mode, 0 ahead pairs are ready");
			Assert::IsTrue(beforeS4.p1LateDrops >= 100ull,
				L"S4 negative control: unretried 1-ahead frames drop P1-late");

			Assert::IsTrue(afterS4.postBeginRetries >= 100ull,
				L"S4: post-Begin retry must actually execute in 1-ahead Games mode");
			Assert::AreEqual(afterS4.totalExpectedPairs, afterS4.pairsUsed,
				L"S4: post-Begin retry must deliver every 1-ahead pair (N -> N+1) in Games mode");
			Assert::AreEqual<uint64_t>(0ull, afterS4.p1LateDrops,
				L"S4: 0 P1-late drops with post-Begin retry active");

			// M11 direct gate truth-table assertions & negative controls.
			Assert::IsTrue(MotionAhead::ShouldRetryOneAheadAfterBegin(1, 1ull, false),
				L"M11: 1-ahead with p1DeferStreak > 0 must retry");
			Assert::IsTrue(MotionAhead::ShouldRetryOneAheadAfterBegin(1, 0ull, true),
				L"M11: 1-ahead with waiting frame after source must retry");
			Assert::IsTrue(MotionAhead::ShouldRetryOneAheadAfterBegin(1, 2ull, true));
			Assert::IsFalse(MotionAhead::ShouldRetryOneAheadAfterBegin(1, 0ull, false),
				L"M11 negative control: 1-ahead idle (streak=0, no waiting) must NOT retry");
			Assert::IsFalse(MotionAhead::ShouldRetryOneAheadAfterBegin(2, 5ull, true),
				L"M11 negative control: deep queue (aheadCap=2) must NOT retry");
			Assert::IsFalse(MotionAhead::ShouldRetryOneAheadAfterBegin(0, 5ull, true),
				L"M11 negative control: 0-ahead Competitive queue must NOT retry");
			Assert::IsFalse(MotionAhead::ShouldRetryOneAheadAfterBegin(-1, 5ull, true),
				L"M11 negative control: unknown aheadCap (-1) must NOT retry");
		}
	};
}
