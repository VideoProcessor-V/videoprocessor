// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 package BO (2026-11-29, design note s2.1, results note s3.8 / s3.12): TD-local band options.
//   (a) Defaults inert: every new field 0, the U2 crossover everywhere, P0 settings path unchanged; an explicit U2 value
//       is bit-identical to the default call; an out-of-range crossover falls back to U2 (visible).
//   (b) tdBandSigmaBase: the TD-local split equals DecomposeActiveBands at the U2 value bit for bit and moves the L/M split
//       as configured (L = G(sigma) by the U2 Taps / BlurTaps, L + M and H unchanged), full- and half-res.
//   (c) hAboveGrainK: H gate 0 on cells whose mean (grain-free H)^2 <= k x retained grain; W_H == 0 there, kept elsewhere.
//   (d) darkLmOnlyPct: H gate 0 on cells whose received mean is below the nominal-range threshold (derived from sourceBits).
//   (e) Chroma: its own crossover (independent of the luma field) and the luma's band-option H-off cells.
//   (f) WARP CPU/GPU parity for each option (luma Reference + RealTime, chroma), H-off masks exact.
// Synthetic fixtures only (same-input negative controls on every positive claim).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2BandOptionNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;
	constexpr double kParityTol = 1e-3; // TD v2 CPU/GPU parity tolerance (1e-3 of a 10-bit code)

	static std::wstring Msg(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0, double d = 0.0)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c, d);
		std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	static double MaxAbsDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		if (a.w != b.w || a.h != b.h)
			return 1e30;
		double m = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
			m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
		return m;
	}

	static bool BitIdentical(const TdV2Plane& a, const TdV2Plane& b)
	{
		if (a.w != b.w || a.h != b.h)
			return false;
		for (size_t i = 0; i < a.v.size(); ++i)
			if (!(a.v[i] == b.v[i]))
				return false;
		return true;
	}

	static double RmsRect(const TdV2Plane& p, const ActiveRect& r)
	{
		double s = 0.0;
		size_t n = 0;
		for (int y = r.y0; y < r.y1; ++y)
			for (int x = r.x0; x < r.x1; ++x)
			{
				s += p.at(x, y) * p.at(x, y);
				++n;
			}
		return n > 0 ? std::sqrt(s / static_cast<double>(n)) : 0.0;
	}

	static TdV2Plane AddUniformNoise(const TdV2Plane& p, double halfWidth, uint32_t seed)
	{
		TdV2Plane o = p;
		std::mt19937 rng(seed);
		std::uniform_real_distribution<double> d(-halfWidth, halfWidth);
		for (double& v : o.v)
			v += d(rng);
		return o;
	}

	static double BandWeightSum(const FrameProcessResult& r, int band, size_t cell)
	{
		double s = 0.0;
		for (int k = 0; k < kMaxBlendRefs; ++k)
			if (cell < r.lumaCellWeights[band][k].size())
				s += r.lumaCellWeights[band][k][cell];
		return s;
	}

	static int BandMaskOf(const std::vector<TdMapsView::Block>& maps, size_t cell)
	{
		return cell < maps.size() ? (static_cast<int>(std::lround(maps[cell].f[TdMapsView::kBandMask])) & 7) : -1;
	}

	// 128 x 64 luma, 8 x 4 cells of 16 px. Columns 0..3 (x < 64): textured; columns 4..7: flat. Rows 0..1 (y < 32): dark
	// (mean ~110 codes at 10-bit, below 64 + 15 % x 876 = 195.4) with a faint fine texture only (mean H^2 ~7 < 8 x 2);
	// rows 2..3 bright (~512) with a 16-px checker + strong fine texture (mean H^2 >> 16). Peaks: scene + small noise; valley: scene + uniform noise 4 (variance 5.33, H share ~4 codes^2).
	struct BoFixture
	{
		int w = 128, h = 64, cw = 8, ch = 4;
		TdV2Plane scene, prev, next, valley;
		CellMotionField still;
		std::vector<double> grain;
		FrameProcessInput in;

		BoFixture()
		{
			scene = TdV2Plane(w, h, 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double base = (y < 32) ? 110.0 : 512.0;
					const double amp = (y < 32) ? 0.12 : 1.0;   // the dark texture keeps its mean far below the threshold
					double v = base;
					if (x < 64)
					{
						const int qx = ((x + 8) / 16) & 1;
						const int qy = ((y + 8) / 16) & 1;
						const double chk = (y < 32) ? 0.0 : ((qx ^ qy) ? 120.0 : -120.0);   // no edges in the dark band
						v += chk + amp * (18.0 * std::sin(1.48 * x - 0.82 * y) + 14.0 * std::cos(1.64 * y + 0.71 * x));
					}
					scene.at(x, y) = v;
				}
			prev = AddUniformNoise(scene, 1.0, 9101u);
			next = AddUniformNoise(scene, 1.0, 9102u);
			valley = AddUniformNoise(scene, 4.0, 9103u);
			still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			grain.assign(static_cast<size_t>(cw * ch), 2.0);   // retained grain LEVEL per cell (P10g input): 8 x 2 = 16 codes^2
			in.seq = 1u;
			in.receivedY = valley;
			in.hasCleanSplit = true;
			in.cleanY = valley;
			in.retainedGrainVar = grain;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 8.0;
			in.prevPeak.cleanPlane = &prev;
			in.prevPeak.motion = &still;
			in.nextPeak.cleanPlane = &next;
			in.nextPeak.motion = &still;
		}
		BoFixture(const BoFixture&) = delete;
		BoFixture& operator=(const BoFixture&) = delete;
		size_t Cells() const { return static_cast<size_t>(cw * ch); }
		static bool Textured(size_t c, int cw) { return static_cast<int>(c % static_cast<size_t>(cw)) < 4; }
		static bool Dark(size_t c, int cw) { return static_cast<int>(c / static_cast<size_t>(cw)) < 2; }
	};

	static Config LumaCfg(Preset pr = Preset::Reference)
	{
		Config c = MakePreset(pr, Mode::On);
		return c;
	}

	// ---- Chroma fixture (TdV2BokehCompletionTests ChromaFixture scene): 128 x 64 luma, coded 4:2:0 64 x 32, delivered 4:2:2 ----
	struct ChromaFixture
	{
		int lumaW = 128, lumaH = 64, cw = 8, ch = 4, cW = 64, cH = 32;
		TdV2Plane masterCb, masterCr, curCb, curCr, prevCb, prevCr, nextCb, nextCr;
		CellMotionField still;
		std::vector<uint8_t> hOffMask;
		ChromaProcessInput in;
		const ActiveRect hOffInterior{ 28, 12, 36, 20 };   // inside luma cells cx 3..4, cy 1..2

		ChromaFixture()
		{
			masterCb = TdV2Plane(cW, cH, 512.0);
			masterCr = TdV2Plane(cW, cH, 512.0);
			for (int y = 0; y < cH; ++y)
				for (int x = 0; x < cW; ++x)
				{
					const double l = 28.0 * std::sin(2.0 * kPi * x / 28.0 + 0.3) * std::cos(2.0 * kPi * y / 22.0);
					const double m = 18.0 * std::sin(2.0 * kPi * (x / 5.5 + y / 6.5) + 0.8);
					const double hh = 15.0 * std::cos(2.0 * kPi * (x / 2.4 - y / 2.7) + 1.2);
					masterCb.at(x, y) = 512.0 + l + m + hh;
					masterCr.at(x, y) = 512.0 - 0.85 * l + 0.9 * m - hh;
				}
			const ThreeBandPlanes bCb = DecomposeActiveBands(masterCb, ActiveRect::Full(cW, cH));
			const ThreeBandPlanes bCr = DecomposeActiveBands(masterCr, ActiveRect::Full(cW, cH));
			curCb = TdV2Plane(cW, cH, 512.0);
			curCr = TdV2Plane(cW, cH, 512.0);
			for (size_t i = 0; i < masterCb.v.size(); ++i)
			{
				curCb.v[i] = 512.0 + 0.25 * (bCb.L.v[i] - 512.0) + 0.15 * bCb.M.v[i] + 0.10 * bCb.H.v[i];
				curCr.v[i] = 512.0 + 0.25 * (bCr.L.v[i] - 512.0) + 0.15 * bCr.M.v[i] + 0.10 * bCr.H.v[i];
			}
			prevCb = masterCb; prevCr = masterCr; nextCb = masterCb; nextCr = masterCr;
			{
				std::mt19937 r1(9131u), r2(9132u);
				std::normal_distribution<double> nd(0.0, 0.35);
				for (size_t i = 0; i < prevCb.v.size(); ++i)
				{
					prevCb.v[i] += nd(r1); prevCr.v[i] += nd(r1);
					nextCb.v[i] += nd(r2); nextCr.v[i] += nd(r2);
				}
			}
			still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			hOffMask.assign(static_cast<size_t>(cw * ch), 0u);
			for (int cy = 1; cy <= 2; ++cy)
				for (int cx = 3; cx <= 4; ++cx)
					hOffMask[static_cast<size_t>(cy * cw + cx)] = 2u;
			const ActiveRect lumaFull = ActiveRect::Full(lumaW, lumaH);
			const SitingSpec siting = SitingSpec::Left();
			in.seq = 50;
			in.lumaW = lumaW;
			in.lumaH = lumaH;
			in.gridStatus = ChromaGridStatus::Identified;
			in.codedSubsampling = ChromaSubsampling::Yuv420;
			in.deliveredFormat = DeliveredChromaFormat::Yuv422;
			in.siting = siting;
			in.activeRect = lumaFull;
			in.receivedCb = UpsampleDeltaToDelivered(curCb, lumaW, lumaH, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv422, siting, lumaFull, nullptr);
			in.receivedCr = UpsampleDeltaToDelivered(curCr, lumaW, lumaH, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv422, siting, lumaFull, nullptr);
			in.hasCleanSplit = true;
			in.cleanCb = curCb;
			in.cleanCr = curCr;
			in.prevPeak.cleanCb = &prevCb;
			in.prevPeak.cleanCr = &prevCr;
			in.prevPeak.lumaMotion = &still;
			in.nextPeak.cleanCb = &nextCb;
			in.nextPeak.cleanCr = &nextCr;
			in.nextPeak.lumaMotion = &still;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 40.0;
			in.deadZonePhi = kDeadZonePhiInter;
			in.zeroCoeffFraction = 0.35;
		}
		ChromaFixture(const ChromaFixture&) = delete;
		ChromaFixture& operator=(const ChromaFixture&) = delete;
	};

	static Config ChromaCfg()
	{
		Config c = MakePreset(Preset::Reference, Mode::On);
		c.estimator = VarianceEstimator::A1_ThreeCorneredHat;
		c.pixelBoundKappa = 3.0;
		c.enableEmpiricalBayesShrinkage = false;
		return c;
	}

	// ---- WARP helpers ----
	struct WarpContext
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		WarpContext()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_ERR;
			log = pl_log_create(PL_API_VER, &lp);
			Assert::IsNotNull(log);
			pl_d3d11_params dp = pl_d3d11_default_params;
			dp.force_software = true;
			dp.allow_software = true;
			d3d11 = pl_d3d11_create(log, &dp);
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			gpu = d3d11->gpu;
			dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch);
		}
		~WarpContext()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (log) pl_log_destroy(&log);
		}
		WarpContext(const WarpContext&) = delete;
		WarpContext& operator=(const WarpContext&) = delete;
	};

	struct LumaGpu
	{
		pl_gpu gpu;
		TdV2GpuEngine eng;
		LumaGpu(pl_gpu g, const Config& c) : gpu(g), eng(c) {}
		~LumaGpu() { eng.Release(gpu); }
	};

	struct ChromaGpu
	{
		pl_gpu gpu;
		TdV2ChromaGpuEngine eng;
		ChromaGpu(pl_gpu g, const Config& c) : gpu(g), eng(c) {}
		~ChromaGpu() { eng.Release(gpu); }
	};

	static GpuProcessResult RunGpu(WarpContext& ctx, const Config& cfg, const FrameProcessInput& in, StandInRegistry* si = nullptr)
	{
		LumaGpu g(ctx.gpu, cfg);
		GpuProcessResult gr = g.eng.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, si);
		Assert::IsTrue(gr.succeeded, L"GPU ProcessFrame failed");
		return gr;
	}

	// CPU vs GPU luma at `cfg`. The RealTime SC-05 half-res L split already differs between the engines on synthetic
	// fixtures with every option off; the option must add no divergence beyond that baseline (+ kParityTol), kBandMask
	// exact, the H-off masks identical.
	static GpuProcessResult LumaParity(WarpContext& ctx, const Config& cfg, const FrameProcessInput& in, const char* tag)
	{
		const std::string t(tag);
		const std::wstring wt(t.begin(), t.end());
		double tol = kParityTol;
		if (cfg.preset == Preset::RealTime)
		{
			Config off = cfg;
			off.tdBandSigmaBase = 0.0;
			off.hAboveGrainK = 0.0;
			off.darkLmOnlyPct = 0.0;
			const FrameProcessResult cOff = TdV2ReferenceEngine(off).ProcessFrame(in);
			const GpuProcessResult gOff = RunGpu(ctx, off, in);
			tol += MaxAbsDiff(cOff.outputY, gOff.outputY);
			Logger::WriteMessage((t + ": RealTime baseline |GPU-CPU| (options off) " + std::to_string(tol - kParityTol)).c_str());
		}
		const FrameProcessResult cpu = TdV2ReferenceEngine(cfg).ProcessFrame(in);
		StandInRegistry gsi;
		const GpuProcessResult gr = RunGpu(ctx, cfg, in, &gsi);
		const double dY = MaxAbsDiff(cpu.outputY, gr.outputY);
		Logger::WriteMessage((t + ": |GPU-CPU| " + std::to_string(dY)).c_str());
		Assert::IsTrue(dY <= tol, (wt + Msg(": outputY |GPU-CPU| = %.6f (tol %.6f)", dY, tol)).c_str());
		Assert::AreEqual(cpu.tdMaps.size(), gr.tdMaps.size());
		for (size_t c = 0; c < cpu.tdMaps.size(); ++c)
			Assert::AreEqual(BandMaskOf(cpu.tdMaps, c), BandMaskOf(gr.tdMaps, c),
				(wt + Msg(": kBandMask CPU/GPU mismatch at cell %.0f", static_cast<double>(c))).c_str());
		Assert::IsTrue(cpu.bandOptionHOffCells == gr.bandOptionHOffCells, (wt + L": band-option H-off cells CPU != GPU").c_str());
		Assert::AreEqual(cpu.bandOptionDarkCells, gr.bandOptionDarkCells, (wt + L": dark cell count").c_str());
		Assert::AreEqual(cpu.bandOptionBelowGrainCells, gr.bandOptionBelowGrainCells, (wt + L": below-grain cell count").c_str());
		Assert::IsTrue(gsi.IsActive(StandInKind::BandOptionsActive), (wt + L": GPU must engage BandOptionsActive").c_str());
		return gr;
	}
}

TEST_CLASS(TdV2BandOptionTests)
{
public:
	// (a) Defaults inert.
	TEST_METHOD(BandOpt_DefaultsInert_U2Everywhere)
	{
		using namespace TdV2BandOptionNs;
		const Config def;
		Assert::AreEqual(0.0, def.tdBandSigmaBase);
		Assert::AreEqual(0.0, def.tdChromaBandSigmaBase);
		Assert::AreEqual(0.0, def.hAboveGrainK);
		Assert::AreEqual(0.0, def.darkLmOnlyPct);
		Assert::IsFalse(BandOptionsRequested(def) || BandCellRulesActive(def) || BandCrossoverOptionActive(def) || ChromaBandCrossoverOptionActive(def));
		Assert::IsTrue(TdBandSigmaBase(def) == VpUnit::BandFromBase::kSigmaBase && TdChromaBandSigmaBase(def) == VpUnit::BandFromBase::kSigmaBase);
		TdV2RuntimeSettings s;
		s.mode = Mode::On;
		const Config p0 = BuildTdV2Config(s, false);
		Assert::IsFalse(BandOptionsRequested(p0), L"P0 (settings path) has every band option off");

		// Explicit U2 arguments are bit-identical to the default calls.
		BoFixture f;
		const ActiveRect full = ActiveRect::Full(f.w, f.h);
		for (bool half : { false, true })
		{
			const ThreeBandPlanes a = DecomposeActiveBands(f.valley, full, nullptr, half);
			const ThreeBandPlanes b = DecomposeActiveBands(f.valley, full, nullptr, half, VpUnit::BandFromBase::kSigmaBase);
			Assert::IsTrue(BitIdentical(a.L, b.L) && BitIdentical(a.M, b.M) && BitIdentical(a.H, b.H) && BitIdentical(a.D3, b.D3),
				L"explicit kSigmaBase == default split");
		}
		const BandWhiteNoiseGains g0 = ComputeBandWhiteNoiseGains();
		const BandWhiteNoiseGains g1 = ComputeBandWhiteNoiseGains(VpUnit::BandFromBase::kSigmaBase);
		Assert::IsTrue(g0.low == g1.low && g0.mid == g1.mid && g0.fine == g1.fine && g0.d3 == g1.d3 && g0.originLow == g1.originLow);
		Assert::IsTrue(AnalyticalEdgeFocusRatio(0.0) == AnalyticalEdgeFocusRatio(0.0, VpUnit::BandFromBase::kSigmaBase));
		Assert::IsTrue(EffectiveSamplesForBand(0, 256.0) == EffectiveSamplesForBand(0, 256.0, VpUnit::BandFromBase::kSigmaBase));

		// Engine: the explicit U2 crossover is bit-identical to the default; no telemetry, no stand-in at the default.
		for (Preset pr : { Preset::Reference, Preset::RealTime })
		{
			const Config c0 = LumaCfg(pr);
			Config cU2 = c0;
			cU2.tdBandSigmaBase = VpUnit::BandFromBase::kSigmaBase;
			StandInRegistry si0;
			const FrameProcessResult r0 = TdV2ReferenceEngine(c0).ProcessFrame(f.in, &si0);
			const FrameProcessResult r1 = TdV2ReferenceEngine(cU2).ProcessFrame(f.in);
			Assert::IsTrue(BitIdentical(r0.outputY, r1.outputY), L"tdBandSigmaBase = kSigmaBase is bit-identical to 0");
			Assert::IsFalse(si0.IsActive(StandInKind::BandOptionsActive) || r0.bandOptionsActive || !r0.bandOptionHOffCells.empty());
			// Out of range (below the M/H crossover): falls back to U2 (bit-identical), visibly.
			Config bad = c0;
			bad.tdBandSigmaBase = 0.5;
			StandInRegistry siBad;
			const FrameProcessResult rb = TdV2ReferenceEngine(bad).ProcessFrame(f.in, &siBad);
			Assert::IsTrue(BitIdentical(r0.outputY, rb.outputY), L"out-of-range crossover falls back to U2");
			Assert::IsTrue(siBad.IsActive(StandInKind::BandOptionsActive) && rb.bandOptionsActive, L"the requested option is visible");
		}
	}

	// (b) The TD-local crossover: U2 Taps / BlurTaps at the configured sigma; L + M and H unchanged; the engine follows.
	TEST_METHOD(BandOpt_Crossover_MovesLMSplitWithU2Taps)
	{
		using namespace TdV2BandOptionNs;
		BoFixture f;
		const ActiveRect full = ActiveRect::Full(f.w, f.h);
		const double sb = 3.5;
		const ThreeBandPlanes u2 = DecomposeActiveBands(f.valley, full);
		const ThreeBandPlanes xb = DecomposeActiveBands(f.valley, full, nullptr, false, sb);
		std::vector<double> ref;
		VpUnit::BandFromBase::BlurTaps(f.valley.v, ref, f.w, f.h, VpUnit::BandFromBase::Taps<double>(sb, 3.0, true, 0.0),
		                               VpUnit::BandFromBase::EdgeMode::Replicate);
		double dL = 0.0, dLM = 0.0;
		for (size_t i = 0; i < ref.size(); ++i)
		{
			dL = (std::max)(dL, std::fabs(xb.L.v[i] - ref[i]));
			dLM = (std::max)(dLM, std::fabs((xb.L.v[i] + xb.M.v[i]) - (u2.L.v[i] + u2.M.v[i])));
		}
		Assert::AreEqual(0.0, dL, 0.0, L"L = BlurTaps(Taps(3.5)) of the active plane, bit for bit");
		Assert::IsTrue(dLM < 1e-9, Msg("L + M = G(kSigmaFine) is unchanged: %.3g", dLM).c_str());
		Assert::IsTrue(BitIdentical(xb.H, u2.H), L"H (M/H crossover) unchanged");
		Assert::IsTrue(MaxAbsDiff(xb.L, u2.L) > 1.0, L"the L/M split moved (non-vacuous)");
		// M energy grows when the crossover moves down in frequency (more of the spectrum in M).
		Assert::IsTrue(RmsRect(xb.M, full) > RmsRect(u2.M, full), L"M band widened");
		// Half-res twin: HalfSigma of the configured sigma.
		const ThreeBandPlanes hx = DecomposeActiveBands(f.valley, full, nullptr, true, sb);
		const ThreeBandPlanes hu = DecomposeActiveBands(f.valley, full, nullptr, true);
		Assert::IsTrue(MaxAbsDiff(hx.L, hu.L) > 1.0 && BitIdentical(hx.H, hu.H), L"half-res L follows, H unchanged");
		Assert::IsTrue(MaxAbsDiff(hx.L, xb.L) < MaxAbsDiff(hu.L, xb.L), L"half-res L at 3.5 is nearer the full-res L at 3.5");
		// Derived quantities follow.
		Assert::IsTrue(ComputeBandWhiteNoiseGains(sb).low < ComputeBandWhiteNoiseGains().low, L"L gain follows");
		Assert::IsTrue(EffectiveSamplesForBand(0, 256.0, sb) < EffectiveSamplesForBand(0, 256.0), L"L-band n_eff follows");
		Assert::IsTrue(AnalyticalEdgeFocusRatio(0.0, sb) != AnalyticalEdgeFocusRatio(0.0), L"focus law follows the measuring band");
		// Engine: the option changes the output, visibly, and only through the split (ring / memo untouched on CPU).
		for (Preset pr : { Preset::Reference, Preset::RealTime })
		{
			Config c = LumaCfg(pr);
			const FrameProcessResult r0 = TdV2ReferenceEngine(c).ProcessFrame(f.in);
			c.tdBandSigmaBase = sb;
			StandInRegistry si;
			const FrameProcessResult r1 = TdV2ReferenceEngine(c).ProcessFrame(f.in, &si);
			Assert::IsTrue(MaxAbsDiff(r0.outputY, r1.outputY) > 1e-6, L"crossover 3.5 changes the luma output");
			Assert::IsTrue(si.IsActive(StandInKind::BandOptionsActive) && r1.bandOptionsActive);
			Assert::IsTrue(r1.bandOptionHOffCells.empty(), L"crossover alone: no cell rule");
		}
	}

	// (c) H above k x grain.
	TEST_METHOD(BandOpt_HAboveGrain_MasksFlatCellsH)
	{
		using namespace TdV2BandOptionNs;
		BoFixture f;
		Config c = LumaCfg();
		const FrameProcessResult r0 = TdV2ReferenceEngine(c).ProcessFrame(f.in);
		c.hAboveGrainK = 8.0;
		const FrameProcessResult r = TdV2ReferenceEngine(c).ProcessFrame(f.in);
		Assert::AreEqual(f.Cells(), r.bandOptionHOffCells.size());
		size_t flatOff = 0, texKept = 0, texH = 0;
		for (size_t ci = 0; ci < f.Cells(); ++ci)
		{
			const bool tex = BoFixture::Textured(ci, f.cw) && !BoFixture::Dark(ci, f.cw);
			const bool flat = !BoFixture::Textured(ci, f.cw);
			if (flat)
			{
				Assert::AreEqual(2, static_cast<int>(r.bandOptionHOffCells[ci]), L"flat cell: H below 8 x grain");
				Assert::AreEqual(0.0, BandWeightSum(r, 2, ci), 0.0, L"flat cell: W_H == 0");
				Assert::AreEqual(0, BandMaskOf(r.tdMaps, ci) & 4, L"flat cell: kBandMask has no H");
				++flatOff;
			}
			if (tex)
			{
				Assert::AreEqual(0, static_cast<int>(r.bandOptionHOffCells[ci]), L"bright textured cell: H allowed");
				if (BandWeightSum(r0, 2, ci) > 0.0)
				{
					++texH;
					if (BandWeightSum(r, 2, ci) > 0.0) ++texKept;
				}
			}
		}
		Assert::IsTrue(flatOff == f.Cells() / 2 && r.bandOptionBelowGrainCells >= flatOff && r.bandOptionDarkCells == 0);
		Assert::IsTrue(texH > 0 && texKept == texH, Msg("textured cells keep H (%.0f of %.0f)", static_cast<double>(texKept), static_cast<double>(texH)).c_str());
		// The rule reads the grain LEVEL: with zero retained grain every cell with any H energy passes.
		FrameProcessInput g0 = f.in;
		g0.retainedGrainVar.assign(f.Cells(), 0.0);
		const FrameProcessResult rz = TdV2ReferenceEngine(c).ProcessFrame(g0);
		for (size_t ci = 0; ci < f.Cells(); ++ci)
			Assert::AreEqual(0, static_cast<int>(rz.bandOptionHOffCells[ci]), L"no grain level -> no H-off");
		// Works without the grain split (clean = received): the same mask.
		FrameProcessInput ns = f.in;
		ns.hasCleanSplit = false;
		ns.cleanY = TdV2Plane();
		const FrameProcessResult rn = TdV2ReferenceEngine(c).ProcessFrame(ns);
		Assert::IsTrue(rn.bandOptionHOffCells == r.bandOptionHOffCells, L"split absent: same grain-level gate");
		// Helper == engine mask.
		const BandOptionCells h = EvaluateBandOptionCells(c, f.in.receivedY, DecomposeActiveBands(f.valley, ActiveRect::Full(f.w, f.h)).H,
			ActiveRect::Full(f.w, f.h), f.cw, f.ch, 16, f.grain, 16, f.cw);
		Assert::IsTrue(h.hOff == r.bandOptionHOffCells);
	}

	// (d) Dark L + M only.
	TEST_METHOD(BandOpt_DarkLmOnly_MasksDarkCellsH)
	{
		using namespace TdV2BandOptionNs;
		BoFixture f;
		Config c = LumaCfg();
		Assert::IsTrue(std::isinf(DarkLmOnlyThresholdCode(c)) && DarkLmOnlyThresholdCode(c) < 0.0, L"off: -inf");
		c.darkLmOnlyPct = 15.0;
		Assert::AreEqual(64.0 + 0.15 * 876.0, DarkLmOnlyThresholdCode(c), 1e-9, L"10-bit nominal range");
		Config c8 = c;
		c8.sourceBits = 8;
		Assert::AreEqual(16.0 + 0.15 * 219.0, DarkLmOnlyThresholdCode(c8), 1e-9, L"8-bit nominal range");
		Config c12 = c;
		c12.sourceBits = 12;
		Assert::AreEqual(4.0 * (64.0 + 0.15 * 876.0), DarkLmOnlyThresholdCode(c12), 1e-9, L"12-bit nominal range");
		const FrameProcessResult r0 = TdV2ReferenceEngine(LumaCfg()).ProcessFrame(f.in);
		const FrameProcessResult r = TdV2ReferenceEngine(c).ProcessFrame(f.in);
		size_t darkOff = 0, brightH = 0;
		for (size_t ci = 0; ci < f.Cells(); ++ci)
		{
			if (BoFixture::Dark(ci, f.cw))
			{
				Assert::AreEqual(1, static_cast<int>(r.bandOptionHOffCells[ci]), L"dark cell: L + M only");
				Assert::AreEqual(0.0, BandWeightSum(r, 2, ci), 0.0, L"dark cell: W_H == 0");
				++darkOff;
			}
			else
			{
				Assert::AreEqual(0, static_cast<int>(r.bandOptionHOffCells[ci]), L"bright cell: H allowed");
				if (BandWeightSum(r0, 2, ci) > 0.0 && BandWeightSum(r, 2, ci) > 0.0) ++brightH;
			}
		}
		Assert::IsTrue(darkOff == f.Cells() / 2 && r.bandOptionDarkCells == darkOff && r.bandOptionBelowGrainCells == 0);
		Assert::IsTrue(brightH > 0, L"bright textured cells keep H (non-vacuous)");
		// L + M stay on the dark textured cells (the rule removes only H).
		for (size_t ci = 0; ci < f.Cells(); ++ci)
			if (BoFixture::Dark(ci, f.cw) && BoFixture::Textured(ci, f.cw) && BandWeightSum(r0, 1, ci) > 0.0)
				Assert::IsTrue(BandWeightSum(r, 1, ci) > 0.0, L"dark textured cell keeps M");
		// A threshold below the dark mean turns the rule off on every cell.
		Config low = c;
		low.darkLmOnlyPct = 1.0;   // 72.8 codes < the dark mean ~110
		const FrameProcessResult rl = TdV2ReferenceEngine(low).ProcessFrame(f.in);
		Assert::AreEqual(static_cast<size_t>(0), rl.bandOptionDarkCells);
		// Both rules: OR of the bits.
		Config both = c;
		both.hAboveGrainK = 8.0;
		const FrameProcessResult rb = TdV2ReferenceEngine(both).ProcessFrame(f.in);
		for (size_t ci = 0; ci < f.Cells(); ++ci)
		{
			const bool brightTex = BoFixture::Textured(ci, f.cw) && !BoFixture::Dark(ci, f.cw);
			const int want = (BoFixture::Dark(ci, f.cw) ? 1 : 0) | (brightTex ? 0 : 2);
			Assert::AreEqual(want, static_cast<int>(rb.bandOptionHOffCells[ci]), L"both rules: dark bit | below-grain bit");
		}
	}

	// (e) Chroma: own crossover, luma H-off cells.
	TEST_METHOD(BandOpt_Chroma_OwnCrossoverAndLumaHOffCells)
	{
		using namespace TdV2BandOptionNs;
		ChromaFixture f;
		const Config cfg = ChromaCfg();
		const ChromaProcessResult c0 = TdV2ChromaEngine(cfg).ProcessFrame(f.in, nullptr);
		// The luma field does not move the chroma split.
		Config lumaOnly = cfg;
		lumaOnly.tdBandSigmaBase = 3.5;
		const ChromaProcessResult cl = TdV2ChromaEngine(lumaOnly).ProcessFrame(f.in, nullptr);
		Assert::IsTrue(BitIdentical(c0.outputCb, cl.outputCb) && BitIdentical(c0.outputCr, cl.outputCr), L"luma crossover leaves chroma unchanged");
		Config chOwn = cfg;
		chOwn.tdChromaBandSigmaBase = 3.5;
		StandInRegistry si;
		const ChromaProcessResult cc = TdV2ChromaEngine(chOwn).ProcessFrame(f.in, &si);
		Assert::IsTrue(MaxAbsDiff(c0.codedDeltaCb, cc.codedDeltaCb) > 1e-6, L"chroma's own crossover changes the chroma output");
		Assert::IsTrue(si.IsActive(StandInKind::BandOptionsActive));
		// Luma H-off cells: H vetoed there, L + M kept; ignored where zero.
		const ThreeBandPlanes b0 = DecomposeActiveBands(c0.codedDeltaCb, ActiveRect::Full(f.cW, f.cH));
		ChromaProcessInput m = f.in;
		m.bandOptionHOffCells = &f.hOffMask;
		const ChromaProcessResult cm = TdV2ChromaEngine(cfg).ProcessFrame(m, nullptr);
		const ThreeBandPlanes bm = DecomposeActiveBands(cm.codedDeltaCb, ActiveRect::Full(f.cW, f.cH));
		const double h0 = RmsRect(b0.H, f.hOffInterior), hm = RmsRect(bm.H, f.hOffInterior);
		const double l0 = RmsRect(b0.L, f.hOffInterior), lm = RmsRect(bm.L, f.hOffInterior);
		Logger::WriteMessage(("chroma H-off rms H " + std::to_string(h0) + " -> " + std::to_string(hm) + ", L " + std::to_string(l0) + " -> " + std::to_string(lm)).c_str());
		Assert::IsTrue(h0 > 2.0 && hm < 0.35 * h0, Msg("H vetoed in the H-off cells: %.3f -> %.3f", h0, hm).c_str());
		Assert::IsTrue(lm > 0.8 * l0, Msg("L kept: %.3f -> %.3f", l0, lm).c_str());
		std::vector<uint8_t> zeros(f.hOffMask.size(), 0u);
		ChromaProcessInput z = f.in;
		z.bandOptionHOffCells = &zeros;
		const ChromaProcessResult cz = TdV2ChromaEngine(cfg).ProcessFrame(z, nullptr);
		Assert::IsTrue(BitIdentical(c0.outputCb, cz.outputCb) && BitIdentical(c0.outputCr, cz.outputCr), L"all-zero mask: bit-identical");
	}

	// (f) WARP parity, luma.
	BEGIN_TEST_METHOD_ATTRIBUTE(BandOpt_Warp_LumaParity_EachOption)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(BandOpt_Warp_LumaParity_EachOption)
	{
		using namespace TdV2BandOptionNs;
		WarpContext ctx;
		BoFixture f;
		for (Preset pr : { Preset::Reference, Preset::RealTime })
		{
			const char* p = (pr == Preset::Reference) ? "ref" : "rt";
			Config x = LumaCfg(pr);
			x.tdBandSigmaBase = 3.5;
			LumaParity(ctx, x, f.in, (std::string(p) + "-crossover3.5").c_str());
			Config hg = LumaCfg(pr);
			hg.hAboveGrainK = 8.0;
			const GpuProcessResult g = LumaParity(ctx, hg, f.in, (std::string(p) + "-hAboveGrain8").c_str());
			for (size_t ci = 0; ci < f.Cells(); ++ci)
				if (g.bandOptionHOffCells[ci] != 0u)
					Assert::AreEqual(0, BandMaskOf(g.tdMaps, ci) & 4, L"GPU: H-off cell has no H");
			Config dk = LumaCfg(pr);
			dk.darkLmOnlyPct = 15.0;
			LumaParity(ctx, dk, f.in, (std::string(p) + "-darkLm15").c_str());
			Config all = LumaCfg(pr);
			all.tdBandSigmaBase = 3.5;
			all.hAboveGrainK = 8.0;
			all.darkLmOnlyPct = 15.0;
			LumaParity(ctx, all, f.in, (std::string(p) + "-all").c_str());
		}
		// The option actually changes the GPU output (non-vacuous).
		const GpuProcessResult a = RunGpu(ctx, LumaCfg(), f.in);
		Config hg = LumaCfg();
		hg.hAboveGrainK = 8.0;
		const GpuProcessResult b = RunGpu(ctx, hg, f.in);
		Assert::IsTrue(MaxAbsDiff(a.outputY, b.outputY) > 1e-6, L"GPU hAboveGrainK changes the output");
		Assert::IsTrue(a.bandOptionHOffCells.empty() && !a.bandOptionsActive, L"GPU default: no band-option telemetry");
	}

	// (f) WARP parity, chroma.
	BEGIN_TEST_METHOD_ATTRIBUTE(BandOpt_Warp_ChromaParity_CrossoverAndHOffCells)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(BandOpt_Warp_ChromaParity_CrossoverAndHOffCells)
	{
		using namespace TdV2BandOptionNs;
		WarpContext ctx;
		ChromaFixture f;
		auto parity = [&](const Config& cfg, const ChromaProcessInput& in, const char* tag)
		{
			const ChromaProcessResult cpu = TdV2ChromaEngine(cfg).ProcessFrame(in, nullptr);
			ChromaGpu g(ctx.gpu, cfg);
			const ChromaGpuProcessResult gr = g.eng.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
			const std::string t(tag);
			const std::wstring wt(t.begin(), t.end());
			Assert::IsTrue(gr.succeeded, (wt + L": GPU chroma failed").c_str());
			const double cCb = MaxAbsDiff(cpu.codedDeltaCb, gr.codedDeltaCb);
			const double cCr = MaxAbsDiff(cpu.codedDeltaCr, gr.codedDeltaCr);
			const double dCb = MaxAbsDiff(cpu.outputCb, gr.outputCb);
			const double dCr = MaxAbsDiff(cpu.outputCr, gr.outputCr);
			Logger::WriteMessage((t + ": coded |GPU-CPU| " + std::to_string((std::max)(cCb, cCr)) + ", delivered " + std::to_string((std::max)(dCb, dCr))).c_str());
			Assert::IsTrue(cCb <= kParityTol && cCr <= kParityTol && dCb <= kParityTol && dCr <= kParityTol,
				(wt + Msg(": chroma |GPU-CPU| coded %.6f delivered %.6f", (std::max)(cCb, cCr), (std::max)(dCb, dCr))).c_str());
			return cpu;
		};
		const Config cfg = ChromaCfg();
		const ChromaProcessResult base = parity(cfg, f.in, "chroma-default");
		Config own = cfg;
		own.tdChromaBandSigmaBase = 3.5;
		const ChromaProcessResult o = parity(own, f.in, "chroma-crossover3.5");
		Assert::IsTrue(MaxAbsDiff(base.codedDeltaCb, o.codedDeltaCb) > 1e-6, L"non-vacuous chroma crossover parity");
		ChromaProcessInput m = f.in;
		m.bandOptionHOffCells = &f.hOffMask;
		const ChromaProcessResult mh = parity(cfg, m, "chroma-hoff-cells");
		Assert::IsTrue(MaxAbsDiff(base.codedDeltaCb, mh.codedDeltaCb) > 0.1, L"non-vacuous H-off parity");
	}
};
}
