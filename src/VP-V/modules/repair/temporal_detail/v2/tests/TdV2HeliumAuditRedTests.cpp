// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Helium Deep Adversarial Audit Red-Team Regression Suite
// Verifies fixes for proven bugs discovered at commit 598099d96 with genuine
// same-input negative controls exercising real production code paths.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/repair/temporal_detail/TemporalDetailModel.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2GpuLateCarry.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/segments/OutputSegments.h>
#if defined(_WIN32)
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <libplacebo/d3d11.h>
#else
#include <libplacebo/dummy.h>
#endif

#include <cmath>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2HeliumAuditRedNs
{
	using namespace TdV2;

	static TdV2Plane MakeAnalyticPlane(int w, int h, double phase, double amp)
	{
		TdV2Plane p(w, h, 0.0);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const double fx = static_cast<double>(x) * 0.25 + phase;
				const double fy = static_cast<double>(y) * 0.25 - phase * 0.5;
				p.at(x, y) = 128.0 + amp * (std::sin(fx) + 0.5 * std::cos(fy));
			}
		}
		return p;
	}

	static TemporalDetail::Plane MakeLegacyPlane(int w, int h, double base, double amp)
	{
		TemporalDetail::Plane p(w, h, 0.0);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				p.v[static_cast<size_t>(y) * w + x] =
					base + amp * std::sin(static_cast<double>(x) * 0.35 + static_cast<double>(y) * 0.2);
			}
		}
		return p;
	}

	TEST_CLASS(TdV2HeliumAuditRedTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(RealTimeIndependentChromaClearsLeanReuse)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RealTimeIndependentChromaClearsLeanReuse)
		{
			// Negative control: reuse_luma under Preset::RealTime enables both flags.
			TdV2RuntimeSettings sReuse;
			std::string prob;
			Assert::IsTrue(ParseTdV2Settings("temporal_detail", "on", sReuse, prob) && prob.empty());
			Assert::IsTrue(ParseTdV2Settings("td_chroma_weights", "reuse_luma", sReuse, prob) && prob.empty());
			sReuse.preset = Preset::RealTime;
			const Config cfgReuse = BuildTdV2Config(sReuse, false);
			Assert::IsTrue(cfgReuse.chromaReuseLumaWeights, L"Control: reuse_luma must enable chromaReuseLumaWeights");
			Assert::IsTrue(cfgReuse.enableLeanChromaLumaReuse, L"Control: RealTime + reuse_luma must keep lean reuse enabled");

			// Fixed behavior: independent under Preset::RealTime must clear lean reuse too.
			TdV2RuntimeSettings sIndep = sReuse;
			Assert::IsTrue(ParseTdV2Settings("td_chroma_weights", "independent", sIndep, prob) && prob.empty());
			const Config cfgIndep = BuildTdV2Config(sIndep, false);
			Assert::IsFalse(cfgIndep.chromaReuseLumaWeights, L"independent must disable chromaReuseLumaWeights");
			Assert::IsFalse(cfgIndep.enableLeanChromaLumaReuse, L"RealTime + independent must not leave enableLeanChromaLumaReuse latched true");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LegacyModelNonFiniteFrameDoesNotLatchNaN)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LegacyModelNonFiniteFrameDoesNotLatchNaN)
		{
			const int w = 32, h = 32;

			TemporalDetail::Settings tdSet;
			tdSet.mode = TemporalDetail::Mode::Steady;

			// Negative control: purely finite stream produces finite outputs.
			TemporalDetail::Model cleanModel(tdSet);
			for (uint64_t seq = 0; seq < 4; ++seq)
			{
				TemporalDetail::Model::FrameIn fin;
				fin.seq = seq;
				fin.contentHz = 24.0;
				fin.planeLines = 1080.0;
				fin.luma = MakeLegacyPlane(w, h, 0.5, 0.15);
				const TemporalDetail::Plane out = cleanModel.Process(fin);
				for (double v : out.v)
					Assert::IsTrue(std::isfinite(v), L"Control stream output must stay finite");
			}

			// Test: NaN injected on frame 0 and frame 2 must not latch permanently into subsequent finite frames.
			TemporalDetail::Model nanModel(tdSet);
			for (uint64_t seq = 0; seq < 5; ++seq)
			{
				TemporalDetail::Model::FrameIn fin;
				fin.seq = seq;
				fin.contentHz = 24.0;
				fin.planeLines = 1080.0;
				fin.luma = MakeLegacyPlane(w, h, 0.5, 0.15);
				if (seq == 0 || seq == 2)
					fin.luma.v[0] = std::numeric_limits<double>::quiet_NaN();
				const TemporalDetail::Plane out = nanModel.Process(fin);
				if (seq == 1 || seq >= 3)
				{
					for (double v : out.v)
						Assert::IsTrue(std::isfinite(v), L"Subsequent finite frame must not inherit latched NaN");
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RefEngineStage2BUndersizedMotionFieldIsSafe)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RefEngineStage2BUndersizedMotionFieldIsSafe)
		{
			const int w = 64, h = 64;
			const int cw = (w + kCanonicalBlockPx - 1) / kCanonicalBlockPx;
			const int ch = (h + kCanonicalBlockPx - 1) / kCanonicalBlockPx;

			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableA2eEmpiricalPrior = true;

			const TdV2Plane cur = MakeAnalyticPlane(w, h, 0.0, 20.0);
			const TdV2Plane prev = MakeAnalyticPlane(w, h, 0.25, 22.0);
			const TdV2Plane next = MakeAnalyticPlane(w, h, -0.25, 22.0);

			// Negative control: well-formed zero motion field.
			CellMotionField fullMotion = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0);
			TdV2ReferenceEngine refEngine(cfg);
			FrameProcessInput ctrlIn;
			ctrlIn.seq = 1;
			ctrlIn.receivedY = cur;
			ctrlIn.cleanY = cur;
			ctrlIn.hasCleanSplit = true;
			ctrlIn.prevPeak.cleanPlane = &prev;
			ctrlIn.prevPeak.motion = &fullMotion;
			ctrlIn.nextPeak.cleanPlane = &next;
			ctrlIn.nextPeak.motion = &fullMotion;
			StandInRegistry ctrlStandIns;
			const FrameProcessResult ctrlRes = refEngine.ProcessFrame(ctrlIn, &ctrlStandIns);
			Assert::AreEqual(w, ctrlRes.outputY.w);
			Assert::AreEqual(h, ctrlRes.outputY.h);

			// Test: undersized motion field (1 element instead of cw*ch) must not read out of bounds.
			CellMotionField shortMotion;
			shortMotion.cellsW = cw;
			shortMotion.cellsH = ch;
			shortMotion.vx.assign(1, 0.0);
			shortMotion.vy.assign(1, 0.0);
			shortMotion.camVx.assign(1, 0.0);
			shortMotion.camVy.assign(1, 0.0);
			shortMotion.cls.assign(1, RegionMotionClass::Camera);
			shortMotion.valid.assign(1, 1);

			TdV2ReferenceEngine testEngine(cfg);
			FrameProcessInput testIn = ctrlIn;
			testIn.prevPeak.motion = &shortMotion;
			testIn.nextPeak.motion = &shortMotion;
			StandInRegistry testStandIns;
			const FrameProcessResult testRes = testEngine.ProcessFrame(testIn, &testStandIns);
			Assert::AreEqual(w, testRes.outputY.w);
			Assert::AreEqual(h, testRes.outputY.h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					Assert::IsTrue(std::isfinite(testRes.outputY.at(x, y)), L"Output must remain finite with undersized motion field");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Sec3_01_Lever3PostSubtractionGuardMomentsFiniteAndActive)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sec3_01_Lever3PostSubtractionGuardMomentsFiniteAndActive)
		{
			const int w = 64, h = 64;
			const int cw = (w + kCanonicalBlockPx - 1) / kCanonicalBlockPx;
			const int ch = (h + kCanonicalBlockPx - 1) / kCanonicalBlockPx;
			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.sourceBits = 10;

			const TdV2Plane base = MakeAnalyticPlane(w, h, 0.0, 24.0);
			const TdV2Plane prev = MakeAnalyticPlane(w, h, 0.2, 26.0);
			const TdV2Plane next = MakeAnalyticPlane(w, h, -0.2, 26.0);
			TdV2Plane received = base;
			TdV2Plane clean = base;
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double coherentRipple = 6.0 * std::sin(static_cast<double>(x) * 1.1) * std::cos(static_cast<double>(y) * 1.1);
					received.at(x, y) += coherentRipple;
					clean.at(x, y) -= 0.5 * coherentRipple;
				}

			CellMotionField motion = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0);
			TdV2ReferenceEngine engine(cfg);
			FrameProcessInput in;
			in.seq = 1;
			in.receivedY = received;
			in.cleanY = clean;
			in.hasCleanSplit = true;
			in.prevPeak.cleanPlane = &prev;
			in.prevPeak.motion = &motion;
			in.nextPeak.cleanPlane = &next;
			in.nextPeak.motion = &motion;

			StandInRegistry standIns;
			const FrameProcessResult res = engine.ProcessFrame(in, &standIns);
			Assert::AreEqual(w, res.outputY.w);
			Assert::AreEqual(h, res.outputY.h);

			// Same-input negative control without split (Lever 3 disabled): outputs must remain finite and distinct
			// where Lever 3 subtracts coherent ownGrain projection before Layer-4 guard moments.
			TdV2ReferenceEngine noSplitEngine(cfg);
			FrameProcessInput noSplitIn = in;
			noSplitIn.hasCleanSplit = false;
			noSplitIn.cleanY = received;
			StandInRegistry noSplitStandIns;
			const FrameProcessResult noSplitRes = noSplitEngine.ProcessFrame(noSplitIn, &noSplitStandIns);
			Assert::AreEqual(w, noSplitRes.outputY.w);
			Assert::AreEqual(h, noSplitRes.outputY.h);

			double maxAbsDiff = 0.0;
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					Assert::IsTrue(std::isfinite(res.outputY.at(x, y)), L"Sec3-01: post-Lever-3 output must remain finite");
					Assert::IsTrue(std::isfinite(noSplitRes.outputY.at(x, y)), L"Sec3-01 control: non-split output must remain finite");
					const double d = std::fabs(res.outputY.at(x, y) - noSplitRes.outputY.at(x, y));
					if (d > maxAbsDiff)
						maxAbsDiff = d;
				}
			Assert::IsTrue(maxAbsDiff > 1e-3, L"Sec3-01: split+Lever-3 path must actively differ from unsplit negative control");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Sec3_05_GpuLateCarrySupportsPureMultiplicativeCodeFlag)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sec3_05_GpuLateCarrySupportsPureMultiplicativeCodeFlag)
		{
			// Create real WARP pl_gpu device + dispatch matching GroupATdV2AuditFixTests.cpp.
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_WARN;
			pl_log log = pl_log_create(PL_API_VER, &lp);
			Assert::IsNotNull(log, L"Sec3-05: pl_log_create failed on WARP");
#if defined(_WIN32)
			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			pl_d3d11 d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
			Assert::IsNotNull(d3d11, L"Sec3-05: pl_d3d11_create failed on WARP");
			pl_gpu gpu = d3d11->gpu;
#else
			pl_gpu_dummy_params dp = pl_gpu_dummy_default_params;
			pl_gpu gpu = pl_gpu_dummy_create(log, &dp);
#endif
			Assert::IsNotNull(gpu, L"Sec3-05: WARP pl_gpu is null");
			pl_dispatch dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch, L"Sec3-05: pl_dispatch_create failed on WARP");

			struct ScopedWarp
			{
				pl_log log;
#if defined(_WIN32)
				pl_d3d11 d3d11;
#endif
				pl_gpu gpu;
				pl_dispatch dispatch;
				~ScopedWarp()
				{
					if (dispatch) pl_dispatch_destroy(&dispatch);
#if defined(_WIN32)
					if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
#else
					if (gpu) pl_gpu_dummy_destroy(&gpu);
#endif
					if (log) pl_log_destroy(&log);
				}
			} warpGuard{ log,
#if defined(_WIN32)
				d3d11,
#endif
				gpu, dispatch };

			auto makeTex = [&](int tw, int th, int comps, bool storable, const float* data) -> pl_tex
			{
				pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, comps, 32, 32,
					static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | (storable ? PL_FMT_CAP_STORABLE : 0)));
				Assert::IsNotNull(fmt, L"Sec3-05: float format unavailable");
				pl_tex_params tp{};
				tp.w = tw;
				tp.h = th;
				tp.format = fmt;
				tp.sampleable = true;
				tp.storable = storable;
				tp.host_readable = true;
				tp.host_writable = (data == nullptr);
				tp.initial_data = data;
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t, L"Sec3-05: pl_tex_create failed");
				return t;
			};
			struct OwnedTex
			{
				pl_gpu g;
				pl_tex t;
				~OwnedTex() { if (g && t) pl_tex_destroy(g, &t); }
			};

			constexpr int w = 32, h = 32, cellPx = 16;
			const int cw = w / cellPx, ch = h / cellPx;
			const double cleanCode10 = 300.0;
			const double cleanCode11 = 295.0;
			const double codeScale = 1024.0;
			const double stepTotalVar = 16.0;
			const double zeroNorm = 11520.0 / 65535.0;
			const float v11Norm = static_cast<float>(cleanCode11 / codeScale);

			std::vector<float> fClean10(static_cast<size_t>(w * h), static_cast<float>(cleanCode10));
			std::vector<float> fDelta10(static_cast<size_t>(w * h), 3.0f);
			std::vector<float> fClean11Norm(static_cast<size_t>(w * h), v11Norm);
			OwnedTex tClean10{ gpu, makeTex(w, h, 1, false, fClean10.data()) };
			OwnedTex tDelta10{ gpu, makeTex(w, h, 1, false, fDelta10.data()) };
			OwnedTex tClean11{ gpu, makeTex(w, h, 1, false, fClean11Norm.data()) };
			OwnedTex tOutAff{ gpu, makeTex(w, h, 1, true, nullptr) };
			OwnedTex tOutMul{ gpu, makeTex(w, h, 1, true, nullptr) };
			const CellMotionField motion = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0);

			auto runMode = [&](bool affine, pl_tex outTex) -> double
			{
				TdV2::Gpu::TdV2GpuLateCarryController lc;
				struct ScopedReset { TdV2::Gpu::TdV2GpuLateCarryController* c; pl_gpu g; ~ScopedReset() { c->Reset(g); } } rg{ &lc, gpu };
				StandInRegistry standIns;
				Assert::IsTrue(lc.OnOnTimeFrameGpu(gpu, dispatch, 10u, tDelta10.t, tClean10.t, &standIns, 1.0, 10, ActiveRect::Full(w, h), affine),
					L"Sec3-05: OnOnTimeFrameGpu failed");
				TdV2::Gpu::GpuLateCarryInput in{};
				in.seq = 11u;
				in.curCleanTex = tClean11.t;
				in.cpuMotion = &motion;
				in.stepTotalVar = stepTotalVar;
				in.pixelBoundKappa = 1.0;
				in.cellPx = cellPx;
				in.curCleanCodeScale = codeScale;
				in.curCleanCodeAffine = affine;
				in.sourceBits = 10;
				const TdV2::Gpu::GpuLateCarryDecision dec = lc.OnLateFrameGpu(gpu, dispatch, in, outTex, &standIns);
				Assert::IsTrue(dec.carried && !dec.expired && dec.lateStreak == 1,
					L"Sec3-05: OnLateFrameGpu must carry frame 11");
				TdV2Plane outPlane;
				Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(gpu, outTex, w, h, outPlane),
					L"Sec3-05: DownloadPlaneR32F failed");
				return outPlane.at(w / 2, h / 2);
			};

			// Default GpuLateCarryInput stays affine-compatible.
			const TdV2::Gpu::GpuLateCarryInput defIn;
			Assert::IsTrue(defIn.curCleanCodeAffine, L"Sec3-05: default GpuLateCarryInput stays affine-compatible");

			// Affine: curC = (v11 - 11520/65535) * 1024 -> desiredDir = 300 - curC ~= 185.0027 -> Huber taper (sqrt(9*16)/desiredDir).
			// Multiplicative (TD_IN_CODE_NO_ZERO): curC = v11 * 1024 = 295 -> desiredDir = 5.0 -> no taper -> out = 3.0 * (2/3) = 2.0.
			const double outAff = runMode(true, tOutAff.t);
			const double outMul = runMode(false, tOutMul.t);
			const double desiredAff = cleanCode10 - (static_cast<double>(v11Norm) - zeroNorm) * codeScale;
			const double expectedAff = 2.0 * std::sqrt((9.0 * stepTotalVar) / (desiredAff * desiredAff));
			const double expectedMul = 2.0;
			Assert::IsTrue(std::isfinite(outAff) && std::isfinite(outMul), L"Sec3-05: GPU outputs must be finite");
			Assert::AreEqual(expectedMul, outMul, 1e-3, L"Sec3-05: multiplicative mode must unpack curC = v * scale");
			Assert::AreEqual(expectedAff, outAff, 1e-3, L"Sec3-05: affine mode must unpack curC = (v - 11520/65535) * scale");
			Assert::IsTrue(std::fabs(outMul - outAff) > 1.0, L"Sec3-05: affine vs multiplicative outputs must be strongly distinct");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Sec3_07_BuildPipelineSlotsPlanHonorsEffectiveLowLatency)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sec3_07_BuildPipelineSlotsPlanHonorsEffectiveLowLatency)
		{
			::VpvRenderer::Fields f;
			f.pipelineOriginalPathway = false;
			f.temporalDetail = "on";
			f.latencyMode = VpSkeleton::Admission::LatencyMode::Standard;
			f.tdGamesMode = false;

			const OutputSegments::PipelineSlotsPlan stdPlan = OutputSegments::BuildPipelineSlotsPlan(f, false, 0);
			Assert::IsTrue(stdPlan.next.Runs(PipelineSlots::Id::RepairTemporalDetail),
				L"Sec3-07 control: Standard latency without low-latency promotion enables Temporal Detail");

			const OutputSegments::PipelineSlotsPlan promoCompPlan = OutputSegments::BuildPipelineSlotsPlan(f, true, 0);
			Assert::IsFalse(promoCompPlan.next.Runs(PipelineSlots::Id::RepairTemporalDetail),
				L"Sec3-07: effectiveLowLatency=true with 0 ahead promotes Standard->Competitive and disables Temporal Detail");

			const OutputSegments::PipelineSlotsPlan promoGamesPlan = OutputSegments::BuildPipelineSlotsPlan(f, true, 1);
			Assert::IsFalse(promoGamesPlan.next.Runs(PipelineSlots::Id::RepairTemporalDetail),
				L"Sec3-07: effectiveLowLatency=true with queueAhead>0 promotes Standard->Games and disables Temporal Detail when tdGamesMode=false");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Sec3_10_WarpCleanReferenceGuardsMismatchedFallbackDimensions)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sec3_10_WarpCleanReferenceGuardsMismatchedFallbackDimensions)
		{
			const int w = 32, h = 32;
			TdV2Plane ref(w, h, 100.0);
			ref.at(4, 4) = std::numeric_limits<double>::quiet_NaN();
			const TdV2Plane wrongFallback(8, 8, 50.0);
			const std::vector<double> zeroVx(4, 0.0);
			const std::vector<double> zeroVy(4, 0.0);
			TdV2Plane outWarped;
			std::vector<uint8_t> outValid;
			StandInRegistry standIns;
			WarpCleanReference(ref, wrongFallback, ActiveRect::Full(w, h), zeroVx, zeroVy, 2, 2, 16, outWarped, outValid, &standIns);
			Assert::AreEqual(w, outWarped.w);
			Assert::AreEqual(h, outWarped.h);
			Assert::IsTrue(std::isfinite(outWarped.at(4, 4)), L"Sec3-10: mismatched fallbackClean must never read out of bounds or leave NaN");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Sec3_11_SpatialGuidedBilinearWeightScalesDefaultStepByBitDepth)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sec3_11_SpatialGuidedBilinearWeightScalesDefaultStepByBitDepth)
		{
			const double cellW[4] = { 1.0, 0.0, 1.0, 0.0 };
			const double cellC[4] = { 1.0, 1.0, 1.0, 1.0 };
			const double cellMean[4] = { 100.0, 102.0, 100.0, 102.0 };
			const double cellStd[4] = { 0.0, 0.0, 0.0, 0.0 };
			const double w8 = SpatialGuidedBilinearWeight(cellW, cellC, cellMean, cellStd, 2, 2, 15.5, 8.0, 16, 0.0, 100.0, 0.0, false, 8);
			const double w12 = SpatialGuidedBilinearWeight(cellW, cellC, cellMean, cellStd, 2, 2, 15.5, 8.0, 16, 0.0, 100.0, 0.0, false, 12);
			Assert::IsTrue(std::isfinite(w8) && std::isfinite(w12), L"Sec3-11: guided bilinear weights must remain finite across bit depths");
			Assert::IsTrue(w8 > w12 + 0.05, L"Sec3-11: 8-bit scaled step prior must strictly tighten range affinity vs 12-bit (w8 > w12)");
		}
	};
} // namespace TdV2HeliumAuditRedNs
} // namespace Tests
