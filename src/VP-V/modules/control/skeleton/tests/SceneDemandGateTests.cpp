// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// CFA-1 review R8 (tests): the two raise gates as pure functions (CF-A integrator approval 2026-12-05; the call sites,
// segments/EntrancePlanner.inl and DejudderPolicyRunner.inl, need the renderer's ImplState and are not reachable on the CPU).
//   R8-M1: SourceResolutionMonitor::LatchUsesU7(selection): the source-resolution latch can use U7 only on "auto".
//   R8-M2: VpMotion::MotionCutVetoWanted(...): the motion cut veto raise is held while the matcher estimates (optical flow off
//          included), in games low latency (queue ahead >= 1), and NEVER in competitive low latency (queue ahead 0).
// Old behaviour that fails:
//   - base 08b3520a4 and blue 500b9999a: neither function exists (compile failure = the missing contract).
//   - in behaviour, blue v1 (before 500b9999a) raised for the SRM whenever the monitor ran (any selection) and had no motion raise
//     with optical flow off; 500b9999a's rule (producer || estimate || synthesisOnly || outcome == PairCheck) holds the raise in
//     competitive mode when the only want is a synthesis one, because VectorDemand::DecideForHost returns synthesisOnly BEFORE its
//     competitive check (TheCompetitiveDejudderOnlyCaseIsNeverWanted fails on that rule).
// The decisions are the real ones: every Decision below comes from VpMotion::VectorEngine::UpdateVectorEngine (and PlanProducer
// before it, in the renderer's order), never a hand-built struct. Bars: booleans only, nothing fitted.
//
// Contract (blue 93a587869, R8-M4): MotionCutVetoWanted(const VectorDemand::Decision&, bool policyEngaged, bool lowLatency,
// int queueAheadCapacity) in DejudderPolicyRunner.h. policyEngaged is the call site's fact (DejudderPolicyRunner.inl): the de-judder is
// held and DejudderPolicy::CanEngageOrAcquiring(reason, pulldownAcquiring). The tests give each frame its policy REASON and derive the bool
// the same way (PolicyEngaged, a held de-judder, no pulldown being acquired). Only MotionCutVetoWantedFor calls the gate.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/motion/consumers/DejudderPolicyRunner.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>

#include <atomic>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SceneDemandGateTestsNs
{
	struct QuietEngineHost : VpMotion::IVectorEngineHost
	{
		void SyncFallback(const FallbackCatalog::Decision&) override {}
		void PublishStatus(bool) override {}
		bool DitherVectorsSupported() const override { return false; }
		void NoteSourceMonitorMotion(double, uint64_t) override {}
		bool IntentActive() const override { return false; }
		void NoteIntentVectors(const IntentInterpreter::VectorSample&) override {}
	};

	// One frame's facts as the renderer hands them to the engine (EngineAbsentPipelineTests' order).
	struct EngineFrame
	{
		bool opticalFlow = true;
		bool lowLatency = false;
		int queueAheadCapacity = 4;
		bool dejudderEstimating = false;
		bool wantGrainMap = false;     // a source-field consumer: the matcher estimates for it while no pairs are expected
		bool wantDejudder = false;     // the de-judder's synthesis want (MotionHostHelpers: dejudder_strength > 0)
	};

	VectorDemand::Input InputOf(const EngineFrame& f)
	{
		VectorDemand::Input in;
		in.enabled = true;
		in.slotsRun = true;
		in.lowLatency = f.lowLatency;
		in.queueAheadCapacity = f.queueAheadCapacity;
		in.pairsExpected = f.opticalFlow;
		in.pairsDeliberatelyOff = !f.opticalFlow;
		// CFA-2: GrainMap is ReuseOnly (never starts the engine); ResidualStabilise is a real SourceField starter.
		in.wants[static_cast<int>(VectorDemand::Consumer::ResidualStabilise)] = f.wantGrainMap;
		in.wants[static_cast<int>(VectorDemand::Consumer::DejudderExtras)] = f.wantDejudder;
		return in;
	}

	// Three frames through PlanProducer (null device: no NVOF producer can start on the CPU) and UpdateVectorEngine; returns the
	// engine's decision for the last one.
	VectorDemand::Decision DecisionOf(const EngineFrame& f)
	{
		VpMotion::VectorEngine engine;
		QuietEngineHost host;
		std::atomic<bool> lowLatencyFlag{ f.lowLatency };
		std::atomic<size_t> queuedAhead{ size_t(f.queueAheadCapacity) };
		for (int i = 0; i < 3; ++i)
		{
			VpMotion::VectorEngine::ProducerInputs pin;
			pin.lowLatency = &lowLatencyFlag;
			pin.queuedFutureFrames = &queuedAhead;
			pin.opticalFlow = f.opticalFlow;
			pin.motionAheadFrames = 4;
			pin.dejudderPresent = f.dejudderEstimating;
			pin.dejudderEstimating = f.dejudderEstimating;
			pin.dejudderCanEngage = f.dejudderEstimating;
			pin.sourceHz = 23.976;
			pin.gpu = nullptr;
			engine.PlanProducer(pin);
			VpMotion::VectorEngine::UpdateFacts facts;
			facts.vectorDemandSetting = true;
			facts.opticalFlow = f.opticalFlow;
			engine.UpdateVectorEngine(InputOf(f), facts, host);
		}
		return engine.vectorDemand;
	}

	// The call site's policy fact for a held de-judder with this policy reason (no pulldown being acquired).
	bool PolicyEngaged(DejudderPolicy::Reason reason)
	{
		return DejudderPolicy::CanEngageOrAcquiring(reason, false);
	}

	// The ONE call of the contract under test.
	bool MotionCutVetoWantedFor(const VectorDemand::Decision& d, DejudderPolicy::Reason policy, const EngineFrame& f)
	{
		return VpMotion::MotionCutVetoWanted(d, PolicyEngaged(policy), f.lowLatency, f.queueAheadCapacity);
	}
}

namespace VideoProcessorTest
{
	using namespace SceneDemandGateTestsNs;
	using DejudderPolicy::Reason;

	TEST_CLASS(SceneDemandGateTests)
	{
	public:
		// R8-M1. Old behaviour: the raise followed `running` alone (any selection). Positive control: "auto" is true.
		TEST_METHOD(TheLatchUsesU7OnlyOnAuto)
		{
			Assert::IsTrue(SourceResolutionMonitor::LatchUsesU7("auto"), L"positive control: auto latches on U7's cuts");
			Assert::IsFalse(SourceResolutionMonitor::LatchUsesU7("native"), L"native never latches");
			Assert::IsFalse(SourceResolutionMonitor::LatchUsesU7("720"), L"a fixed height never latches");
			Assert::IsFalse(SourceResolutionMonitor::LatchUsesU7("1080"), L"a fixed height never latches");
			Assert::IsFalse(SourceResolutionMonitor::LatchUsesU7(""), L"an empty value is not auto");
		}

		// R8-M2: optical flow off, a source-field consumer served by the matcher (P2m: estimate with no pairs expected).
		// Old behaviour (blue v1): no raise with optical flow off. Negative control: no consumer, de-judder settled off -> not wanted.
		TEST_METHOD(TheMotionVetoIsWantedWhileTheMatcherEstimatesWithOpticalFlowOff)
		{
			EngineFrame idle;
			idle.opticalFlow = false;
			const VectorDemand::Decision none = DecisionOf(idle);
			Assert::IsFalse(none.estimate || none.producer || none.synthesisOnly, L"precondition: nothing runs");
			Assert::IsFalse(MotionCutVetoWantedFor(none, Reason::Off, idle), L"negative control: nothing estimates");

			EngineFrame f = idle;
			f.wantGrainMap = true;
			const VectorDemand::Decision d = DecisionOf(f);
			Assert::IsTrue(d.estimate, L"precondition: the matcher estimates (optical flow off)");
			Assert::IsTrue(MotionCutVetoWantedFor(d, Reason::Off, f), L"optical flow off, matcher estimating: wanted");
		}

		// R8-M2: the de-judder engaged (policy Active: its matcher estimates) with optical flow off and only its synthesis want.
		// Old behaviour (blue v1): no raise with optical flow off. Negative control: the same frames with no want at all and the
		// de-judder settled off -> not wanted.
		TEST_METHOD(TheMotionVetoIsWantedWhileTheDejudderPairsWithOpticalFlowOff)
		{
			EngineFrame idle;
			idle.opticalFlow = false;
			Assert::IsFalse(MotionCutVetoWantedFor(DecisionOf(idle), Reason::Off, idle), L"negative control");

			EngineFrame f = idle;
			f.wantDejudder = true;
			f.dejudderEstimating = true;
			const VectorDemand::Decision d = DecisionOf(f);
			Assert::IsTrue(d.synthesisOnly, L"precondition: only the de-judder wants vectors");
			Assert::IsTrue(MotionCutVetoWantedFor(d, Reason::Active, f), L"the de-judder's matcher estimates: wanted");
		}

		// R8-M2: games low latency (queue ahead 1: ForwardShallow, vectors from the frames already queued) is wanted with optical flow
		// off (matcher) and on (producer). Old behaviour (blue v1): no raise with optical flow off. Negative control: the competitive
		// test below (queue ahead 0) on the same wants.
		TEST_METHOD(TheMotionVetoIsWantedInGamesLowLatency)
		{
			EngineFrame games;
			games.lowLatency = true;
			games.queueAheadCapacity = 1;
			games.wantGrainMap = true;
			games.opticalFlow = false;
			const VectorDemand::Decision off = DecisionOf(games);
			Assert::IsTrue(off.reason == VectorDemand::Reason::ForwardShallow && off.estimate, L"precondition: games, matcher estimating");
			Assert::IsTrue(MotionCutVetoWantedFor(off, Reason::Off, games), L"games, optical flow off: wanted");
			games.opticalFlow = true;
			const VectorDemand::Decision on = DecisionOf(games);
			Assert::IsTrue(on.reason == VectorDemand::Reason::ForwardShallow && on.producer, L"precondition: games, producer decided");
			Assert::IsTrue(MotionCutVetoWantedFor(on, Reason::Off, games), L"games, optical flow on: wanted");
		}

		// R8-M2: competitive low latency (queue ahead 0, BackwardDepth0: motion-free) with a source-field want is never wanted, optical
		// flow off or on. Positive control: the games test above with the same wants.
		TEST_METHOD(TheMotionVetoIsNeverWantedInCompetitiveLowLatency)
		{
			EngineFrame competitive;
			competitive.lowLatency = true;
			competitive.queueAheadCapacity = 0;
			competitive.wantGrainMap = true;
			for (int flow = 0; flow <= 1; ++flow)
			{
				competitive.opticalFlow = flow != 0;
				const VectorDemand::Decision d = DecisionOf(competitive);
				Assert::IsTrue(d.reason == VectorDemand::Reason::BackwardDepth0, L"precondition: competitive");
				Assert::IsFalse(d.estimate || d.producer, L"precondition: motion-free");
				Assert::IsFalse(MotionCutVetoWantedFor(d, Reason::Off, competitive), L"competitive: never wanted");
			}
		}

		// R8-M2 (the hole found in 500b9999a): competitive low latency with ONLY a synthesis want. DecideForHost returns synthesisOnly
		// before its competitive check, so 500b9999a's "|| synthesisOnly" term held the raise here. The de-judder settles off in low
		// latency (DejudderPolicyRunner: the settled-off branch). Fails on 500b9999a. Negative control: the same want with queue ahead
		// 1 (games) and the de-judder pairing is wanted.
		TEST_METHOD(TheCompetitiveDejudderOnlyCaseIsNeverWanted)
		{
			EngineFrame competitive;
			competitive.lowLatency = true;
			competitive.queueAheadCapacity = 0;
			competitive.opticalFlow = false;
			competitive.wantDejudder = true;
			const VectorDemand::Decision d = DecisionOf(competitive);
			Assert::IsTrue(d.synthesisOnly, L"precondition: the decision is synthesisOnly (returned before the competitive check)");
			Assert::IsFalse(MotionCutVetoWantedFor(d, Reason::Off, competitive), L"competitive, de-judder only: not wanted");
			// Even a policy that claims to engage (the competitive check is the gate's own, never the caller's).
			Assert::IsFalse(MotionCutVetoWantedFor(d, Reason::Active, competitive), L"competitive: not wanted whatever the policy says");

			EngineFrame games = competitive;
			games.queueAheadCapacity = 1;
			games.dejudderEstimating = true;
			Assert::IsTrue(MotionCutVetoWantedFor(DecisionOf(games), Reason::Active, games),
				L"negative control: games with the de-judder pairing is wanted");
		}

		// R8-M4: no flapping on cadence repeats. With the de-judder held and only its synthesis want (optical flow off: no producer, no
		// source-field estimate), a film cadence moves the policy between Active (a new pair) and the "waiting for B" reasons on the
		// repeats (NoNextFrame / NextFrameDiffers; the decision outcome there is NoEstimate). The raise must stay wanted on EVERY
		// frame. Old behaviour (b64b91feb, the per-frame rule producer || estimate || outcome == PairCheck): wanted on the pairing
		// frames only, so the U7 raise came and went every other frame (and b64b91feb's form takes no policy fact: compile failure).
		// Negative control: the policy settles off (Off, SmoothMotion, LowLatency: CanEngage false) -> not wanted on any frame.
		TEST_METHOD(TheMotionVetoDoesNotFlapOnCadenceRepeatsWhileTheDejudderIsEngaged)
		{
			EngineFrame f;
			f.opticalFlow = false;
			f.wantDejudder = true;
			f.dejudderEstimating = true;
			const VectorDemand::Decision d = DecisionOf(f);
			Assert::IsFalse(d.producer || d.estimate, L"precondition: only the de-judder's own pairs could want the veto");
			const Reason cadence[] = { Reason::Active, Reason::NoNextFrame, Reason::Active, Reason::NextFrameDiffers,
				Reason::NoNextFrame, Reason::Active };
			for (Reason r : cadence)
				Assert::IsTrue(MotionCutVetoWantedFor(d, r, f), L"engaged de-judder: wanted on every frame, repeats included");

			const Reason settled[] = { Reason::Off, Reason::SmoothMotion, Reason::LowLatency };
			for (Reason r : settled)
				Assert::IsFalse(MotionCutVetoWantedFor(d, r, f), L"negative control: the policy settled off, not wanted");
		}
	};
}
