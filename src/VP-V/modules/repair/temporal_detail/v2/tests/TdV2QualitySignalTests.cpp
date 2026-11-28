// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD-OPT-3 (Owner D1; optimisation-track brief item 3): the one switch Config::qualitySignalMode (td_quality_signal) selects
// the quality / coding-step signal that feeds the engines' step prior through TdV2QualitySignal.h:
//   (a) AlignedSharpnessA2e: input untouched (the engine's own-error A2e prior);
//   (b) NonBlockPictureStep: the picture-only (no 8-px edges) step of the current frame + measured AC-sparsity pi0;
//   LegacyBlockEdge8px: 8-px block-edge step, diagnostic.
// A caller-measured step always wins; no measurable step leaves the engine on its visible 1-LSB default; the P16 product
// replaces the stand-in through the existing ICodingGridSource interface. The routed step is consumed 1:1 by the CPU engine
// and the GPU engine (WARP).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2QualitySignal.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2QualitySignalNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kLumaParityTol = 1e-3;

	struct WarpCtx
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;

		WarpCtx()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_ERR;
			log = pl_log_create(PL_API_VER, &lp);
			Assert::IsNotNull(log, L"pl_log_create failed");
			pl_d3d11_params dp = pl_d3d11_default_params;
			dp.force_software = true;
			dp.allow_software = true;
			d3d11 = pl_d3d11_create(log, &dp);
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			gpu = d3d11->gpu;
			Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
			dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
		}

		~WarpCtx()
		{
			if (dispatch != nullptr)
				pl_dispatch_destroy(&dispatch);
			if (d3d11 != nullptr)
				pl_d3d11_destroy(&d3d11);
			if (log != nullptr)
				pl_log_destroy(&log);
		}

		WarpCtx(const WarpCtx&) = delete;
		WarpCtx& operator=(const WarpCtx&) = delete;
	};

	struct LumaGpuGuard
	{
		pl_gpu gpu = nullptr;
		TdV2GpuEngine engine;
		LumaGpuGuard(pl_gpu g, const Config& cfg) : gpu(g), engine(cfg) {}
		~LumaGpuGuard() { engine.Release(gpu); }
		LumaGpuGuard(const LumaGpuGuard&) = delete;
		LumaGpuGuard& operator=(const LumaGpuGuard&) = delete;
	};

	static std::wstring Msg(const char* fmt, ...)
	{
		char buf[768];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(buf, sizeof(buf), fmt, ap);
		va_end(ap);
		const std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	static double MaxAbsDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		if (a.w != b.w || a.h != b.h || a.Empty())
			return std::numeric_limits<double>::infinity();
		double m = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
			m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
		return m;
	}

	static double Mse(const TdV2Plane& a, const TdV2Plane& b)
	{
		double s = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
		{
			const double d = a.v[i] - b.v[i];
			s += d * d;
		}
		return s / static_cast<double>(a.v.size());
	}

	// A 12-code quantisation staircase on 5-px plateaus (never 8-px aligned) over a 2.4-code/px ramp, as TdU1 (D1 b) uses,
	// plus two references carrying the true ramp with 0.3-code independent noise.
	struct StairScene
	{
		int w = 128, h = 96;
		TdV2Plane master, stair, pk1, pk2;
		CellMotionField still;
	};

	static void BuildStairScene(StairScene& s)
	{
		s.master = TdV2Plane(s.w, s.h, 0.0);
		s.stair = TdV2Plane(s.w, s.h, 0.0);
		for (int y = 0; y < s.h; ++y)
			for (int x = 0; x < s.w; ++x)
			{
				s.master.at(x, y) = 200.0 + (12.0 / 5.0) * static_cast<double>(x);
				s.stair.at(x, y) = 200.0 + 12.0 * std::floor(static_cast<double>(x) / 5.0 + 0.5);
			}
		std::mt19937 r1(3101u), r2(3102u);
		std::normal_distribution<double> nd(0.0, 0.3);
		s.pk1 = s.master;
		s.pk2 = s.master;
		for (size_t i = 0; i < s.pk1.v.size(); ++i)
		{
			s.pk1.v[i] += nd(r1);
			s.pk2.v[i] += nd(r2);
		}
		s.still = CellMotionField::Uniform(s.w / kCanonicalBlockPx, s.h / kCanonicalBlockPx, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
	}

	static FrameProcessInput StairInput(const StairScene& s)
	{
		FrameProcessInput in;
		in.seq = 1;
		in.receivedY = s.stair;
		in.prevPeak.cleanPlane = &s.pk1;
		in.prevPeak.motion = &s.still;
		in.nextPeak.cleanPlane = &s.pk2;
		in.nextPeak.motion = &s.still;
		return in;
	}

	static Config ModeConfig(QualitySignalMode mode)
	{
		TdV2RuntimeSettings st;
		st.mode = Mode::On;
		st.preset = Preset::Reference;
		st.qualitySignalMode = mode;
		st.limitKappa = 3.0;
		Config cfg = BuildTdV2Config(st, false);
		cfg.enableLongAnchor = false;
		return cfg;
	}

	TEST_CLASS(TdV2QualitySignalTests)
	{
	public:
		// (a) A2e selected: the bridge touches nothing; the own-error prior stays the engine's signal.
		TEST_METHOD(QualitySignalA2eLeavesTheInputUntouched)
		{
			StairScene s;
			BuildStairScene(s);
			FrameProcessInput in = StairInput(s);
			const Config cfg = ModeConfig(QualitySignalMode::AlignedSharpnessA2e);
			Assert::IsTrue(cfg.enableA2eEmpiricalPrior, L"aligned_a2e must keep the A2e prior");
			StandInRegistry si;
			const QualitySignalStepPriorReport r = ApplyQualitySignalStepPrior(cfg, in, &si);
			Assert::IsTrue(!r.applied && !in.hasStepPrior && in.estimatedStepDelta == 0.0 && in.zeroCoeffFraction == 0.0,
				L"A2e mode must leave the step prior untouched");
			Assert::IsTrue(r.status.find("own-error A2e") != std::string::npos, Msg("status: %s", r.status.c_str()).c_str());
		}

		// (b) Non-block selected: the measured picture-only step and the measured AC-sparsity pi0 become the step prior,
		// visibly, and the engine uses it (closer to the master than the 1-LSB default on the same input).
		TEST_METHOD(QualitySignalNonBlockRoutesTheMeasuredStepIntoTheEngine)
		{
			StairScene s;
			BuildStairScene(s);
			const Config cfg = ModeConfig(QualitySignalMode::NonBlockPictureStep);
			Assert::IsTrue(cfg.qualitySignalMode == QualitySignalMode::NonBlockPictureStep && !cfg.enableA2eEmpiricalPrior,
				L"non_block_step must select (b) and switch the A2e prior off");
			FrameProcessInput in = StairInput(s);
			StandInRegistry si;
			const QualitySignalStepPriorReport r = ApplyQualitySignalStepPrior(cfg, in, &si);
			Assert::IsTrue(r.applied && in.hasStepPrior && in.estimatedStepDelta >= 9.5 && in.estimatedStepDelta <= 14.5,
				Msg("picture-only step must be routed (applied=%d step=%.3f, want ~12)", r.applied ? 1 : 0, in.estimatedStepDelta).c_str());
			Assert::IsTrue(r.pi0Measured && in.zeroCoeffFraction >= 0.0 && in.zeroCoeffFraction <= 1.0 && in.zeroCoeffFraction == r.zeroFraction,
				Msg("pi0 must be the measured AC sparsity (measured=%d pi0=%.4f)", r.pi0Measured ? 1 : 0, in.zeroCoeffFraction).c_str());
			Assert::IsTrue(si.IsActive(StandInKind::P16BlockGrid) && si.Detail(StandInKind::P16BlockGrid).find("non-block") != std::string::npos,
				L"the routed step must be visible on the status line");

			TdV2ReferenceEngine engStep(cfg), engDefault(cfg);
			const FrameProcessResult rStep = engStep.ProcessFrame(in, nullptr);
			const FrameProcessResult rDef = engDefault.ProcessFrame(StairInput(s), nullptr);
			const double mseIn = Mse(s.stair, s.master);
			const double mseStep = Mse(rStep.outputY, s.master);
			const double mseDef = Mse(rDef.outputY, s.master);
			Assert::IsTrue(mseStep < mseDef && mseStep < mseIn,
				Msg("the engine must use the routed step (MSE received %.3f, 1-LSB default %.3f, routed step %.3f)", mseIn, mseDef, mseStep).c_str());
		}

		// A caller-measured step prior (an upstream P16 product) always wins; nothing is re-measured.
		TEST_METHOD(QualitySignalKeepsACallerMeasuredStep)
		{
			StairScene s;
			BuildStairScene(s);
			FrameProcessInput in = StairInput(s);
			in.hasStepPrior = true;
			in.estimatedStepDelta = 7.0;
			in.zeroCoeffFraction = 0.4;
			const QualitySignalStepPriorReport r = ApplyQualitySignalStepPrior(ModeConfig(QualitySignalMode::NonBlockPictureStep), in, nullptr);
			Assert::IsTrue(r.callerStepKept && !r.applied && in.estimatedStepDelta == 7.0 && in.zeroCoeffFraction == 0.4,
				L"a caller step prior must be kept untouched");
		}

		// No staircase (clean smooth gradient): nothing is invented; the engine keeps its visible 1-LSB default.
		TEST_METHOD(QualitySignalInventsNoStepOnASmoothPicture)
		{
			StairScene s;
			BuildStairScene(s);
			TdV2Plane smooth(s.w, s.h, 0.0);
			for (int y = 0; y < s.h; ++y)
				for (int x = 0; x < s.w; ++x)
					smooth.at(x, y) = std::round(120.0 + 4.2 * static_cast<double>(x) + 1.7 * static_cast<double>(y));
			FrameProcessInput in = StairInput(s);
			in.receivedY = smooth;
			const QualitySignalStepPriorReport r = ApplyQualitySignalStepPrior(ModeConfig(QualitySignalMode::NonBlockPictureStep), in, nullptr);
			Assert::IsTrue(!r.applied && !in.hasStepPrior && r.status.find("not measurable") != std::string::npos,
				Msg("a smooth picture must not get a step (applied=%d step=%.4f: %s)", r.applied ? 1 : 0, in.estimatedStepDelta, r.status.c_str()).c_str());
			TdV2ReferenceEngine eng(ModeConfig(QualitySignalMode::NonBlockPictureStep));
			StandInRegistry si;
			(void)eng.ProcessFrame(in, &si);
			Assert::IsTrue(si.IsActive(StandInKind::StepPriorDefault), L"the engine's 1-LSB default must stay visible");
		}

		// 8-px block-edge signal: diagnostic route, labelled as such.
		TEST_METHOD(QualitySignalLegacyBlockEdgeIsADiagnosticRoute)
		{
			const int w = 128, h = 96;
			TdV2Plane blocky(w, h, 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double clean = 300.0 + 1.5 * static_cast<double>(x) + 0.8 * static_cast<double>(y);
					const double blockMean = 300.0 + 1.5 * (8.0 * std::floor(x / 8.0) + 3.5) + 0.8 * (8.0 * std::floor(y / 8.0) + 3.5);
					blocky.at(x, y) = blockMean + 0.15 * (clean - blockMean);
				}
			StairScene s;
			BuildStairScene(s);
			FrameProcessInput in = StairInput(s);
			in.receivedY = blocky;
			StandInRegistry si;
			const QualitySignalStepPriorReport r = ApplyQualitySignalStepPrior(ModeConfig(QualitySignalMode::LegacyBlockEdge8px), in, &si);
			Assert::IsTrue(r.applied && in.hasStepPrior && in.estimatedStepDelta > 0.0 && r.status.find("diagnostic") != std::string::npos &&
			               si.Detail(StandInKind::P16BlockGrid).find("8-px") != std::string::npos,
				Msg("legacy route must apply visibly as a diagnostic (applied=%d step=%.3f: %s)", r.applied ? 1 : 0, in.estimatedStepDelta, r.status.c_str()).c_str());
		}

		// The P16 coding-evidence product plugs in through the existing one-line swap interface (ICodingGridSource): its
		// step replaces the TD stand-in for the selected signal, with no stand-in engaged; without it the stand-in runs.
		TEST_METHOD(QualitySignalCodingEvidenceSourceReplacesTheStandIn)
		{
			struct FixedP16 : public ICodingGridSource
			{
				mutable int calls = 0;
				CodingGridSummary Measure(const double*, const double*, const double*, int w, int h, int, StandInRegistry*) const override
				{
					++calls;
					CodingGridSummary out;
					out.cellsW = w / kCanonicalBlockPx;
					out.cellsH = h / kCanonicalBlockPx;
					out.stepMean = 9.25;
					out.valid = true;
					return out;
				}
			};
			StairScene s;
			BuildStairScene(s);
			const Config cfg = ModeConfig(QualitySignalMode::NonBlockPictureStep);
			FixedP16 p16;
			FrameProcessInput in = StairInput(s);
			StandInRegistry si;
			const QualitySignalStepPriorReport r = ApplyQualitySignalStepPrior(cfg, in, &si, &p16);
			Assert::IsTrue(p16.calls == 1 && r.applied && in.hasStepPrior && in.estimatedStepDelta == 9.25,
				Msg("the P16 source's step must be routed (calls=%d applied=%d step=%.3f)", p16.calls, r.applied ? 1 : 0, in.estimatedStepDelta).c_str());
			Assert::IsTrue(r.status.find("coding evidence (P16)") != std::string::npos && !si.IsActive(StandInKind::P16BlockGrid),
				Msg("a real P16 source is not a stand-in (status: %s)", r.status.c_str()).c_str());
			// Control: the same input without the source measures with the stand-in (step ~12 on this staircase), visibly.
			FrameProcessInput in2 = StairInput(s);
			StandInRegistry si2;
			const QualitySignalStepPriorReport r2 = ApplyQualitySignalStepPrior(cfg, in2, &si2);
			Assert::IsTrue(r2.applied && in2.estimatedStepDelta >= 9.5 && in2.estimatedStepDelta <= 14.5 && si2.IsActive(StandInKind::P16BlockGrid),
				Msg("control: the stand-in must run without a source (step=%.3f)", in2.estimatedStepDelta).c_str());
		}

		// The routed step prior is consumed 1:1 by the GPU engine (WARP).
		BEGIN_TEST_METHOD_ATTRIBUTE(QualitySignalRoutedStepCpuGpuParityWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(QualitySignalRoutedStepCpuGpuParityWarp)
		{
			WarpCtx ctx;
			StairScene s;
			BuildStairScene(s);
			const Config cfg = ModeConfig(QualitySignalMode::NonBlockPictureStep);
			FrameProcessInput in = StairInput(s);
			const QualitySignalStepPriorReport r = ApplyQualitySignalStepPrior(cfg, in, nullptr);
			Assert::IsTrue(r.applied, L"the step must be routed before the parity run");
			TdV2ReferenceEngine cpuEng(cfg);
			const FrameProcessResult cpu = cpuEng.ProcessFrame(in, nullptr);
			LumaGpuGuard g(ctx.gpu, cfg);
			const GpuProcessResult gpu = g.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
			Assert::IsTrue(gpu.succeeded, Msg("GPU run failed: %s", gpu.lastError.c_str()).c_str());
			const double dY = MaxAbsDiff(cpu.outputY, gpu.outputY);
			Assert::IsTrue(MaxAbsDiff(cpu.outputY, s.stair) > 0.5 && dY <= kLumaParityTol,
				Msg("routed-step CPU/GPU parity |dY| %.6f (tol %.4f)", dY, kLumaParityTol).c_str());
		}
	};
}
}
