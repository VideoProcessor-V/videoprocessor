// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P5a-4: the vector engine's decision/statistics logic moved out of the renderer (VectorEngine). Pure CPU: a fake
// host records what the engine asks of the renderer; no GPU, no producer. The renderer-side identity of these
// functions is covered by the on-screen chain gate (motion subset); here the rules are pinned: what is
// synchronised, when the status is republished, the global-pair hysteresis, the engine size and the shadow check.
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/EstimateState.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/modules/motion/estimation/MotionRecordPublish.h>
#include <VP-V/modules/control/diagnostics/DiagnosticHistory.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace VpMotion;

namespace VectorEngineTest
{
	namespace
	{
		struct FakeHost : IVectorEngineHost
		{
			std::vector<std::string> fallbackIds;
			std::vector<bool> fallbackEngaged;
			int publishes = 0;
			bool ditherSupported = false;
			int monitorMotions = 0;
			bool intentActive = false;
			int intentVectors = 0;
			void SyncFallback(const FallbackCatalog::Decision& d) override
			{
				fallbackIds.push_back(d.id);
				fallbackEngaged.push_back(d.engaged);
			}
			void PublishStatus(bool) override { ++publishes; }
			bool DitherVectorsSupported() const override { return ditherSupported; }
			void NoteSourceMonitorMotion(double, uint64_t) override { ++monitorMotions; }
			bool IntentActive() const override { return intentActive; }
			void NoteIntentVectors(const IntentInterpreter::VectorSample&) override { ++intentVectors; }
		};

		// W1-C4: a host that records every source-statistics call, in order, with its exact arguments.
		struct RecordingHost : IVectorEngineHost
		{
			std::vector<std::string> calls;
			bool intentActive = false;
			void SyncFallback(const FallbackCatalog::Decision&) override {}
			void PublishStatus(bool) override {}
			bool DitherVectorsSupported() const override { return false; }
			void NoteSourceMonitorMotion(double sourcePixelsPerFrame, uint64_t sequence) override
			{
				char text[96];
				std::snprintf(text, sizeof(text), "monitor %.17g %llu", sourcePixelsPerFrame, static_cast<unsigned long long>(sequence));
				calls.push_back(text);
			}
			bool IntentActive() const override
			{
				const_cast<RecordingHost*>(this)->calls.push_back(intentActive ? "intent? yes" : "intent? no");
				return intentActive;
			}
			void NoteIntentVectors(const IntentInterpreter::VectorSample& s) override
			{
				char text[128];
				std::snprintf(text, sizeof(text), "intent %llu %llu %d %.17g", static_cast<unsigned long long>(s.from),
					static_cast<unsigned long long>(s.to), s.valid ? 1 : 0, s.heightsPerFrame);
				calls.push_back(text);
			}
		};

		// The two feeds BEFORE W1-C4, copied from VectorEngine.cpp ServeStatistics (estimate off) and
		// VectorEngineEstimate.inl RunDejudderEstimate (estimate on), written against the host.
		void BeforeServeStatistics(uint64_t from, uint64_t to, const float* global, int halvings, int pictureHeight,
			bool servesMonitor, bool servesIntent, IVectorEngineHost& host)
		{
			const VectorDemand::GlobalSample g = VectorDemand::SampleGlobal(DejudderPolicy::EngineGlobalSourcePixels(
				static_cast<double>(global[0]), static_cast<double>(global[1]), halvings), global[2], global[3], pictureHeight);
			if (g.usable && servesMonitor)
				host.NoteSourceMonitorMotion(g.sourcePixels, to);
			if (servesIntent && host.IntentActive())
			{
				IntentInterpreter::VectorSample vectors;
				vectors.from = from;
				vectors.to = to;
				vectors.valid = g.intentValid;
				vectors.heightsPerFrame = g.heightsPerFrame;
				host.NoteIntentVectors(vectors);
			}
		}

		void BeforeEstimate(uint64_t aSequence, uint64_t bSequence, const float* global, int searchHalvings, int pictureHeight,
			IVectorEngineHost& host)
		{
			if (global)
			{
				const VectorDemand::GlobalSample sample = VectorDemand::SampleGlobal(DejudderPolicy::EngineGlobalSourcePixels(
					static_cast<double>(global[0]), static_cast<double>(global[1]), searchHalvings), global[2], global[3], 0);
				if (sample.usable)
					host.NoteSourceMonitorMotion(sample.sourcePixels, bSequence);
			}
			if (global && host.IntentActive())
			{
				IntentInterpreter::VectorSample vectors;
				vectors.from = aSequence;
				vectors.to = bSequence;
				const VectorDemand::GlobalSample sample = VectorDemand::SampleGlobal(DejudderPolicy::EngineGlobalSourcePixels(
					static_cast<double>(global[0]), static_cast<double>(global[1]), searchHalvings), global[2], global[3], pictureHeight);
				vectors.valid = sample.intentValid;
				vectors.heightsPerFrame = sample.heightsPerFrame;
				host.NoteIntentVectors(vectors);
			}
		}

		// The record's motion group BEFORE W1-C4 (the MotionRecordPublish.h SummaryOf body).
		FrameAnalysis::MotionSummary BeforeSummary(bool pairValid, uint64_t from, uint64_t to, const float* global, int halvings)
		{
			if (!pairValid || !global || from == 0 || to <= from)
				return FrameAnalysis::MotionSummary();
			const VectorDemand::GlobalSample sample = VectorDemand::SampleGlobal(DejudderPolicy::EngineGlobalSourcePixels(
				static_cast<double>(global[0]), static_cast<double>(global[1]), halvings), global[2], global[3], 0);
			if (!sample.usable)
				return FrameAnalysis::MotionSummary();
			const double cell = DejudderPolicy::EngineCellSourcePixels(halvings);
			const double periods = static_cast<double>(to - from);
			FrameAnalysis::MotionSummary m;
			m.vectorsValid = true;
			m.pairFrom = from;
			m.globalX = cell * static_cast<double>(global[0]) / periods;
			m.globalY = cell * static_cast<double>(global[1]) / periods;
			m.source = FrameAnalysis::VectorSource::EngineAhead;
			return m;
		}

		// The input grid both modes run over: ambiguity / validity on both sides of the thresholds, signed globals,
		// halvings, picture heights (0 = none), adjacent and spanning pairs.
		template<class Fn>
		void ForEachPairInput(Fn fn)
		{
			const float zs[] = { 0.0f, 0.2f, 0.89f, 0.9f, 1.5f };
			const float ws[] = { 0.0f, 0.5f, 0.51f, 1.0f };
			const float gs[][2] = { { 0.0f, 0.0f }, { 3.5f, -2.0f }, { -40.0f, 12.25f } };
			const int halvingsSet[] = { 0, 1, 2 };
			const int heights[] = { 0, 800, 1080 };
			const uint64_t pairs[][2] = { { 10, 11 }, { 10, 12 } };
			for (float z : zs)
				for (float w : ws)
					for (const auto& g : gs)
						for (int h : halvingsSet)
							for (int ph : heights)
								for (const auto& p : pairs)
								{
									const float global[4] = { g[0], g[1], z, w };
									fn(p[0], p[1], global, h, ph);
								}
		}

		VectorDemand::Input OneConsumer(VectorDemand::Consumer c)
		{
			VectorDemand::Input in;
			in.enabled = true;
			in.slotsRun = true;
			in.queueAheadCapacity = 4;   // batch B: no starter input (the ON engine serves every want)
			in.wants[static_cast<int>(c)] = true;
			return in;
		}
		// CFA-2 (owner OD:1176 / OD:814): only the owner's users start the engine (VectorDemand::Starts); a reuse-only want alone is
		// idle (Reason::ReuseOnly). These host tests exercise the engine's own machinery (entries, state, fallback, counters), so the
		// generic consumer is a starter in the grain map's domain (source field): the hybrid scalers' residual stabilise.
		const VectorDemand::Consumer kStarter = VectorDemand::Consumer::ResidualStabilise;
		// A reuse-only want served because the de-judder / hiccup synthesis demand runs the producer (Input::synthesisRunsProducer).
		VectorDemand::Input Running(VectorDemand::Input in)
		{
			in.synthesisRunsProducer = true;
			return in;
		}
		// A starter plus a second want (the statistics consumer without pairs beside a served starter).
		VectorDemand::Input StarterAnd(VectorDemand::Consumer c)
		{
			VectorDemand::Input in = OneConsumer(kStarter);
			in.wants[static_cast<int>(c)] = true;
			return in;
		}
	}

	TEST_CLASS(VectorEngineTests)
	{
	public:
		TEST_METHOD(AGlobalIsUsableOnlyWithWeightAndConfidence)   // GEM VE-GLOBAL MUST-10
		{
			Assert::IsTrue(VectorDemand::SampleGlobal(10.0, 0.5f, 1.0f, 1080).usable);
			Assert::IsFalse(VectorDemand::SampleGlobal(10.0, 0.5f, 0.0f, 1080).usable, L"an unset global (w = 0) is not usable");
			Assert::IsFalse(VectorDemand::SampleGlobal(10.0, 1.0f, 1.0f, 1080).usable, L"a failed FlowGlobal (z = 1) is not usable");
		}

		TEST_METHOD(DemandOffTouchesNothingAndNeverPublishes)
		{
			VectorEngine engine;
			FakeHost host;
			VectorEngine::UpdateFacts facts;   // vector_demand setting off
			engine.UpdateVectorEngine(OneConsumer(kStarter), facts, host);
			Assert::AreEqual(0, host.publishes);
			Assert::AreEqual<size_t>(0, host.fallbackIds.size());
			Assert::IsTrue(engine.vectorDemand.mode != VectorDemand::Mode::Off, L"the decision is still made");
		}

		TEST_METHOD(TheCameraFitWantStartsTheEngineLikeAnyFieldConsumer)
		{
			// SK-W stage D: nobody in the renderer wants vectors, but the camera link declared the fit: the engine counts CameraFit as the consumer.
			VectorEngine engine;
			FakeHost host;
			VectorEngine::UpdateFacts facts;
			facts.vectorDemandSetting = true;
			VectorDemand::Input none;
			none.enabled = true;
			none.slotsRun = true;
			none.queueAheadCapacity = 4;
			engine.UpdateVectorEngine(none, facts, host);
			Assert::IsTrue(engine.vectorDemand.mode == VectorDemand::Mode::Off, L"no consumer: idle");
			engine.SetCameraFitWanted(true);
			Assert::IsTrue(engine.CameraFitWanted());
			engine.UpdateVectorEngine(none, facts, host);
			Assert::IsTrue(engine.vectorDemand.mode == VectorDemand::Mode::Forward, L"the camera fit starts the engine");
			Assert::IsTrue(engine.vectorDemand.Serves(VectorDemand::Consumer::CameraFit));
			Assert::IsTrue(engine.vectorDemand.estimate && engine.vectorDemand.producer, L"a source-field consumer: the producer and the render-time estimate");
			engine.SetCameraFitWanted(false);
			engine.UpdateVectorEngine(none, facts, host);
			Assert::IsTrue(engine.vectorDemand.mode == VectorDemand::Mode::Off, L"withdrawn: idle again");
		}


		TEST_METHOD(DemandOnSyncsTheThreeEntriesEveryFrameAndPublishesOnlyWhenTheLineChanges)
		{
			VectorEngine engine;
			FakeHost host;
			VectorEngine::UpdateFacts facts;
			facts.vectorDemandSetting = true;
			const VectorDemand::Input in = OneConsumer(kStarter);
			engine.UpdateVectorEngine(in, facts, host);
			Assert::AreEqual(1, host.publishes, L"first line is new");
			// T1 (plan 58 B3): the fourth entry, "vector producer" (the look-ahead's restarts), joins the three.
			// W2-C1: the fifth, "motion engine" (the one engine state), joins them.
			Assert::AreEqual<size_t>(5, host.fallbackIds.size());
			Assert::AreEqual(std::string("vector_engine"), host.fallbackIds[0]);
			Assert::AreEqual(std::string("vector_engine_producer"), host.fallbackIds[1]);
			Assert::AreEqual(std::string("vector_engine_global"), host.fallbackIds[2]);
			Assert::AreEqual(std::string("vector producer"), host.fallbackIds[3]);
			Assert::AreEqual(std::string("motion engine"), host.fallbackIds[4]);
			engine.UpdateVectorEngine(in, facts, host);
			Assert::AreEqual(1, host.publishes, L"an unchanged line is not republished");
			Assert::AreEqual<size_t>(10, host.fallbackIds.size());
		}

		// W2-C1: the engine state is derived in the same UpdateVectorEngine call that decides (no lag for the decision part).
		// Batch B (WAIVER-B1-ENGINE-01): was UpdateDerivesTheEngineStateAndCountsRefusedStarts. No starter gate and no refused-start
		// counter: the hard Off case (entry engaged, the consumer affected) moves to an interlaced source; the same want on a
		// progressive source is served and the engine is Degraded until its producer runs (the producer's first frames, no entry).
		TEST_METHOD(UpdateDerivesTheEngineState)
		{
			VectorEngine engine;
			FakeHost host;
			VectorEngine::UpdateFacts facts;
			facts.vectorDemandSetting = true;
			VectorDemand::Input in = OneConsumer(kStarter);   // CFA-2: was DetailPulse (reuse-only: idle alone)
			in.interlaced = true;
			engine.UpdateVectorEngine(in, facts, host);
			VectorDemand::MotionEngineStatus st = engine.State();
			Assert::IsTrue(st.state == VectorDemand::MotionEngineState::Off && st.reason == VectorDemand::MotionEngineReason::Interlaced, L"interlaced: off");
			Assert::AreEqual(1u << static_cast<int>(kStarter), st.affected, L"the unserved consumer is affected");
			Assert::AreEqual(1ull, static_cast<unsigned long long>(st.frame));
			Assert::AreEqual(std::string("motion engine"), host.fallbackIds[4]);
			Assert::IsTrue(host.fallbackEngaged[4], L"the motion engine entry is engaged");
			Assert::IsTrue(host.fallbackEngaged[0], L"the vector_engine entry names the interlaced consumer");
			in.interlaced = false;
			engine.UpdateVectorEngine(in, facts, host);
			st = engine.State();
			Assert::IsTrue(engine.vectorDemand.Serves(kStarter) && engine.vectorDemand.producer, L"served, the producer wanted");
			Assert::IsTrue(st.state == VectorDemand::MotionEngineState::Degraded, L"degraded until the producer runs");
			Assert::IsFalse(st.Has(VectorDemand::MotionEngineReason::NoStarter), L"NoStarter is never derived");
			Assert::AreEqual(1u << static_cast<int>(kStarter), st.affected, L"served by a degraded engine: affected");
			Assert::AreEqual(2ull, static_cast<unsigned long long>(st.frame));
			Assert::AreEqual<size_t>(10, host.fallbackIds.size());
			Assert::AreEqual(std::string("motion engine"), host.fallbackIds[9]);
			Assert::IsFalse(host.fallbackEngaged[9], L"the producer's first frames: no entry");
			Assert::IsFalse(host.fallbackEngaged[5], L"served: vector_engine released");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(engine.Work().producerPairs), L"no producer: no pairs");
		}

		// Batch B: optical-flow pairs are expected only with optical flow on, a producer that did not fail to start and is not recovering,
		// and motion_ahead_frames != 0 (VectorEngine.cpp UpdateVectorEngine). Without them the field consumers use the matcher fallback;
		// a deliberate cause (a setting) is not a vector_engine entry (review M4), a failed start is.
		TEST_METHOD(WithoutPairsTheEngineUsesTheMatcherFallback)
		{
			{
				VectorEngine engine;
				FakeHost host;
				VectorEngine::UpdateFacts facts;
				facts.vectorDemandSetting = true;
				facts.opticalFlow = false;
				engine.UpdateVectorEngine(OneConsumer(kStarter), facts, host);
				Assert::IsTrue(engine.vectorDemand.Serves(VectorDemand::Consumer::ResidualStabilise), L"optical flow off: still served");
				Assert::IsTrue(engine.vectorDemand.matcherFallback && engine.vectorDemand.estimate, L"optical flow off: the matcher fallback");
				Assert::IsTrue(engine.vectorDemand.pairsDeliberatelyOff, L"optical flow off: deliberate");
				const VectorDemand::MotionEngineStatus st = engine.State();
				Assert::IsTrue(st.state == VectorDemand::MotionEngineState::Degraded && st.reason == VectorDemand::MotionEngineReason::OpticalFlowOff);
				Assert::IsFalse(host.fallbackEngaged[4], L"optical_flow off is deliberate: no motion engine entry");
				Assert::IsFalse(host.fallbackEngaged[0], L"served by the fallback: no vector_engine entry");
				Assert::IsTrue(VectorDemand::StatusLine(engine.vectorDemand).find("matcher fallback") != std::string::npos, L"named in Ctrl+I");

				// CFA-2: was the statistics consumer alone (idle since CFA-2): beside the starter it is named unserved for want of pairs.
				engine.UpdateVectorEngine(StarterAnd(VectorDemand::Consumer::SourceMonitorPan), facts, host);
				Assert::AreEqual(1u << static_cast<int>(VectorDemand::Consumer::SourceMonitorPan), engine.vectorDemand.noPairs, L"statistics: no pairs");
				Assert::IsFalse(FallbackCatalog::VectorEngine(engine.vectorDemand).engaged, L"deliberate: named in Ctrl+I, not an entry");
				Assert::IsTrue(VectorDemand::StatusLine(engine.vectorDemand).find("source monitor without vectors") != std::string::npos);
			}
			{
				VectorEngine engine;
				FakeHost host;
				VectorEngine::UpdateFacts facts;
				facts.vectorDemandSetting = true;
				engine.motionProducerStartFailed = true;   // NVOF did not start (a fault, not a setting)
				engine.UpdateVectorEngine(OneConsumer(kStarter), facts, host);
				Assert::IsTrue(engine.vectorDemand.matcherFallback, L"failed start: the matcher fallback");
				Assert::IsFalse(engine.vectorDemand.pairsDeliberatelyOff, L"failed start: not deliberate");
				const VectorDemand::MotionEngineStatus st = engine.State();
				Assert::IsTrue(st.state == VectorDemand::MotionEngineState::Degraded && st.Has(VectorDemand::MotionEngineReason::NvofUnavailable));
				Assert::IsTrue(host.fallbackEngaged[4], L"failed start: the motion engine entry is engaged");
				engine.UpdateVectorEngine(StarterAnd(VectorDemand::Consumer::SourceMonitorPan), facts, host);   // CFA-2: beside the starter
				const FallbackCatalog::Decision f = FallbackCatalog::VectorEngine(engine.vectorDemand);
				Assert::IsTrue(f.engaged, L"failed start: the unserved statistics consumer is an entry");
				Assert::IsTrue(f.reason.find("source monitor without vectors (no optical-flow pairs") != std::string::npos);
			}
			{
				VectorEngine engine;
				FakeHost host;
				VectorEngine::UpdateFacts facts;
				facts.vectorDemandSetting = true;
				engine.motionAheadSetting = 0;   // motion_ahead_frames 0: no producer pairs by the setting
				engine.UpdateVectorEngine(OneConsumer(kStarter), facts, host);
				Assert::IsTrue(engine.vectorDemand.matcherFallback && engine.vectorDemand.pairsDeliberatelyOff, L"ahead 0: deliberate fallback");
			}
			{
				VectorEngine engine;
				FakeHost host;
				VectorEngine::UpdateFacts facts;
				facts.vectorDemandSetting = true;
				engine.UpdateVectorEngine(OneConsumer(kStarter), facts, host);
				Assert::IsFalse(engine.vectorDemand.matcherFallback || engine.vectorDemand.estimate, L"pairs expected (not planned yet): no fallback");
			}
		}

		TEST_METHOD(SwitchingDemandOffReleasesTheEntriesOnce)
		{
			VectorEngine engine;
			FakeHost host;
			VectorEngine::UpdateFacts facts;
			facts.vectorDemandSetting = true;
			engine.UpdateVectorEngine(OneConsumer(kStarter), facts, host);
			host.fallbackIds.clear();
			facts.vectorDemandSetting = false;
			engine.UpdateVectorEngine(OneConsumer(kStarter), facts, host);
			Assert::AreEqual<size_t>(5, host.fallbackIds.size());
			for (bool engaged : host.fallbackEngaged)
				Assert::IsFalse(engaged, L"released");
			host.fallbackIds.clear();
			engine.UpdateVectorEngine(OneConsumer(kStarter), facts, host);
			Assert::AreEqual<size_t>(0, host.fallbackIds.size(), L"released once");
		}

		// WAIVER-T1-01: the fourth Release is the reason the counts above went 3 -> 4. An engaged
		// "vector producer" entry must not outlive vector_demand: the real UpdateVectorEngine path releases it.
		TEST_METHOD(DemandOffReleasesAnEngagedVectorProducerEntry)
		{
			VectorEngine engine;
			FakeHost host;
			VectorEngine::UpdateFacts facts;
			facts.vectorDemandSetting = true;
			engine.UpdateVectorEngine(OneConsumer(kStarter), facts, host);   // a line is logged
			host.SyncFallback(FallbackCatalog::VectorProducer(true, true, 2, "no device"));   // the entry engages
			Assert::IsTrue(host.fallbackEngaged.back(), L"engaged");
			facts.vectorDemandSetting = false;
			engine.UpdateVectorEngine(OneConsumer(kStarter), facts, host);
			int last = -1;
			for (size_t i = 0; i < host.fallbackIds.size(); ++i)
				if (host.fallbackIds[i] == "vector producer")
					last = static_cast<int>(i);
			Assert::IsTrue(last >= 0);
			Assert::IsFalse(host.fallbackEngaged[static_cast<size_t>(last)], L"released with vector_demand off");
		}

		TEST_METHOD(GlobalPairMissIsSustainedOnlyAfter24InARowAndNeedsAServedConsumer)
		{
			VectorEngine engine;
			// CFA-2: the statistics consumer is served while the producer runs (here for the synthesis demand).
			engine.vectorDemand = VectorDemand::DecideForHost(Running(OneConsumer(VectorDemand::Consumer::SourceMonitorPan)));
			for (int i = 0; i < 23; ++i)
				engine.NoteGlobalPair(false);
			Assert::IsFalse(engine.vectorGlobalMissSustained);
			engine.NoteGlobalPair(false);
			Assert::IsTrue(engine.vectorGlobalMissSustained);
			for (int i = 0; i < 23; ++i)
				engine.NoteGlobalPair(true);
			Assert::IsTrue(engine.vectorGlobalMissSustained, L"23 hits do not release it");
			engine.NoteGlobalPair(true);
			Assert::IsFalse(engine.vectorGlobalMissSustained);
			engine.vectorDemand = VectorDemand::DecideForHost(OneConsumer(kStarter));
			for (int i = 0; i < 30; ++i)
				engine.NoteGlobalPair(false);
			Assert::IsFalse(engine.vectorGlobalMissSustained, L"no statistics consumer served: counters stay clear");
			Assert::AreEqual(0u, engine.vectorGlobalMisses);
		}

		TEST_METHOD(EngineSizeHalvesTheSearchInput)
		{
			int w = 0, h = 0, halvings = 0;
			VectorEngine::SizeFor(true, 3840, 2160, w, h, halvings);
			Assert::IsTrue(halvings >= 0 && halvings <= 4);
			// (width+1)/2, then (x+1)/2 per halving: derived, not hard-coded
			int ew = (3840 + 1) / 2, eh = (2160 + 1) / 2;
			for (int i = 0; i < halvings; ++i) { ew = (ew + 1) / 2; eh = (eh + 1) / 2; }
			Assert::AreEqual(ew, w);
			Assert::AreEqual(eh, h);
			Assert::AreEqual(1, halvings, L"2160 lines with low-res on: one halving");
			Assert::AreEqual(960, w);
			Assert::AreEqual(540, h);
			int w2 = 0, h2 = 0, halvings2 = 0;
			VectorEngine::SizeFor(false, 3840, 2160, w2, h2, halvings2);
			Assert::IsTrue(halvings2 <= halvings, L"low-res off never halves more");
		}

		TEST_METHOD(ServeStatisticsWithoutARunningProducerDoesNothing)
		{
			VectorEngine engine;
			FakeHost host;
			// CFA-2: served (the synthesis demand runs the producer) but no producer running here.
			engine.vectorDemand = VectorDemand::DecideForHost(Running(OneConsumer(VectorDemand::Consumer::SourceMonitorPan)));
			VectorEngine::ServeFacts serve;
			engine.ServeStatistics(10, 11, 1920, 1080, serve, host);
			Assert::AreEqual(0, host.monitorMotions);
			Assert::AreEqual(0, host.intentVectors);
			Assert::AreEqual<unsigned long long>(0, engine.motionAheadMisses, L"no producer: not even a miss is counted");
			// Batch B fold (WAIVER-B1-ENGINE-06): the served-sequence member is vectorStatsSequence (was vectorBackwardSequence; the
			// backward leg it was named after is retired, the forward statistics service used it too).
			Assert::AreEqual<uint64_t>(0, engine.vectorStatsSequence, L"the sequence is not consumed");
		}

		TEST_METHOD(ShadowCheckCountsOnlyWhileTheDeliverySlotRuns)
		{
			VectorEngine engine;
			engine.MotionShadowCheck(false, 5, 6, true);
			Assert::AreEqual<unsigned long long>(0, engine.motionShadowChecks);
			engine.MotionShadowCheck(true, 5, 6, false);   // nothing published: the segment says no, the host says no
			Assert::AreEqual<unsigned long long>(1, engine.motionShadowChecks);
			Assert::AreEqual<unsigned long long>(0, engine.motionShadowMismatches);
			engine.MotionShadowCheck(true, 5, 6, true);    // the host says live, the segment has nothing: a mismatch
			Assert::AreEqual<unsigned long long>(1, engine.motionShadowMismatches);
		}

		// The reservations (doc 72 item 7): both are absent placeholders until the camera + motion lead implements them.
		TEST_METHOD(TheReservedRefinementAndLongPairEntryPointsAnswerAbsent)
		{
			struct Absent : IVectorEngine
			{
				uint64_t LatestVerifiedFieldSeq() const override { return 0; }
				uint64_t FieldEra() const override { return 0; }
				bool FieldOf(uint64_t, VerifiedField&) const override { return false; }
				float FieldScale() const override { return 1.0f; }
				bool GlobalFromEngine() const override { return false; }
				bool EngineGlobal(uint64_t, GlobalVec&) const override { return false; }
				bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
				bool FlowIsCpuResident() const override { return false; }
				bool FlowOf(uint64_t, FlowView&) const override { return false; }
				void SetPreEstimateHook(IPreEstimateHook*) override {}
			} engine;
			VerifiedField field;
			Assert::IsFalse(engine.RefinedFieldAvailable());
			Assert::IsFalse(engine.RefinedFieldOf(7, field));
			uint64_t ticket = 99;
			HintField hint;
			Assert::IsTrue(engine.SubmitLongPair(nullptr, nullptr, &hint, 3, 9, ticket) == LongPairResult::Unavailable);
			Assert::AreEqual<uint64_t>(0, ticket, L"no ticket is issued for an absent service");
			Assert::IsFalse(engine.PollLongPair(0, field));
			engine.CancelLongPair(0);   // a no-op, never a fault
			Assert::IsTrue(std::string(kLongPairFallbackText).find("matcher") != std::string::npos,
				L"the fallback wording names the matcher");
			Assert::AreEqual(std::string("refined_field"), std::string(kRefinedFieldProduct));
		}

		// W2-C1 MUST 1: the first refresh seeds the epoch; it opens no resync window.
		TEST_METHOD(TheFirstRefreshIsNoResync)
		{
			VectorEngine engine;
			FakeHost host;
			VectorEngine::UpdateFacts facts;
			facts.vectorDemandSetting = true;
			engine.UpdateVectorEngine(OneConsumer(kStarter), facts, host);
			Assert::IsFalse(engine.State().Has(VectorDemand::MotionEngineReason::Resync), L"first refresh: no resync");
			engine.UpdateVectorEngine(OneConsumer(kStarter), facts, host);
			Assert::IsFalse(engine.State().Has(VectorDemand::MotionEngineReason::Resync), L"same epoch: no resync");
		}

		// W2-C1 MUST 5: an invalidation (a new epoch) opens the resync window (1 s); the engine is degraded meanwhile.
		TEST_METHOD(AnInvalidationOpensTheResyncWindow)
		{
			VectorEngine engine;
			FakeHost host;
			VectorEngine::UpdateFacts facts;
			facts.vectorDemandSetting = true;
			const VectorDemand::Input in = OneConsumer(kStarter);
			engine.UpdateVectorEngine(in, facts, host);
			engine.motionValidity.Invalidate(MotionValidity::Cause::Resync);
			engine.UpdateVectorEngine(in, facts, host);
			const VectorDemand::MotionEngineStatus st = engine.State();
			Assert::IsTrue(st.Has(VectorDemand::MotionEngineReason::Resync), L"the new epoch: resync");
			Assert::IsTrue(st.state == VectorDemand::MotionEngineState::Degraded, L"degraded, not off");
			Assert::IsTrue(engine.motionStatusEpochAtMs != 0, L"the window start is recorded");
			engine.motionStatusEpochAtMs = GetTickCount64() - 1001;   // the window's clock: 1 s later (no sleep)
			engine.UpdateVectorEngine(in, facts, host);
			Assert::IsFalse(engine.State().Has(VectorDemand::MotionEngineReason::Resync), L"the window closed after 1 s");
		}

		// W2-C1 MUST 5: the VRAM release is a hard off, fed each decision (NoteVramRelease).
		TEST_METHOD(TheVramReleaseTurnsTheEngineOff)
		{
			VectorEngine engine;
			FakeHost host;
			VectorEngine::UpdateFacts facts;
			facts.vectorDemandSetting = true;
			const VectorDemand::Input in = OneConsumer(kStarter);
			engine.NoteVramRelease(true);
			engine.UpdateVectorEngine(in, facts, host);
			VectorDemand::MotionEngineStatus st = engine.State();
			Assert::IsTrue(st.state == VectorDemand::MotionEngineState::Off && st.Has(VectorDemand::MotionEngineReason::VramRelease));
			Assert::IsTrue(host.fallbackEngaged.back(), L"the motion engine entry names the release");
			engine.NoteVramRelease(false);
			engine.UpdateVectorEngine(in, facts, host);
			st = engine.State();
			Assert::IsFalse(st.Has(VectorDemand::MotionEngineReason::VramRelease), L"released latch cleared the next decision");
		}

		// W2-C1 MUST 5: the camera fit reads only the optical-flow seed: with optical flow off it does not start the engine.
		TEST_METHOD(TheCameraFitDoesNotStartTheEngineWithOpticalFlowOff)
		{
			VectorEngine engine;
			FakeHost host;
			VectorEngine::UpdateFacts facts;
			facts.vectorDemandSetting = true;
			facts.opticalFlow = false;
			VectorDemand::Input none;
			none.enabled = true;
			none.slotsRun = true;
			none.queueAheadCapacity = 4;
			engine.SetCameraFitWanted(true);
			engine.UpdateVectorEngine(none, facts, host);
			Assert::IsTrue(engine.vectorDemand.mode == VectorDemand::Mode::Off, L"gated: idle");
			Assert::IsFalse(engine.vectorDemand.Serves(VectorDemand::Consumer::CameraFit));
			Assert::IsTrue((engine.State().affected & (1u << static_cast<int>(VectorDemand::Consumer::CameraFit))) != 0, L"the camera fit is named affected");
			// Batch B review M2: the gated camera fit alone names the gate's cause (never a blank "motion engine off: ;" reason).
			Assert::IsTrue(engine.State().state == VectorDemand::MotionEngineState::Off, L"gated alone: off");
			Assert::IsTrue(engine.State().reason == VectorDemand::MotionEngineReason::OpticalFlowOff, L"gated alone: optical flow off is the reason");
			Assert::AreEqual(1u << static_cast<int>(VectorDemand::MotionEngineReason::OpticalFlowOff), engine.State().reasons);
			Assert::AreEqual(std::string("motion engine"), host.fallbackIds[4]);
			Assert::IsTrue(host.fallbackEngaged[4], L"gated alone: the motion engine entry is engaged");
			Assert::AreEqual(std::string("motion engine off: optical flow is off (the matcher runs alone); camera fit take their non-motion path"),
				FallbackCatalog::MotionEngine(engine.State()).reason, L"the entry names the gate's cause and the camera fit");
			facts.opticalFlow = true;
			engine.UpdateVectorEngine(none, facts, host);
			Assert::IsTrue(engine.vectorDemand.Serves(VectorDemand::Consumer::CameraFit), L"optical flow on: the camera fit starts it");
			Assert::IsFalse(engine.motionCameraGated, L"no longer gated (still affected while the producer has not started: degraded)");
		}

		TEST_METHOD(TheAtomicEngagedFlagKeepsTheOldValues)
		{
			VectorEngine engine;
			Assert::IsFalse(engine.motionAheadEngaged);
			engine.motionAheadEngaged = true;
			Assert::IsTrue(engine.motionAheadEngaged);
			engine.motionAheadEngaged = false;
			Assert::IsFalse(engine.motionAheadEngaged);
		}

		// W1-C4: estimate OFF (the ServeStatistics feed): the one sample + Feed with the demand's Serves gates makes the
		// byte-identical SetMotion / intent call sequence of the old feed, for every gate and intent combination.
		TEST_METHOD(OneFeedMatchesTheStatisticsFeedCallSequence)
		{
			size_t cases = 0, monitorCalls = 0, intentCalls = 0;
			ForEachPairInput([&](uint64_t from, uint64_t to, const float* global, int halvings, int pictureHeight)
			{
				for (int gates = 0; gates < 4; ++gates)
					for (int active = 0; active < 2; ++active)
					{
						const bool servesMonitor = (gates & 1) != 0, servesIntent = (gates & 2) != 0;
						RecordingHost before, after;
						before.intentActive = after.intentActive = active != 0;
						BeforeServeStatistics(from, to, global, halvings, pictureHeight, servesMonitor, servesIntent, before);
						MotionRecord::Feed(MotionRecord::SampleOf(from, to, global, halvings, pictureHeight), servesMonitor,
							servesIntent, after);
						Assert::IsTrue(before.calls == after.calls, L"estimate off: the call sequence is unchanged");
						++cases;
						for (const std::string& c : after.calls)
						{
							if (c.compare(0, 8, "monitor ") == 0) ++monitorCalls;
							if (c.compare(0, 7, "intent ") == 0) ++intentCalls;
						}
					}
			});
			// GEM VE-GLOBAL MUST-10: usable needs w > 0.5 too, so a count of calls against cases is no coverage measure; each consumer is counted.
			Assert::IsTrue(cases > 0 && monitorCalls > 0 && intentCalls > 0, L"the grid made calls (monitor and intent both seen)");
		}

		// W1-C4: estimate ON (the render-time estimate feed): the one sample + Feed with gates true / true makes the
		// byte-identical call sequence of the old two-sample ungated feed, including no pair (no call at all).
		TEST_METHOD(OneFeedMatchesTheEstimateFeedCallSequence)
		{
			size_t monitorCalls = 0, intentCalls = 0;
			ForEachPairInput([&](uint64_t from, uint64_t to, const float* global, int halvings, int pictureHeight)
			{
				for (int active = 0; active < 2; ++active)
				{
					RecordingHost before, after;
					before.intentActive = after.intentActive = active != 0;
					BeforeEstimate(from, to, global, halvings, pictureHeight, before);
					MotionRecord::Feed(MotionRecord::SampleOf(from, to, global, halvings, pictureHeight), true, true, after);
					Assert::IsTrue(before.calls == after.calls, L"estimate on: the call sequence is unchanged");
					for (const std::string& c : after.calls)
					{
						if (c.compare(0, 8, "monitor ") == 0) ++monitorCalls;
						if (c.compare(0, 7, "intent ") == 0) ++intentCalls;
					}
				}
			});
			Assert::IsTrue(monitorCalls > 0 && intentCalls > 0, L"both consumers were fed on the grid");
			for (int active = 0; active < 2; ++active)
			{
				RecordingHost before, after;
				before.intentActive = after.intentActive = active != 0;
				BeforeEstimate(10, 11, nullptr, 1, 1080, before);
				MotionRecord::Feed(MotionRecord::SampleOf(10, 11, nullptr, 1, 1080), true, true, after);
				Assert::IsTrue(before.calls == after.calls && after.calls.empty(), L"no engine pair: no call, as before");
			}
		}

		// W1-C4: the record's motion group from the pair's one sample equals the old SummaryOf, field for field.
		TEST_METHOD(RecordFromTheOneSampleMatchesTheOldSummary)
		{
			ForEachPairInput([&](uint64_t from, uint64_t to, const float* global, int halvings, int pictureHeight)
			{
				for (int valid = 0; valid < 2; ++valid)
				{
					const FrameAnalysis::MotionSummary a = BeforeSummary(valid != 0, from, to, global, halvings);
					const FrameAnalysis::MotionSummary b = MotionRecord::SummaryOf(valid != 0,
						MotionRecord::SampleOf(from, to, global, halvings, pictureHeight));
					const FrameAnalysis::MotionSummary c = MotionRecord::SummaryOf(valid != 0, from, to, global, halvings);
					Assert::IsTrue(a.vectorsValid == b.vectorsValid && a.pairFrom == b.pairFrom && a.globalX == b.globalX &&
						a.globalY == b.globalY && a.source == b.source && a.magnitudeP50 == b.magnitudeP50 &&
						a.magnitudeP95 == b.magnitudeP95, L"the sample's record equals the old record");
					Assert::IsTrue(c.vectorsValid == a.vectorsValid && c.globalX == a.globalX && c.globalY == a.globalY &&
						c.pairFrom == a.pairFrom && c.source == a.source, L"the old entry point is unchanged");
				}
			});
			const FrameAnalysis::MotionSummary none = MotionRecord::SummaryOf(true, MotionRecord::SampleOf(10, 11, nullptr, 1, 0));
			Assert::IsFalse(none.vectorsValid, L"no engine pair: absent");
		}

		// W1-C4 audit MUST 1: the render-time estimate samples the engine global ONCE per pair (the record and the feed read that
		// one sample); the engine's CPU record equals the old two-sample record, and with the demand not deciding (vector_demand
		// off) the feed's call sequence equals the old ungated estimate feed.
		TEST_METHOD(TheEstimatePathSamplesEachPairOnce)
		{
			VectorDemand::Decision off;   // vector_demand off: Reason::Disabled, served 0
			Assert::IsTrue(off.reason == VectorDemand::Reason::Disabled, L"premise: the default decision is the demand off");
			size_t pairs = 0;
			ForEachPairInput([&](uint64_t from, uint64_t to, const float* global, int halvings, int pictureHeight)
			{
				for (int active = 0; active < 2; ++active)
				{
					VectorEngine oldEngine, newEngine;
					RecordingHost before, after;
					before.intentActive = after.intentActive = active != 0;
					oldEngine.NoteEngineGlobal(from, to, global, halvings);
					BeforeEstimate(from, to, global, halvings, pictureHeight, before);
					const uint64_t samplesBefore = MotionRecord::SamplesTaken().load();
					MotionRecord::EstimatePair(newEngine, off, from, to, global, halvings, pictureHeight, after);
					Assert::AreEqual<uint64_t>(1, MotionRecord::SamplesTaken().load() - samplesBefore, L"one sample per pair");
					Assert::IsTrue(before.calls == after.calls, L"demand off: the old ungated estimate feed, call for call");
					GlobalVec a, b;
					const bool oldServed = oldEngine.EngineGlobal(to, a), newServed = newEngine.EngineGlobal(to, b);
					Assert::IsTrue(oldServed == newServed && a.valid == b.valid && a.x == b.x && a.y == b.y,
						L"the engine's CPU record equals the old record");
					++pairs;
				}
			});
			Assert::IsTrue(pairs > 0, L"the grid ran");
			VectorEngine engine;
			RecordingHost host;
			host.intentActive = true;
			const uint64_t samplesBefore = MotionRecord::SamplesTaken().load();
			MotionRecord::EstimatePair(engine, off, 10, 11, nullptr, 1, 1080, host);
			Assert::AreEqual<uint64_t>(0, MotionRecord::SamplesTaken().load() - samplesBefore, L"no engine pair: nothing sampled");
			Assert::IsTrue(host.calls.empty(), L"no engine pair: no call, as before");
			GlobalVec none;
			Assert::IsFalse(engine.EngineGlobal(11, none), L"no engine pair: the record says so");
		}

		// W1-C4 audit MUST 2 (WAIVER-C4-01): while the demand decides, the render-time estimate's feed is gated by its Serves,
		// exactly as the statistics feed: for each served combination the sequence equals the old statistics feed with those gates;
		// serving both (source_resolution auto, intent active, a running producer: CFA-2) equals the old ungated estimate feed call for call.
		TEST_METHOD(TheEstimateFeedFollowsTheDemandWhileItDecides)
		{
			using C = VectorDemand::Consumer;
			size_t differing = 0;
			ForEachPairInput([&](uint64_t from, uint64_t to, const float* global, int halvings, int pictureHeight)
			{
				for (int gates = 0; gates < 4; ++gates)
					for (int active = 0; active < 2; ++active)
					{
						const bool servesMonitor = (gates & 1) != 0, servesIntent = (gates & 2) != 0;
						VectorDemand::Decision on;
						on.reason = VectorDemand::Reason::Forward;
						on.served = (servesMonitor ? 1u << static_cast<int>(C::SourceMonitorPan) : 0u) |
							(servesIntent ? 1u << static_cast<int>(C::MotionIntent) : 0u);
						VectorEngine engine;
						RecordingHost gated, statistics, ungated;
						gated.intentActive = statistics.intentActive = ungated.intentActive = active != 0;
						MotionRecord::EstimatePair(engine, on, from, to, global, halvings, pictureHeight, gated);
						BeforeServeStatistics(from, to, global, halvings, pictureHeight, servesMonitor, servesIntent, statistics);
						BeforeEstimate(from, to, global, halvings, pictureHeight, ungated);
						Assert::IsTrue(gated.calls == statistics.calls, L"demand on: the statistics feed's gates and sequence");
						if (servesMonitor && servesIntent)
							Assert::IsTrue(gated.calls == ungated.calls, L"both served: the old estimate feed, call for call");
						else if (gated.calls != ungated.calls)
							++differing;
					}
			});
			Assert::IsTrue(differing > 0, L"a consumer the demand does not serve is no longer fed on the estimate path");
			// The real decision with both consumers wanted and the producer running (vector_demand on, source_resolution auto, the de-judder) serves both.
			// CFA-2 (OD:1176): the source monitor and intent are reuse-only; served while the de-judder's synthesis demand runs the
			// producer (the default configuration without a vector user leaves both idle: VectorDemandStartersTests).
			VectorDemand::Input in = Running(OneConsumer(C::SourceMonitorPan));
			in.wants[static_cast<int>(C::MotionIntent)] = true;
			in.wants[static_cast<int>(C::DejudderExtras)] = true;
			const VectorDemand::Decision decided = VectorDemand::DecideForHost(in);
			Assert::IsTrue(MotionRecord::EstimateGate(decided, C::SourceMonitorPan) && MotionRecord::EstimateGate(decided, C::MotionIntent),
				L"producer running: both gates open, the estimate feed is unchanged");
			VectorDemand::Input interlaced = in;
			interlaced.interlaced = true;
			const VectorDemand::Decision unserved = VectorDemand::DecideForHost(interlaced);
			Assert::IsFalse(MotionRecord::EstimateGate(unserved, C::SourceMonitorPan) || MotionRecord::EstimateGate(unserved, C::MotionIntent),
				L"interlaced: the demand serves neither, the estimate path feeds neither");
			VectorDemand::Input disabled = in;
			disabled.enabled = false;
			const VectorDemand::Decision legacy = VectorDemand::DecideForHost(disabled);
			Assert::IsTrue(MotionRecord::EstimateGate(legacy, C::SourceMonitorPan) && MotionRecord::EstimateGate(legacy, C::MotionIntent),
				L"vector_demand off: the legacy ungated feed");
		}

		// ForwardShallow backward-pair serve counter: zero-gated in ProducerStatusSegment() and recorded in
		// DiagnosticHistory ("vector-shallow-back") once per increase in the 5-s stats block.
		TEST_METHOD(ForwardShallowBackwardPairsAreVisibleAndZeroGated)
		{
			Assert::IsTrue(std::strlen("vector-shallow-back") < sizeof(DiagnosticHistory::EventRecord().name),
				L"the DiagnosticHistory event name fits EventRecord::name[24]");
			auto decisionsWritten = []() -> uint64_t {
				DiagnosticHistory::RingCounters c;
				DiagnosticHistory::Global().decisions.Snapshot(&c, 1);
				return c.written;
			};
			auto shallowBackRecordsSince = [](uint64_t from) {
				std::vector<DiagnosticHistory::EventRecord> out;
				for (const auto& e : DiagnosticHistory::Global().decisions.Snapshot())
					if (e.index >= from && std::strcmp(e.record.name, "vector-shallow-back") == 0)
						out.push_back(e.record);
				return out;
			};

			VectorEngine engine;
			FakeHost host;
			VectorEngine::UpdateFacts facts;
			facts.vectorDemandSetting = true;
			const VectorDemand::Input in = OneConsumer(kStarter);
			auto update = [&]() { engine.vectorStatsTick = 0; engine.UpdateVectorEngine(in, facts, host); };

			const uint64_t from = decisionsWritten();
			Assert::AreEqual(0ull, engine.ShallowBackwardPairs());
			Assert::AreEqual(std::string(), engine.ProducerStatusSegment(), L"zero-gated: empty when count == 0");

			update();
			Assert::IsTrue(engine.vectorDemand.mode != VectorDemand::Mode::Off, L"the 5-s block runs only while the engine is on");
			Assert::AreEqual<size_t>(0, shallowBackRecordsSince(from).size(), L"count == 0 emits no DiagnosticHistory record");

			engine.vectorShallowBackwardPairs.fetch_add(3, std::memory_order_relaxed);
			Assert::AreEqual(3ull, engine.ShallowBackwardPairs());
			Assert::AreEqual(std::string("ForwardShallow backward pairs served 3"), engine.ProducerStatusSegment(),
				L"ProducerStatusSegment reports the non-zero count");

			update();
			auto recs = shallowBackRecordsSince(from);
			Assert::AreEqual<size_t>(1, recs.size(), L"first increase records vector-shallow-back once");
			Assert::AreEqual(std::string("vector-shallow-back"), std::string(recs[0].name));
			Assert::AreEqual(std::string("ForwardShallow backward pairs served 3"), std::string(recs[0].detail));
			Assert::AreEqual(int64_t(3), recs[0].a);

			// Unchanged count must not emit a duplicate record.
			update();
			update();
			Assert::AreEqual<size_t>(1, shallowBackRecordsSince(from).size(), L"unchanged count is not duplicated");

			// A further increase emits a new record with the updated total.
			engine.vectorShallowBackwardPairs.fetch_add(2, std::memory_order_relaxed);
			Assert::AreEqual(5ull, engine.ShallowBackwardPairs());
			Assert::AreEqual(std::string("ForwardShallow backward pairs served 5"), engine.ProducerStatusSegment());
			update();
			recs = shallowBackRecordsSince(from);
			Assert::AreEqual<size_t>(2, recs.size(), L"second increase records vector-shallow-back once more");
			Assert::AreEqual(std::string("ForwardShallow backward pairs served 5"), std::string(recs[1].detail));
			Assert::AreEqual(int64_t(5), recs[1].a);
		}

		// FIX2-D9: drive VectorEngine::ServeStatistics end-to-end through the real (N-1, N) ForwardShallow
		// substitution path (zero direct atomic writes), with negative controls proving:
		//  1) Forward (N, N+1) present wins without unnecessary substitution;
		//  2) Normal non-shallow queue (reason != ForwardShallow) NEVER substitutes (N-1, N);
		//  3) Discontinuity / epoch invalidation blocks (N-1, N) substitution even under ForwardShallow.
		TEST_METHOD(ServeStatisticsForwardShallowSubstitutesIncomingPair)
		{
			VectorEngine engine;
			FakeHost host;
			engine.motionProducer = std::make_shared<MotionAhead::Producer>();
			engine.motionProducer->SetSlot(engine.p2Slot);
			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			Assert::IsTrue(engine.motionProducer->StartForTest(seam), L"CPU test producer started");
			struct ProducerStopGuard {
				MotionAhead::Producer& p;
				~ProducerStopGuard() { p.Stop(); }
			} stopGuard{ *engine.motionProducer };

			const uint64_t gen = engine.motionValidity.StreamGeneration();
			engine.p2Slot->SetGeneration(gen);

			auto publishPair = [&](uint64_t from, uint64_t to, float gx, float gy) {
				auto flow = std::make_shared<MotionAhead::Flow>();
				flow->halfW = 960;
				flow->halfH = 540;
				flow->global[0][0] = gx;
				flow->global[0][1] = gy;
				flow->global[0][2] = 0.0f;
				flow->global[0][3] = 1.0f;
				flow->globalSet = true;
				Assert::IsTrue(engine.p2Slot->Publish(from, to, engine.motionValidity.StreamGeneration(), flow));
			};
			auto makeDemand = [&](bool lowLatency, int aheadCap) {
				VectorDemand::Input in = Running(OneConsumer(VectorDemand::Consumer::SourceMonitorPan));   // CFA-2: served while the producer runs
				in.lowLatency = lowLatency;
				in.queueAheadCapacity = aheadCap;
				return VectorDemand::DecideForHost(in);
			};

			VectorEngine::ServeFacts serve;
			serve.pictureHeight = 1080;

			// 1. Protected path: ForwardShallow naturally substitutes incoming pair (9, 10) when (10, 11) is absent.
			engine.vectorDemand = makeDemand(/*lowLatency=*/true, /*aheadCap=*/1);
			Assert::IsTrue(engine.vectorDemand.mode == VectorDemand::Mode::Forward
				&& engine.vectorDemand.reason == VectorDemand::Reason::ForwardShallow
				&& !engine.vectorDemand.estimate,
				L"premise: low-latency depth-1 queue selects ForwardShallow statistics mode");
			engine.motionValidity.NoteKept(9, MotionValidity::Cause::DriftDrop);
			engine.motionValidity.NoteKept(10, MotionValidity::Cause::DriftDrop);
			publishPair(9, 10, 16.0f, -8.0f);   // do NOT publish (10, 11)
			engine.ServeStatistics(10, 11, 1920, 1080, serve, host);
			Assert::AreEqual(1ull, engine.ShallowBackwardPairs(), L"ServeStatistics incremented vectorShallowBackwardPairs naturally");
			Assert::AreEqual(1ull, engine.motionAheadHits);
			Assert::AreEqual(1ull, engine.vectorPairs);
			Assert::AreEqual(0ull, engine.motionAheadMisses);
			Assert::AreEqual(1, host.monitorMotions, L"SourceMonitorPan received real motion statistics from (9, 10)");
			Assert::AreEqual(std::string("ForwardShallow backward pairs served 1"), engine.ProducerStatusSegment());

			// 2. Forward (N, N+1) present wins: no unnecessary backward-pair substitution.
			engine.motionValidity.NoteKept(11, MotionValidity::Cause::DriftDrop);
			publishPair(10, 11, 8.0f, 0.0f);
			publishPair(11, 12, 12.0f, 0.0f);
			engine.ServeStatistics(11, 12, 1920, 1080, serve, host);
			Assert::AreEqual(1ull, engine.ShallowBackwardPairs(), L"forward (11, 12) wins without incrementing shallow backward");
			Assert::AreEqual(2ull, engine.motionAheadHits);
			Assert::AreEqual(2, host.monitorMotions);

			// 3. In-Test Negative Control: Normal non-shallow queue (reason != ForwardShallow) NEVER substitutes (N-1, N).
			engine.vectorDemand = makeDemand(/*lowLatency=*/false, /*aheadCap=*/4);
			Assert::IsTrue(engine.vectorDemand.mode == VectorDemand::Mode::Forward
				&& engine.vectorDemand.reason != VectorDemand::Reason::ForwardShallow,
				L"negative control premise: normal queue is not ForwardShallow");
			engine.motionValidity.NoteKept(12, MotionValidity::Cause::DriftDrop);
			engine.motionValidity.NoteKept(13, MotionValidity::Cause::DriftDrop);
			publishPair(12, 13, 8.0f, 0.0f);   // do NOT publish (13, 14)
			engine.ServeStatistics(13, 14, 1920, 1080, serve, host);
			Assert::AreEqual(1ull, engine.ShallowBackwardPairs(),
				L"negative control: normal non-shallow mode MUST NOT trigger backward-pair substitution");
			Assert::AreEqual(1ull, engine.motionAheadMisses);
			Assert::AreEqual(2, host.monitorMotions);

			// 4. Discontinuity / epoch guard blocks (N-1, N) substitution even under ForwardShallow.
			engine.vectorDemand = makeDemand(/*lowLatency=*/true, /*aheadCap=*/1);
			engine.motionValidity.NoteKept(14, MotionValidity::Cause::DriftDrop);
			publishPair(14, 15, 8.0f, 0.0f);
			engine.motionValidity.Invalidate(MotionValidity::Cause::Gap);   // Epoch() moves past EpochOfLastKept()
			engine.ServeStatistics(15, 16, 1920, 1080, serve, host);
			Assert::AreEqual(1ull, engine.ShallowBackwardPairs(),
				L"epoch invalidation MUST block ForwardShallow (14, 15) substitution");
			Assert::AreEqual(2ull, engine.motionAheadMisses);
			Assert::AreEqual(2, host.monitorMotions);
		}
	};

	TEST_CLASS(EstimateStateContractAuditTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveBwdReturnsNullptrToPreserveVerifiedFieldContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveBwdReturnsNullptrToPreserveVerifiedFieldContract)
		{
			VpMotion::VectorEngine engine;
			VpMotion::EstimateState<int> st(engine);
			Assert::IsNull(st.LiveBwd());
			st.dejudderLiveFieldFrom = 42;
			Assert::IsNull(st.LiveBwd(), L"unverified half-res backward search texture must never masquerade as VerifiedField::bwd");
		}
	};
}
