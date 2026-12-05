// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/motion/consumers/IntentMotionMethods.h>
#include <VP-V/modules/motion/consumers/IntentMotionStep.h>

#include <cmath>
#include <limits>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	// F-15 / PROD-BUG-6: Direct unit coverage for Vpv::IntentMotion::Configure and EaseBlackShareStep
	// across cuts, missing measurements, easeSeconds == 0 / non-finite, dt clamping, and non-finite measured values.
	TEST_CLASS(IntentMotionMethodsTests)
	{
	public:
		TEST_METHOD(ConfigureForwardsSwitchesMotionSettingsAndContentClassSource)
		{
			Vpv::MotionIntentState state;
			VpvRenderer::Fields fields;
			fields.intentContent = true;
			fields.intentMotion = true;
			fields.intentBlack = BlackIntentMode::LedProtect;
			fields.intentDisplay = true;
			fields.intentMotionPolicy = MotionIntentPolicy::EaseFast;
			fields.intentMotionMin = 0.25f;
			fields.intentMotionMinShotSeconds = 1.5f;
			fields.intentEaseSeconds = 0.8f;
			fields.dejudderMotionRolloff = true;

			// Unknown content class -> IntentSource::Off even when contentIntent observer is active.
			ContentIntent::Observer contentObs;
			contentObs.Configure(true, 1.0);
			Vpv::IntentMotion::Configure(state, fields, &contentObs, false);
			Assert::IsTrue(state.intentInterpreter->MotionStatus().enabled, L"intent_motion forwarded");
			Assert::IsTrue(state.intentInterpreter->MotionStatus().policy == MotionIntentPolicy::EaseFast, L"policy forwarded");
			Assert::IsTrue(state.intentInterpreter->Descriptor().content.source == IntentSource::Off,
				L"ContentClass::Unknown maps to IntentSource::Off");

			// Negative control: known content class (via L11 Film metadata held past holdSeconds=1.0 at 24 Hz)
			// preserves non-Off source.
			ContentIntent::LumaGrid grid;
			ContentIntent::FrameContext cctx;
			cctx.contentHz = 24.0;
			cctx.l11Present = true;
			cctx.l11ContentType = 1;   // Film
			for (uint64_t seq = 1; seq <= 30; ++seq)
				contentObs.ObserveGrid(seq, grid, cctx);
			Assert::IsTrue(contentObs.Status().content == ContentClass::Film, L"premise: observer classified L11 Film after hold");
			Vpv::IntentMotion::Configure(state, fields, &contentObs, false);
			Assert::IsTrue(state.intentInterpreter->Descriptor().content.source != IntentSource::Off,
				L"negative control: known content class preserves non-Off source");

			// intentBlack == Off disables black switch (while all other switches off makes observer idle).
			VpvRenderer::Fields allOff;
			allOff.intentContent = false;
			allOff.intentMotion = false;
			allOff.intentBlack = BlackIntentMode::Off;
			allOff.intentDisplay = false;
			allOff.ambientAdapt = false;
			Vpv::IntentMotion::Configure(state, allOff, &contentObs, false);
			Assert::IsFalse(state.intentInterpreter->MotionStatus().enabled, L"intent_motion off disables motion status");
		}

		TEST_METHOD(EaseBlackShareStepHandlesZeroEaseCutsMissingStatsDtClampAndNonFinite)
		{
			Vpv::MotionIntentState state;
			VpvRenderer::Fields fields;
			fields.intentMotion = true;
			fields.intentBlack = BlackIntentMode::LedProtect;
			Vpv::IntentMotion::Configure(state, fields, nullptr, false);

			ContentIntent::LumaGrid grid;
			IntentInterpreter::FrameContext ctx;
			ctx.contentHz = 24.0;
			state.intentInterpreter->ObserveGrid(1, grid, ctx, false);
			(void)state.intentInterpreter->AppliedMotionScale(1);
			Assert::AreEqual<uint64_t>(1ull, state.intentInterpreter->DisplayedShotStart());

			// 1. easeSeconds <= 0 and NaN return measured immediately and clear blackShareValid.
			const double nanVal = std::numeric_limits<double>::quiet_NaN();
			const double infVal = std::numeric_limits<double>::infinity();
			Assert::AreEqual(0.42, Vpv::IntentMotion::EaseBlackShareStep(state, 0.0, 0.42, true, 0.1), 1e-12);
			Assert::IsFalse(state.blackShareValid, L"easeSeconds == 0 clears blackShareValid");
			Assert::AreEqual(0.33, Vpv::IntentMotion::EaseBlackShareStep(state, -1.0, 0.33, true, 0.1), 1e-12);
			Assert::IsFalse(state.blackShareValid);
			Assert::AreEqual(0.25, Vpv::IntentMotion::EaseBlackShareStep(state, nanVal, 0.25, true, 0.1), 1e-12);
			Assert::IsFalse(state.blackShareValid);
			// Non-finite measured with easeSeconds == 0 and no prior valid share fails closed to 0.0.
			const double zNan = Vpv::IntentMotion::EaseBlackShareStep(state, 0.0, nanVal, true, 0.1);
			Assert::IsTrue(std::isfinite(zNan) && zNan == 0.0, L"non-finite measured with no prior share returns 0.0");

			// 2. First frame of shot 1 adopts measured immediately; rate-limited step moves by exact dt / easeSeconds.
			const double s0 = Vpv::IntentMotion::EaseBlackShareStep(state, 1.0, 0.20, true, 0.0);
			Assert::AreEqual(0.20, s0, 1e-12, L"first frame adopts provisional measured share");
			Assert::IsTrue(state.blackShareValid);

			const double s1 = Vpv::IntentMotion::EaseBlackShareStep(state, 1.0, 0.80, true, 0.10);
			Assert::AreEqual(0.30, s1, 1e-12, L"dt=0.1s at ease=1.0s moves by exact +0.10");

			// 3. Large dt (5.0 s) clamps to 0.25 s max step (+0.25); negative and NaN dt clamp to 0.0.
			const double s2 = Vpv::IntentMotion::EaseBlackShareStep(state, 1.0, 0.95, true, 5.0);
			Assert::AreEqual(0.55, s2, 1e-12, L"dt=5.0s clamps to 0.25s -> +0.25 step");
			const double sNegDt = Vpv::IntentMotion::EaseBlackShareStep(state, 1.0, 0.95, true, -2.0);
			Assert::AreEqual(0.55, sNegDt, 1e-12, L"negative dt clamps to 0.0");
			const double sNanDt = Vpv::IntentMotion::EaseBlackShareStep(state, 1.0, 0.95, true, nanVal);
			Assert::AreEqual(0.55, sNanDt, 1e-12, L"NaN dt clamps to 0.0");

			// 4. Non-finite measured (NaN / +Inf / -Inf) never poisons blackShareApplied.
			// Negative control (N-16): an UNGUARDED copy of the step's adoption (`applied = measured` whenever a measurement
			// is flagged: the cut / first-frame branch without the isfinite guards) is poisoned by the same NaN and +Inf
			// inputs, so the finite results asserted here and in 6. come from the production guard, not from the inputs.
			auto unguardedAdopt = [](double applied, double measured, bool haveMeasurement) {
				return haveMeasurement ? measured : applied;
			};
			Assert::IsTrue(std::isnan(unguardedAdopt(0.55, nanVal, true)), L"negative control: an unguarded adoption keeps the NaN");
			Assert::IsFalse(std::isfinite(unguardedAdopt(0.55, infVal, true)), L"negative control: an unguarded adoption keeps the +Inf");
			const double sNanMeas = Vpv::IntentMotion::EaseBlackShareStep(state, 1.0, nanVal, true, 0.10);
			Assert::IsTrue(std::isfinite(sNanMeas), L"NaN measured keeps blackShareApplied finite");
			Assert::AreEqual(0.55, sNanMeas, 1e-12, L"NaN measured preserves previous valid share");
			const double sInfMeas = Vpv::IntentMotion::EaseBlackShareStep(state, 1.0, infVal, true, 0.10);
			Assert::IsTrue(std::isfinite(sInfMeas) && sInfMeas == 0.55, L"+Inf measured preserves previous valid share");
			const double sNinfMeas = Vpv::IntentMotion::EaseBlackShareStep(state, 1.0, -infVal, true, 0.10);
			Assert::IsTrue(std::isfinite(sNinfMeas) && sNinfMeas == 0.55, L"-Inf measured preserves previous valid share");

			// 5. Cut to shot 2 WITHOUT measurement carries over previous share (negative control vs cut WITH measurement).
			state.intentInterpreter->ObserveGrid(2, grid, ctx, true);
			(void)state.intentInterpreter->AppliedMotionScale(2);
			Assert::AreEqual<uint64_t>(2ull, state.intentInterpreter->DisplayedShotStart());
			const double cutNoStat = Vpv::IntentMotion::EaseBlackShareStep(state, 1.0, 0.90, false, 0.10);
			Assert::AreEqual(0.55, cutNoStat, 1e-12, L"cut without measurement carries over previous share");

			// Cut to shot 3 WITH measurement adopts the new shot's measured share immediately.
			state.intentInterpreter->ObserveGrid(3, grid, ctx, true);
			(void)state.intentInterpreter->AppliedMotionScale(3);
			Assert::AreEqual<uint64_t>(3ull, state.intentInterpreter->DisplayedShotStart());
			const double cutWithStat = Vpv::IntentMotion::EaseBlackShareStep(state, 1.0, 0.90, true, 0.10);
			Assert::AreEqual(0.90, cutWithStat, 1e-12, L"cut with measurement adopts measured share immediately");

			// 6. Cut to shot 4 with a flagged but NaN measurement: the adoption branch the unguarded copy in 4. poisons.
			// The guarded step carries the previous valid share over (finite), where the unguarded copy returns NaN.
			state.intentInterpreter->ObserveGrid(4, grid, ctx, true);
			(void)state.intentInterpreter->AppliedMotionScale(4);
			Assert::AreEqual<uint64_t>(4ull, state.intentInterpreter->DisplayedShotStart());
			Assert::IsTrue(std::isnan(unguardedAdopt(cutWithStat, nanVal, true)), L"negative control: unguarded cut adoption is NaN");
			const double cutNanStat = Vpv::IntentMotion::EaseBlackShareStep(state, 1.0, nanVal, true, 0.10);
			Assert::IsTrue(std::isfinite(cutNanStat), L"cut with a NaN measurement keeps blackShareApplied finite");
			Assert::AreEqual(0.90, cutNanStat, 1e-12, L"cut with a NaN measurement carries over the previous valid share");
			Assert::IsTrue(state.blackShareValid, L"the carried share stays valid");
		}
	};
}
