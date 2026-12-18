// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave-A Track 1B + Track 2 Strictly Additive Regression & Signal-Physics Suite:
//   1. T1_05_NetSlotBeginRenderFrameAndParamSsboPoolMultiPassIsolation (Cpu):
//      Verifies INetRunner::BeginRenderFrame forwarding through NetSlot and ParamSsboPool multi-pass
//      in-flight SSBO isolation within a single render frame vs naive per-pass BeginFrame() ring wrap.
//   2. T1_07_AnchorOutputFrameBitEncodingPreservesWidened8BitAndP010CodeUnits (Cpu):
//      Verifies VpvGpu::AnchorOutputFrameBitEncoding anchors 8-bit & P010 UNORM {sample_depth, color_depth}
//      without mutating bit_shift, vs naive un-anchored widening collapsing CodeUnit 257x (1/255 -> 1/65535).
//   3. T1_08_ActiveRectFromFrameClampsInt32OverflowAndRejectsPartialNanCrops (Cpu):
//      Verifies TdV2::ActiveRectFromFrame clamps out-of-int32 finite crop bounds (1e20f) and partial-NaN
//      crops cleanly without signed float-to-int overflow UB (1-px sliver collapse negative control).
//   4. T1_09_RepairTemporalDetailSlotContractEnforcesVectorPrecedenceStatefulZoneAndNetKey (Cpu):
//      Verifies real PipelineSlots::ContractOf(Id::RepairTemporalDetail) declares {modifies=true,
//      needsVectors=true, stateful=true}, PipelineSlots::Validate rejects ordering before MotionEstimation
//      or after ColourToneGamut, and VpNets::NormaliseUpstreamKey retains "repair.temporal_detail".
//   5. Noct120_SpectralBandWarpVarianceGainDebiasesDecayingStructureAndMatchesWhiteLimit (Cpu):
//      Verifies first-principles [1/1] Pade spectral-centroid sub-pixel warp transfer against empirical
//      bicubic-warped M/H band energy on 2D radially decaying structure + exact white-noise boundary identity,
//      contrasted against naive flat-white BandWarpVarianceGain over-inflation negative control.
//   6. Noct120_SpectralWarpDebiasAndMonotonicEnergyRecoverSubpixelPanMiniGopPeaks (Cpu):
//      End-to-end GrainSplit::Compute -> WarpCleanReference -> DecomposeActiveBands ->
//      MeasureAlignedSharpnessFromCellEnergies -> AlignedSharpnessTracker -> FrameRoleDetector(2) test on
//      deterministic 8-bit sub-pixel panning mini-GOP frames paired with flat-white warp-bias, non-monotonic
//      shrinkage-inversion, and 5%-bright-highlight median-hijack negative controls.
//   7. Noct120_EffectiveLowBandBaseGrainVarStopsDarkShadowThreeCorneredHatGrainInjection (Cpu):
//      End-to-end GrainSplit::Compute -> TdV2ReferenceEngine::ProcessFrame & TdV2ChromaEngine::ProcessFrame
//      test proving EffectiveLowBandBaseGrainVar reconstructs unattenuated GrainSplit `base` low-band grain
//      on dark shadow cells (f -> 0, retainedGrainVar -> 0), eliminating spurious Band-L grain transfer
//      while preserving clean M/H recovery and contrasting against uncorrected low-band negative control.
//   8. T1_07_ChromaCflGpuPreservesP010ZeroSampleDepthBitShiftAndNeutralChromaOnWarp (GpuWarp):
//      Verifies ChromaUpscale::Gpu::CflModule::Apply on P010 {sample_depth=0, color_depth=10, bit_shift=6}
//      preserves bit_shift == 6 and neutral chroma ~0.5 on D3D11 WARP (vs pre-fix bit_shift=12 64x saturation).
//   9. Noct120_GpuQualityEvidenceAndLowBandGrainSolveMatchCpuReferenceOnWarp (GpuWarp):
//      Verifies 1:1 CPU <-> GPU WARP parity for ComputeQualityEvidenceGpu (with prevCellPriorTex) and
//      TdV2GpuEngine / TdV2ChromaGpuEngine low-band base-grain Three-Cornered Hat debiasing.
//
// Strict MSVC C++14 clean (#include "pch.h", (std::min)/(std::max), explicit Category attributes, 0 skips).

#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/OrderValidator.h>
#include <VP-V/core/Ramp.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/SlotContracts.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostInternal.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Metrics.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/scaling/chroma_upscale/ChromaCflGpu.h>
#include <VP-V/nets/NetFingerprint.h>
#include <VP-V/nets/NetSlot.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/SharedTestPlCache.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace WaveADeltaNoct120TestsNs
{
	namespace
	{
		constexpr double kPi = 3.14159265358979323846;

		class RecordingNetRunner final : public VpNets::INetRunner
		{
		public:
			uint64_t lastRenderKey = 0;
			size_t beginRenderFrameCalls = 0;

			const char* Name() const override { return "recording"; }

			VpNets::NetCapabilities Capabilities(const VpNets::NetDeviceContext&) const override
			{
				VpNets::NetCapabilities c{};
				c.compute = true;
				c.renderableRgba16f = true;
				c.renderableRgba32f = true;
				c.storableRgba16f = true;
				c.storableRgba32f = true;
				c.linearRgba16f = true;
				c.linearRgba32f = true;
				return c;
			}
			bool Prepare(const VpNets::NetDeviceContext&, const VpNets::NetPackage&,
				const VpNets::NetPrepareParams&, std::string*) override
			{
				return true;
			}
			bool Run(const VpNets::NetDeviceContext&, const VpNets::NetRunInputs&,
				VpNets::NetTexture&, std::string*) override
			{
				return true;
			}
			void Release() override {}
			void BeginRenderFrame(uint64_t renderKey) noexcept override
			{
				lastRenderKey = renderKey;
				++beginRenderFrameCalls;
			}
		};

		TdV2::TdV2Plane RenderNocturnalSyntheticMaster(int w, int h, double panX, double panY, int sourceBits)
		{
			const double ds = TdV2::DepthScale(sourceBits);
			const double peak = TdV2::PeakCodeForBits(sourceBits);
			TdV2::TdV2Plane p(w, h, 0.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const double sx = static_cast<double>(x) - panX;
					const double sy = static_cast<double>(y) - panY;
					// 75% dark low-gradient nocturnal shadow background + 25% lit multi-scale architectural window.
					double v10 = 96.0 + 24.0 * std::sin(2.0 * kPi * sx / 96.0) * std::cos(2.0 * kPi * sy / 80.0);
					v10 += 7.5 * std::sin(2.0 * kPi * (sx / 9.5 + sy / 11.0)) +
					       5.5 * std::cos(2.0 * kPi * (sx / 4.4 - sy / 4.9));
					const double wx = TdV2::SmoothstepC1(44.0, 56.0, sx) * (1.0 - TdV2::SmoothstepC1(132.0, 144.0, sx));
					const double wy = TdV2::SmoothstepC1(24.0, 36.0, sy) * (1.0 - TdV2::SmoothstepC1(92.0, 104.0, sy));
					const double litMask = wx * wy;
					if (litMask > 0.0)
					{
						const double arch = 240.0 +
							88.0 * std::sin(2.0 * kPi * sx / 13.0) * std::cos(2.0 * kPi * sy / 15.0) +
							54.0 * std::cos(2.0 * kPi * (sx / 5.2 + sy / 5.9)) +
							36.0 * std::sin(2.0 * kPi * (sx / 2.8 - sy / 3.2));
						v10 += litMask * arch;
					}
					p.at(x, y) = (std::max)(16.0 * ds, (std::min)(peak - 8.0 * ds, v10 * ds));
				}
			}
			return p;
		}

		TdV2::TdV2Plane MakeBandShapedGrain(int w, int h, uint32_t seed, double sigma8Bit, int sourceBits)
		{
			const double ds = TdV2::DepthScale(sourceBits) / TdV2::DepthScale(8);
			const double targetStd = sigma8Bit * ds;
			TdV2::TdV2Plane raw(w, h, 0.0);
			std::mt19937 rng(seed);
			std::normal_distribution<double> nd(0.0, 1.0);
			for (size_t i = 0; i < raw.v.size(); ++i)
				raw.v[i] = nd(rng);
			const TdV2::ThreeBandPlanes rb = TdV2::DecomposeActiveBands(raw, TdV2::ActiveRect::Full(w, h));
			TdV2::TdV2Plane g(w, h, 0.0);
			double m2 = 0.0;
			for (size_t i = 0; i < g.v.size(); ++i)
			{
				g.v[i] = 0.50 * rb.L.v[i] + 1.25 * rb.M.v[i] + 0.95 * rb.H.v[i];
				m2 += g.v[i] * g.v[i];
			}
			const double scale = targetStd / std::sqrt(m2 / static_cast<double>(g.v.size()));
			for (size_t i = 0; i < g.v.size(); ++i)
				g.v[i] *= scale;
			return g;
		}

		TdV2::TdV2Plane Quantize8x8DeadZone(
			const TdV2::TdV2Plane& master,
			const TdV2::TdV2Plane* pred,
			double step8Bit,
			double deadZonePhi,
			double hfRdoScale,
			int sourceBits)
		{
			const double ds = TdV2::DepthScale(sourceBits) / TdV2::DepthScale(8);
			const double stepBase = step8Bit * ds;
			const double peak = TdV2::PeakCodeForBits(sourceBits);
			TdV2::TdV2Plane rec(master.w, master.h, 0.0);
			for (int by = 0; by < master.h; by += 8)
			{
				for (int bx = 0; bx < master.w; bx += 8)
				{
					double blk[64] = {}, coeff[64] = {}, recon[64] = {};
					for (int y = 0; y < 8; ++y)
						for (int x = 0; x < 8; ++x)
							blk[y * 8 + x] = master.at(bx + x, by + y) - (pred ? pred->at(bx + x, by + y) : 0.0);
					TdV2::ForwardDct8x8(blk, coeff);
					for (int v = 0; v < 8; ++v)
					{
						for (int u = 0; u < 8; ++u)
						{
							if (u == 0 && v == 0 && pred == nullptr)
								continue;
							const double freqNorm = std::hypot(static_cast<double>(u), static_cast<double>(v)) / std::hypot(7.0, 7.0);
							const double qStep = stepBase * (1.0 + (hfRdoScale - 1.0) * freqNorm);
							const double theta = deadZonePhi * qStep;
							const double c = coeff[v * 8 + u];
							const double ac = std::fabs(c);
							if (ac < theta)
								coeff[v * 8 + u] = 0.0;
							else
							{
								const double k = std::floor((ac - theta) / qStep) + 1.0;
								coeff[v * 8 + u] = (c >= 0.0) ? (k * qStep) : (-k * qStep);
							}
						}
					}
					TdV2::InverseDct8x8(coeff, recon);
					for (int y = 0; y < 8; ++y)
					{
						for (int x = 0; x < 8; ++x)
						{
							const double p = pred ? pred->at(bx + x, by + y) : 0.0;
							const double val = std::nearbyint(p + recon[y * 8 + x]);
							rec.at(bx + x, by + y) = (std::max)(0.0, (std::min)(peak, val));
						}
					}
				}
			}
			return rec;
		}

		void RunGrainSplitWithRetainedVar(
			const TdV2::TdV2Plane& src,
			int cellPx,
			int sourceBits,
			TdV2::TdV2Plane& outClean,
			std::vector<double>& outRetainedVar)
		{
			GrainSplit::Params gsParams = GrainSplit::DefaultParams();
			gsParams.sourceBits = sourceBits;
			GrainSplit::Plane gp(src.w, src.h);
			gp.v = src.v;
			const GrainSplit::Split sp = GrainSplit::Compute(gp, 1.0, cellPx, gsParams);
			outClean = TdV2::TdV2Plane(src.w, src.h);
			outClean.v = sp.clean.v;
			const int cw = (src.w + cellPx - 1) / cellPx;
			const int ch = (src.h + cellPx - 1) / cellPx;
			outRetainedVar.assign(static_cast<size_t>(cw * ch), 0.0);
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const int gx = (std::min)(sp.bw - 1, TdV2::MapCellToGrainGrid(cx, cellPx, sp.B));
					const int gy = (std::min)(sp.bh - 1, TdV2::MapCellToGrainGrid(cy, cellPx, sp.B));
					double sumF2 = 0.0;
					size_t cnt = 0;
					for (int y = cy * cellPx; y < (std::min)(src.h, (cy + 1) * cellPx); ++y)
					{
						for (int x = cx * cellPx; x < (std::min)(src.w, (cx + 1) * cellPx); ++x)
						{
							const double fv = sp.f.at(x, y);
							sumF2 += fv * fv;
							++cnt;
						}
					}
					const double meanF2 = cnt > 0 ? (sumF2 / static_cast<double>(cnt)) : 0.0;
					outRetainedVar[static_cast<size_t>(cy * cw + cx)] =
						sp.N[static_cast<size_t>(gy * sp.bw + gx)] * meanF2;
				}
			}
		}

		struct WarpScope
		{
			std::string capturedLog;
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;

			static void LogCb(void* priv, enum pl_log_level level, const char* msg)
			{
				if (!priv || !msg || level > PL_LOG_WARN)
					return;
				std::string* dst = static_cast<std::string*>(priv);
				dst->append(msg);
				dst->push_back('\n');
			}

			WarpScope()
			{
				pl_log_params lp{};
				lp.log_cb = &WarpScope::LogCb;
				lp.log_priv = &capturedLog;
				lp.log_level = PL_LOG_WARN;
				log = pl_log_create(PL_API_VER, &lp);
				if (!log)
					return;
				const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
				d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
				if (!d3d11 || !d3d11->gpu)
					return;
				gpu = d3d11->gpu;
				dispatch = pl_dispatch_create(log, gpu);
			}

			~WarpScope()
			{
				if (dispatch)
					pl_dispatch_destroy(&dispatch);
				if (d3d11)
					::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
				if (log)
					pl_log_destroy(&log);
			}

			WarpScope(const WarpScope&) = delete;
			WarpScope& operator=(const WarpScope&) = delete;

			void AssertReady() const
			{
				Assert::IsNotNull(log);
				Assert::IsNotNull(d3d11);
				Assert::IsNotNull(gpu);
				Assert::IsNotNull(dispatch);
			}
		};

		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~ScopedPlTex()
			{
				if (gpu && tex)
					pl_tex_destroy(gpu, &tex);
			}
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
		};
	}

	TEST_CLASS(WaveATrack1BCpuAndContractTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(T1_05_NetSlotBeginRenderFrameAndParamSsboPoolMultiPassIsolation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_05_NetSlotBeginRenderFrameAndParamSsboPoolMultiPassIsolation)
		{
			RecordingNetRunner runner;
			FallbackStatus::Registry fallbackReg;
			VpNets::NetBypassSet bypass(fallbackReg);
			VpNets::NetSlot slot(runner, bypass);

			// Negative control 1: before BeginRenderFrame, runner has 0 recorded render-frame boundaries.
			Assert::AreEqual(static_cast<size_t>(0), runner.beginRenderFrameCalls);
			Assert::AreEqual(static_cast<uint64_t>(0), runner.lastRenderKey);

			slot.BeginRenderFrame(77u);
			Assert::AreEqual(static_cast<size_t>(1), runner.beginRenderFrameCalls);
			Assert::AreEqual(static_cast<uint64_t>(77), runner.lastRenderKey);

			// Multi-pass single-render-frame ParamSsboPool isolation vs naive per-pass BeginFrame() ring wrap:
			VpvGpu::ParamSsboPool protectedPool;
			VpvGpu::ParamSsboPool naivePool;
			uint64_t protPass1Gen = 0;
			uint64_t naivePass1Gen = 0;
			for (int pass = 0; pass < 4; ++pass)
			{
				protectedPool.BeginRenderFrame(77u);
				naivePool.BeginFrame();
				if (pass == 0)
				{
					protPass1Gen = protectedPool.frameGen;
					naivePass1Gen = naivePool.frameGen;
				}
			}
			Assert::AreEqual(static_cast<uint64_t>(1), protectedPool.frameGen,
				L"BeginRenderFrame(77) across 4 passes in one render frame must advance frameGen exactly once");
			Assert::IsTrue((protectedPool.frameGen - protPass1Gen) < VpvGpu::kParamSsboInFlightFrames,
				L"Protected multi-pass frame must keep pass-1 SSBO slot locked in-flight across all 4 passes");
			// Same-input naive negative control: per-pass BeginFrame() reaches frameGen=4 on pass 4 (4 - 1 >= 3),
			// prematurely unlocking pass 1's still-queued SSBO inside the same unflushed D3D11 frame!
			Assert::IsTrue((naivePool.frameGen - naivePass1Gen) >= VpvGpu::kParamSsboInFlightFrames,
				L"Negative control: naive per-pass BeginFrame() wraps the 3-frame in-flight guard on pass 4");

			protectedPool.BeginRenderFrame(78u);
			Assert::AreEqual(static_cast<uint64_t>(2), protectedPool.frameGen,
				L"Advancing renderKey 77 -> 78 must advance frameGen to 2");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T1_07_AnchorOutputFrameBitEncodingPreservesWidened8BitAndP010CodeUnits)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_07_AnchorOutputFrameBitEncodingPreservesWidened8BitAndP010CodeUnits)
		{
			pl_fmt_t fmtR8Unorm{};
			fmtR8Unorm.type = PL_FMT_UNORM;
			fmtR8Unorm.component_depth[0] = 8;
			pl_tex_t texR8{};
			texR8.params.format = &fmtR8Unorm;

			pl_fmt_t fmtR16Unorm{};
			fmtR16Unorm.type = PL_FMT_UNORM;
			fmtR16Unorm.component_depth[0] = 16;
			pl_tex_t texWidenedR16{};
			texWidenedR16.params.format = &fmtR16Unorm;

			// 1. 8-bit UNORM source with {sample_depth=0, color_depth=8, bit_shift=0} widened to R16_UNORM:
			//    Naive negative control (un-anchored) collapses VpvGpu::CodeUnit 257x from 1/255 to 1/65535!
			const pl_bit_encoding unanchored8{ 0, 8, 0 };
			const double naiveCuWidened = VpvGpu::CodeUnit(&texWidenedR16, unanchored8, 8);
			Assert::AreEqual(1.0 / 65535.0, naiveCuWidened, 1e-12,
				L"Negative control: un-anchored sample_depth==0 on widened R16 collapses CodeUnit 257x to 1/65535");

			pl_bit_encoding anchored8 = unanchored8;
			VpvGpu::AnchorOutputFrameBitEncoding(&texR8, anchored8);
			Assert::AreEqual(8, anchored8.sample_depth);
			Assert::AreEqual(8, anchored8.color_depth);
			Assert::AreEqual(0, anchored8.bit_shift);
			const double fixedCuWidened = VpvGpu::CodeUnit(&texWidenedR16, anchored8, 8);
			Assert::AreEqual(1.0 / 255.0, fixedCuWidened, 1e-12,
				L"AnchorOutputFrameBitEncoding must preserve 1/255 CodeUnit after widening 8-bit UNORM to R16");

			// 2. P010 {sample_depth=0, color_depth=10, bit_shift=6} on R16_UNORM: must anchor sample_depth=16
			//    WITHOUT double-shifting bit_shift (bit_shift stays 6, never 6 + (16 - 10) = 12!).
			pl_bit_encoding p010Bits{ 0, 10, 6 };
			VpvGpu::AnchorOutputFrameBitEncoding(&texWidenedR16, p010Bits);
			Assert::AreEqual(16, p010Bits.sample_depth);
			Assert::AreEqual(10, p010Bits.color_depth);
			Assert::AreEqual(6, p010Bits.bit_shift,
				L"AnchorOutputFrameBitEncoding must NEVER double-shift P010 bit_shift from 6 to 12");
			Assert::AreEqual(64.0 / 65535.0, VpvGpu::CodeUnit(&texWidenedR16, p010Bits, 10), 1e-12);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T1_08_ActiveRectFromFrameClampsInt32OverflowAndRejectsPartialNanCrops)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_08_ActiveRectFromFrameClampsInt32OverflowAndRejectsPartialNanCrops)
		{
			constexpr int kW = 1920;
			constexpr int kH = 1080;

			// Naive negative control reproducing pre-fix signed int64/int32 wrap model without invoking C++ UB:
			// when x1 > INT_MAX wraps negative (like x86 cvttsd2si 0x80000000), max(x0 + 1, min(w, wrapped)) collapses to 1 px!
			const int wrappedIntMin = (std::numeric_limits<int>::min)();
			const int naiveCollapsedX1 = (std::max)(0 + 1, (std::min)(kW, wrappedIntMin));
			Assert::AreEqual(1, naiveCollapsedX1,
				L"Negative control: wrapped out-of-int32 ceiling collapses active width to a 1-pixel sliver");

			// 1. Out-of-int32 finite crop bounds (1e20f) must clamp cleanly to full frame [0, 1920] x [0, 1080].
			pl_frame hugeCropFrame{};
			hugeCropFrame.crop.x0 = -1.0e20f;
			hugeCropFrame.crop.y0 = 140.0f;
			hugeCropFrame.crop.x1 = 1.0e20f;
			hugeCropFrame.crop.y1 = 940.0f;
			const TdV2::ActiveRect arHuge = TdV2::ActiveRectFromFrame(hugeCropFrame, kW, kH);
			Assert::AreEqual(0, arHuge.x0);
			Assert::AreEqual(kW, arHuge.x1,
				L"ActiveRectFromFrame must clamp x1 = 1e20f to frame width 1920 (never collapse to 1-px sliver)");
			Assert::AreEqual(140, arHuge.y0);
			Assert::AreEqual(940, arHuge.y1);

			// 2. Partial-NaN crop {x0 = 120, x1 = NaN} must reject the corrupt crop and return full frame [0, 1920].
			pl_frame nanCropFrame{};
			nanCropFrame.crop.x0 = 120.0f;
			nanCropFrame.crop.y0 = 0.0f;
			nanCropFrame.crop.x1 = std::numeric_limits<float>::quiet_NaN();
			nanCropFrame.crop.y1 = 1080.0f;
			const TdV2::ActiveRect arNan = TdV2::ActiveRectFromFrame(nanCropFrame, kW, kH);
			Assert::AreEqual(0, arNan.x0, L"Partial-NaN crop must fall back cleanly to full-frame x0 = 0");
			Assert::AreEqual(kW, arNan.x1);
			Assert::AreEqual(0, arNan.y0);
			Assert::AreEqual(kH, arNan.y1);

			// Shared RampMath crop-span & floor helpers (HIGH-01 sibling sweep):
			Assert::AreEqual(1920, RampMath::ClampFiniteSpanToInt(0.0, 1920.0, false));
			Assert::AreEqual(0, RampMath::ClampFiniteSpanToInt(1920.0, 100.0, false),
				L"Ordered target span must return 0 on inverted x1 < x0");
			Assert::AreEqual(1820, RampMath::ClampFiniteSpanToInt(1920.0, 100.0, true),
				L"Unordered abs span must return |x1 - x0|");
			Assert::AreEqual((std::numeric_limits<int>::max)() / 2, RampMath::ClampFiniteSpanToInt(0.0, 1.0e20, true),
				L"Out-of-int32 finite span 1e20 must saturate cleanly at INT_MAX/2 without lround overflow");
			Assert::AreEqual(0, RampMath::ClampFiniteSpanToInt(0.0, std::numeric_limits<double>::quiet_NaN(), true));
			Assert::AreEqual(0, RampMath::ClampFiniteSpanToInt(0.0, std::numeric_limits<double>::infinity(), true));
			Assert::AreEqual(1919, RampMath::ClampFiniteFloorToInt(1.0e20, 0, 1919));
			Assert::AreEqual(0, RampMath::ClampFiniteFloorToInt(-1.0e20, 0, 1919));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(T1_09_RepairTemporalDetailSlotContractEnforcesVectorPrecedenceStatefulZoneAndNetKey)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_09_RepairTemporalDetailSlotContractEnforcesVectorPrecedenceStatefulZoneAndNetKey)
		{
			const PipelineSlots::Contract tdC = PipelineSlots::ContractOf(PipelineSlots::Id::RepairTemporalDetail);
			Assert::IsTrue(tdC.modifies, L"RepairTemporalDetail live contract must set modifies = true");
			Assert::IsTrue(tdC.needsVectors, L"RepairTemporalDetail live contract must set needsVectors = true");
			Assert::IsTrue(tdC.stateful, L"RepairTemporalDetail live contract must set stateful = true");

			// Same-input negative control: a non-modifying, stateless, vector-free contract (pre-fix 6b25070c4 bug)
			// wrongly permits RepairTemporalDetail before MotionEstimation and strips it from NormaliseUpstreamKey!
			std::vector<PipelineSlots::Id> tdBeforeMotion = PipelineSlots::DefaultOrder();
			const auto tdIt = std::find(tdBeforeMotion.begin(), tdBeforeMotion.end(), PipelineSlots::Id::RepairTemporalDetail);
			Assert::IsTrue(tdIt != tdBeforeMotion.end());
			tdBeforeMotion.erase(tdIt);
			const auto meIt = std::find(tdBeforeMotion.begin(), tdBeforeMotion.end(), PipelineSlots::Id::MotionEstimation);
			Assert::IsTrue(meIt != tdBeforeMotion.end());
			tdBeforeMotion.insert(meIt, PipelineSlots::Id::RepairTemporalDetail);

			auto brokenPreFixContract = [](PipelineSlots::Id id) -> PipelineSlots::Contract {
				PipelineSlots::Contract c = PipelineSlots::ContractOf(id);
				if (id == PipelineSlots::Id::RepairTemporalDetail)
				{
					c.modifies = false;
					c.needsVectors = false;
					c.stateful = false;
				}
				return c;
			};
			std::string negReason;
			Assert::IsTrue(PipelineSlots::ValidateWithContracts(tdBeforeMotion, brokenPreFixContract, &negReason),
				L"Negative control: pre-fix {modifies=false, needsVectors=false, stateful=false} wrongly accepts TD before MotionEstimation");

			// Real production PipelineSlots::Validate MUST reject TD before MotionEstimation and TD after ColourToneGamut!
			std::string errBeforeMotion;
			Assert::IsFalse(PipelineSlots::Validate(tdBeforeMotion, &errBeforeMotion),
				L"Real PipelineSlots::Validate must reject RepairTemporalDetail placed before MotionEstimation");
			Assert::IsTrue(errBeforeMotion.find("repair.temporal_detail") != std::string::npos);

			std::vector<PipelineSlots::Id> tdAfterToneGamut = PipelineSlots::DefaultOrder();
			const auto tdIt2 = std::find(tdAfterToneGamut.begin(), tdAfterToneGamut.end(), PipelineSlots::Id::RepairTemporalDetail);
			tdAfterToneGamut.erase(tdIt2);
			const auto tgIt = std::find(tdAfterToneGamut.begin(), tdAfterToneGamut.end(), PipelineSlots::Id::ColourToneGamut);
			Assert::IsTrue(tgIt != tdAfterToneGamut.end());
			tdAfterToneGamut.insert(tgIt + 1, PipelineSlots::Id::RepairTemporalDetail);
			std::string errAfterFv;
			Assert::IsFalse(PipelineSlots::Validate(tdAfterToneGamut, &errAfterFv),
				L"Real PipelineSlots::Validate must reject stateful RepairTemporalDetail downstream of frame-varying ColourToneGamut");

			// NetFingerprint::NormaliseUpstreamKey MUST retain "repair.temporal_detail" when TD runs upstream of a net!
			Assert::AreEqual(std::string("scaling.rebase>repair.temporal_detail"),
				VpNets::NormaliseUpstreamKey("motion.estimation>scaling.rebase>repair.temporal_detail"));
		}
	};

	TEST_CLASS(WaveATrack2Noct120PhysicsCpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(Noct120_SpectralBandWarpVarianceGainDebiasesDecayingStructureAndMatchesWhiteLimit)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Noct120_SpectralBandWarpVarianceGainDebiasesDecayingStructureAndMatchesWhiteLimit)
		{
			constexpr int kW = 128;
			constexpr int kH = 96;
			constexpr int kCellPx = 16;
			constexpr int kCW = kW / kCellPx;
			constexpr int kCH = kH / kCellPx;
			constexpr int kBits = 8;

			const TdV2::BandWhiteNoiseGains gains = TdV2::ComputeBandWhiteNoiseGains(0.0);
			const double ds = TdV2::DepthScale(kBits);
			const double midTexFloor = 2.0 * gains.mid * (ds * ds / 12.0);

			// 1. Exact boundary limits: white-noise H/M ratio -> exact BandWarpVarianceGain; DC-only H=0 -> 1.0.
			const double betaWhiteH = TdV2::BandWarpVarianceGain(2, false, 0.50, -0.25, 0.0);
			const double betaSpecWhiteLimit = TdV2::SpectralBandWarpVarianceGain(
				2, false, 0.50, -0.25, 100.0 * gains.mid, 100.0 * gains.fine, midTexFloor, gains.mid, gains.fine, 0.0);
			Assert::AreEqual(betaWhiteH, betaSpecWhiteLimit, 1e-12,
				L"At flat white-noise r_HM = r_white, SpectralBandWarpVarianceGain must equal BandWarpVarianceGain identically");
			const double betaSpecLowLimit = TdV2::SpectralBandWarpVarianceGain(
				2, false, 0.50, -0.25, 100.0, 0.0, midTexFloor, gains.mid, gains.fine, 0.0);
			Assert::AreEqual(1.0, betaSpecLowLimit, 1e-12,
				L"At vanishing H/M ratio r_HM = 0, SpectralBandWarpVarianceGain must approach 1.0");

			// 2. Empirical sub-pixel warp test on natural radially decaying coded structure at (0.50, -0.25) px shift:
			const TdV2::TdV2Plane src = RenderNocturnalSyntheticMaster(kW, kH, 0.0, 0.0, kBits);
			const TdV2::TdV2Plane cur = RenderNocturnalSyntheticMaster(kW, kH, 0.50, -0.25, kBits);
			const TdV2::CellMotionField mv =
				TdV2::CellMotionField::Uniform(kCW, kCH, -0.50, 0.25, -0.50, 0.25, TdV2::RegionMotionClass::Camera);
			TdV2::TdV2Plane warpedSrc;
			std::vector<uint8_t> validPx;
			TdV2::WarpCleanReference(src, cur, TdV2::ActiveRect::Full(kW, kH),
				mv.vx, mv.vy, kCW, kCH, kCellPx, warpedSrc, validPx,
				nullptr, &mv.valid, &mv.cls, nullptr, nullptr, true, false);

			const TdV2::ThreeBandPlanes bCur = TdV2::DecomposeActiveBands(cur, TdV2::ActiveRect::Full(kW, kH));
			const TdV2::ThreeBandPlanes bWrp = TdV2::DecomposeActiveBands(warpedSrc, TdV2::ActiveRect::Full(kW, kH));

			std::vector<double> curM(kCW * kCH, 0.0), curH(kCW * kCH, 0.0), prvM(kCW * kCH, 0.0), prvH(kCW * kCH, 0.0);
			for (int cy = 1; cy < kCH - 1; ++cy)
			{
				for (int cx = 1; cx < kCW - 1; ++cx)
				{
					const size_t ci = static_cast<size_t>(cy * kCW + cx);
					double cm = 0.0, ch = 0.0, pm = 0.0, ph = 0.0;
					size_t cnt = 0;
					for (int y = cy * kCellPx; y < (cy + 1) * kCellPx; ++y)
					{
						for (int x = cx * kCellPx; x < (cx + 1) * kCellPx; ++x)
						{
							const size_t p = static_cast<size_t>(y * kW + x);
							if (!validPx[p]) continue;
							cm += bCur.M.v[p] * bCur.M.v[p];
							ch += bCur.H.v[p] * bCur.H.v[p];
							pm += bWrp.M.v[p] * bWrp.M.v[p];
							ph += bWrp.H.v[p] * bWrp.H.v[p];
							++cnt;
						}
					}
					if (cnt > 0)
					{
						curM[ci] = cm / static_cast<double>(cnt);
						curH[ci] = ch / static_cast<double>(cnt);
						prvM[ci] = pm / static_cast<double>(cnt);
						prvH[ci] = ph / static_cast<double>(cnt);
					}
				}
			}
			std::vector<uint8_t> interiorMask(kCW * kCH, 0u);
			for (int cy = 1; cy < kCH - 1; ++cy)
				for (int cx = 1; cx < kCW - 1; ++cx)
					interiorMask[static_cast<size_t>(cy * kCW + cx)] = 1u;

			// Identical intrinsic sharpness (cur and src have identical continuous spectrum before sub-pixel pan):
			// MeasureAlignedSharpnessFromCellEnergies MUST stay near r_t ~ 0 (|r_t| < 0.14), whereas naive flat-white
			// BandWarpVarianceGain over-divides prvH by 0.4126 and biases r_t strongly negative (< -0.25)!
			const TdV2::AlignedSharpnessSummary fixedEqualSharp = TdV2::MeasureAlignedSharpnessFromCellEnergies(
				curM, curH, prvM, prvH, mv.vx, mv.vy, interiorMask, nullptr, nullptr, kBits);
			Assert::IsTrue(fixedEqualSharp.valid);
			Assert::IsTrue(std::fabs(fixedEqualSharp.relativeSharpnessR) < 0.14,
				L"Equal-sharpness sub-pixel pan must stay within |r_t| < 0.14 under SpectralBandWarpVarianceGain");

			// Same-input naive negative control: flat-white BandWarpVarianceGain over-inflates prvH by 1 / 0.4126 = 2.42x!
			std::vector<double> naiveLrs;
			for (size_t ci = 0; ci < interiorMask.size(); ++ci)
			{
				if (!interiorMask[ci] || curH[ci] <= midTexFloor || prvH[ci] <= midTexFloor)
					continue;
				const double bMp = TdV2::BandWarpVarianceGain(1, false, mv.vx[ci], mv.vy[ci], 0.0);
				const double bHp = TdV2::BandWarpVarianceGain(2, false, mv.vx[ci], mv.vy[ci], 0.0);
				const double eCurNaive = curM[ci] + curH[ci];
				const double ePrvNaive = (prvM[ci] / bMp) + (prvH[ci] / bHp);
				naiveLrs.push_back(std::log(eCurNaive / ePrvNaive));
			}
			Assert::IsFalse(naiveLrs.empty());
			const double naiveEqualSharpR = RobustStats::Median(naiveLrs, RobustStats::MedianRule::MeanOfMiddle);
			Assert::IsTrue(naiveEqualSharpR < -0.20,
				L"Negative control: flat-white BandWarpVarianceGain severely biases equal-sharpness sub-pixel pan negative");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Noct120_SpectralWarpDebiasAndMonotonicEnergyRecoverSubpixelPanMiniGopPeaks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Noct120_SpectralWarpDebiasAndMonotonicEnergyRecoverSubpixelPanMiniGopPeaks)
		{
			// Part A: Sub-pixel panning 8-bit mini-GOP peak recovery under SpectralBandWarpVarianceGain +
			// prevWarpedGrain + 50%-breakdown unweighted median (vs flat-white BandWarpVarianceGain negative control).
			constexpr int kW = 192;
			constexpr int kH = 128;
			constexpr int kCellPx = 16;
			constexpr int kCW = kW / kCellPx;
			constexpr int kCH = kH / kCellPx;
			constexpr size_t kCells = static_cast<size_t>(kCW * kCH);
			constexpr int kBits = 8;
			constexpr int kFrames = 16;

			// Mini-GOP pattern matching 5-frame hierarchical B structure: 0=I, 1=b, 2=B(peak), 3=b, 4=b, 5=P(peak), ...
			std::vector<char> sliceType(kFrames, 'b');
			sliceType[0] = 'I';
			for (int g = 0; g < kFrames; g += 5)
			{
				if (g > 0 && g < kFrames) sliceType[g] = 'P';
				if (g + 2 < kFrames) sliceType[g + 2] = 'B';
			}

			std::vector<double> panX(kFrames), panY(kFrames);
			std::vector<TdV2::TdV2Plane> masterY(kFrames), recY(kFrames), recCleanY(kFrames);
			std::vector<std::vector<double>> recRetG(kFrames);
			std::vector<TdV2::ThreeBandPlanes> recBands(kFrames);

			auto warpMc = [&](const TdV2::TdV2Plane& ref, double dx, double dy) {
				const TdV2::CellMotionField mv =
					TdV2::CellMotionField::Uniform(kCW, kCH, dx, dy, dx, dy, TdV2::RegionMotionClass::Camera);
				TdV2::TdV2Plane wPlane;
				std::vector<uint8_t> vPx;
				TdV2::WarpCleanReference(ref, ref, TdV2::ActiveRect::Full(kW, kH),
					mv.vx, mv.vy, kCW, kCH, kCellPx, wPlane, vPx,
					nullptr, &mv.valid, &mv.cls, nullptr, nullptr, true, false);
				return wPlane;
			};
			auto biPred = [](const TdV2::TdV2Plane& a, const TdV2::TdV2Plane& b, double wa) {
				TdV2::TdV2Plane out(a.w, a.h, 0.0);
				for (size_t i = 0; i < out.v.size(); ++i)
					out.v[i] = wa * a.v[i] + (1.0 - wa) * b.v[i];
				return out;
			};

			const double peakCode = TdV2::PeakCodeForBits(kBits);
			const double ds8 = TdV2::DepthScale(kBits);
			std::vector<TdV2::TdV2Plane> cleanMaster(kFrames);
			for (int t = 0; t < kFrames; ++t)
			{
				panX[t] = 0.50 * static_cast<double>(t);
				panY[t] = -0.50 * static_cast<double>(t);
				// Multi-scale M-dominant 1/f^2 scene: 50% smooth top background (so GrainSplit's MAD estimator
				// recovers the exact post-coding grain floor without spilling into textured blocks) + 50% M-dominant textured foreground.
				cleanMaster[t] = TdV2::TdV2Plane(kW, kH, 0.0);
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const double sx = static_cast<double>(x) - panX[t];
						const double sy = static_cast<double>(y) - panY[t];
						const double mask = (y >= (kH / 2)) ? 1.0 : 0.0;
						// Center mid-grey scene at v10 = 320.0 (midpoint of GrainSplit NLF Bin 2 [256, 384))
						// so all quiet and textured blocks stay 44+ 10-bit codes inside Bin 2 across all pan offsets,
						// eliminating the 112+18=130 > 128 Bin-0/Bin-1 levelMinBlocks=8 threshold crossing at t=12!
						const double v10 = 320.0 +
							mask * (18.0 * std::sin(2.0 * kPi * sx / 96.0) * std::cos(2.0 * kPi * sy / 80.0) +
							        48.0 * std::sin(2.0 * kPi * sx / 14.0) * std::cos(2.0 * kPi * sy / 15.0) +
							        12.0 * std::cos(2.0 * kPi * (sx / 4.6 - sy / 4.8)));
						cleanMaster[t].at(x, y) = (std::max)(16.0 * ds8, (std::min)(peakCode - 8.0 * ds8, v10 * ds8));
					}
				}
				masterY[t] = cleanMaster[t];
			}

			auto inLoopSmooth = [](const TdV2::TdV2Plane& src, double sideW) {
				const double centerW = 1.0 - 2.0 * sideW;
				TdV2::TdV2Plane tmp(src.w, src.h, 0.0), out(src.w, src.h, 0.0);
				for (int y = 0; y < src.h; ++y)
				{
					for (int x = 0; x < src.w; ++x)
					{
						const int xm = (x > 0) ? (x - 1) : 0;
						const int xp = (x + 1 < src.w) ? (x + 1) : (src.w - 1);
						tmp.at(x, y) = sideW * src.at(xm, y) + centerW * src.at(x, y) + sideW * src.at(xp, y);
					}
				}
				for (int y = 0; y < src.h; ++y)
				{
					const int ym = (y > 0) ? (y - 1) : 0;
					const int yp = (y + 1 < src.h) ? (y + 1) : (src.h - 1);
					for (int x = 0; x < src.w; ++x)
						out.at(x, y) = sideW * tmp.at(x, ym) + centerW * tmp.at(x, y) + sideW * tmp.at(x, yp);
				}
				return out;
			};

			auto makeSteadyAnchor = [&](int idx) {
				const TdV2::TdV2Plane a = warpMc(warpMc(cleanMaster[idx], 0.50, -0.50), -0.50, 0.50);
				return Quantize8x8DeadZone(cleanMaster[idx], &a, 1.8, 0.55, 1.15, kBits);
			};
			recY[0] = makeSteadyAnchor(0);
			for (int g = 0; g < kFrames; g += 5)
			{
				if (g + 5 < kFrames)
				{
					const TdV2::TdV2Plane baseAnchor = (g == 0) ? recY[0] : makeSteadyAnchor(g);
					const TdV2::TdV2Plane predP = warpMc(baseAnchor, -(panX[g + 5] - panX[g]), -(panY[g + 5] - panY[g]));
					recY[g + 5] = Quantize8x8DeadZone(cleanMaster[g + 5], &predP, 1.8, 0.55, 1.15, kBits);
				}
				if (g + 2 < kFrames)
				{
					const int tB = g + 2;
					const TdV2::TdV2Plane predB = (g + 5 < kFrames)
						? biPred(warpMc(recY[g], -(panX[tB] - panX[g]), -(panY[tB] - panY[g])),
						         warpMc(recY[g + 5], -(panX[tB] - panX[g + 5]), -(panY[tB] - panY[g + 5])), 0.6)
						: warpMc(recY[g], -(panX[tB] - panX[g]), -(panY[tB] - panY[g]));
					recY[tB] = Quantize8x8DeadZone(cleanMaster[tB], &predB, 1.8, 0.55, 1.15, kBits);
				}
				const int offs[3] = { 1, 3, 4 };
				for (int oi = 0; oi < 3; ++oi)
				{
					const int off = offs[oi];
					if (g + off >= kFrames) continue;
					const int tb = g + off;
					const int r0 = (off == 1) ? g : ((g + 2 < kFrames) ? (g + 2) : g);
					const int r1 = (off == 1) ? ((g + 2 < kFrames) ? (g + 2) : g) : ((g + 5 < kFrames) ? (g + 5) : r0);
					const double w0 = (off == 3) ? 0.65 : ((off == 4) ? 0.35 : 0.50);
					const TdV2::TdV2Plane pred = biPred(
						warpMc(recY[r0], -(panX[tb] - panX[r0]), -(panY[tb] - panY[r0])),
						warpMc(recY[r1], -(panX[tb] - panX[r1]), -(panY[tb] - panY[r1])), w0);
					recY[tb] = inLoopSmooth(Quantize8x8DeadZone(cleanMaster[tb], &pred, 4.6, 0.72, 1.55, kBits), 0.075);
				}
			}
			// Add independent band-shaped film grain post-coding (above 1-LSB floor so GrainSplit recovers stationary N on all 16 frames).
			for (int t = 0; t < kFrames; ++t)
			{
				const TdV2::TdV2Plane grain = MakeBandShapedGrain(kW, kH, 4000u + static_cast<uint32_t>(t) * 53u, 1.5, kBits);
				for (size_t i = 0; i < recY[t].v.size(); ++i)
					recY[t].v[i] = (std::max)(0.0, (std::min)(peakCode, std::nearbyint(recY[t].v[i] + grain.v[i])));
			}

			for (int t = 0; t < kFrames; ++t)
			{
				RunGrainSplitWithRetainedVar(recY[t], kCellPx, kBits, recCleanY[t], recRetG[t]);
				recBands[t] = TdV2::DecomposeActiveBands(recCleanY[t], TdV2::ActiveRect::Full(kW, kH));
			}

			TdV2::AlignedSharpnessTracker tracker;
			QualityPattern::FrameRoleDetector detector(2);
			std::vector<QualityPattern::Record> roles(kFrames);
			auto saveDec = [&](const QualityPattern::FrameRoleDecision& d) {
				for (size_t k = 0; k < d.flushedBeforeCut.size(); ++k)
					if (d.flushedBeforeCut[k].produced && d.flushedBeforeCut[k].record.seq < roles.size())
						roles[static_cast<size_t>(d.flushedBeforeCut[k].record.seq)] = d.flushedBeforeCut[k].record;
				if (d.produced && d.record.seq < roles.size())
					roles[static_cast<size_t>(d.record.seq)] = d.record;
			};

			// Same-input end-to-end naive negative control: feed flat-white BandWarpVarianceGain summaries
			// through an identical AlignedSharpnessTracker + FrameRoleDetector(2) on the exact same frames!
			TdV2::AlignedSharpnessTracker naiveTracker;
			QualityPattern::FrameRoleDetector naiveDetector(2);
			std::vector<QualityPattern::Record> naiveRoles(kFrames);
			auto saveNaiveDec = [&](const QualityPattern::FrameRoleDecision& d) {
				for (size_t k = 0; k < d.flushedBeforeCut.size(); ++k)
					if (d.flushedBeforeCut[k].produced && d.flushedBeforeCut[k].record.seq < naiveRoles.size())
						naiveRoles[static_cast<size_t>(d.flushedBeforeCut[k].record.seq)] = d.flushedBeforeCut[k].record;
				if (d.produced && d.record.seq < naiveRoles.size())
					naiveRoles[static_cast<size_t>(d.record.seq)] = d.record;
			};

			double p5ProtectedR = 0.0;
			double p5NaiveR = 0.0;
			std::vector<double> protRTrace(kFrames, 0.0), naiveRTrace(kFrames, 0.0), evScoreTrace(kFrames, 0.0);
			std::vector<double> meanCurMTrace(kFrames, 0.0), meanCurHTrace(kFrames, 0.0);
			std::vector<double> meanPrvMTrace(kFrames, 0.0), meanPrvHTrace(kFrames, 0.0), meanRetGTrace(kFrames, 0.0);
			std::vector<size_t> trustedCellsTrace(kFrames, 0u);
			const TdV2::BandWhiteNoiseGains gains = TdV2::ComputeBandWhiteNoiseGains(0.0);
			const double ds = TdV2::DepthScale(kBits);
			const double bqv = (ds * ds) / 12.0;
			const double mFloor = 2.0 * gains.mid * bqv;
			const double hFloor = 2.0 * gains.fine * bqv;

			for (int t = 0; t < kFrames; ++t)
			{
				TdV2::AlignedSharpnessSummary sum{};
				TdV2::AlignedSharpnessSummary naiveSum{};
				if (t >= 1)
				{
					const double dx = -(panX[t] - panX[t - 1]);
					const double dy = -(panY[t] - panY[t - 1]);
					const TdV2::CellMotionField mv =
						TdV2::CellMotionField::Uniform(kCW, kCH, dx, dy, dx, dy, TdV2::RegionMotionClass::Camera);
					TdV2::TdV2Plane warpedPrev;
					std::vector<uint8_t> validPx;
					TdV2::WarpCleanReference(recCleanY[t - 1], recCleanY[t], TdV2::ActiveRect::Full(kW, kH),
						mv.vx, mv.vy, kCW, kCH, kCellPx, warpedPrev, validPx,
						nullptr, &mv.valid, &mv.cls, nullptr, nullptr, true, false);
					const TdV2::ThreeBandPlanes prevB = TdV2::DecomposeActiveBands(warpedPrev, TdV2::ActiveRect::Full(kW, kH));

					std::vector<double> curM(kCells, 0.0), curH(kCells, 0.0), prvM(kCells, 0.0), prvH(kCells, 0.0);
					std::vector<double> odM(kCells, 0.0), odH(kCells, 0.0);
					for (int cy = 0; cy < kCH; ++cy)
					{
						for (int cx = 0; cx < kCW; ++cx)
						{
							const size_t ci = static_cast<size_t>(cy * kCW + cx);
							double cm = 0.0, ch = 0.0, pm = 0.0, ph = 0.0, dm = 0.0, dh = 0.0;
							size_t cnt = 0;
							for (int y = cy * kCellPx; y < (cy + 1) * kCellPx; ++y)
							{
								for (int x = cx * kCellPx; x < (cx + 1) * kCellPx; ++x)
								{
									const size_t p = static_cast<size_t>(y * kW + x);
									if (!validPx[p]) continue;
									const double cMv = recBands[t].M.v[p], cHv = recBands[t].H.v[p];
									const double pMv = prevB.M.v[p], pHv = prevB.H.v[p];
									cm += cMv * cMv; ch += cHv * cHv;
									pm += pMv * pMv; ph += pHv * pHv;
									dm += (cMv - pMv) * (cMv - pMv);
									dh += (cHv - pHv) * (cHv - pHv);
									++cnt;
								}
							}
							if (cnt > 0)
							{
								const double inv = 1.0 / static_cast<double>(cnt);
								curM[ci] = cm * inv; curH[ci] = ch * inv;
								prvM[ci] = pm * inv; prvH[ci] = ph * inv;
								odM[ci] = dm * inv; odH[ci] = dh * inv;
							}
						}
					}

					sum = TdV2::MeasureAlignedSharpnessFromCellEnergies(
						curM, curH, prvM, prvH, mv.vx, mv.vy, mv.valid, nullptr, &recRetG[t], kBits,
						0.0, 0.0, nullptr, nullptr, nullptr, nullptr, nullptr, 0.0, false,
						&odM, &odH, &recRetG[t - 1]);

					// Compute same-input naive flat-white BandWarpVarianceGain summary for every frame t:
					std::vector<double> naiveLrs;
					for (size_t ci = 0; ci < kCells; ++ci)
					{
						const double gm = recRetG[t][ci] * gains.mid, gh = recRetG[t][ci] * gains.fine;
						const double pgm = recRetG[t - 1][ci] * gains.mid, pgh = recRetG[t - 1][ci] * gains.fine;
						const double bMp = TdV2::BandWarpVarianceGain(1, false, mv.vx[ci], mv.vy[ci], 0.0);
						const double bHp = TdV2::BandWarpVarianceGain(2, false, mv.vx[ci], mv.vy[ci], 0.0);
						const double ecm = (std::max)(0.0, curM[ci] - gm);
						const double ech = (std::max)(0.0, curH[ci] - gh);
						const double epm = (std::max)(0.0, (prvM[ci] / bMp) - pgm);
						const double eph = (std::max)(0.0, (prvH[ci] / bHp) - pgh);
						const double dotM = 0.5 * (curM[ci] + prvM[ci] - odM[ci]);
						const double dotH = 0.5 * (curH[ci] + prvH[ci] - odH[ci]);
						const double seM = std::sqrt((curM[ci] * prvM[ci]) / TdV2::EffectiveSamplesForBand(1, 256.0));
						const double seH = std::sqrt((curH[ci] * prvH[ci]) / TdV2::EffectiveSamplesForBand(2, 256.0));
						const bool uM = (ecm > mFloor && epm > mFloor && dotM > (std::max)(mFloor, 2.0 * seM));
						const bool uH = (ech > hFloor && eph > hFloor && dotH > (std::max)(hFloor, 2.0 * seH));
						if (!uM && !uH) continue;
						const double ec = (uM ? ecm : 0.0) + (uH ? ech : 0.0);
						const double ep = (uM ? epm : 0.0) + (uH ? eph : 0.0);
						const double fl = (uM ? mFloor : 0.0) + (uH ? hFloor : 0.0);
						if (ec > fl && ep > fl)
							naiveLrs.push_back(std::log(ec / ep));
					}
					Assert::IsFalse(naiveLrs.empty());
					naiveSum = sum;
					naiveSum.relativeSharpnessR = RobustStats::Median(naiveLrs, RobustStats::MedianRule::MeanOfMiddle);
					naiveSum.trustedCellCount = naiveLrs.size();

					double sCM = 0.0, sCH = 0.0, sPM = 0.0, sPH = 0.0, sRG = 0.0;
					for (size_t ci = 0; ci < kCells; ++ci)
					{
						sCM += curM[ci]; sCH += curH[ci];
						sPM += prvM[ci]; sPH += prvH[ci];
						sRG += recRetG[t][ci];
					}
					const double invCells = 1.0 / static_cast<double>(kCells);
					meanCurMTrace[t] = sCM * invCells;
					meanCurHTrace[t] = sCH * invCells;
					meanPrvMTrace[t] = sPM * invCells;
					meanPrvHTrace[t] = sPH * invCells;
					meanRetGTrace[t] = sRG * invCells;
					trustedCellsTrace[t] = sum.trustedCellCount;

					protRTrace[t] = sum.relativeSharpnessR;
					naiveRTrace[t] = naiveSum.relativeSharpnessR;
					if (t == 5)
					{
						p5ProtectedR = sum.relativeSharpnessR;
						p5NaiveR = naiveSum.relativeSharpnessR;
					}
				}
				const QualityPattern::FrameRoleEvidence protEv =
					tracker.PushPairAndBuildEvidence(static_cast<uint64_t>(t), sum, nullptr, false, false, kBits);
				evScoreTrace[t] = protEv.qualityScore;
				saveDec(detector.PushAndClassify(protEv));
				saveNaiveDec(naiveDetector.PushAndClassify(
					naiveTracker.PushPairAndBuildEvidence(static_cast<uint64_t>(t), naiveSum, nullptr, false, false, kBits)));
			}
			const std::vector<QualityPattern::FrameRoleDecision> tail = detector.FlushEndOfStream();
			for (size_t k = 0; k < tail.size(); ++k)
				saveDec(tail[k]);
			const std::vector<QualityPattern::FrameRoleDecision> naiveTail = naiveDetector.FlushEndOfStream();
			for (size_t k = 0; k < naiveTail.size(); ++k)
				saveNaiveDec(naiveTail[k]);

			Assert::IsTrue(p5ProtectedR > 0.05,
				(L"SpectralBandWarpVarianceGain must recover positive P-frame r_5 (prot=" +
					std::to_wstring(p5ProtectedR) + L")").c_str());
			Assert::IsTrue(p5NaiveR < 0.0,
				(L"Negative control (Rule 3): flat-white BandWarpVarianceGain must genuinely invert sign r_5 < 0 on P-frame peak (naive=" +
					std::to_wstring(p5NaiveR) + L")").c_str());
			Assert::IsTrue(p5ProtectedR > p5NaiveR + 0.15,
				(L"SpectralBandWarpVarianceGain must remove flat-white sub-pixel pan bias (prot=" +
					std::to_wstring(p5ProtectedR) + L", naive=" + std::to_wstring(p5NaiveR) + L")").c_str());

			int encPeaks = 0, detPeaks = 0, tpPeaks = 0, naiveTpPeaks = 0;
			std::wstring peakDiag;
			for (int t = 0; t < kFrames; ++t)
			{
				const bool interior = (t >= 1 && t < kFrames - 1);
				const bool gtPeak = (sliceType[t] == 'P' || sliceType[t] == 'B');
				const bool predPeak = (roles[static_cast<size_t>(t)].role == static_cast<uint8_t>(QualityPattern::FrameRole::Peak));
				const bool naivePredPeak = (naiveRoles[static_cast<size_t>(t)].role == static_cast<uint8_t>(QualityPattern::FrameRole::Peak));
				if (interior)
				{
					if (gtPeak) ++encPeaks;
					if (predPeak) ++detPeaks;
					if (gtPeak && predPeak) ++tpPeaks;
					if (gtPeak && naivePredPeak) ++naiveTpPeaks;
				}
				peakDiag += L" [t=" + std::to_wstring(t) + L":" + static_cast<wchar_t>(sliceType[t]) +
					L" r=" + std::to_wstring(protRTrace[t]) +
					L" sc=" + std::to_wstring(evScoreTrace[t]) +
					L" cM=" + std::to_wstring(meanCurMTrace[t]) +
					L" pM=" + std::to_wstring(meanPrvMTrace[t]) +
					L" rG=" + std::to_wstring(meanRetGTrace[t]) +
					L" nC=" + std::to_wstring(trustedCellsTrace[t]) +
					L" prot=" + std::to_wstring(roles[static_cast<size_t>(t)].role) +
					L" naive=" + (naivePredPeak ? L"1" : L"0") + L"]";
			}
			Assert::IsTrue(encPeaks >= 5);
			Assert::AreEqual(encPeaks, tpPeaks,
				(L"All interior P/B mini-GOP peaks must be detected under sub-pixel pan with SpectralBandWarpVarianceGain:" +
					peakDiag).c_str());
			Assert::AreEqual(detPeaks, tpPeaks,
				L"Zero false-positive valley peaks (100% precision) on sub-pixel pan mini-GOP");
			Assert::IsTrue(naiveTpPeaks < encPeaks,
				L"Negative control (Rule 3): naive flat-white BandWarpVarianceGain must fail to recover all mini-GOP peaks in FrameRoleDetector(2)");

			// Part B: Monotonicity & 50%-breakdown negative controls (Rule 1 + Rule 3):
			// 1. A 50% detail loss (S_prev = 4*N -> S_cur = 2*N at constant grain N) MUST yield r < 0
			//    (whereas naive 1/max(1/3, 1 - 2*N/(S+N))^2 shrinkage division falsely flips r > +0.4!).
			// 2. A 5% bright highlight outlier (500x dark energy) moving opposite to 95% dark cells MUST NOT
			//    hijack the 50%-breakdown median (whereas unbounded energy-weighted median flips sign!).
			constexpr size_t kNC = 20u;
			const double gVar = 10.0;
			const double gM = gVar * gains.mid;
			const double gH = gVar * gains.fine;
			std::vector<double> curM(kNC, 2.0 * gM + gM); // S_cur = 2*gM (blurred valley)
			std::vector<double> curH(kNC, 2.0 * gH + gH);
			std::vector<double> prvM(kNC, 4.0 * gM + gM); // S_prev = 4*gM (sharp peak)
			std::vector<double> prvH(kNC, 4.0 * gH + gH);
			// Cell 0 (5% of frame): huge bright highlight moving OPPOSITE (cur 2x sharper than prev, 500x energy!):
			curM[0] = 2000.0 * gM + gM; curH[0] = 2000.0 * gH + gH;
			prvM[0] = 1000.0 * gM + gM; prvH[0] = 1000.0 * gH + gH;
			std::vector<double> vxZ(kNC, 0.0), vyZ(kNC, 0.0);
			std::vector<uint8_t> mvV(kNC, 1u);
			std::vector<double> retGArr(kNC, gVar);
			const TdV2::AlignedSharpnessSummary monoRes = TdV2::MeasureAlignedSharpnessFromCellEnergies(
				curM, curH, prvM, prvH, vxZ, vyZ, mvV, nullptr, &retGArr, kBits,
				0.0, 0.0, nullptr, nullptr, nullptr, nullptr, nullptr, 0.0, false,
				nullptr, nullptr, &retGArr);
			Assert::IsTrue(monoRes.valid && monoRes.relativeSharpnessR < -0.5,
				L"50% detail loss across 95% of dark cells must stay strictly negative (< -0.5) despite 5% bright highlight");
			// Same-input negative controls evaluated directly over the 20-cell curM/curH/prvM/prvH/retGArr vectors:
			std::vector<double> naiveShrinkLrs;
			std::vector<std::pair<double, double>> energyWeightedPairs;
			double totalWeight = 0.0;
			for (size_t ci = 0; ci < kNC; ++ci)
			{
				const double gm = retGArr[ci] * gains.mid;
				const double gh = retGArr[ci] * gains.fine;
				const double eCur = (std::max)(0.0, curM[ci] - gm) + (std::max)(0.0, curH[ci] - gh);
				const double ePrv = (std::max)(0.0, prvM[ci] - gm) + (std::max)(0.0, prvH[ci] - gh);
				const double qC = (gm + gh) / (std::max)(1e-9, curM[ci] + curH[ci]);
				const double qP = (gm + gh) / (std::max)(1e-9, prvM[ci] + prvH[ci]);
				const double fC = (std::max)(1.0 / 3.0, 1.0 - 2.0 * qC);
				const double fP = (std::max)(1.0 / 3.0, 1.0 - 2.0 * qP);
				naiveShrinkLrs.push_back(std::log((eCur / (fC * fC)) / (ePrv / (fP * fP))));
				const double wCell = std::sqrt(eCur * ePrv);
				energyWeightedPairs.push_back(std::make_pair(std::log(eCur / ePrv), wCell));
				totalWeight += wCell;
			}
			const double naiveShrinkMedianR = RobustStats::Median(naiveShrinkLrs, RobustStats::MedianRule::MeanOfMiddle);
			Assert::IsTrue(naiveShrinkMedianR > 0.4,
				L"Negative control: naive 1/f_eff^2 shrinkage division on the 20-cell input inverts 50% detail loss into > +0.4 fake gain");
			std::sort(energyWeightedPairs.begin(), energyWeightedPairs.end(),
				[](const std::pair<double, double>& a, const std::pair<double, double>& b) { return a.first < b.first; });
			double cumW = 0.0;
			double naiveEnergyWeightedMedianR = energyWeightedPairs.back().first;
			for (size_t i = 0; i < energyWeightedPairs.size(); ++i)
			{
				cumW += energyWeightedPairs[i].second;
				if (cumW >= 0.5 * totalWeight)
				{
					naiveEnergyWeightedMedianR = energyWeightedPairs[i].first;
					break;
				}
			}
			Assert::IsTrue(naiveEnergyWeightedMedianR > 0.5,
				L"Negative control: unbounded linear energy-weighted median on the 20-cell input lets 1 bright cell flip r > +0.5");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Noct120_AlignedSharpnessRecoversGrainyHevcMiniGopPeaksUnderAsymmetricGrainSplitAndShadowMajority)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Noct120_AlignedSharpnessRecoversGrainyHevcMiniGopPeaksUnderAsymmetricGrainSplitAndShadowMajority)
		{
			constexpr int kW = 192;
			constexpr int kH = 128;
			constexpr int kCellPx = 16;
			constexpr int kCW = kW / kCellPx;
			constexpr int kCH = kH / kCellPx;
			constexpr size_t kCells = static_cast<size_t>(kCW * kCH);
			constexpr int kBits = 8;
			constexpr int kFrames = 16;

			std::vector<char> sliceType(kFrames, 'b');
			sliceType[0] = 'I';
			for (int g = 0; g < kFrames; g += 5)
			{
				if (g > 0 && g < kFrames) sliceType[g] = 'P';
				if (g + 2 < kFrames) sliceType[g + 2] = 'B';
			}

			std::vector<double> panX(kFrames), panY(kFrames);
			std::vector<TdV2::TdV2Plane> masterY(kFrames), recY(kFrames), recCleanY(kFrames);
			std::vector<std::vector<double>> recRetG(kFrames);
			std::vector<TdV2::ThreeBandPlanes> recBands(kFrames);

			auto warpMc = [&](const TdV2::TdV2Plane& ref, double dx, double dy) {
				const TdV2::CellMotionField mv =
					TdV2::CellMotionField::Uniform(kCW, kCH, dx, dy, dx, dy, TdV2::RegionMotionClass::Camera);
				TdV2::TdV2Plane wPlane;
				std::vector<uint8_t> vPx;
				TdV2::WarpCleanReference(ref, ref, TdV2::ActiveRect::Full(kW, kH),
					mv.vx, mv.vy, kCW, kCH, kCellPx, wPlane, vPx,
					nullptr, &mv.valid, &mv.cls, nullptr, nullptr, true, false);
				return wPlane;
			};
			auto biPred = [](const TdV2::TdV2Plane& a, const TdV2::TdV2Plane& b, double wa) {
				TdV2::TdV2Plane out(a.w, a.h, 0.0);
				for (size_t i = 0; i < out.v.size(); ++i)
					out.v[i] = wa * a.v[i] + (1.0 - wa) * b.v[i];
				return out;
			};

			const double peakCode = TdV2::PeakCodeForBits(kBits);
			for (int t = 0; t < kFrames; ++t)
			{
				panX[t] = 0.50 * static_cast<double>(t);
				panY[t] = -0.25 * static_cast<double>(t);
				const TdV2::TdV2Plane clean = RenderNocturnalSyntheticMaster(kW, kH, panX[t], panY[t], kBits);
				const TdV2::TdV2Plane grain = MakeBandShapedGrain(kW, kH, 4000u + static_cast<uint32_t>(t) * 53u, 3.8, kBits);
				masterY[t] = TdV2::TdV2Plane(kW, kH, 0.0);
				for (size_t i = 0; i < masterY[t].v.size(); ++i)
					masterY[t].v[i] = (std::max)(0.0, (std::min)(peakCode, std::nearbyint(clean.v[i] + grain.v[i])));
			}

			recY[0] = Quantize8x8DeadZone(masterY[0], nullptr, 2.5, 0.58, 1.15, kBits);
			for (int g = 0; g < kFrames; g += 5)
			{
				if (g + 5 < kFrames)
				{
					const TdV2::TdV2Plane predP = warpMc(recY[g], -(panX[g + 5] - panX[g]), -(panY[g + 5] - panY[g]));
					recY[g + 5] = Quantize8x8DeadZone(masterY[g + 5], &predP, 4.2, 0.68, 1.40, kBits);
				}
				if (g + 2 < kFrames)
				{
					const int tB = g + 2;
					const TdV2::TdV2Plane predB = (g + 5 < kFrames)
						? biPred(warpMc(recY[g], -(panX[tB] - panX[g]), -(panY[tB] - panY[g])),
						         warpMc(recY[g + 5], -(panX[tB] - panX[g + 5]), -(panY[tB] - panY[g + 5])), 0.6)
						: warpMc(recY[g], -(panX[tB] - panX[g]), -(panY[tB] - panY[g]));
					recY[tB] = Quantize8x8DeadZone(masterY[tB], &predB, 6.2, 0.74, 1.75, kBits);
				}
				const int offs[3] = { 1, 3, 4 };
				for (int oi = 0; oi < 3; ++oi)
				{
					const int off = offs[oi];
					if (g + off >= kFrames) continue;
					const int tb = g + off;
					const int r0 = (off == 1) ? g : ((g + 2 < kFrames) ? (g + 2) : g);
					const int r1 = (off == 1) ? ((g + 2 < kFrames) ? (g + 2) : g) : ((g + 5 < kFrames) ? (g + 5) : r0);
					const double w0 = (off == 3) ? 0.65 : ((off == 4) ? 0.35 : 0.50);
					const TdV2::TdV2Plane pred = biPred(
						warpMc(recY[r0], -(panX[tb] - panX[r0]), -(panY[tb] - panY[r0])),
						warpMc(recY[r1], -(panX[tb] - panX[r1]), -(panY[tb] - panY[r1])), w0);
					recY[tb] = Quantize8x8DeadZone(masterY[tb], &pred, 9.5, 0.78, 2.20, kBits);
				}
			}

			for (int t = 0; t < kFrames; ++t)
			{
				RunGrainSplitWithRetainedVar(recY[t], kCellPx, kBits, recCleanY[t], recRetG[t]);
				recBands[t] = TdV2::DecomposeActiveBands(recCleanY[t], TdV2::ActiveRect::Full(kW, kH));
			}

			TdV2::AlignedSharpnessTracker tracker;
			QualityPattern::FrameRoleDetector detector(2);
			std::vector<QualityPattern::Record> roles(kFrames);
			auto saveDec = [&](const QualityPattern::FrameRoleDecision& d) {
				for (size_t k = 0; k < d.flushedBeforeCut.size(); ++k)
					if (d.flushedBeforeCut[k].produced && d.flushedBeforeCut[k].record.seq < roles.size())
						roles[static_cast<size_t>(d.flushedBeforeCut[k].record.seq)] = d.flushedBeforeCut[k].record;
				if (d.produced && d.record.seq < roles.size())
					roles[static_cast<size_t>(d.record.seq)] = d.record;
			};

			double p5ProtectedR = 0.0;
			double p5NaiveR = 0.0;
			const TdV2::BandWhiteNoiseGains gains = TdV2::ComputeBandWhiteNoiseGains(0.0);
			const double ds = TdV2::DepthScale(kBits);
			const double bqv = (ds * ds) / 12.0;
			const double mFloor = 2.0 * gains.mid * bqv;
			const double hFloor = 2.0 * gains.fine * bqv;

			for (int t = 0; t < kFrames; ++t)
			{
				TdV2::AlignedSharpnessSummary sum{};
				if (t >= 1)
				{
					const double dx = -(panX[t] - panX[t - 1]);
					const double dy = -(panY[t] - panY[t - 1]);
					const TdV2::CellMotionField mv =
						TdV2::CellMotionField::Uniform(kCW, kCH, dx, dy, dx, dy, TdV2::RegionMotionClass::Camera);
					TdV2::TdV2Plane warpedPrev;
					std::vector<uint8_t> validPx;
					TdV2::WarpCleanReference(recCleanY[t - 1], recCleanY[t], TdV2::ActiveRect::Full(kW, kH),
						mv.vx, mv.vy, kCW, kCH, kCellPx, warpedPrev, validPx,
						nullptr, &mv.valid, &mv.cls, nullptr, nullptr, true, false);
					const TdV2::ThreeBandPlanes prevB = TdV2::DecomposeActiveBands(warpedPrev, TdV2::ActiveRect::Full(kW, kH));

					std::vector<double> curM(kCells, 0.0), curH(kCells, 0.0), prvM(kCells, 0.0), prvH(kCells, 0.0);
					std::vector<double> odM(kCells, 0.0), odH(kCells, 0.0);
					for (int cy = 0; cy < kCH; ++cy)
					{
						for (int cx = 0; cx < kCW; ++cx)
						{
							const size_t ci = static_cast<size_t>(cy * kCW + cx);
							double cm = 0.0, ch = 0.0, pm = 0.0, ph = 0.0, dm = 0.0, dh = 0.0;
							size_t cnt = 0;
							for (int y = cy * kCellPx; y < (cy + 1) * kCellPx; ++y)
							{
								for (int x = cx * kCellPx; x < (cx + 1) * kCellPx; ++x)
								{
									const size_t p = static_cast<size_t>(y * kW + x);
									if (!validPx[p]) continue;
									const double cMv = recBands[t].M.v[p], cHv = recBands[t].H.v[p];
									const double pMv = prevB.M.v[p], pHv = prevB.H.v[p];
									cm += cMv * cMv; ch += cHv * cHv;
									pm += pMv * pMv; ph += pHv * pHv;
									dm += (cMv - pMv) * (cMv - pMv);
									dh += (cHv - pHv) * (cHv - pHv);
									++cnt;
								}
							}
							if (cnt > 0)
							{
								const double inv = 1.0 / static_cast<double>(cnt);
								curM[ci] = cm * inv; curH[ci] = ch * inv;
								prvM[ci] = pm * inv; prvH[ci] = ph * inv;
								odM[ci] = dm * inv; odH[ci] = dh * inv;
							}
						}
					}

					sum = TdV2::MeasureAlignedSharpnessFromCellEnergies(
						curM, curH, prvM, prvH, mv.vx, mv.vy, mv.valid, nullptr, &recRetG[t], kBits,
						0.0, 0.0, nullptr, nullptr, nullptr, nullptr, nullptr, 0.0, false,
						&odM, &odH, &recRetG[t - 1]);

					if (t == 5)
					{
						p5ProtectedR = sum.relativeSharpnessR;
						std::vector<double> naiveLrs;
						for (size_t ci = 0; ci < kCells; ++ci)
						{
							const double gm = recRetG[t][ci] * gains.mid, gh = recRetG[t][ci] * gains.fine;
							const double pgm = recRetG[t - 1][ci] * gains.mid, pgh = recRetG[t - 1][ci] * gains.fine;
							const double bMp = TdV2::BandWarpVarianceGain(1, false, mv.vx[ci], mv.vy[ci], 0.0);
							const double bHp = TdV2::BandWarpVarianceGain(2, false, mv.vx[ci], mv.vy[ci], 0.0);
							const double ecm = (std::max)(0.0, curM[ci] - gm);
							const double ech = (std::max)(0.0, curH[ci] - gh);
							const double epm = (std::max)(0.0, (prvM[ci] / bMp) - pgm);
							const double eph = (std::max)(0.0, (prvH[ci] / bHp) - pgh);
							const double dotM = 0.5 * (curM[ci] + prvM[ci] - odM[ci]);
							const double dotH = 0.5 * (curH[ci] + prvH[ci] - odH[ci]);
							const double seM = std::sqrt((curM[ci] * prvM[ci]) / TdV2::EffectiveSamplesForBand(1, 256.0));
							const double seH = std::sqrt((curH[ci] * prvH[ci]) / TdV2::EffectiveSamplesForBand(2, 256.0));
							const bool uM = (ecm > mFloor && epm > mFloor && dotM > (std::max)(mFloor, 2.0 * seM));
							const bool uH = (ech > hFloor && eph > hFloor && dotH > (std::max)(hFloor, 2.0 * seH));
							if (!uM && !uH) continue;
							const double ec = (uM ? ecm : 0.0) + (uH ? ech : 0.0);
							const double ep = (uM ? epm : 0.0) + (uH ? eph : 0.0);
							const double fl = (uM ? mFloor : 0.0) + (uH ? hFloor : 0.0);
							if (ec > fl && ep > fl)
								naiveLrs.push_back(std::log(ec / ep));
						}
						Assert::IsFalse(naiveLrs.empty());
						p5NaiveR = RobustStats::Median(naiveLrs, RobustStats::MedianRule::MeanOfMiddle);
					}
				}
				saveDec(detector.PushAndClassify(
					tracker.PushPairAndBuildEvidence(static_cast<uint64_t>(t), sum, nullptr, false, false, kBits)));
			}
			const std::vector<QualityPattern::FrameRoleDecision> tail = detector.FlushEndOfStream();
			for (size_t k = 0; k < tail.size(); ++k)
				saveDec(tail[k]);

			Assert::IsTrue(p5ProtectedR > 0.15,
				L"P-frame peak t=5 must produce strongly positive relativeSharpnessR > +0.15");
			Assert::IsTrue(p5NaiveR < 0.0,
				L"Negative control: un-debiased flat-white unweighted median sign-inverts r_5 < 0 on grainy P-frame peak");

			int encPeaks = 0, detPeaks = 0, tpPeaks = 0;
			for (int t = 1; t < kFrames - 1; ++t)
			{
				const bool gtPeak = (sliceType[t] == 'P' || sliceType[t] == 'B');
				const bool predPeak = (roles[static_cast<size_t>(t)].role == static_cast<uint8_t>(QualityPattern::FrameRole::Peak));
				if (gtPeak) ++encPeaks;
				if (predPeak) ++detPeaks;
				if (gtPeak && predPeak) ++tpPeaks;
			}
			Assert::IsTrue(encPeaks >= 5);
			Assert::AreEqual(encPeaks, tpPeaks,
				L"All interior P/B mini-GOP peaks must be detected under heavy 8-bit nocturnal grain");
			Assert::AreEqual(detPeaks, tpPeaks,
				L"Zero false-positive valley peaks (100% precision) on grainy 8-bit mini-GOP");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Noct120_EffectiveLowBandBaseGrainVarStopsDarkShadowThreeCorneredHatGrainInjection)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Noct120_EffectiveLowBandBaseGrainVarStopsDarkShadowThreeCorneredHatGrainInjection)
		{
			constexpr int kW = 128;
			constexpr int kH = 96;
			constexpr int kCellPx = 16;
			constexpr int kCW = kW / kCellPx;
			constexpr int kCH = kH / kCellPx;
			constexpr int kBits = 8;

			// Pure low-gradient dark nocturnal shadow scene + independent per-frame 8-bit film grain (sigma = 4.2 codes)
			// where true clean structural difference between valley and peak refs is ZERO: any non-zero low-band blend
			// weight w_L transfers uncorrelated reference low-band grain and worsens MSE!
			TdV2::TdV2Plane cleanDark(kW, kH, 0.0);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
					cleanDark.at(x, y) = 24.0 + 3.0 * std::sin(2.0 * kPi * static_cast<double>(x) / 128.0);

			auto makeGrainyDarkFrame = [&](uint32_t seed, double sigma8) {
				const TdV2::TdV2Plane g = MakeBandShapedGrain(kW, kH, seed, sigma8, kBits);
				TdV2::TdV2Plane out(kW, kH, 0.0);
				for (size_t i = 0; i < out.v.size(); ++i)
					out.v[i] = (std::max)(0.0, (std::min)(255.0, std::nearbyint(cleanDark.v[i] + g.v[i])));
				return out;
			};

			const TdV2::TdV2Plane recPrevPk = makeGrainyDarkFrame(9101u, 2.4);
			const TdV2::TdV2Plane recVal1 = makeGrainyDarkFrame(9202u, 4.2);
			const TdV2::TdV2Plane recVal2 = makeGrainyDarkFrame(9255u, 4.2);
			const TdV2::TdV2Plane recNextPk = makeGrainyDarkFrame(9303u, 2.4);

			TdV2::TdV2Plane cleanPrevPk, cleanVal1, cleanVal2, cleanNextPk;
			std::vector<double> retPrev, retVal1, retVal2, retNext;
			RunGrainSplitWithRetainedVar(recPrevPk, kCellPx, kBits, cleanPrevPk, retPrev);
			RunGrainSplitWithRetainedVar(recVal1, kCellPx, kBits, cleanVal1, retVal1);
			RunGrainSplitWithRetainedVar(recVal2, kCellPx, kBits, cleanVal2, retVal2);
			RunGrainSplitWithRetainedVar(recNextPk, kCellPx, kBits, cleanNextPk, retNext);

			// Panning camera motion class (matching nocturnal panning footage where Still-only dark gate is inactive).
			const TdV2::CellMotionField camMv =
				TdV2::CellMotionField::Uniform(kCW, kCH, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Camera);

			TdV2::Config cfg = TdV2::MakePreset(TdV2::Preset::RealTime, TdV2::Mode::On);
			cfg.sourceBits = kBits;
			TdV2::TdV2ReferenceEngine eng(cfg);

			auto makeValInput = [&](uint64_t seq, const TdV2::TdV2Plane& rec, const TdV2::TdV2Plane& cl, const std::vector<double>& rv) {
				TdV2::FrameProcessInput in{};
				in.seq = seq;
				in.receivedY = rec;
				in.hasCleanSplit = true;
				in.cleanY = cl;
				in.retainedGrainVar = rv;
				in.frameRole = QualityPattern::FrameRole::NonReference;
				in.prevPeak.cleanPlane = &cleanPrevPk;
				in.prevPeak.motion = &camMv;
				in.prevPeak.frameSpan = 1;
				in.nextPeak.cleanPlane = &cleanNextPk;
				in.nextPeak.motion = &camMv;
				in.nextPeak.frameSpan = 1;
				return in;
			};

			(void)eng.ProcessFrame(makeValInput(1u, recVal1, cleanVal1, retVal1));
			const TdV2::FrameProcessResult protRes = eng.ProcessFrame(makeValInput(2u, recVal2, cleanVal2, retVal2));
			double meanProtWL = 0.0;
			for (size_t ci = 0; ci < static_cast<size_t>(kCW * kCH); ++ci)
				meanProtWL += protRes.lumaCellWeights[0][0][ci] + protRes.lumaCellWeights[0][1][ci];
			meanProtWL /= static_cast<double>(kCW * kCH);

			// Same-input naive negative control: feeding the exact same GrainSplit cleanY planes WITHOUT reconstructing
			// unattenuated base grain (hasCleanSplit = false, so ownGrainVar = 0 while retainedGrainVar ~ 0 on dark shadow)
			// causes Three-Cornered Hat C_01,L = +g_{L,base} to hallucinate ~0.85 low-band blend weight w_L!
			TdV2::TdV2ReferenceEngine engNaive(cfg);
			TdV2::FrameProcessInput naive1 = makeValInput(1u, cleanVal1, cleanVal1, retVal1);
			naive1.hasCleanSplit = false;
			(void)engNaive.ProcessFrame(naive1);
			TdV2::FrameProcessInput naive2 = makeValInput(2u, cleanVal2, cleanVal2, retVal2);
			naive2.hasCleanSplit = false;
			const TdV2::FrameProcessResult naiveRes = engNaive.ProcessFrame(naive2);
			double meanNaiveWL = 0.0;
			for (size_t ci = 0; ci < static_cast<size_t>(kCW * kCH); ++ci)
				meanNaiveWL += naiveRes.lumaCellWeights[0][0][ci] + naiveRes.lumaCellWeights[0][1][ci];
			meanNaiveWL /= static_cast<double>(kCW * kCH);

			Assert::IsTrue(meanProtWL < 0.04,
				L"EffectiveLowBandBaseGrainVar must suppress hallucinated dark-shadow Band-L grain transfer (< 0.04)");
			Assert::IsTrue(meanNaiveWL > 0.25 && meanNaiveWL > 6.0 * (std::max)(meanProtWL, 1e-4),
				L"Negative control: omitting unattenuated GrainSplit base grain hallucinates > 0.25 Band-L grain weight");

			// CPU-lane TdV2ChromaEngine dark-shadow check (matching file header contract):
			{
				constexpr int kCWCh = kW / 2;
				constexpr int kCHCh = kH / 2;
				auto makeGrainyChroma = [&](uint32_t seed, double sigma8) {
					const TdV2::TdV2Plane g = MakeBandShapedGrain(kCWCh, kCHCh, seed, sigma8, kBits);
					TdV2::TdV2Plane out(kCWCh, kCHCh, 128.0);
					for (size_t i = 0; i < out.v.size(); ++i)
						out.v[i] = (std::max)(16.0, (std::min)(240.0, std::nearbyint(128.0 + g.v[i])));
					return out;
				};
				const TdV2::TdV2Plane recPrevCb = makeGrainyChroma(9401u, 2.2), recPrevCr = makeGrainyChroma(9402u, 2.2);
				const TdV2::TdV2Plane recNextCb = makeGrainyChroma(9501u, 2.2), recNextCr = makeGrainyChroma(9502u, 2.2);
				const TdV2::TdV2Plane recCurCb = makeGrainyChroma(9601u, 3.8), recCurCr = makeGrainyChroma(9602u, 3.8);
				TdV2::TdV2Plane clPrevCb, clPrevCr, clNextCb, clNextCr, clCurCb, clCurCr;
				std::vector<double> rvPrevCb, rvPrevCr, rvNextCb, rvNextCr, rvCurCb, rvCurCr;
				RunGrainSplitWithRetainedVar(recPrevCb, 8, kBits, clPrevCb, rvPrevCb);
				RunGrainSplitWithRetainedVar(recPrevCr, 8, kBits, clPrevCr, rvPrevCr);
				RunGrainSplitWithRetainedVar(recNextCb, 8, kBits, clNextCb, rvNextCb);
				RunGrainSplitWithRetainedVar(recNextCr, 8, kBits, clNextCr, rvNextCr);
				RunGrainSplitWithRetainedVar(recCurCb, 8, kBits, clCurCb, rvCurCb);
				RunGrainSplitWithRetainedVar(recCurCr, 8, kBits, clCurCr, rvCurCr);

				TdV2::Config chCfg = cfg;
				chCfg.chromaReuseLumaWeights = false;
				chCfg.enableLeanChromaLumaReuse = false;
				TdV2::TdV2ChromaEngine chProt(chCfg), chNaive(chCfg);
				TdV2::ChromaProcessInput cIn{};
				cIn.seq = 1u;
				cIn.deliveredFormat = TdV2::DeliveredChromaFormat::Yuv420;
				cIn.codedSubsampling = TdV2::ChromaSubsampling::Yuv420;
				cIn.lumaW = kW;
				cIn.lumaH = kH;
				cIn.receivedCb = recCurCb;
				cIn.receivedCr = recCurCr;
				cIn.hasCleanSplit = true;
				cIn.cleanCb = clCurCb;
				cIn.cleanCr = clCurCr;
				cIn.retainedGrainVarCb = rvCurCb;
				cIn.retainedGrainVarCr = rvCurCr;
				cIn.frameRole = QualityPattern::FrameRole::NonReference;
				cIn.prevPeak.cleanCb = &clPrevCb;
				cIn.prevPeak.cleanCr = &clPrevCr;
				cIn.prevPeak.lumaMotion = &camMv;
				cIn.nextPeak.cleanCb = &clNextCb;
				cIn.nextPeak.cleanCr = &clNextCr;
				cIn.nextPeak.lumaMotion = &camMv;
				const TdV2::ChromaProcessResult chProtRes = chProt.ProcessFrame(cIn);

				TdV2::ChromaProcessInput cInNaive = cIn;
				cInNaive.receivedCb = clCurCb;
				cInNaive.receivedCr = clCurCr;
				cInNaive.hasCleanSplit = false;
				const TdV2::ChromaProcessResult chNaiveRes = chNaive.ProcessFrame(cInNaive);

				double protDeltaRms = 0.0, naiveDeltaRms = 0.0;
				for (size_t i = 0; i < recCurCb.v.size(); ++i)
				{
					const double dp = chProtRes.outputCb.v[i] - recCurCb.v[i];
					const double dn = chNaiveRes.outputCb.v[i] - clCurCb.v[i];
					protDeltaRms += dp * dp;
					naiveDeltaRms += dn * dn;
				}
				protDeltaRms = std::sqrt(protDeltaRms / static_cast<double>(recCurCb.v.size()));
				naiveDeltaRms = std::sqrt(naiveDeltaRms / static_cast<double>(recCurCb.v.size()));
				Assert::IsTrue(protDeltaRms < naiveDeltaRms,
					L"TdV2ChromaEngine EffectiveLowBandBaseGrainVar must suppress dark-shadow chroma grain transfer vs unsplit naive path");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Noct120_MatchedNeighborhoodGrainPoolingStopsSpatiallyVaryingGrainLeak)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Noct120_MatchedNeighborhoodGrainPoolingStopsSpatiallyVaryingGrainLeak)
		{
			constexpr int kW = 128;
			constexpr int kH = 96;
			constexpr int kCellPx = 16;
			constexpr int kCW = kW / kCellPx; // 8
			constexpr int kCH = kH / kCellPx; // 6
			constexpr int kBits = 8;

			// Spatially varying independent per-frame white grain on a flat scene (true structural delta == 0):
			// Quiet 2x2 center island (cx in [3,4], cy in [2,3]) has sigma = 0 (g_center = 0), surrounded by a
			// noisy outer ring (sigma = 4.5, g_nbr = 20.25). Under bandPoolR > 0 (5x5 L / 3x3 M), pooled C[0][1]
			// averages in the noisy neighbors; subtracting only single-center grain (g_center = 0) hallucinates
			// massive positive cIvRaw, whereas matched neighborhood grain pooling cancels it cleanly!
			auto isQuietCenterCell = [](int cx, int cy) {
				return (cx >= 3 && cx <= 4 && cy >= 2 && cy <= 3);
			};

			auto makeSpatiallyVaryingGrainFrame = [&](uint32_t seed) {
				TdV2::TdV2Plane p(kW, kH, 128.0);
				uint32_t st = seed;
				auto nextU = [&]() {
					st ^= st << 13;
					st ^= st >> 17;
					st ^= st << 5;
					return (static_cast<double>(st & 0x00FFFFFFu) + 0.5) / 16777216.0;
				};
				for (int y = 0; y < kH; ++y)
				{
					const int cy = y / kCellPx;
					for (int x = 0; x < kW; ++x)
					{
						const int cx = x / kCellPx;
						if (isQuietCenterCell(cx, cy))
							continue;
						const double u1 = (std::max)(1e-9, nextU());
						const double u2 = nextU();
						const double z = std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * kPi * u2);
						p.at(x, y) = 128.0 + 4.5 * z;
					}
				}
				return p;
			};

			const TdV2::TdV2Plane cur1 = makeSpatiallyVaryingGrainFrame(4101u);
			const TdV2::TdV2Plane cur2 = makeSpatiallyVaryingGrainFrame(4202u);
			const TdV2::TdV2Plane refPrev = makeSpatiallyVaryingGrainFrame(4303u);
			const TdV2::TdV2Plane refNext = makeSpatiallyVaryingGrainFrame(4404u);

			std::vector<double> retG(static_cast<size_t>(kCW * kCH), 4.5 * 4.5);
			for (int cy = 0; cy < kCH; ++cy)
				for (int cx = 0; cx < kCW; ++cx)
					if (isQuietCenterCell(cx, cy))
						retG[static_cast<size_t>(cy * kCW + cx)] = 0.0;

			// Exact same-input negative control on the 3x3 M-band pool around quiet center cell (3, 2):
			// Measure pooled C[0][1] directly from cur2 vs (refPrev, refNext) Band-M planes and compare
			// old single-center subtraction (g_center = 0) vs matched neighborhood-pooled grain subtraction.
			const TdV2::ThreeBandPlanes bCur = TdV2::DecomposeActiveBands(cur2, TdV2::ActiveRect::Full(kW, kH));
			const TdV2::ThreeBandPlanes bPrev = TdV2::DecomposeActiveBands(refPrev, TdV2::ActiveRect::Full(kW, kH));
			const TdV2::ThreeBandPlanes bNext = TdV2::DecomposeActiveBands(refNext, TdV2::ActiveRect::Full(kW, kH));
			const TdV2::BandWhiteNoiseGains gains = TdV2::ComputeBandWhiteNoiseGains(0.0);
			const double ds = TdV2::DepthScale(kBits);
			const double baseQ = (ds * ds) / 12.0;
			double sumD0D1 = 0.0;
			double sumPoolG = 0.0;
			size_t cntPool = 0;
			for (int py = 1 * kCellPx; py < 4 * kCellPx; ++py)
			{
				const int pcy = py / kCellPx;
				for (int px = 2 * kCellPx; px < 5 * kCellPx; ++px)
				{
					const int pcx = px / kCellPx;
					const size_t pCell = static_cast<size_t>(pcy * kCW + pcx);
					const double d0 = bCur.M.at(px, py) - bPrev.M.at(px, py);
					const double d1 = bCur.M.at(px, py) - bNext.M.at(px, py);
					sumD0D1 += d0 * d1;
					const double gg = TdV2::SmoothstepC1(2.0 * baseQ, 4.0 * baseQ, retG[pCell]);
					sumPoolG += retG[pCell] * gg * gains.mid;
					++cntPool;
				}
			}
			const double pooledC01 = sumD0D1 / static_cast<double>(cntPool);
			const double pooledG = sumPoolG / static_cast<double>(cntPool);
			const double naiveCenterSubRawIv = pooledC01 - 0.0; // old single-center g_center == 0!
			const double fixedPoolSubRawIv = (std::max)(0.0, pooledC01 - pooledG);
			Assert::IsTrue(pooledG > 0.4 && naiveCenterSubRawIv > 0.75 * pooledG,
				L"Negative control: pre-fix single-center grain subtraction must leak neighbor grain bias (~pooledG ~= 0.545)");
			Assert::IsTrue(fixedPoolSubRawIv < 0.25 * naiveCenterSubRawIv,
				L"Matched neighborhood grain pooling must cancel >75% of spatially varying neighbor grain bias");

			// End-to-end TdV2ReferenceEngine check (Band L 5x5 + Band M 3x3) on the quiet center island
			// averaged across 6 independent grain draws (suppressing 1-draw 5x5 Band-L finite-sample variance)
			// plus a same-input positive control proving genuine center detail deficit is still recovered.
			const TdV2::CellMotionField mv =
				TdV2::CellMotionField::Uniform(kCW, kCH, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Camera);
			TdV2::Config cfg = TdV2::MakePreset(TdV2::Preset::RealTime, TdV2::Mode::On);
			cfg.sourceBits = kBits;
			cfg.enableEmpiricalBayesShrinkage = false;

			double centerWL = 0.0, centerWM = 0.0;
			int centerN = 0;
			for (int trial = 0; trial < 6; ++trial)
			{
				const TdV2::TdV2Plane tCur = makeSpatiallyVaryingGrainFrame(4501u + static_cast<uint32_t>(trial * 97));
				const TdV2::TdV2Plane tPrev = makeSpatiallyVaryingGrainFrame(4603u + static_cast<uint32_t>(trial * 97));
				const TdV2::TdV2Plane tNext = makeSpatiallyVaryingGrainFrame(4705u + static_cast<uint32_t>(trial * 97));
				TdV2::TdV2ReferenceEngine eng(cfg);
				TdV2::FrameProcessInput in{};
				in.seq = 1u;
				in.receivedY = tCur;
				in.hasCleanSplit = false;
				in.retainedGrainVar = retG;
				in.frameRole = QualityPattern::FrameRole::NonReference;
				in.prevPeak.cleanPlane = &tPrev;
				in.prevPeak.motion = &mv;
				in.prevPeak.frameSpan = 1;
				in.nextPeak.cleanPlane = &tNext;
				in.nextPeak.motion = &mv;
				in.nextPeak.frameSpan = 1;
				const TdV2::FrameProcessResult res = eng.ProcessFrame(in);
				for (int cy = 2; cy <= 3; ++cy)
				{
					for (int cx = 3; cx <= 4; ++cx)
					{
						const size_t ci = static_cast<size_t>(cy * kCW + cx);
						centerWL += res.lumaCellWeights[0][0][ci] + res.lumaCellWeights[0][1][ci];
						centerWM += res.lumaCellWeights[1][0][ci] + res.lumaCellWeights[1][1][ci];
						++centerN;
					}
				}
			}
			centerWL /= static_cast<double>(centerN);
			centerWM /= static_cast<double>(centerN);

			Assert::IsTrue(centerWL < 0.08,
				L"Fixed Band-L matched neighborhood grain pooling must suppress quiet-center hallucinated blend weight (< 0.08)");
			Assert::IsTrue(centerWM < 0.05,
				L"Fixed Band-M matched neighborhood grain pooling must suppress quiet-center hallucinated blend weight (< 0.05)");

			// Engine-level same-input negative control (zeroed neighbor retainedGrainVar mimics center-only g_center == 0):
			const std::vector<double> zeroRetG(static_cast<size_t>(kCW * kCH), 0.0);
			double naiveCenterWM = 0.0;
			for (int trial = 0; trial < 6; ++trial)
			{
				const TdV2::TdV2Plane tCur = makeSpatiallyVaryingGrainFrame(4501u + static_cast<uint32_t>(trial * 97));
				const TdV2::TdV2Plane tPrev = makeSpatiallyVaryingGrainFrame(4603u + static_cast<uint32_t>(trial * 97));
				const TdV2::TdV2Plane tNext = makeSpatiallyVaryingGrainFrame(4705u + static_cast<uint32_t>(trial * 97));
				TdV2::TdV2ReferenceEngine engNeg(cfg);
				TdV2::FrameProcessInput inNeg{};
				inNeg.seq = 1u;
				inNeg.receivedY = tCur;
				inNeg.hasCleanSplit = false;
				inNeg.retainedGrainVar = zeroRetG;
				inNeg.frameRole = QualityPattern::FrameRole::NonReference;
				inNeg.prevPeak.cleanPlane = &tPrev;
				inNeg.prevPeak.motion = &mv;
				inNeg.prevPeak.frameSpan = 1;
				inNeg.nextPeak.cleanPlane = &tNext;
				inNeg.nextPeak.motion = &mv;
				inNeg.nextPeak.frameSpan = 1;
				const TdV2::FrameProcessResult resNeg = engNeg.ProcessFrame(inNeg);
				for (int cy = 2; cy <= 3; ++cy)
					for (int cx = 3; cx <= 4; ++cx)
					{
						const size_t ci = static_cast<size_t>(cy * kCW + cx);
						naiveCenterWM += resNeg.lumaCellWeights[1][0][ci] + resNeg.lumaCellWeights[1][1][ci];
					}
			}
			naiveCenterWM /= static_cast<double>(centerN);
			Assert::IsTrue(naiveCenterWM > 0.30 && naiveCenterWM > 6.0 * (std::max)(centerWM, 1e-4),
				L"Engine negative control: omitting matched neighbor grain pooling hallucinates > 0.30 Band-M weight on quiet center");

			// Same-input positive control: genuine Band-M detail deficit on the quiet center island still recovers:
			TdV2::TdV2Plane prevCheck = makeSpatiallyVaryingGrainFrame(4603u);
			TdV2::TdV2Plane nextCheck = makeSpatiallyVaryingGrainFrame(4705u);
			TdV2::TdV2Plane curCheck = makeSpatiallyVaryingGrainFrame(4501u);
			TdV2::TdV2Plane masterCheck = curCheck;
			for (int y = 2 * kCellPx; y < 4 * kCellPx; ++y)
			{
				for (int x = 3 * kCellPx; x < 5 * kCellPx; ++x)
				{
					const double pat = 28.0 * std::sin(2.0 * kPi * static_cast<double>(x) / 10.0) *
					                          std::cos(2.0 * kPi * static_cast<double>(y) / 10.0);
					masterCheck.at(x, y) = 128.0 + pat;
					prevCheck.at(x, y) = 128.0 + pat + 1.0 * std::sin(2.0 * kPi * static_cast<double>(x) / 32.0) + (((x * 3 + y * 5) & 1) ? 0.5 : -0.5);
					nextCheck.at(x, y) = 128.0 + pat + 1.0 * std::cos(2.0 * kPi * static_cast<double>(y) / 32.0) + (((x * 7 + y * 11) & 1) ? 0.5 : -0.5);
					curCheck.at(x, y) = 128.0 + 0.25 * pat;
				}
			}
			TdV2::Config checkCfg = cfg;
			checkCfg.enableEmpiricalBayesShrinkage = true;
			TdV2::TdV2ReferenceEngine engineCheck(checkCfg);
			TdV2::FrameProcessInput inputCheck{};
			inputCheck.seq = 1u;
			inputCheck.receivedY = curCheck;
			inputCheck.hasCleanSplit = false;
			inputCheck.retainedGrainVar = retG;
			inputCheck.frameRole = QualityPattern::FrameRole::NonReference;
			inputCheck.prevPeak.cleanPlane = &prevCheck;
			inputCheck.prevPeak.motion = &mv;
			inputCheck.prevPeak.frameSpan = 1;
			inputCheck.nextPeak.cleanPlane = &nextCheck;
			inputCheck.nextPeak.motion = &mv;
			inputCheck.nextPeak.frameSpan = 1;
			const TdV2::FrameProcessResult resultCheck = engineCheck.ProcessFrame(inputCheck);
			double mseBefore = 0.0, mseAfter = 0.0;
			for (int y = 2 * kCellPx + 4; y < 4 * kCellPx - 4; ++y)
			{
				for (int x = 3 * kCellPx + 4; x < 5 * kCellPx - 4; ++x)
				{
					const double db = curCheck.at(x, y) - masterCheck.at(x, y);
					const double da = resultCheck.outputY.at(x, y) - masterCheck.at(x, y);
					mseBefore += db * db;
					mseAfter += da * da;
				}
			}
			const size_t cCenter = static_cast<size_t>(2 * kCW + 3);
			Assert::IsTrue((resultCheck.lumaCellWeights[1][0][cCenter] + resultCheck.lumaCellWeights[1][1][cCenter]) > 0.70 &&
				mseAfter < 0.60 * mseBefore,
				L"Positive control: genuine center Band-M detail deficit must recover (> 0.70 weight, > 40% full-band MSE reduction) despite noisy neighbors");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Noct120_CoherentRefBandEnergyCancelsHigherRefGrainWhilePreservingDetailRecovery)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Noct120_CoherentRefBandEnergyCancelsHigherRefGrainWhilePreservingDetailRecovery)
		{
			// Part A: Equal structure S_ref == S_cur == 100, higher reference grain N_ref = 64 > N_cur = 4.
			// curBandE = S + N_cur = 104, refBandE = S + N_ref = 164, ownCkk = N_cur + N_ref = 68.
			const double curE_eq = 104.0;
			const double refE_eq = 164.0;
			const double ownCkk_eq = 68.0;
			const double gCur_eq = 4.0;
			const double qMargin = 1.0;
			const double nEff = 64.0;

			const double cohRef_eq = TdV2::ComputeCoherentRefBandEnergy(curE_eq, refE_eq, ownCkk_eq, gCur_eq);
			Assert::IsTrue(std::fabs(cohRef_eq - 100.0) < 1e-9,
				L"ComputeCoherentRefBandEnergy must recover exact S_ref = 100.0 despite 16x higher reference grain");
			const double fixedWarpDef_eq =
				TdV2::ComputeWarpDebiasedParsevalDeficitC(curE_eq, refE_eq, ownCkk_eq, gCur_eq, qMargin, nEff, 1.0);
			const double fixedAsymDef_eq =
				TdV2::EstimateAsymmetricParsevalDeficitC(curE_eq, refE_eq, ownCkk_eq, ownCkk_eq, gCur_eq, qMargin, nEff);
			Assert::AreEqual(0.0, fixedWarpDef_eq, 1e-12,
				L"Higher reference grain with equal structure must produce exact 0.0 warp-debiased Parseval deficit");
			Assert::AreEqual(0.0, fixedAsymDef_eq, 1e-12,
				L"Higher reference grain with equal structure must produce exact 0.0 asymmetric Parseval deficit");

			// Same-input unprotected negative control: old N_cur-only formula (refERaw = refBandE - gCur = 160)
			// mistakes the excess +60 reference grain for missing structure (exact analytical deltaE ~= 2.74 > 0)!
			const double naiveExcess = (refE_eq - gCur_eq) - (curE_eq - gCur_eq);
			const double naiveWarpDef = TdV2::ComputeWarpDebiasedParsevalDeficitC(
				curE_eq, refE_eq, 0.0,
				gCur_eq, qMargin, nEff, 1.0);
			Assert::IsTrue(naiveExcess > 59.0,
				L"Negative control: naive N_cur-only subtraction hallucinates +60 excess energy from higher ref grain");
			Assert::IsTrue(naiveWarpDef > 2.0,
				L"Negative control: without ownCkk cancellation, warp-debiased Parseval deficit leaks > 2.0 (exact ~= 2.74)");

			// Part B (Positive control): Genuine detail attenuation S_cur = alpha^2 * S_ref (alpha = 0.5, S_ref = 100)
			// even WITH 4x higher reference grain (N_ref = 16 vs N_cur = 4)!
			// curBandE = 25 + 4 = 29, refBandE = 100 + 16 = 116, ownCkk = (1 - 0.5)^2 * 100 + 4 + 16 = 45.
			const double curE_loss = 29.0;
			const double refE_loss = 116.0;
			const double ownCkk_loss = 45.0;
			const double cohRef_loss = TdV2::ComputeCoherentRefBandEnergy(curE_loss, refE_loss, ownCkk_loss, gCur_eq);
			Assert::AreEqual(100.0, cohRef_loss, 1e-9,
				L"Positive control: genuine attenuated detail must recover exact coherent S_ref == 100.0 without leaking N_ref = 16");
			// Pass-A HIGH-1 regression: slightly sharper ref (S_cur=25, S_ref=36) with heavy excess ref grain
			// (N_cur=0, N_ref=400 -> curE=25, refE=436, ownCkk=(6-5)^2 + 400 = 401 -> innerXR=30 > cleanCur=25)
			// must return exact Cauchy-Schwarz coherent projection 30^2/25 = 36.0 (NOT cleanRefRaw = 436.0!).
			const double cohRef_sharpNoisy = TdV2::ComputeCoherentRefBandEnergy(25.0, 436.0, 401.0, 0.0, 0.0, 1.0);
			Assert::AreEqual(36.0, cohRef_sharpNoisy, 1e-9,
				L"Sharper noisy ref must project to exact coherent S_ref = 36.0 instead of leaking N_ref = 400");
			// Sub-pixel warp gain (bw = 0.5 < 1.0) with equal sharpness (S_cur = S_ref = 25, N_cur = 0, N_ref = 400):
			// innerXR = 25 > sqrt(0.5)*25 must STILL return exact 25.0 (zero discontinuity / zero N_ref leak!).
			const double cohRef_subpel = TdV2::ComputeCoherentRefBandEnergy(25.0, 425.0, 400.0, 0.0, 0.0, 0.5);
			Assert::AreEqual(25.0, cohRef_subpel, 1e-9,
				L"Sub-pixel bw < 1.0 with equal sharpness and heavy N_ref must return exact 25.0 without jump discontinuity");
			const double fixedWarpDef_loss =
				TdV2::ComputeWarpDebiasedParsevalDeficitC(curE_loss, refE_loss, ownCkk_loss, gCur_eq, qMargin, nEff, 1.0);
			const double fixedAsymDef_loss =
				TdV2::EstimateAsymmetricParsevalDeficitC(curE_loss, refE_loss, ownCkk_loss, ownCkk_loss, gCur_eq, qMargin, nEff);
			Assert::IsTrue(fixedWarpDef_loss > 15.0,
				L"Positive control: genuine detail loss must still trigger warp-debiased Parseval deficit (> 15.0)");
			Assert::IsTrue(fixedAsymDef_loss > 15.0,
				L"Positive control: genuine detail loss must still trigger asymmetric Parseval deficit (> 15.0)");

			// Part C (Dead-zone preservation): Total wipeout cleanCur == 0 still recovers detail.
			const double cohRef_dz = TdV2::ComputeCoherentRefBandEnergy(4.0, 40.0, 40.0, 4.0);
			Assert::IsTrue(std::fabs(cohRef_dz - 36.0) < 1e-9,
				L"Dead-zone fallback must preserve cleanRefRaw = 36.0 when cleanCur == 0");
			const double warpDef_dz =
				TdV2::ComputeWarpDebiasedParsevalDeficitC(4.0, 40.0, 40.0, 4.0, qMargin, nEff, 0.64);
			Assert::IsTrue(warpDef_dz > 0.0,
				L"Dead-zone warp-debiased Parseval deficit must remain strictly positive");

			// Part D (End-to-end TdV2ReferenceEngine): Equal textured structure (S_ref == S_cur) with
			// noisier peaks (sigma_ref = 4.5) vs cleaner current frame (sigma_cur = 1.0) must NOT inject
			// reference grain into Band M or Band H!
			constexpr int kW = 128;
			constexpr int kH = 96;
			constexpr int kCellPx = 16;
			constexpr int kCW = kW / kCellPx;
			constexpr int kCH = kH / kCellPx;
			constexpr int kBits = 8;

			TdV2::TdV2Plane tex(kW, kH, 0.0);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const double s = 128.0
						+ 18.0 * std::sin(2.0 * kPi * static_cast<double>(x) / 9.0) * std::cos(2.0 * kPi * static_cast<double>(y) / 11.0)
						+ 12.0 * std::cos(2.0 * kPi * static_cast<double>(x + y) / 5.0);
					tex.at(x, y) = s;
				}
			}
			auto addWhite = [&](uint32_t seed, double sigma) {
				TdV2::TdV2Plane out = tex;
				uint32_t st = seed;
				auto nextU = [&]() {
					st ^= st << 13;
					st ^= st >> 17;
					st ^= st << 5;
					return (static_cast<double>(st & 0x00FFFFFFu) + 0.5) / 16777216.0;
				};
				for (size_t i = 0; i < out.v.size(); ++i)
				{
					const double u1 = (std::max)(1e-9, nextU());
					const double u2 = nextU();
					out.v[i] += sigma * std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * kPi * u2);
				}
				return out;
			};

			const TdV2::TdV2Plane curClean = addWhite(5101u, 0.25);
			const TdV2::TdV2Plane refPrevNoisy = addWhite(5203u, 4.5);
			const TdV2::TdV2Plane refNextQuiet = addWhite(5304u, 0.5);
			const std::vector<double> retCur(static_cast<size_t>(kCW * kCH), 0.25 * 0.25);
			const TdV2::CellMotionField mv =
				TdV2::CellMotionField::Uniform(kCW, kCH, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Camera);

			TdV2::Config cfg = TdV2::MakePreset(TdV2::Preset::Reference, TdV2::Mode::On);
			cfg.sourceBits = kBits;
			TdV2::TdV2ReferenceEngine eng(cfg);

			TdV2::FrameProcessInput in{};
			in.seq = 1u;
			in.receivedY = curClean;
			in.hasCleanSplit = false;
			in.retainedGrainVar = retCur;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 1.0;
			in.deadZonePhi = TdV2::kDeadZonePhiInter;
			in.zeroCoeffFraction = 0.5;
			in.frameRole = QualityPattern::FrameRole::NonReference;
			in.prevPeak.cleanPlane = &refPrevNoisy;
			in.prevPeak.motion = &mv;
			in.prevPeak.frameSpan = 1;
			in.nextPeak.cleanPlane = &refNextQuiet;
			in.nextPeak.motion = &mv;
			in.nextPeak.frameSpan = 1;
			const TdV2::FrameProcessResult res = eng.ProcessFrame(in);
			double meanPrevWM = 0.0, meanPrevWH = 0.0;
			for (size_t ci = 0; ci < static_cast<size_t>(kCW * kCH); ++ci)
			{
				meanPrevWM += res.lumaCellWeights[1][0][ci];
				meanPrevWH += res.lumaCellWeights[2][0][ci];
			}
			meanPrevWM /= static_cast<double>(kCW * kCH);
			meanPrevWH /= static_cast<double>(kCW * kCH);

			Assert::IsTrue(meanPrevWM < 0.05,
				L"Noisier peak (sigma=4.5) with identical structure must not inject Band-M grain (< 0.05 weight)");
			Assert::IsTrue(meanPrevWH < 0.05,
				L"Noisier peak (sigma=4.5) with identical structure must not inject Band-H grain (< 0.05 weight)");
		}

		// =========================================================================
		// Track 2.7: Unbiased Median A2e Prior — Zeroes Pure-Grain Positive Tail
		//            While Preserving Localized Genuine Detail Deficit Recovery
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Noct120_MedianA2ePriorZeroesPureGrainTailWhilePreservingLocalizedDeficitRecovery)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Noct120_MedianA2ePriorZeroesPureGrainTailWhilePreservingLocalizedDeficitRecovery)
		{
			// Part A: Pure-grain / clean zero-error cell distribution (>= 50% zeros + positive noise tail):
			// Exact analytical contrast between ComputeMedianA2ePrior (fixed) vs ComputeActiveA2ePriorQ3 (old fallback).
			std::vector<double> pureGrainTail55Zero = {
				0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, // 11 zeros (55%)
				0.4, 0.7, 1.1, 1.5, 2.0, 2.5, 3.0, 3.8, 4.6            // 9 positive noise-tail outliers (45%)
			};
			std::vector<double> negQ3Copy = pureGrainTail55Zero;
			const double fixedPrior55 = TdV2::ComputeMedianA2ePrior(pureGrainTail55Zero);
			const double oldQ3Prior55 = TdV2::ComputeActiveA2ePriorQ3(negQ3Copy);
			Assert::AreEqual(0.0, fixedPrior55, 1e-12,
				L"Median A2e prior must return exact 0.0 when >= 50% of cells have zero own error");
			Assert::IsTrue(oldQ3Prior55 > 1.5,
				L"Negative control: old Q3 fallback leaks > 1.5 false positive prior on 55%-zero grain tail");

			// Sparse positive noise outliers (90% zeros, 10% +5.0 outliers): old posMean jumps to 5.0!
			std::vector<double> sparseNoise90Zero(20, 0.0);
			sparseNoise90Zero[18] = 5.0;
			sparseNoise90Zero[19] = 5.0;
			std::vector<double> negPosMeanCopy = sparseNoise90Zero;
			const double fixedPrior90 = TdV2::ComputeMedianA2ePrior(sparseNoise90Zero);
			const double oldPosMean90 = TdV2::ComputeActiveA2ePriorQ3(negPosMeanCopy);
			Assert::AreEqual(0.0, fixedPrior90, 1e-12,
				L"Median A2e prior must return exact 0.0 on 90%-zero noise-tail field");
			Assert::AreEqual(5.0, oldPosMean90, 1e-12,
				L"Negative control: old posMean fallback fabricates prior = 5.0 from 10% tail outliers");

			// Same-input EB shrinkage check on a clean zero-error dark cell (cRaw = -0.3, seSq = 4.0, tauSq = 0.5):
			const double fixedShrunkClean = TdV2::EmpiricalBayesShrinkC(-0.3, 4.0, fixedPrior90, 0.5, 10.0);
			const double fixedShrunkUnderPosPrior = TdV2::EmpiricalBayesShrinkC(-0.3, 4.0, oldPosMean90, 0.5, 10.0);
			const double naiveB = 0.5 / (0.5 + 4.0);
			const double oldNormalNormalEbClean = oldPosMean90 + naiveB * (-0.3 - oldPosMean90);
			Assert::AreEqual(0.0, fixedShrunkClean, 1e-12,
				L"With priorU == 0.0, clean dark cell (cRaw <= 0) must stay strictly 0.0 under EB shrinkage");
			Assert::AreEqual(0.0, fixedShrunkUnderPosPrior, 1e-12,
				L"Non-fabricating EB shrinkage must keep clean dark cell (cRaw <= 0) strictly 0.0 even when priorU > 0");
			Assert::IsTrue(oldNormalNormalEbClean > 3.5,
				L"Negative control: unprotected normal-normal EB with old fabricated priorU = 5.0 pulls clean dark cell upward to > 3.5");
			// Positive EB spike-suppression check: noisy upward spike cRaw = 12.0 > priorU = 5.0 STILL shrinks down toward 5.0!
			const double shrunkSpike = TdV2::EmpiricalBayesShrinkC(12.0, 4.0, 5.0, 1.0, 20.0);
			Assert::IsTrue(shrunkSpike > 6.0 && shrunkSpike < 7.0,
				L"Conservative non-fabricating EB must still shrink noisy upward spikes (cRaw > priorU) down toward priorU");

			// Part B: Positive control — localized genuine detail deficit (30% damaged cells, 70% clean cells,
			// priorU == 0.0) STILL recovers via EB tau^2 > 0 (B = tau^2/(tau^2+se^2)) AND on majority-damaged frames!
			std::vector<double> majorityDamaged = { 0.0, 0.0, 3.0, 4.0, 5.0, 6.0, 7.0 };
			Assert::AreEqual(4.0, TdV2::ComputeMedianA2ePrior(majorityDamaged), 1e-12,
				L"Majority-damaged frame must preserve exact positive median A2e prior");
			// Localized damaged cell (cRaw = 16.0, seSq = 2.0) in a 70%-clean frame (priorU = 0.0, tauSq = 20.0):
			const double localizedRecovered = TdV2::EmpiricalBayesShrinkC(16.0, 2.0, 0.0, 20.0, 25.0);
			Assert::IsTrue(localizedRecovered > 12.0,
				L"Positive control: localized genuine detail deficit must still recover strongly via EB tau^2 > 0 when priorU == 0.0");

			// Part C: Full TdV2ReferenceEngine end-to-end check on a localized blurred patch inside a clean dark frame:
			constexpr int kW = 128, kH = 128, kCellPx = 16, kBits = 8;
			constexpr int kCW = kW / kCellPx, kCH = kH / kCellPx;
			TdV2::TdV2Plane master(kW, kH, 24.0);
			for (int y = 48; y < 80; ++y)
			{
				for (int x = 48; x < 80; ++x)
				{
					const double pat = ((x & 2) ? 28.0 : -28.0) * ((y & 2) ? 1.0 : -1.0);
					master.v[static_cast<size_t>(y) * kW + static_cast<size_t>(x)] = 80.0 + pat;
				}
			}
			TdV2::TdV2Plane prevPeak = master;
			TdV2::TdV2Plane nextPeak = master;
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
					prevPeak.v[idx] += 1.5 * std::sin(2.0 * 3.14159265358979323846 * static_cast<double>(x) / 32.0) +
						(((x * 3 + y * 5) & 1) ? 0.5 : -0.5);
					nextPeak.v[idx] += 1.5 * std::cos(2.0 * 3.14159265358979323846 * static_cast<double>(y) / 32.0) +
						(((x * 7 + y * 11) & 1) ? 0.5 : -0.5);
				}
			}
			TdV2::TdV2Plane curClean = master;
			for (int y = 48; y < 80; ++y)
				for (int x = 48; x < 80; ++x)
					curClean.v[static_cast<size_t>(y) * kW + static_cast<size_t>(x)] = 80.0;

			TdV2::Config cfg = TdV2::MakePreset(TdV2::Preset::RealTime, TdV2::Mode::On);
			cfg.sourceBits = kBits;
			cfg.enableA2eEmpiricalPrior = true;
			TdV2::TdV2ReferenceEngine eng(cfg);
			const TdV2::CellMotionField zeroMv =
				TdV2::CellMotionField::Uniform(kCW, kCH, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Still);

			TdV2::FrameProcessInput fIn{};
			fIn.seq = 2u;
			fIn.receivedY = curClean;
			fIn.hasCleanSplit = true;
			fIn.cleanY = curClean;
			fIn.frameRole = QualityPattern::FrameRole::NonReference;
			fIn.prevPeak.cleanPlane = &prevPeak;
			fIn.prevPeak.motion = &zeroMv;
			fIn.prevPeak.frameSpan = 1;
			fIn.nextPeak.cleanPlane = &nextPeak;
			fIn.nextPeak.motion = &zeroMv;
			fIn.nextPeak.frameSpan = 1;

			const TdV2::FrameProcessResult res = eng.ProcessFrame(fIn);
			double mseBefore = 0.0, mseAfter = 0.0;
			for (int y = 52; y < 76; ++y)
			{
				for (int x = 52; x < 76; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
					const double db = curClean.v[idx] - master.v[idx];
					const double da = res.outputY.v[idx] - master.v[idx];
					mseBefore += db * db;
					mseAfter += da * da;
				}
			}
			const double psnrGainDb = 10.0 * std::log10((mseBefore + 1e-12) / (mseAfter + 1e-12));
			Assert::IsTrue(psnrGainDb >= 1.5,
				L"Positive control: localized 6.25%-area detail wipe must still recover >= +1.5 dB with unbiased median A2e prior");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Noct120_BandLHVarianceHomogeneityGatePreventsEdgeBleedIntoCleanDarkCells)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Noct120_BandLHVarianceHomogeneityGatePreventsEdgeBleedIntoCleanDarkCells)
		{
			// Synthetic Rule-3 Red->Green proof for the 3-sigma (kHuberKneeSq = 9.0) variance-homogeneity
			// neighbor gate on BOTH Band L (5x5, radius 2) AND Band H (3x3, radius 1, b != 1):
			// Left region [0..68) is a clean dark region with tiny sub-LSB residual (~0.15 Band-L, ~0.08 Band-H);
			// Right region [68..128) is a bright damaged region carrying BOTH a +20-code Band-L offset AND a
			// +-14-code Nyquist Band-H checkerboard error on cur vs prevP/nextP (4-px inset keeps cx=3 [48..63]
			// strictly outside G_fine's 3-px filter-tap skirt!).
			// Without the Band-L/H homogeneity gate, dark cell cx=2 (5x5 Band-L pool includes cx=4) and dark cell
			// cx=3 (3x3 Band-H pool includes cx=4) absorb huge bright-side C[0][1]. With the derived 3-sigma gate,
			// cx=2 (Band L) and cx=3 (Band H) reject bright-side neighbors while bright interior cx=6 recovers strongly!
			constexpr int kW = 128, kH = 128, kCellPx = 16, kBits = 8;
			constexpr int kCW = kW / kCellPx, kCH = kH / kCellPx;
			const TdV2::CellMotionField zeroMv =
				TdV2::CellMotionField::Uniform(kCW, kCH, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Still);

			TdV2::Config cfg = TdV2::MakePreset(TdV2::Preset::RealTime, TdV2::Mode::On);
			cfg.sourceBits = kBits;
			cfg.enableBandDependentPool = true;
			cfg.enableEmpiricalBayesShrinkage = true;

			// Part A (Band-L 5x5 homogeneity gate): sharp +20-code Band-L step at cell boundary x = 64 (cx >= 4)
			// so G_coarse's 12-px skirt reaches cx = 3 (> 3-sigma) while cx = 2 (17..32 px from x = 64) stays clean.
			{
				TdV2::TdV2Plane cur(kW, kH, 20.0);
				TdV2::TdV2Plane prevP(kW, kH, 20.0);
				TdV2::TdV2Plane nextP(kW, kH, 20.0);
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
						if (x >= 64)
						{
							prevP.v[idx] = 160.0 + 1.5 * std::sin(2.0 * 3.14159265358979323846 * static_cast<double>(x) / 32.0);
							nextP.v[idx] = 160.0 + 1.5 * std::cos(2.0 * 3.14159265358979323846 * static_cast<double>(y) / 32.0);
							cur.v[idx] = 180.0;
						}
						else
						{
							cur.v[idx] = 20.0;
							prevP.v[idx] = 20.0 + 0.15 * std::sin(2.0 * 3.14159265358979323846 * static_cast<double>(x) / 32.0);
							nextP.v[idx] = 20.0 + 0.15 * std::cos(2.0 * 3.14159265358979323846 * static_cast<double>(y) / 32.0);
						}
					}
				}

				TdV2::TdV2ReferenceEngine engL(cfg);
				TdV2::FrameProcessInput fIn{};
				fIn.seq = 1u;
				fIn.receivedY = cur;
				fIn.hasCleanSplit = true;
				fIn.cleanY = cur;
				fIn.frameRole = QualityPattern::FrameRole::NonReference;
				fIn.prevPeak.cleanPlane = &prevP;
				fIn.prevPeak.motion = &zeroMv;
				fIn.prevPeak.frameSpan = 1;
				fIn.nextPeak.cleanPlane = &nextP;
				fIn.nextPeak.motion = &zeroMv;
				fIn.nextPeak.frameSpan = 1;

				const TdV2::FrameProcessResult res = engL.ProcessFrame(fIn);
				const TdV2::ThreeBandPlanes curB = TdV2::DecomposeActiveBands(cur, TdV2::ActiveRect::Full(kW, kH));
				const TdV2::ThreeBandPlanes prevB = TdV2::DecomposeActiveBands(prevP, TdV2::ActiveRect::Full(kW, kH));
				const TdV2::ThreeBandPlanes nextB = TdV2::DecomposeActiveBands(nextP, TdV2::ActiveRect::Full(kW, kH));
				double ungatedSumC01 = 0.0;
				int ungatedN = 0;
				double ownTraceDark = 0.0;
				int ownN = 0;
				for (int ncy = 2; ncy <= 6; ++ncy)
				{
					for (int ncx = 0; ncx <= 4; ++ncx)
					{
						for (int y = ncy * kCellPx; y < (ncy + 1) * kCellPx; ++y)
						{
							for (int x = ncx * kCellPx; x < (ncx + 1) * kCellPx; ++x)
							{
								const double d0 = curB.L.at(x, y) - prevB.L.at(x, y);
								const double d1 = curB.L.at(x, y) - nextB.L.at(x, y);
								ungatedSumC01 += d0 * d1;
								++ungatedN;
								if (ncx == 2 && ncy == 4)
								{
									ownTraceDark += 0.5 * (d0 * d0 + d1 * d1);
									++ownN;
								}
							}
						}
					}
				}
				const double measuredUngatedC01 = ungatedSumC01 / static_cast<double>(ungatedN);
				const double measuredOwnTraceDark = ownTraceDark / static_cast<double>(ownN);
				Assert::IsTrue(measuredOwnTraceDark < 0.1,
					L"Precondition: dark cell (cx=2, cy=4) must have near-zero own Band-L residual trace");
				Assert::IsTrue(measuredUngatedC01 > 30.0,
					L"Negative control: real ungated 5x5 Band-L pooling over input planes leaks > 30.0 false C_01 into dark cell cx=2");

				const size_t darkCell = static_cast<size_t>(4) * kCW + 2u;
				const double darkLowW = res.lumaCellWeights[0][0][darkCell] + res.lumaCellWeights[0][1][darkCell];
				const size_t brightCell = static_cast<size_t>(4) * kCW + 6u;
				const double brightLowW = res.lumaCellWeights[0][0][brightCell] + res.lumaCellWeights[0][1][brightCell];
				Assert::IsTrue(darkLowW < 0.05,
					L"3-sigma Band-L homogeneity gate must block bright-side variance bleed into clean dark cell cx=2");
				Assert::IsTrue(brightLowW > 0.50,
					L"Positive control: homogeneous bright damaged interior cell cx=6 must retain strong L-band recovery weight");
			}

			// Part B (Band-H 3x3 homogeneity gate): isolated Nyquist +-14 checkerboard on uniform DC 128 at x >= 68
			// (outside G_fine's 3-px support from cx = 3 [48..63]) with orthogonal fine reference perturbations
			// so G_coarse and G_fine filter skirts never cross-interfere.
			{
				TdV2::TdV2Plane curH(kW, kH, 128.0);
				TdV2::TdV2Plane prevPH(kW, kH, 128.0);
				TdV2::TdV2Plane nextPH(kW, kH, 128.0);
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
						const double checker = (((x + y) & 1) != 0) ? 1.0 : -1.0;
						const double stripeX = ((x & 1) != 0) ? 1.0 : -1.0;
						const double stripeY = ((y & 1) != 0) ? 1.0 : -1.0;
						if (x >= 68)
						{
							prevPH.v[idx] = 128.0 + 0.50 * stripeX;
							nextPH.v[idx] = 128.0 + 0.50 * stripeY;
							curH.v[idx] = 128.0 + 14.0 * checker;
						}
						else
						{
							curH.v[idx] = 128.0;
							prevPH.v[idx] = 128.0 + 0.08 * stripeX;
							nextPH.v[idx] = 128.0 + 0.08 * stripeY;
						}
					}
				}

				TdV2::TdV2ReferenceEngine engH(cfg);
				TdV2::FrameProcessInput fInH{};
				fInH.seq = 1u;
				fInH.receivedY = curH;
				fInH.hasCleanSplit = true;
				fInH.cleanY = curH;
				fInH.frameRole = QualityPattern::FrameRole::NonReference;
				fInH.prevPeak.cleanPlane = &prevPH;
				fInH.prevPeak.motion = &zeroMv;
				fInH.prevPeak.frameSpan = 1;
				fInH.nextPeak.cleanPlane = &nextPH;
				fInH.nextPeak.motion = &zeroMv;
				fInH.nextPeak.frameSpan = 1;

				const TdV2::FrameProcessResult resH = engH.ProcessFrame(fInH);
				const TdV2::ThreeBandPlanes curBH = TdV2::DecomposeActiveBands(curH, TdV2::ActiveRect::Full(kW, kH));
				const TdV2::ThreeBandPlanes prevBH = TdV2::DecomposeActiveBands(prevPH, TdV2::ActiveRect::Full(kW, kH));
				const TdV2::ThreeBandPlanes nextBH = TdV2::DecomposeActiveBands(nextPH, TdV2::ActiveRect::Full(kW, kH));
				double ungatedSumHC01 = 0.0;
				int ungatedHN = 0;
				double ownTraceDarkH = 0.0;
				int ownHN = 0;
				for (int ncy = 3; ncy <= 5; ++ncy)
				{
					for (int ncx = 2; ncx <= 4; ++ncx)
					{
						for (int y = ncy * kCellPx; y < (ncy + 1) * kCellPx; ++y)
						{
							for (int x = ncx * kCellPx; x < (ncx + 1) * kCellPx; ++x)
							{
								const double d0H = curBH.H.at(x, y) - prevBH.H.at(x, y);
								const double d1H = curBH.H.at(x, y) - nextBH.H.at(x, y);
								ungatedSumHC01 += d0H * d1H;
								++ungatedHN;
								if (ncx == 3 && ncy == 4)
								{
									ownTraceDarkH += 0.5 * (d0H * d0H + d1H * d1H);
									++ownHN;
								}
							}
						}
					}
				}
				const double measuredUngatedHC01 = ungatedSumHC01 / static_cast<double>(ungatedHN);
				const double measuredOwnTraceDarkH = ownTraceDarkH / static_cast<double>(ownHN);
				Assert::IsTrue(measuredOwnTraceDarkH < 0.05,
					L"Precondition: dark cell (cx=3, cy=4) must have near-zero own Band-H residual trace");
				Assert::IsTrue(measuredUngatedHC01 > 30.0,
					L"Negative control: real ungated 3x3 Band-H pooling over input planes leaks > 30.0 false C_01 into dark cell cx=3");

				const size_t darkCellH = static_cast<size_t>(4) * kCW + 3u;
				const double darkHighW = resH.lumaCellWeights[2][0][darkCellH] + resH.lumaCellWeights[2][1][darkCellH];
				const size_t brightCellH = static_cast<size_t>(4) * kCW + 6u;
				const double brightHighW = resH.lumaCellWeights[2][0][brightCellH] + resH.lumaCellWeights[2][1][brightCellH];
				Assert::IsTrue(darkHighW < 0.05,
					L"3-sigma Band-H homogeneity gate must block bright-side Band-H variance bleed into clean dark cell cx=3");
				Assert::IsTrue(brightHighW > 0.35,
					L"Positive control: homogeneous bright damaged interior cell cx=6 must retain strong H-band recovery weight");
			}
		}
	};

	TEST_CLASS(WaveATrack1BAndTrack2GpuWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(T1_07_ChromaCflGpuPreservesP010ZeroSampleDepthBitShiftAndNeutralChromaOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_07_ChromaCflGpuPreservesP010ZeroSampleDepthBitShiftAndNeutralChromaOnWarp)
		{
			WarpScope wf;
			wf.AssertReady();

			constexpr int kW = 32;
			constexpr int kH = 32;
			constexpr int kCW = kW / 2;
			constexpr int kCH = kH / 2;

			// P010 MSB-aligned 10-bit codes in 16-bit UNORM: luma 512 << 6 = 32768, neutral Cb/Cr = 512 << 6 = 32768.
			const std::vector<uint16_t> lumaP010(static_cast<size_t>(kW * kH), static_cast<uint16_t>(512u << 6));
			const std::vector<uint16_t> uvP010(static_cast<size_t>(kCW * kCH * 2), static_cast<uint16_t>(512u << 6));

			pl_tex_params lp{};
			lp.w = kW;
			lp.h = kH;
			lp.format = pl_find_named_fmt(wf.gpu, "r16");
			lp.sampleable = true;
			lp.initial_data = lumaP010.data();
			ScopedPlTex yTex(wf.gpu, pl_tex_create(wf.gpu, &lp));
			Assert::IsNotNull(yTex.tex);

			pl_tex_params cp{};
			cp.w = kCW;
			cp.h = kCH;
			cp.format = pl_find_named_fmt(wf.gpu, "rg16");
			cp.sampleable = true;
			cp.initial_data = uvP010.data();
			ScopedPlTex uvTex(wf.gpu, pl_tex_create(wf.gpu, &cp));
			Assert::IsNotNull(uvTex.tex);

			pl_frame src{};
			src.num_planes = 2;
			src.planes[0].texture = yTex.tex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.planes[1].texture = uvTex.tex;
			src.planes[1].components = 2;
			src.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_LIMITED;
			// Critical trigger: sample_depth == 0 on P010 16-bit UNORM textures with color_depth = 10, bit_shift = 6!
			src.repr.bits.sample_depth = 0;
			src.repr.bits.color_depth = 10;
			src.repr.bits.bit_shift = 6;

			ChromaUpscale::Gpu::CflModule mod;
			struct ModGuard
			{
				pl_gpu g;
				ChromaUpscale::Gpu::CflModule& m;
				~ModGuard() { if (g) m.Release(g); }
			} mg{ wf.gpu, mod };

			ChromaUpscale::Gpu::Params params{};
			params.settings.mode = ChromaUpscale::Mode::Cfl;
			params.colorDepth = 10;
			params.cfl.grainGuard = false;

			pl_frame out{};
			Assert::IsTrue(mod.Apply(wf.gpu, wf.dispatch, src, params, out),
				L"ChromaCflGpu::Apply must succeed on P010 {sample_depth=0, color_depth=10, bit_shift=6}");
			Assert::AreEqual(16, out.repr.bits.sample_depth);
			Assert::AreEqual(10, out.repr.bits.color_depth);
			Assert::AreEqual(6, out.repr.bits.bit_shift,
				L"ChromaCflGpu must preserve bit_shift == 6 (never double-shift to 12)");

			std::vector<uint16_t> outUv(static_cast<size_t>(kW * kH * 2), 0u);
			pl_tex_params rbParams{};
			rbParams.w = kW;
			rbParams.h = kH;
			rbParams.format = out.planes[1].texture->params.format;
			rbParams.blit_dst = true;
			rbParams.host_readable = true;
			ScopedPlTex rbTex(wf.gpu, pl_tex_create(wf.gpu, &rbParams));
			Assert::IsNotNull(rbTex.tex, L"staging readback texture for ChromaCflGpu output");
			pl_tex_blit_params bp{};
			bp.src = out.planes[1].texture;
			bp.dst = rbTex.tex;
			pl_tex_blit(wf.gpu, &bp);
			pl_gpu_finish(wf.gpu);
			pl_tex_transfer_params dl{};
			dl.tex = rbTex.tex;
			dl.ptr = outUv.data();
			Assert::IsTrue(pl_tex_download(wf.gpu, &dl));
			// Center neutral chroma texel must stay ~32768 (512 << 6), NOT 65535 (64x saturated)!
			const uint16_t centerCb = outUv[static_cast<size_t>((kH / 2) * kW + (kW / 2)) * 2u];
			Assert::IsTrue(std::abs(static_cast<int>(centerCb) - 32768) <= 128,
				L"Neutral P010 chroma must stay near 32768 (512 << 6), never 64x saturated to 65535");

			// Same-input negative control: feeding corrupted double-shifted bit_shift = 12 (pre-fix bug output contract)
			// inflates VpvGpu::CodeUnit 64x from 64/65535 to 4096/65535!
			pl_bit_encoding doubleShifted{ 16, 10, 12 };
			Assert::AreEqual(64.0 * VpvGpu::CodeUnit(out.planes[1].texture, out.repr.bits, 10),
				VpvGpu::CodeUnit(out.planes[1].texture, doubleShifted, 10), 1e-12);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Noct120_GpuQualityEvidenceAndLowBandGrainSolveMatchCpuReferenceOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Noct120_GpuQualityEvidenceAndLowBandGrainSolveMatchCpuReferenceOnWarp)
		{
			WarpScope wf;
			wf.AssertReady();

			constexpr int kW = 64;
			constexpr int kH = 48;
			constexpr int kCellPx = 16;
			constexpr int kCW = kW / kCellPx;
			constexpr int kCH = kH / kCellPx;
			constexpr int kBits = 8;

			// Part A: CPU ComputeAlignedSharpness vs GPU ComputeQualityEvidenceGpu (with distinct prevCellPriorTex!)
			const TdV2::TdV2Plane prevMaster = RenderNocturnalSyntheticMaster(kW, kH, 0.0, 0.0, kBits);
			const TdV2::TdV2Plane curMaster = RenderNocturnalSyntheticMaster(kW, kH, 0.50, -0.25, kBits);
			const TdV2::TdV2Plane prevVal = Quantize8x8DeadZone(
				prevMaster, nullptr, 8.5, 0.78, 2.10, kBits);
			const TdV2::TdV2Plane curPeak = Quantize8x8DeadZone(
				curMaster, nullptr, 2.5, 0.58, 1.15, kBits);

			const TdV2::CellMotionField mv =
				TdV2::CellMotionField::Uniform(kCW, kCH, -0.50, 0.25, -0.50, 0.25, TdV2::RegionMotionClass::Camera);
			TdV2::TdV2Plane prevWarped;
			std::vector<uint8_t> validPx;
			TdV2::WarpCleanReference(prevVal, curPeak, TdV2::ActiveRect::Full(kW, kH),
				mv.vx, mv.vy, kCW, kCH, kCellPx, prevWarped, validPx,
				nullptr, &mv.valid, &mv.cls, nullptr, nullptr, true, false);

			const TdV2::ThreeBandPlanes bCur = TdV2::DecomposeActiveBands(curPeak, TdV2::ActiveRect::Full(kW, kH));
			const TdV2::ThreeBandPlanes bPrv = TdV2::DecomposeActiveBands(prevWarped, TdV2::ActiveRect::Full(kW, kH));

			std::vector<double> curPrior(kCW * kCH, 3.2), prevPrior(kCW * kCH, 1.4);
			std::vector<double> curM(kCW * kCH, 0.0), curH(kCW * kCH, 0.0), prvM(kCW * kCH, 0.0), prvH(kCW * kCH, 0.0);
			std::vector<double> odM(kCW * kCH, 0.0), odH(kCW * kCH, 0.0);
			for (int cy = 0; cy < kCH; ++cy)
			{
				for (int cx = 0; cx < kCW; ++cx)
				{
					const size_t ci = static_cast<size_t>(cy * kCW + cx);
					double cm = 0.0, ch = 0.0, pm = 0.0, ph = 0.0, dm = 0.0, dh = 0.0;
					for (int y = cy * kCellPx; y < (cy + 1) * kCellPx; ++y)
					{
						for (int x = cx * kCellPx; x < (cx + 1) * kCellPx; ++x)
						{
							const size_t p = static_cast<size_t>(y * kW + x);
							cm += bCur.M.v[p] * bCur.M.v[p]; ch += bCur.H.v[p] * bCur.H.v[p];
							pm += bPrv.M.v[p] * bPrv.M.v[p]; ph += bPrv.H.v[p] * bPrv.H.v[p];
							dm += (bCur.M.v[p] - bPrv.M.v[p]) * (bCur.M.v[p] - bPrv.M.v[p]);
							dh += (bCur.H.v[p] - bPrv.H.v[p]) * (bCur.H.v[p] - bPrv.H.v[p]);
						}
					}
					curM[ci] = cm / 256.0; curH[ci] = ch / 256.0;
					prvM[ci] = pm / 256.0; prvH[ci] = ph / 256.0;
					odM[ci] = dm / 256.0; odH[ci] = dh / 256.0;
				}
			}
			const TdV2::AlignedSharpnessSummary cpuSharp = TdV2::MeasureAlignedSharpnessFromCellEnergies(
				curM, curH, prvM, prvH, mv.vx, mv.vy, mv.valid, nullptr, &curPrior, kBits,
				0.0, 0.0, nullptr, nullptr, nullptr, nullptr, nullptr, 0.0, false,
				&odM, &odH, &prevPrior);

			const pl_fmt rgba32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::RGBA32F);
			const pl_fmt r32 = VpSkeleton::PlTexBackend::FindFormat(wf.gpu, VpSkeleton::TexFormat::R32F);
			Assert::IsNotNull(rgba32);
			Assert::IsNotNull(r32);

			auto uploadBands = [&](const TdV2::ThreeBandPlanes& bp) {
				std::vector<float> buf(static_cast<size_t>(kW * kH * 4), 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(kW * kH); ++i)
				{
					buf[i * 4u + 0u] = static_cast<float>(bp.L.v[i]);
					buf[i * 4u + 1u] = static_cast<float>(bp.M.v[i]);
					buf[i * 4u + 2u] = static_cast<float>(bp.H.v[i]);
					buf[i * 4u + 3u] = static_cast<float>(bp.D3.v[i]);
				}
				pl_tex_params tp{};
				tp.w = kW; tp.h = kH; tp.format = rgba32; tp.sampleable = true; tp.initial_data = buf.data();
				return pl_tex_create(wf.gpu, &tp);
			};

			ScopedPlTex curBandsTex(wf.gpu, uploadBands(bCur));
			ScopedPlTex prvBandsTex(wf.gpu, uploadBands(bPrv));
			std::vector<float> cleanBuf(static_cast<size_t>(kW * kH), 0.0f);
			for (size_t i = 0; i < cleanBuf.size(); ++i)
				cleanBuf[i] = static_cast<float>(curPeak.v[i]);
			pl_tex_params tpR{};
			tpR.w = kW; tpR.h = kH; tpR.format = r32; tpR.sampleable = true; tpR.initial_data = cleanBuf.data();
			ScopedPlTex curCleanTex(wf.gpu, pl_tex_create(wf.gpu, &tpR));

			std::vector<float> curPriorBuf(kCW * kCH * 4, 0.0f), prvPriorBuf(kCW * kCH * 4, 0.0f);
			std::vector<float> mvBuf(kCW * kCH * 4, 0.0f), mmBuf(kCW * kCH * 4, 0.0f);
			for (size_t ci = 0; ci < static_cast<size_t>(kCW * kCH); ++ci)
			{
				curPriorBuf[ci * 4u + 0u] = static_cast<float>(curPrior[ci]);
				prvPriorBuf[ci * 4u + 0u] = static_cast<float>(prevPrior[ci]);
				mvBuf[ci * 4u + 0u] = -0.50f;
				mvBuf[ci * 4u + 1u] = 0.25f;
				mmBuf[ci * 4u + 0u] = 1.0f;
				mmBuf[ci * 4u + 1u] = 1.0f;
			}
			pl_tex_params tpCell{};
			tpCell.w = kCW; tpCell.h = kCH; tpCell.format = rgba32; tpCell.sampleable = true;
			tpCell.initial_data = curPriorBuf.data();
			ScopedPlTex curPriorTex(wf.gpu, pl_tex_create(wf.gpu, &tpCell));
			tpCell.initial_data = prvPriorBuf.data();
			ScopedPlTex prvPriorTex(wf.gpu, pl_tex_create(wf.gpu, &tpCell));
			tpCell.initial_data = mvBuf.data();
			ScopedPlTex mvTex(wf.gpu, pl_tex_create(wf.gpu, &tpCell));
			tpCell.initial_data = mmBuf.data();
			ScopedPlTex mmTex(wf.gpu, pl_tex_create(wf.gpu, &tpCell));

			pl_tex_params tpOut{};
			tpOut.w = kCW; tpOut.h = kCH; tpOut.format = rgba32;
			tpOut.sampleable = true; tpOut.storable = true; tpOut.host_readable = true;
			ScopedPlTex outQualTex(wf.gpu, pl_tex_create(wf.gpu, &tpOut));

			TdV2::Config cfg = TdV2::MakePreset(TdV2::Preset::Reference, TdV2::Mode::On);
			cfg.sourceBits = kBits;
			TdV2::Gpu::TdV2GpuEngine gpuEng(cfg);
			struct EngGuard
			{
				pl_gpu g;
				TdV2::Gpu::TdV2GpuEngine& e;
				~EngGuard() { if (g) e.Release(g); }
			} eg{ wf.gpu, gpuEng };

			TdV2::AlignedSharpnessSummary gpuSharp{};
			Assert::IsTrue(gpuEng.ComputeQualityEvidenceGpu(
				wf.gpu, wf.dispatch, curBandsTex.tex, prvBandsTex.tex, curCleanTex.tex, curPriorTex.tex,
				mvTex.tex, mmTex.tex, outQualTex.tex, kW, kH, TdV2::ActiveRect::Full(kW, kH), kBits,
				&gpuSharp, nullptr, nullptr, 1.0f, prvPriorTex.tex));
			Assert::IsTrue(cpuSharp.valid && gpuSharp.valid);
			Assert::AreEqual(cpuSharp.trustedCellCount, gpuSharp.trustedCellCount);
			Assert::AreEqual(cpuSharp.relativeSharpnessR, gpuSharp.relativeSharpnessR, 1.5e-3,
				L"GPU ComputeQualityEvidenceGpu must match CPU ComputeAlignedSharpness within 1.5e-3 on WARP");

			// Part B: CPU TdV2ReferenceEngine vs GPU TdV2GpuEngine parity on dark GrainSplit shadow frame!
			TdV2::TdV2Plane darkBase(kW, kH, 24.0);
			auto makeGrainy = [&](uint32_t seed) {
				const TdV2::TdV2Plane g = MakeBandShapedGrain(kW, kH, seed, 4.0, kBits);
				TdV2::TdV2Plane out(kW, kH, 0.0);
				for (size_t i = 0; i < out.v.size(); ++i)
					out.v[i] = (std::max)(0.0, (std::min)(255.0, std::nearbyint(darkBase.v[i] + g.v[i])));
				return out;
			};
			const TdV2::TdV2Plane r0 = makeGrainy(5101u), r1 = makeGrainy(5202u), r2 = makeGrainy(5303u);
			TdV2::TdV2Plane c0, c1, c2;
			std::vector<double> gv0, gv1, gv2;
			RunGrainSplitWithRetainedVar(r0, kCellPx, kBits, c0, gv0);
			RunGrainSplitWithRetainedVar(r1, kCellPx, kBits, c1, gv1);
			RunGrainSplitWithRetainedVar(r2, kCellPx, kBits, c2, gv2);
			const TdV2::CellMotionField zeroMv =
				TdV2::CellMotionField::Uniform(kCW, kCH, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Still);

			TdV2::Config rtCfg = TdV2::MakePreset(TdV2::Preset::RealTime, TdV2::Mode::On);
			rtCfg.sourceBits = kBits;
			rtCfg.enableA2eEmpiricalPrior = false;
			TdV2::TdV2ReferenceEngine cpuRt(rtCfg);
			TdV2::Gpu::TdV2GpuEngine gpuRt(rtCfg);
			struct RtGuard
			{
				pl_gpu g;
				TdV2::Gpu::TdV2GpuEngine& e;
				~RtGuard() { if (g) e.Release(g); }
			} rg{ wf.gpu, gpuRt };

			VpSkeleton::PlTexBackend backend(wf.gpu);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
				TdV2::Gpu::TdV2GpuEngine::ArenaRequestsForConfig(wf.gpu, kW, kH, rtCfg), VpSkeleton::Tier::T1)));

			TdV2::FrameProcessInput fIn{};
			fIn.seq = 2u;
			fIn.receivedY = r1;
			fIn.hasCleanSplit = true;
			fIn.cleanY = c1;
			fIn.retainedGrainVar = gv1;
			fIn.frameRole = QualityPattern::FrameRole::NonReference;
			fIn.prevPeak.cleanPlane = &c0;
			fIn.prevPeak.motion = &zeroMv;
			fIn.prevPeak.frameSpan = 1;
			fIn.nextPeak.cleanPlane = &c2;
			fIn.nextPeak.motion = &zeroMv;
			fIn.nextPeak.frameSpan = 1;

			const TdV2::FrameProcessResult cpuOut = cpuRt.ProcessFrame(fIn);
			arena.BeginFrame();
			const TdV2::Gpu::GpuProcessResult gpuOut = gpuRt.ProcessFrame(wf.gpu, wf.dispatch, fIn, &arena);
			Assert::IsTrue(gpuOut.succeeded);

			double maxCpuGpuDiff = 0.0;
			double maxNaiveAvgDiff = 0.0;
			for (size_t i = 0; i < r1.v.size(); ++i)
			{
				maxCpuGpuDiff = (std::max)(maxCpuGpuDiff, std::fabs(cpuOut.outputY.v[i] - gpuOut.outputY.v[i]));
				const double naive3Avg = (r0.v[i] + r1.v[i] + r2.v[i]) / 3.0;
				maxNaiveAvgDiff = (std::max)(maxNaiveAvgDiff, std::fabs(r1.v[i] - naive3Avg));
			}
			Assert::IsTrue(maxCpuGpuDiff <= 0.15,
				L"GPU TdV2GpuEngine output must match CPU TdV2ReferenceEngine within 0.15 codes on dark GrainSplit frame");
			Assert::IsTrue(maxNaiveAvgDiff > 4.0,
				L"Negative control: naive 3-frame temporal average wipes > 4.0 codes of own film grain");
			arena.Release();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Noct120_GpuMultiFrameRolePoolHomogeneityAndChromaSplitUnsplitMatchCpuOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Noct120_GpuMultiFrameRolePoolHomogeneityAndChromaSplitUnsplitMatchCpuOnWarp)
		{
			WarpScope wf;
			wf.AssertReady();

			constexpr int kW = 128;
			constexpr int kH = 64;
			constexpr int kCellPx = 16;
			constexpr int kCW = kW / kCellPx;
			constexpr int kCH = kH / kCellPx;
			constexpr int kBits = 8;
			const TdV2::CellMotionField zeroMv =
				TdV2::CellMotionField::Uniform(kCW, kCH, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Still);

			// Part A (HIGH-5): Multi-frame (seq=1,2,3 across NonReference -> Peak -> NonReference) Luma CPU vs GPU WARP
			// parity exercising 3*cw two-frame same-role stats pooling (prevRoleRefEnergyTex_), GPU A2e empirical prior,
			// Band-L/H 3-sigma variance-homogeneity gate across dark/bright boundary, and excess-ref-grain coherent energy!
			{
				TdV2::Config lumaCfg = TdV2::MakePreset(TdV2::Preset::RealTime, TdV2::Mode::On);
				lumaCfg.sourceBits = kBits;
				lumaCfg.enableTwoFrameSameRoleStatsPool = true;
				lumaCfg.enableBandDependentPool = true;
				lumaCfg.enableA2eEmpiricalPrior = true;
				lumaCfg.enableEmpiricalBayesShrinkage = true;

				TdV2::TdV2ReferenceEngine cpuLuma(lumaCfg);
				TdV2::Gpu::TdV2GpuEngine gpuLuma(lumaCfg);
				struct LumaGuard
				{
					pl_gpu g;
					TdV2::Gpu::TdV2GpuEngine& e;
					~LumaGuard() { if (g) e.Release(g); }
				} lg{ wf.gpu, gpuLuma };

				VpSkeleton::PlTexBackend backend(wf.gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
					TdV2::Gpu::TdV2GpuEngine::ArenaRequestsForConfig(wf.gpu, kW, kH, lumaCfg), VpSkeleton::Tier::T1)));

				auto buildScenePlane = [&](double brightOffset, double brightFine, uint32_t grainSeed, double grainSigma) {
					const TdV2::TdV2Plane g = MakeBandShapedGrain(kW, kH, grainSeed, grainSigma, kBits);
					TdV2::TdV2Plane p(kW, kH, 20.0);
					for (int y = 0; y < kH; ++y)
					{
						for (int x = 0; x < kW; ++x)
						{
							const size_t idx = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
							const double chk = (((x + y) & 1) != 0) ? 1.0 : -1.0;
							const double base = (x >= 68)
								? (150.0 + brightOffset + brightFine * chk + 4.0 * std::sin(0.25 * static_cast<double>(x)))
								: 24.0;
							p.v[idx] = (std::max)(0.0, (std::min)(255.0, std::nearbyint(base + g.v[idx])));
						}
					}
					return p;
				};

				const TdV2::TdV2Plane refA = buildScenePlane(0.0, 0.0, 7101u, 3.2); // Excess grain on prevPeak!
				const TdV2::TdV2Plane refB = buildScenePlane(0.0, 0.0, 7202u, 1.4);
				TdV2::TdV2Plane cleanRefA, cleanRefB;
				std::vector<double> gvRefA, gvRefB;
				RunGrainSplitWithRetainedVar(refA, kCellPx, kBits, cleanRefA, gvRefA);
				RunGrainSplitWithRetainedVar(refB, kCellPx, kBits, cleanRefB, gvRefB);

				const QualityPattern::FrameRole roles3[3] = {
					QualityPattern::FrameRole::NonReference,
					QualityPattern::FrameRole::Peak,
					QualityPattern::FrameRole::NonReference
				};
				for (int step = 0; step < 3; ++step)
				{
					const double errL = (step == 1) ? 0.0 : (14.0 + 2.0 * static_cast<double>(step));
					const double errH = (step == 1) ? 0.0 : 9.0;
					const TdV2::TdV2Plane rec = buildScenePlane(errL, errH, 7300u + static_cast<uint32_t>(step * 37), 1.6);
					TdV2::TdV2Plane cleanCur;
					std::vector<double> gvCur;
					RunGrainSplitWithRetainedVar(rec, kCellPx, kBits, cleanCur, gvCur);

					TdV2::FrameProcessInput fIn{};
					fIn.seq = static_cast<uint64_t>(step + 1);
					fIn.receivedY = rec;
					fIn.hasCleanSplit = true;
					fIn.cleanY = cleanCur;
					fIn.retainedGrainVar = gvCur;
					fIn.frameRole = roles3[step];
					fIn.prevPeak.cleanPlane = &cleanRefA;
					fIn.prevPeak.motion = &zeroMv;
					fIn.prevPeak.frameSpan = 1;
					fIn.nextPeak.cleanPlane = &cleanRefB;
					fIn.nextPeak.motion = &zeroMv;
					fIn.nextPeak.frameSpan = 1;

					const TdV2::FrameProcessResult cpuOut = cpuLuma.ProcessFrame(fIn);
					arena.BeginFrame();
					gpuLuma.BeginRenderFrame(fIn.seq);
					const TdV2::Gpu::GpuProcessResult gpuOut = gpuLuma.ProcessFrame(wf.gpu, wf.dispatch, fIn, &arena);
					Assert::IsTrue(gpuOut.succeeded, L"Multi-frame Luma GPU WARP ProcessFrame must succeed");

					double maxDiff = 0.0;
					for (size_t i = 0; i < rec.v.size(); ++i)
						maxDiff = (std::max)(maxDiff, std::fabs(cpuOut.outputY.v[i] - gpuOut.outputY.v[i]));
					Assert::IsTrue(maxDiff <= 0.25,
						(L"Multi-frame Luma CPU vs GPU WARP maxDiff exceeded 0.25 codes at step=" +
							std::to_wstring(step) + L": " + std::to_wstring(maxDiff)).c_str());
				}
				arena.Release();
			}

			// Part B (Pass-A MED-1) & Part C (Pass-A MED-2): Chroma CPU TdV2ChromaEngine vs GPU TdV2ChromaGpuEngine parity!
			{
				constexpr int kCWCh = kW / 2;
				constexpr int kCHCh = kH / 2;
				TdV2::Config chCfg = TdV2::MakePreset(TdV2::Preset::Reference, TdV2::Mode::On);
				chCfg.sourceBits = kBits;
				chCfg.enableEmpiricalBayesShrinkage = true;
				chCfg.chromaReuseLumaWeights = false;
				chCfg.enableLeanChromaLumaReuse = false;

				VpSkeleton::PlTexBackend backend(wf.gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> chArena(backend);
				Assert::IsTrue(chArena.Reserve(VpSkeleton::PlanArena(
					TdV2::Gpu::TdV2ChromaGpuEngine::ArenaRequestsForConfig(
						wf.gpu, kW, kH, TdV2::ChromaSubsampling::Yuv420,
						TdV2::DeliveredChromaFormat::Yuv420, chCfg),
					VpSkeleton::Tier::T1)));

				// Case 1 (Pass-A MED-1): hasCleanSplit=true with sharp cell boundary at luma cx=4 (coded cx >= 32):
				// Left cells have 0 split chroma grain (received == clean), right cells have heavy +-6.0 split chroma
				// grain (ownGrainVar = 36.0, retainedGrainVar = 0.20) + low-band coding offset (+8 Cb / -6 Cr).
				// Verifies 1x1 own-cell cell_own_grain in GPU Chroma Pass 2A & Pass 2B matches CPU 1:1!
				{
					TdV2::TdV2ChromaEngine cpuCh(chCfg);
					TdV2::Gpu::TdV2ChromaGpuEngine gpuCh(chCfg);
					struct ChGuard1
					{
						pl_gpu g;
						TdV2::Gpu::TdV2ChromaGpuEngine& e;
						~ChGuard1() { if (g) e.Release(g); }
					} cg1{ wf.gpu, gpuCh };

					TdV2::TdV2Plane refCb0(kCWCh, kCHCh, 128.0), refCr0(kCWCh, kCHCh, 128.0);
					TdV2::TdV2Plane refCb1(kCWCh, kCHCh, 128.0), refCr1(kCWCh, kCHCh, 128.0);
					TdV2::TdV2Plane cleanCb(kCWCh, kCHCh, 128.0), cleanCr(kCWCh, kCHCh, 128.0);
					TdV2::TdV2Plane recCb(kCWCh, kCHCh, 128.0), recCr(kCWCh, kCHCh, 128.0);
					for (int y = 0; y < kCHCh; ++y)
					{
						for (int x = 0; x < kCWCh; ++x)
						{
							const double wave = 3.0 * std::sin(0.2 * static_cast<double>(x)) * std::cos(0.25 * static_cast<double>(y));
							refCb0.at(x, y) = 128.0 + wave;
							refCb1.at(x, y) = 128.0 + wave + 0.2 * std::sin(0.3 * static_cast<double>(x + y));
							refCr0.at(x, y) = 128.0 - wave;
							refCr1.at(x, y) = 128.0 - wave - 0.2 * std::cos(0.3 * static_cast<double>(x - y));
							const bool rightHalf = (x >= (kCWCh / 2));
							cleanCb.at(x, y) = 128.0 + wave + (rightHalf ? 8.0 : 0.0);
							cleanCr.at(x, y) = 128.0 - wave - (rightHalf ? 6.0 : 0.0);
							const double splitGrain = rightHalf ? ((((x + y) & 1) != 0) ? 6.0 : -6.0) : 0.0;
							recCb.at(x, y) = cleanCb.at(x, y) + splitGrain;
							recCr.at(x, y) = cleanCr.at(x, y) - splitGrain;
						}
					}

					TdV2::ChromaProcessInput cIn{};
					cIn.seq = 1u;
					cIn.deliveredFormat = TdV2::DeliveredChromaFormat::Yuv420;
					cIn.codedSubsampling = TdV2::ChromaSubsampling::Yuv420;
					cIn.lumaW = kW;
					cIn.lumaH = kH;
					cIn.receivedCb = recCb;
					cIn.receivedCr = recCr;
					cIn.hasCleanSplit = true;
					cIn.cleanCb = cleanCb;
					cIn.cleanCr = cleanCr;
					cIn.retainedGrainVarCb.assign(static_cast<size_t>(kCW * kCH), 0.20);
					cIn.retainedGrainVarCr.assign(static_cast<size_t>(kCW * kCH), 0.20);
					cIn.frameRole = QualityPattern::FrameRole::NonReference;
					cIn.prevPeak.cleanCb = &refCb0;
					cIn.prevPeak.cleanCr = &refCr0;
					cIn.prevPeak.lumaMotion = &zeroMv;
					cIn.nextPeak.cleanCb = &refCb1;
					cIn.nextPeak.cleanCr = &refCr1;
					cIn.nextPeak.lumaMotion = &zeroMv;

					const TdV2::ChromaProcessResult cpuRes = cpuCh.ProcessFrame(cIn);
					chArena.BeginFrame();
					gpuCh.BeginRenderFrame(1u);
					const TdV2::Gpu::ChromaGpuProcessResult gpuRes =
						gpuCh.ProcessChromaPlanes(wf.gpu, wf.dispatch, cIn, &chArena);
					Assert::IsTrue(gpuRes.succeeded, L"Chroma MED-1 GPU WARP ProcessChromaPlanes must succeed");

					double maxDiffCb = 0.0, maxDiffCr = 0.0;
					for (size_t i = 0; i < recCb.v.size(); ++i)
					{
						maxDiffCb = (std::max)(maxDiffCb, std::fabs(cpuRes.outputCb.v[i] - gpuRes.outputCb.v[i]));
						maxDiffCr = (std::max)(maxDiffCr, std::fabs(cpuRes.outputCr.v[i] - gpuRes.outputCr.v[i]));
					}
					Assert::IsTrue(maxDiffCb <= 0.10 && maxDiffCr <= 0.10,
						(L"Pass-A MED-1 Chroma hasCleanSplit own-cell grain CPU vs GPU WARP parity exceeded 0.10 codes (Cb=" +
							std::to_wstring(maxDiffCb) + L", Cr=" + std::to_wstring(maxDiffCr) + L")").c_str());
				}

				// Case 2 (Pass-A MED-2): hasCleanSplit=false, retainedGrainVar=0 with sub-quantization 0.22-code
				// digital dust (rawProjIr < 2 * bqv) + smooth +4.0-code coding error. Verifies the unsplit
				// Projection-IR SmoothstepC1(2*bqv, 4*bqv) gate in GPU Pass 2A & Pass 2B matches CPU 1:1!
				{
					TdV2::TdV2ChromaEngine cpuCh2(chCfg);
					TdV2::Gpu::TdV2ChromaGpuEngine gpuCh2(chCfg);
					struct ChGuard2
					{
						pl_gpu g;
						TdV2::Gpu::TdV2ChromaGpuEngine& e;
						~ChGuard2() { if (g) e.Release(g); }
					} cg2{ wf.gpu, gpuCh2 };

					TdV2::TdV2Plane refCb0(kCWCh, kCHCh, 128.0), refCr0(kCWCh, kCHCh, 128.0);
					TdV2::TdV2Plane refCb1(kCWCh, kCHCh, 128.0), refCr1(kCWCh, kCHCh, 128.0);
					TdV2::TdV2Plane recCb(kCWCh, kCHCh, 128.0), recCr(kCWCh, kCHCh, 128.0);
					for (int y = 0; y < kCHCh; ++y)
					{
						for (int x = 0; x < kCWCh; ++x)
						{
							const double smooth =
								4.0 * std::sin(0.18 * static_cast<double>(x)) * std::cos(0.22 * static_cast<double>(y)) +
								2.5 * std::sin(0.80 * static_cast<double>(x)) * std::cos(0.80 * static_cast<double>(y));
							const double dust = (((x + y) & 1) != 0) ? 0.38 : -0.38;
							refCb0.at(x, y) = 128.0 + smooth;
							refCb1.at(x, y) = 128.0 + smooth + 0.25 * std::sin(0.3 * static_cast<double>(x + y));
							refCr0.at(x, y) = 128.0 - smooth;
							refCr1.at(x, y) = 128.0 - smooth - 0.25 * std::cos(0.3 * static_cast<double>(x - y));
							recCb.at(x, y) = 128.0 + smooth + 4.0 + dust;
							recCr.at(x, y) = 128.0 - smooth - 4.0 - dust;
						}
					}

					TdV2::ChromaProcessInput cIn2{};
					cIn2.seq = 1u;
					cIn2.deliveredFormat = TdV2::DeliveredChromaFormat::Yuv420;
					cIn2.codedSubsampling = TdV2::ChromaSubsampling::Yuv420;
					cIn2.lumaW = kW;
					cIn2.lumaH = kH;
					cIn2.receivedCb = recCb;
					cIn2.receivedCr = recCr;
					cIn2.hasCleanSplit = false;
					cIn2.frameRole = QualityPattern::FrameRole::NonReference;
					cIn2.prevPeak.cleanCb = &refCb0;
					cIn2.prevPeak.cleanCr = &refCr0;
					cIn2.prevPeak.lumaMotion = &zeroMv;
					cIn2.nextPeak.cleanCb = &refCb1;
					cIn2.nextPeak.cleanCr = &refCr1;
					cIn2.nextPeak.lumaMotion = &zeroMv;

					const TdV2::ChromaProcessResult cpuRes2 = cpuCh2.ProcessFrame(cIn2);
					chArena.BeginFrame();
					gpuCh2.BeginRenderFrame(1u);
					const TdV2::Gpu::ChromaGpuProcessResult gpuRes2 =
						gpuCh2.ProcessChromaPlanes(wf.gpu, wf.dispatch, cIn2, &chArena);
					Assert::IsTrue(gpuRes2.succeeded, L"Chroma MED-2 GPU WARP ProcessChromaPlanes must succeed");

					double maxDiffCb2 = 0.0, maxDiffCr2 = 0.0, meanRecoveryCb = 0.0;
					for (size_t i = 0; i < recCb.v.size(); ++i)
					{
						maxDiffCb2 = (std::max)(maxDiffCb2, std::fabs(cpuRes2.outputCb.v[i] - gpuRes2.outputCb.v[i]));
						maxDiffCr2 = (std::max)(maxDiffCr2, std::fabs(cpuRes2.outputCr.v[i] - gpuRes2.outputCr.v[i]));
						meanRecoveryCb += std::fabs(recCb.v[i] - gpuRes2.outputCb.v[i]);
					}
					meanRecoveryCb /= static_cast<double>(recCb.v.size());
					Assert::IsTrue(meanRecoveryCb > 1.0,
						L"Positive control: unsplit grain-free chroma coding offset must recover > 1.0 code");
					Assert::IsTrue(maxDiffCb2 <= 0.10 && maxDiffCr2 <= 0.10,
						(L"Pass-A MED-2 Chroma unsplit Projection-IR SmoothstepC1 CPU vs GPU WARP parity exceeded 0.10 codes (Cb=" +
							std::to_wstring(maxDiffCb2) + L", Cr=" + std::to_wstring(maxDiffCr2) + L")").c_str());
				}
				chArena.Release();
			}
		}
	};
}
