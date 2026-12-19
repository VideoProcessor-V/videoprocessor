// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Cross-Module Seams Track S1 — Runtime Red-Team Regression Tests.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/drive/led_compensation/LedController.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>

#include <cmath>
#include <limits>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(SeamAuditS1DataPlaneRedTests)
	{
	public:
		// Seam 1D: ScriptController::Tick must guard non-finite and out-of-range stats.maximum
		// against double->int UB while preserving finite values in [0, 255].
		BEGIN_TEST_METHOD_ATTRIBUTE(S1_01_ScriptControllerGuardsNonFiniteAndOutOfRangeMaximum)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S1_01_ScriptControllerGuardsNonFiniteAndOutOfRangeMaximum)
		{
			LedDrive::LedDriveConfig cfg;
			LedDrive::ScriptController ctrl(cfg);

			// Same-input negative control: finite maximum 128 logs exact max=128.
			LedDrive::FrameStats finiteStats;
			finiteStats.apl = 64.0;
			finiteStats.highlight = 96.0;
			finiteStats.maximum = 128.0;
			const LedDrive::ControllerOutput finiteOut = ctrl.Tick(finiteStats);
			Assert::IsTrue(finiteOut.log.find(" max=128 ") != std::string::npos ||
				finiteOut.log.find(" max=128*") != std::string::npos,
				L"Control finite maximum 128 must log max=128");

			// NaN and negative maximum must clamp cleanly to max=0.
			LedDrive::FrameStats nanStats = finiteStats;
			nanStats.maximum = std::numeric_limits<double>::quiet_NaN();
			const LedDrive::ControllerOutput nanOut = ctrl.Tick(nanStats);
			Assert::IsTrue(nanOut.log.find(" max=0 ") != std::string::npos ||
				nanOut.log.find(" max=0*") != std::string::npos,
				L"NaN stats.maximum must clamp cleanly to max=0");

			LedDrive::FrameStats negStats = finiteStats;
			negStats.maximum = -50.0;
			const LedDrive::ControllerOutput negOut = ctrl.Tick(negStats);
			Assert::IsTrue(negOut.log.find(" max=0 ") != std::string::npos ||
				negOut.log.find(" max=0*") != std::string::npos,
				L"Negative stats.maximum must clamp cleanly to max=0");

			// Non-finite +Inf stats.maximum must clamp cleanly to max=0; oversized finite maximum clamps to max=255.
			LedDrive::FrameStats infStats = finiteStats;
			infStats.maximum = (std::numeric_limits<double>::infinity)();
			const LedDrive::ControllerOutput infOut = ctrl.Tick(infStats);
			Assert::IsTrue(infOut.log.find(" max=0 ") != std::string::npos ||
				infOut.log.find(" max=0*") != std::string::npos,
				L"Non-finite +Inf stats.maximum must clamp cleanly to max=0");

			LedDrive::FrameStats bigStats = finiteStats;
			bigStats.maximum = 9999.0;
			const LedDrive::ControllerOutput bigOut = ctrl.Tick(bigStats);
			Assert::IsTrue(bigOut.log.find(" max=255 ") != std::string::npos ||
				bigOut.log.find(" max=255*") != std::string::npos,
				L"Oversized finite stats.maximum must clamp cleanly to max=255");
		}

		// Seam 1C: TdHostConnection::ReleaseGpu(nullptr) repeated calls remain idempotent and
		// Frame::hasLatencyModeOverride defaults false and honors explicit true override.
		BEGIN_TEST_METHOD_ATTRIBUTE(S1_02_TdHostConnectionDoubleReleaseAndLatencyOverrideFlag)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S1_02_TdHostConnectionDoubleReleaseAndLatencyOverrideFlag)
		{
			TdV2::TdHostConnection conn;
			conn.ReleaseGpu(nullptr);
			conn.ReleaseGpu(nullptr);

			TdV2::TdHostConnection::Frame frame;
			Assert::IsFalse(frame.hasLatencyModeOverride,
				L"Control: hasLatencyModeOverride defaults false when caller omits explicit override");
			frame.hasLatencyModeOverride = true;
			frame.latencyMode = VpSkeleton::Admission::LatencyMode::Standard;
			Assert::IsTrue(frame.hasLatencyModeOverride);
			Assert::IsTrue(frame.latencyMode == VpSkeleton::Admission::LatencyMode::Standard);
		}

		// Seam 1B: AdaptiveDownscale motion helpers reject non-finite inputs cleanly without NaN latch.
		BEGIN_TEST_METHOD_ATTRIBUTE(S1_03_AdaptiveDownscaleMotionHelpersSanitizeNonFiniteInputs)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S1_03_AdaptiveDownscaleMotionHelpersSanitizeNonFiniteInputs)
		{
			const float nanF = std::numeric_limits<float>::quiet_NaN();
			const float infF = (std::numeric_limits<float>::infinity)();

			// Control: valid unit value preserved.
			Assert::AreEqual(0.5f, AdaptiveDownscale::MotionSanitizeUnit(0.5f), 1e-6f);
			// Non-finite inputs must never escape as NaN or Inf.
			const float sNan = AdaptiveDownscale::MotionSanitizeUnit(nanF);
			const float sInf = AdaptiveDownscale::MotionSanitizeUnit(infF);
			Assert::AreEqual(0.0f, sNan, 0.0f,
				L"MotionSanitizeUnit(NaN) must return exact 0.0f (untrusted/off)");
			Assert::AreEqual(0.0f, sInf, 0.0f,
				L"MotionSanitizeUnit(+Inf) must return exact 0.0f (never clamp +Inf to 1.0f)");

			// Asymmetric step with reset=true tracks finite target exactly.
			const float stepped = AdaptiveDownscale::MotionStepAsymmetric(0.25f, 0.75f, 0.5f, 0.5f, true);
			Assert::AreEqual(0.75f, stepped, 1e-6f);
		}
	};
}
