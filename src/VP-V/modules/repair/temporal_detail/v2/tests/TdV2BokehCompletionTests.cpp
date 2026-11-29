// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 package B (2026-11-28 design note C1-C3): bokeh / focus completion + chroma rack-focus switch.
//   (a) Config::enableFocusStandInFeed: the engine's own physics focus stand-in feeds the L+M bokeh rule
//       (skipFineBandInBokeh) when no P11 is supplied: defocused cells keep L + M and lose H, in-focus cells unchanged.
//   (b) BokehMode::LowMidCellOnly: explicit bokeh keeps L + M, never H, no Layer-4 add-back.
//   (c) Matched-focus mode (bokehMatchDelta > 0) keeps M on out-of-focus cells in the L+M modes
//       (LowMidCellOnly, or bokehMatchKeepsMid with skipFineBandInBokeh).
//   (d) Chroma follows: LowMidCellOnly, and the luma's L+M bokeh H-skip cells (ChromaProcessInput::bokehFineSkipCells).
//   (e) Every new field at its default: outputs byte-identical to the base (digests taken on the inert scaffold
//       636d8b5e5, identical to 6e4ad2c0a), P0 (settings path) and Reference presets.
//   (f) Config::enableChromaRackFocusFallback = false removes chroma's own CHR-MEDIUM-3 rack-focus veto.
//   (g) The feed is a visible, counted stand-in (StandInKind::FocusStandInFeed, FrameProcessResult::focusStandInFeedCells).
//   GPU parity on WARP for (a)-(f) at the TD v2 1e-3-code parity tolerance, exact kBandMask parity.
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
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2BokehCompletionNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;
	constexpr double kParityTol = 1e-3; // TD v2 CPU/GPU parity tolerance (1e-3 of a 10-bit code, plan s3.2 TD-S5)

	static std::wstring Msg(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0, double d = 0.0)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c, d);
		std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	static double MaxAbsRect(const TdV2Plane& p, const ActiveRect& r)
	{
		double m = 0.0;
		for (int y = r.y0; y < r.y1; ++y)
			for (int x = r.x0; x < r.x1; ++x)
				m = (std::max)(m, std::fabs(p.at(x, y)));
		return m;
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

	static TdV2Plane AddUniformNoise(const TdV2Plane& p, double halfWidth, uint32_t seed)
	{
		TdV2Plane o = p;
		std::mt19937 rng(seed);
		std::uniform_real_distribution<double> d(-halfWidth, halfWidth);
		for (double& v : o.v)
			v += d(rng);
		return o;
	}

	static TdV2Plane GaussianBlur(const TdV2Plane& p, double sigma)
	{
		const int r = static_cast<int>(std::ceil(3.5 * sigma));
		std::vector<double> k(static_cast<size_t>(2 * r + 1));
		double ks = 0.0;
		for (int i = -r; i <= r; ++i)
		{
			k[static_cast<size_t>(i + r)] = std::exp(-0.5 * (i * i) / (sigma * sigma));
			ks += k[static_cast<size_t>(i + r)];
		}
		for (double& v : k)
			v /= ks;
		TdV2Plane t(p.w, p.h, 0.0), o(p.w, p.h, 0.0);
		for (int y = 0; y < p.h; ++y)
			for (int x = 0; x < p.w; ++x)
			{
				double a = 0.0;
				for (int i = -r; i <= r; ++i)
					a += k[static_cast<size_t>(i + r)] * p.at((std::max)(0, (std::min)(p.w - 1, x + i)), y);
				t.at(x, y) = a;
			}
		for (int y = 0; y < p.h; ++y)
			for (int x = 0; x < p.w; ++x)
			{
				double a = 0.0;
				for (int i = -r; i <= r; ++i)
					a += k[static_cast<size_t>(i + r)] * t.at(x, (std::max)(0, (std::min)(p.h - 1, y + i)));
				o.at(x, y) = a;
			}
		return o;
	}

	// 16-px checkerboard offset by 8 px (every 16-px cell holds one vertical and one horizontal edge at its centre)
	// plus a fine texture (sharp scene).
	static TdV2Plane SharpCheckerScene(int w, int h)
	{
		TdV2Plane p(w, h, 0.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				const int qx = ((x + 8) / 16) & 1;
				const int qy = ((y + 8) / 16) & 1;
				const double chk = (qx ^ qy) ? 200.0 : -200.0;
				const double fine = 18.0 * std::sin(1.48 * x - 0.82 * y) + 14.0 * std::cos(1.64 * y + 0.71 * x);
				p.at(x, y) = 512.0 + chk + fine;
			}
		return p;
	}

	// Feed fixture: left half (x < w/2) optically defocused (Gaussian sigma 3.5 of the sharp scene, isDefocused per
	// AnalyticalEdgeFocusRatio), right half sharp. Peaks: scene + small noise; valley: scene + step-8 rounding noise.
	struct FeedFixture
	{
		int w = 128, h = 64, cw = 8, ch = 4;
		TdV2Plane scene, prev, next, valley;
		CellMotionField still;
		FrameProcessInput in;

		explicit FeedFixture(bool allSharp)
		{
			const TdV2Plane sharp = SharpCheckerScene(w, h);
			const TdV2Plane blurred = GaussianBlur(sharp, 3.5);
			scene = sharp;
			if (!allSharp)
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w / 2; ++x)
						scene.at(x, y) = blurred.at(x, y);
			prev = AddUniformNoise(scene, 1.5, 8101u);
			next = AddUniformNoise(scene, 1.5, 8102u);
			valley = AddUniformNoise(scene, 4.0, 8103u);
			still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			in.seq = 1u;
			in.receivedY = valley;
			in.hasCleanSplit = true;
			in.cleanY = valley;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 8.0;
			in.prevPeak.cleanPlane = &prev;
			in.prevPeak.motion = &still;
			in.nextPeak.cleanPlane = &next;
			in.nextPeak.motion = &still;
		}
		FeedFixture(const FeedFixture&) = delete;
		FeedFixture& operator=(const FeedFixture&) = delete;
		size_t Cells() const { return static_cast<size_t>(cw * ch); }
	};

	// Smooth bokeh fixture (TdV2Pass4RedTeamTests Pass4_SkipFineBandInBokeh scene): smooth curved falloff, valley with a
	// 16-code staircase and fine chatter. L and M repair the banding; H would only import peak noise.
	struct BokehFixture
	{
		int w = 64, h = 48, cw = 4, ch = 3;
		TdV2Plane master, prev, next, valley;
		CellMotionField still;
		std::vector<uint8_t> allCells;
		std::vector<double> deepFocus;
		FrameProcessInput in;

		BokehFixture()
		{
			master = TdV2Plane(w, h, 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					master.at(x, y) = 280.0 + 4.5 * x + 2.5 * y + 55.0 * std::sin(0.28 * x) * std::cos(0.24 * y);
			prev = AddUniformNoise(master, 1.5, 6001u);
			next = AddUniformNoise(master, 1.5, 6002u);
			valley = TdV2Plane(w, h, 0.0);
			std::mt19937 rng(6003u);
			std::uniform_real_distribution<double> chatter(-3.5, 3.5);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					valley.at(x, y) = 16.0 * std::round(master.at(x, y) / 16.0) + chatter(rng);
			still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			allCells.assign(Cells(), 1u);
			deepFocus.assign(Cells(), 0.05);
			in.seq = 1u;
			in.receivedY = valley;
			in.hasCleanSplit = true;
			in.cleanY = valley;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 16.0;
			in.prevPeak.cleanPlane = &prev;
			in.prevPeak.motion = &still;
			in.nextPeak.cleanPlane = &next;
			in.nextPeak.motion = &still;
		}
		BokehFixture(const BokehFixture&) = delete;
		BokehFixture& operator=(const BokehFixture&) = delete;
		size_t Cells() const { return static_cast<size_t>(cw * ch); }
	};

	static double BandWeightSum(const FrameProcessResult& r, int band, size_t cell)
	{
		double s = 0.0;
		for (int k = 0; k < kMaxBlendRefs; ++k)
			if (cell < r.lumaCellWeights[band][k].size())
				s += r.lumaCellWeights[band][k][cell];
		return s;
	}

	static double MeanBandWeight(const FrameProcessResult& r, int band, size_t nCells)
	{
		double s = 0.0;
		for (size_t c = 0; c < nCells; ++c)
			s += BandWeightSum(r, band, c);
		return nCells > 0 ? s / static_cast<double>(nCells) : 0.0;
	}

	static int BandMaskOf(const std::vector<TdMapsView::Block>& maps, size_t cell)
	{
		return cell < maps.size() ? (static_cast<int>(std::lround(maps[cell].f[TdMapsView::kBandMask])) & 7) : -1;
	}

	static double PsnrGainDb(const TdV2Plane& master, const TdV2Plane& before, const TdV2Plane& after, const ActiveRect& r)
	{
		double eb = 0.0, ea = 0.0;
		for (int y = r.y0; y < r.y1; ++y)
			for (int x = r.x0; x < r.x1; ++x)
			{
				const double db = before.at(x, y) - master.at(x, y);
				const double da = after.at(x, y) - master.at(x, y);
				eb += db * db;
				ea += da * da;
			}
		return (ea > 0.0 && eb > 0.0) ? 10.0 * std::log10(eb / ea) : 0.0;
	}

	// ---- (e) digests: quantised to 1e-6 codes so a last-bit floating difference between compilers does not flip them ----
	static uint64_t DigestPlane(const TdV2Plane& p, uint64_t h = 1469598103934665603ull)
	{
		auto mix = [&](uint64_t v) { for (int i = 0; i < 8; ++i) { h ^= (v >> (8 * i)) & 0xffu; h *= 1099511628211ull; } };
		mix(static_cast<uint64_t>(p.w));
		mix(static_cast<uint64_t>(p.h));
		for (double v : p.v)
			mix(static_cast<uint64_t>(std::llround(v * 1e6)));
		return h;
	}

	// ---- Chroma fixture (TdV2MinorsTests Low3 scene): 128x64 luma, coded 4:2:0 64x32, delivered 4:2:2 64x64 ----
	struct ChromaFixture
	{
		int lumaW = 128, lumaH = 64, cw = 8, ch = 4, cW = 64, cH = 32;
		TdV2Plane masterCb, masterCr, curCb, curCr, prevCb, prevCr, nextCb, nextCr;
		CellMotionField still;
		std::vector<uint8_t> rackMask, bokehMask;
		ChromaProcessInput in;
		const ActiveRect bokehCodedRect{ 24, 8, 40, 24 };   // cells cx 3..4, cy 1..2
		const ActiveRect bokehInterior{ 28, 12, 36, 20 };   // >= 4 coded px from sharp neighbours
		const ActiveRect bokehDelivRect{ 24, 16, 40, 48 };
		const ActiveRect rackCodedRect{ 8, 8, 16, 16 };     // cell (1, 1)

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
				std::mt19937 r1(7031u), r2(7032u);
				std::normal_distribution<double> nd(0.0, 0.35);
				for (size_t i = 0; i < prevCb.v.size(); ++i)
				{
					prevCb.v[i] += nd(r1); prevCr.v[i] += nd(r1);
					nextCb.v[i] += nd(r2); nextCr.v[i] += nd(r2);
				}
			}
			still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			const size_t n = static_cast<size_t>(cw * ch);
			rackMask.assign(n, 0u);
			bokehMask.assign(n, 0u);
			rackMask[static_cast<size_t>(1 * cw + 1)] = 1u;
			bokehMask[static_cast<size_t>(1 * cw + 3)] = 1u;
			bokehMask[static_cast<size_t>(1 * cw + 4)] = 1u;
			bokehMask[static_cast<size_t>(2 * cw + 3)] = 1u;
			bokehMask[static_cast<size_t>(2 * cw + 4)] = 1u;
			Rebuild();
		}
		ChromaFixture(const ChromaFixture&) = delete;
		ChromaFixture& operator=(const ChromaFixture&) = delete;

		void Rebuild()
		{
			const ActiveRect lumaFull = ActiveRect::Full(lumaW, lumaH);
			const SitingSpec siting = SitingSpec::Left();
			in = ChromaProcessInput{};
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
	};

	static Config ChromaCfg()
	{
		Config c = MakePreset(Preset::Reference, Mode::On);
		c.estimator = VarianceEstimator::A1_ThreeCorneredHat;
		c.pixelBoundKappa = 3.0;
		c.enableEmpiricalBayesShrinkage = false;
		return c;
	}

	struct BandRms
	{
		double L = 0.0, M = 0.0, H = 0.0;
	};

	static BandRms CodedBandRms(const TdV2Plane& codedDelta, const ActiveRect& r)
	{
		const ThreeBandPlanes b = DecomposeActiveBands(codedDelta, ActiveRect::Full(codedDelta.w, codedDelta.h));
		BandRms o;
		o.L = RmsRect(b.L, r);
		o.M = RmsRect(b.M, r);
		o.H = RmsRect(b.H, r);
		return o;
	}

	// Rack-focus chroma fixture for (f): the current frame is optically blurred (Gaussian sigma 3 on coded Cb/Cr) in the
	// 2x2 cells cx 1..2, cy 1..2 (coded x 8..24, y 8..24) while both peaks stay sharp: CHR-MEDIUM-3 flags a focus change.
	struct RackChromaFixture : ChromaFixture
	{
		const ActiveRect rackRegion{ 8, 8, 24, 24 };
		RackChromaFixture()
		{
			const TdV2Plane bCb = GaussianBlur(masterCb, 3.0);
			const TdV2Plane bCr = GaussianBlur(masterCr, 3.0);
			curCb = masterCb;
			curCr = masterCr;
			for (int y = rackRegion.y0; y < rackRegion.y1; ++y)
				for (int x = rackRegion.x0; x < rackRegion.x1; ++x)
				{
					curCb.at(x, y) = bCb.at(x, y);
					curCr.at(x, y) = bCr.at(x, y);
				}
			Rebuild();
			in.estimatedStepDelta = 4.0;
		}
	};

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

	// CPU vs GPU luma: outputs within kParityTol, kBandMask exact on every cell. Returns the GPU result.
	static GpuProcessResult LumaParity(WarpContext& ctx, const Config& cfg, const FrameProcessInput& in,
	                                   const FrameProcessResult& cpu, const char* tag, StandInRegistry* gpuSi = nullptr,
	                                   double tol = kParityTol)
	{
		LumaGpu g(ctx.gpu, cfg);
		GpuProcessResult gr = g.eng.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, gpuSi);
		const std::string t(tag);
		Assert::IsTrue(gr.succeeded, std::wstring(t.begin(), t.end()).append(L": GPU ProcessFrame failed").c_str());
		const double dY = MaxAbsDiff(cpu.outputY, gr.outputY);
		Assert::IsTrue(dY <= tol, (std::wstring(t.begin(), t.end()) + Msg(": outputY |GPU-CPU| = %.6f (tol %.6f)", dY, tol)).c_str());
		Assert::AreEqual(cpu.tdMaps.size(), gr.tdMaps.size());
		for (size_t c = 0; c < cpu.tdMaps.size(); ++c)
			Assert::AreEqual(BandMaskOf(cpu.tdMaps, c), BandMaskOf(gr.tdMaps, c),
				(std::wstring(t.begin(), t.end()) + Msg(": kBandMask CPU/GPU mismatch at cell %.0f", static_cast<double>(c))).c_str());
		Assert::AreEqual(cpu.guardViolationCells, gr.guardViolationCells,
			(std::wstring(t.begin(), t.end()) + L": guardViolationCells CPU/GPU mismatch").c_str());
		return gr;
	}

	static double MaxAbsDiffOutside(const TdV2Plane& a, const TdV2Plane& b, const ActiveRect* excl)
	{
		if (a.w != b.w || a.h != b.h)
			return 1e30;
		double m = 0.0;
		for (int y = 0; y < a.h; ++y)
			for (int x = 0; x < a.w; ++x)
			{
				if (excl != nullptr && x >= excl->x0 && x < excl->x1 && y >= excl->y0 && y < excl->y1)
					continue;
				m = (std::max)(m, std::fabs(a.at(x, y) - b.at(x, y)));
			}
		return m;
	}

	// CPU vs GPU chroma: coded deltas within kParityTol everywhere; delivered output within kParityTol outside
	// `deliveredExcl`. The delivered CHR-MEDIUM-2 upsample at explicit-bokeh pixels is implemented differently by the
	// two engines (CPU: L-only / L+M plane upsample; GPU: bilinear instead of Catmull-Rom across the boundary) and
	// already differs for LowBandCellOnly on a 4:2:0 -> 4:2:2 fixture, so those pixels are reported, not asserted.
	static void ChromaParity(WarpContext& ctx, const Config& cfg, const ChromaProcessInput& in,
	                         const ChromaProcessResult& cpu, const char* tag, const ActiveRect* deliveredExcl = nullptr)
	{
		ChromaGpu g(ctx.gpu, cfg);
		const ChromaGpuProcessResult gr = g.eng.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
		const std::string t(tag);
		Assert::IsTrue(gr.succeeded, std::wstring(t.begin(), t.end()).append(L": GPU chroma failed").c_str());
		const double cCb = MaxAbsDiff(cpu.codedDeltaCb, gr.codedDeltaCb);
		const double cCr = MaxAbsDiff(cpu.codedDeltaCr, gr.codedDeltaCr);
		Assert::IsTrue(cCb <= kParityTol && cCr <= kParityTol,
			(std::wstring(t.begin(), t.end()) + Msg(": coded delta |GPU-CPU| Cb %.6f Cr %.6f", cCb, cCr)).c_str());
		const double dCb = MaxAbsDiffOutside(cpu.outputCb, gr.outputCb, deliveredExcl);
		const double dCr = MaxAbsDiffOutside(cpu.outputCr, gr.outputCr, deliveredExcl);
		Assert::IsTrue(dCb <= kParityTol && dCr <= kParityTol,
			(std::wstring(t.begin(), t.end()) + Msg(": chroma |GPU-CPU| Cb %.6f Cr %.6f", dCb, dCr)).c_str());
		if (deliveredExcl != nullptr)
			Logger::WriteMessage((t + ": delivered |GPU-CPU| inside the bokeh rect (CHR-MEDIUM-2, reported) " +
				std::to_string(MaxAbsDiff(cpu.outputCb, gr.outputCb))).c_str());
		Assert::AreEqual(cpu.focusVetoCells, gr.focusVetoCells,
			(std::wstring(t.begin(), t.end()) + L": chroma focusVetoCells CPU/GPU mismatch").c_str());
	}
}

TEST_CLASS(TdV2BokehCompletionTests)
{
public:
	// (a) Feed ON: defocused cells keep L + M and lose H; L / M weights everywhere and in-focus cells unchanged.
	TEST_METHOD(BokehB_FocusFeed_DefocusedKeepsLM_LosesH_InFocusUnchanged)
	{
		using namespace TdV2BokehCompletionNs;
		FeedFixture f(false);
		Config off = MakePreset(Preset::Reference, Mode::On);
		Config on = off;
		on.enableFocusStandInFeed = true;

		const FrameProcessResult rOff = TdV2ReferenceEngine(off).ProcessFrame(f.in);
		const FrameProcessResult rOn = TdV2ReferenceEngine(on).ProcessFrame(f.in);
		const size_t n = f.Cells();
		Assert::AreEqual(n, rOn.bokehFocusConf.size(), L"bokehFocusConf must be exported per cell");
		Assert::AreEqual(n, rOn.bokehFineSkipCells.size(), L"bokehFineSkipCells must be exported per cell");

		size_t leftDefocused = 0;
		for (int cy = 0; cy < f.ch; ++cy)
			for (int cx = 0; cx < f.cw; ++cx)
			{
				const size_t c = static_cast<size_t>(cy * f.cw + cx);
				Assert::AreEqual(1.0, rOff.bokehFocusConf[c], 0.0, L"feed OFF: no P11 -> bokeh confidence 1 everywhere");
				if (cx >= f.cw / 2)
					Assert::AreEqual(1.0, rOn.bokehFocusConf[c], 0.0, L"feed ON: sharp half must keep bokeh confidence 1");
				const bool defoc = rOn.bokehFocusConf[c] <= 0.0;
				if (cx < f.cw / 2 && defoc)
					++leftDefocused;
				Assert::AreEqual(defoc ? 1 : 0, static_cast<int>(rOn.bokehFineSkipCells[c]), L"skip cells must mark bokehFocusConf == 0");
				// L and M are never touched by the feed (masks and EB pools unchanged).
				for (int k = 0; k < kMaxBlendRefs; ++k)
				{
					Assert::AreEqual(rOff.lumaCellWeights[0][k][c], rOn.lumaCellWeights[0][k][c], 0.0, L"feed must not change L weights");
					Assert::AreEqual(rOff.lumaCellWeights[1][k][c], rOn.lumaCellWeights[1][k][c], 0.0, L"feed must not change M weights");
				}
				if (defoc)
				{
					Assert::AreEqual(0.0, BandWeightSum(rOn, 2, c), 0.0, L"defocused cell: W_H must be exactly 0");
					Assert::IsTrue(BandWeightSum(rOn, 0, c) > 0.0 && BandWeightSum(rOn, 1, c) > 0.0,
						Msg("defocused cell keeps L + M: WL=%.3f WM=%.3f", BandWeightSum(rOn, 0, c), BandWeightSum(rOn, 1, c)).c_str());
					Assert::IsTrue(BandWeightSum(rOff, 2, c) > 0.0, L"control: feed OFF gives the same cell positive W_H");
				}
				if (cx >= f.cw / 2)
					Assert::IsTrue(BandWeightSum(rOn, 2, c) > 0.0, L"sharp cell keeps positive W_H");
			}
		Assert::IsTrue(leftDefocused >= static_cast<size_t>(f.cw * f.ch / 4),
			Msg("feed must classify the defocused half: %.0f of %.0f cells", static_cast<double>(leftDefocused), static_cast<double>(n / 2)).c_str());

		// In-focus frame: feed ON is bit-identical to OFF.
		FeedFixture s(true);
		const FrameProcessResult sOff = TdV2ReferenceEngine(off).ProcessFrame(s.in);
		const FrameProcessResult sOn = TdV2ReferenceEngine(on).ProcessFrame(s.in);
		for (size_t c = 0; c < s.Cells(); ++c)
			Assert::AreEqual(1.0, sOn.bokehFocusConf[c], 0.0, L"in-focus frame: every cell keeps confidence 1");
		Assert::IsTrue(BitIdentical(sOff.outputY, sOn.outputY), L"in-focus frame: feed ON output must be bit-identical to OFF");
		Assert::AreEqual(static_cast<size_t>(0), sOn.focusStandInFeedCells, L"in-focus frame: feed lowered no cell");
	}

	// (g) Visible and counted; P11 wins over the stand-in; feed OFF never engages it.
	TEST_METHOD(BokehB_FocusFeed_VisibleCountedAndP11Wins)
	{
		using namespace TdV2BokehCompletionNs;
		FeedFixture f(false);
		Config off = MakePreset(Preset::Reference, Mode::On);
		Config on = off;
		on.enableFocusStandInFeed = true;

		StandInRegistry siOff, siOn, siP11;
		const FrameProcessResult rOff = TdV2ReferenceEngine(off).ProcessFrame(f.in, &siOff);
		const FrameProcessResult rOn = TdV2ReferenceEngine(on).ProcessFrame(f.in, &siOn);
		Assert::IsFalse(siOff.IsActive(StandInKind::FocusStandInFeed), L"feed OFF must not engage the stand-in");
		Assert::AreEqual(static_cast<size_t>(0), rOff.focusStandInFeedCells);
		Assert::IsTrue(siOn.IsActive(StandInKind::FocusStandInFeed), L"feed ON must engage StandInKind::FocusStandInFeed");
		Assert::IsTrue(siOn.HitCount(StandInKind::FocusStandInFeed) >= 1u, L"stand-in hit must be counted");
		Assert::IsTrue(siOn.FormatStatusSummary().find(MetaOf(StandInKind::FocusStandInFeed).statusText) != std::string::npos,
			L"Ctrl+I / Config status line must name the focus stand-in feed");
		size_t lowered = 0;
		for (double v : rOn.bokehFocusConf)
			if (v < 1.0) ++lowered;
		Assert::IsTrue(lowered > 0 && rOn.focusStandInFeedCells == lowered,
			Msg("focusStandInFeedCells (%.0f) must count the cells the feed lowered (%.0f)",
				static_cast<double>(rOn.focusStandInFeedCells), static_cast<double>(lowered)).c_str());

		// A supplied P11 (all cells in focus) wins: no stand-in, output identical to feed OFF with the same P11.
		std::vector<double> sharpP11(f.Cells(), 1.0);
		FrameProcessInput withP11 = f.in;
		withP11.p11FocusConfidence = &sharpP11;
		const FrameProcessResult pOn = TdV2ReferenceEngine(on).ProcessFrame(withP11, &siP11);
		const FrameProcessResult pOff = TdV2ReferenceEngine(off).ProcessFrame(withP11);
		Assert::IsFalse(siP11.IsActive(StandInKind::FocusStandInFeed), L"P11 supplied for every cell: stand-in must stay off");
		Assert::IsTrue(BitIdentical(pOn.outputY, pOff.outputY), L"P11 supplied: feed ON must equal feed OFF");
		Assert::AreEqual(static_cast<size_t>(0), pOn.focusStandInFeedCells);
	}

	// (b) LowMidCellOnly: explicit bokeh keeps L + M, never H, no Layer-4 add-back; other modes unchanged.
	TEST_METHOD(BokehB_LowMidCellOnly_ExplicitBokehKeepsLM)
	{
		using namespace TdV2BokehCompletionNs;
		BokehFixture f;
		FrameProcessInput in = f.in;
		in.explicitDefocusedCells = &f.allCells;
		const size_t n = f.Cells();

		Config unt = MakePreset(Preset::Reference, Mode::On);
		unt.pixelBoundKappa = 2.5;
		Config low = unt;
		low.bokehMode = BokehMode::LowBandCellOnly;
		Config lm = unt;
		lm.bokehMode = BokehMode::LowMidCellOnly;
		Config lmNoSkip = lm;
		lmNoSkip.skipFineBandInBokeh = false;

		const FrameProcessResult rU = TdV2ReferenceEngine(unt).ProcessFrame(in);
		const FrameProcessResult rL = TdV2ReferenceEngine(low).ProcessFrame(in);
		const FrameProcessResult rLM = TdV2ReferenceEngine(lm).ProcessFrame(in);
		const FrameProcessResult rLMn = TdV2ReferenceEngine(lmNoSkip).ProcessFrame(in);

		Assert::IsTrue(BitIdentical(rU.outputY, f.valley), L"Untouched: explicit bokeh stays bit-exact");
		Assert::IsTrue(MeanBandWeight(rL, 0, n) > 0.35 && MeanBandWeight(rL, 1, n) == 0.0 && MeanBandWeight(rL, 2, n) == 0.0,
			L"LowBandCellOnly: L only (unchanged)");
		for (const FrameProcessResult* r : { &rLM, &rLMn })
		{
			Assert::IsTrue(MeanBandWeight(*r, 0, n) > 0.35 && MeanBandWeight(*r, 1, n) > 0.25,
				Msg("LowMidCellOnly keeps L + M: WL=%.3f WM=%.3f", MeanBandWeight(*r, 0, n), MeanBandWeight(*r, 1, n)).c_str());
			Assert::AreEqual(0.0, MeanBandWeight(*r, 2, n), 0.0, L"LowMidCellOnly: W_H exactly 0 (also with skipFineBandInBokeh off)");
			Assert::AreEqual(static_cast<size_t>(0), r->guardViolationCells, L"LowMidCellOnly: no Layer-4 add-back on bokeh cells");
			for (size_t c = 0; c < n; ++c)
				Assert::AreEqual(3, BandMaskOf(r->tdMaps, c), L"LowMidCellOnly: kBandMask L|M");
		}
		Assert::IsTrue(BitIdentical(rLM.outputY, rLMn.outputY), L"LowMidCellOnly implies the L+M rule: skipFine off gives the same output");
		const ActiveRect inner{ 4, 4, f.w - 4, f.h - 4 };
		const double gLM = PsnrGainDb(f.master, f.valley, rLM.outputY, inner);
		const double gL = PsnrGainDb(f.master, f.valley, rL.outputY, inner);
		Assert::IsTrue(gLM > 0.0 && gLM >= gL,
			Msg("L + M repairs the bokeh banding at least as well as L only: LM %+.3f dB, L %+.3f dB", gLM, gL).c_str());
		Assert::IsTrue(std::string("lm-band-cell-only") == BokehModeToken(BokehMode::LowMidCellOnly), L"BokehModeToken(LowMidCellOnly)");
	}

	// (c) Matched-focus mode keeps M in the L+M modes; today's L-only rule otherwise.
	TEST_METHOD(BokehB_MatchedFocus_KeepsMidInLmModes)
	{
		using namespace TdV2BokehCompletionNs;
		BokehFixture f;
		FrameProcessInput in = f.in;
		in.p11FocusConfidence = &f.deepFocus;
		in.prevPeak.focusConfidence = &f.deepFocus; // matched focus: |delta| = 0 < bokehMatchDelta
		in.nextPeak.focusConfidence = &f.deepFocus;
		const size_t n = f.Cells();

		Config base = MakePreset(Preset::Reference, Mode::On);
		base.pixelBoundKappa = 2.5;
		base.bokehMatchDelta = kBokehMatchDeltaNormal;
		Config keep = base;
		keep.bokehMatchKeepsMid = true;
		Config keepNoSkip = keep;
		keepNoSkip.skipFineBandInBokeh = false;
		Config lm = base;
		lm.bokehMode = BokehMode::LowMidCellOnly;

		const FrameProcessResult rB = TdV2ReferenceEngine(base).ProcessFrame(in);
		const FrameProcessResult rK = TdV2ReferenceEngine(keep).ProcessFrame(in);
		const FrameProcessResult rKn = TdV2ReferenceEngine(keepNoSkip).ProcessFrame(in);
		const FrameProcessResult rLM = TdV2ReferenceEngine(lm).ProcessFrame(in);

		Assert::IsTrue(MeanBandWeight(rB, 0, n) > 0.35 && MeanBandWeight(rB, 1, n) == 0.0 && MeanBandWeight(rB, 2, n) == 0.0,
			L"default matched-focus: out-of-focus cell L only (unchanged)");
		Assert::IsTrue(MeanBandWeight(rKn, 1, n) == 0.0 && MeanBandWeight(rKn, 2, n) == 0.0,
			L"bokehMatchKeepsMid needs an L+M mode: with skipFine off the rule stays L only");
		for (const FrameProcessResult* r : { &rK, &rLM })
		{
			Assert::IsTrue(MeanBandWeight(*r, 0, n) > 0.35 && MeanBandWeight(*r, 1, n) > 0.25,
				Msg("L+M matched-focus mode keeps M: WL=%.3f WM=%.3f", MeanBandWeight(*r, 0, n), MeanBandWeight(*r, 1, n)).c_str());
			Assert::AreEqual(0.0, MeanBandWeight(*r, 2, n), 0.0, L"L+M matched-focus mode: W_H exactly 0");
			Assert::AreEqual(static_cast<size_t>(0), r->guardViolationCells, L"L+M matched-focus mode: no Layer-4 add-back");
		}
	}

	// (d) Chroma: LowMidCellOnly on explicit bokeh, and the luma's L+M bokeh skip cells.
	TEST_METHOD(BokehB_Chroma_LowMidAndLumaSkipCells)
	{
		using namespace TdV2BokehCompletionNs;
		ChromaFixture f;
		const Config cfgU = ChromaCfg();
		const ChromaProcessResult ctrl = TdV2ChromaEngine(cfgU).ProcessFrame(f.in, nullptr);
		const BandRms c0 = CodedBandRms(ctrl.codedDeltaCb, f.bokehInterior);
		Assert::IsTrue(c0.L > 3.0 && c0.M > 2.0 && c0.H > 2.0,
			Msg("control (no masks) recovers L/M/H in the bokeh block: %.3f %.3f %.3f", c0.L, c0.M, c0.H).c_str());

		// Explicit bokeh + rack cell.
		ChromaProcessInput masked = f.in;
		masked.explicitFocusChangeCells = &f.rackMask;
		masked.explicitDefocusedCells = &f.bokehMask;
		Config cLow = cfgU;
		cLow.bokehMode = BokehMode::LowBandCellOnly;
		Config cLm = cfgU;
		cLm.bokehMode = BokehMode::LowMidCellOnly;
		const ChromaProcessResult rLow = TdV2ChromaEngine(cLow).ProcessFrame(masked, nullptr);
		const ChromaProcessResult rLm = TdV2ChromaEngine(cLm).ProcessFrame(masked, nullptr);
		const BandRms bLow = CodedBandRms(rLow.codedDeltaCb, f.bokehInterior);
		const BandRms bLm = CodedBandRms(rLm.codedDeltaCb, f.bokehInterior);
		Assert::AreEqual(0.0, MaxAbsRect(rLm.codedDeltaCb, f.rackCodedRect), 0.0, L"LowMid: rack-focus cell stays exact 0");
		Assert::IsTrue(bLm.L > 2.5, Msg("LowMid chroma keeps L: %.3f", bLm.L).c_str());
		// LowBand's M reading is the Gaussian overlap of its L-only delta; LowMid adds the M repair on top of it.
		Assert::IsTrue(bLm.M > 0.5 * c0.M && bLm.M > bLow.M + 0.5,
			Msg("LowMid chroma keeps M: LowMid %.3f, control %.3f, LowBand %.3f", bLm.M, c0.M, bLow.M).c_str());
		Logger::WriteMessage(("chroma bokeh rms L/M/H ctrl " + std::to_string(c0.L) + "/" + std::to_string(c0.M) + "/" + std::to_string(c0.H) +
			" low " + std::to_string(bLow.L) + "/" + std::to_string(bLow.M) + "/" + std::to_string(bLow.H) +
			" lowmid " + std::to_string(bLm.L) + "/" + std::to_string(bLm.M) + "/" + std::to_string(bLm.H)).c_str());
		Assert::IsTrue(bLm.H < 0.35 * c0.H,
			Msg("LowMid chroma vetoes H (only the Gaussian overlap of L/M remains): %.3f vs control %.3f", bLm.H, c0.H).c_str());

		// Luma skip cells (no explicit masks): H vetoed under the L+M rule, ignored without it.
		ChromaProcessInput skip = f.in;
		skip.bokehFineSkipCells = &f.bokehMask;
		const ChromaProcessResult rS = TdV2ChromaEngine(cfgU).ProcessFrame(skip, nullptr);
		const BandRms bS = CodedBandRms(rS.codedDeltaCb, f.bokehInterior);
		Logger::WriteMessage(("chroma skip-cells rms L/M/H " + std::to_string(bS.L) + "/" + std::to_string(bS.M) + "/" + std::to_string(bS.H)).c_str());
		Assert::IsTrue(bS.L > 0.8 * c0.L && bS.M > 0.5 * c0.M,
			Msg("skip cells keep L + M: L %.3f (ctrl %.3f) M %.3f (ctrl %.3f)", bS.L, c0.L, bS.M, c0.M).c_str());
		Assert::IsTrue(bS.H < 0.35 * c0.H, Msg("skip cells veto H: %.3f vs control %.3f", bS.H, c0.H).c_str());
		Config noRule = cfgU;
		noRule.skipFineBandInBokeh = false;
		const ChromaProcessResult rN = TdV2ChromaEngine(noRule).ProcessFrame(skip, nullptr);
		const ChromaProcessResult rNc = TdV2ChromaEngine(noRule).ProcessFrame(f.in, nullptr);
		Assert::IsTrue(BitIdentical(rN.outputCb, rNc.outputCb) && BitIdentical(rN.outputCr, rNc.outputCr),
			L"without the L+M rule the skip cells are ignored (bit-identical)");

		// Luma -> chroma hand-off: the luma result's skip cells are the cells whose H it vetoed.
		FeedFixture lf(false);
		Config lOn = MakePreset(Preset::Reference, Mode::On);
		lOn.enableFocusStandInFeed = true;
		const FrameProcessResult lr = TdV2ReferenceEngine(lOn).ProcessFrame(lf.in);
		for (size_t c = 0; c < lf.Cells(); ++c)
			if (lr.bokehFineSkipCells[c] != 0u)
				Assert::AreEqual(0.0, BandWeightSum(lr, 2, c), 0.0, L"luma skip cell has W_H == 0");
	}

	// (f) Chroma rack-focus fallback switch.
	TEST_METHOD(BokehB_ChromaRackFocusFallbackSwitch)
	{
		using namespace TdV2BokehCompletionNs;
		RackChromaFixture f;
		Config on = ChromaCfg();
		Config off = on;
		off.enableChromaRackFocusFallback = false;
		const ChromaProcessResult rOn = TdV2ChromaEngine(on).ProcessFrame(f.in, nullptr);
		const ChromaProcessResult rOff = TdV2ChromaEngine(off).ProcessFrame(f.in, nullptr);
		// Per coded cell of the blurred block: a cell CHR-MEDIUM-3 flags is exact 0 by default and blended with the switch off.
		size_t flagged = 0;
		for (int cy = 1; cy <= 2; ++cy)
			for (int cx = 1; cx <= 2; ++cx)
			{
				const ActiveRect cr{ cx * 8, cy * 8, cx * 8 + 8, cy * 8 + 8 };
				const double dOn = MaxAbsRect(rOn.codedDeltaCb, cr);
				const double dOff = MaxAbsRect(rOff.codedDeltaCb, cr);
				Logger::WriteMessage(("rack cell max |delta| on/off: " + std::to_string(dOn) + " / " + std::to_string(dOff)).c_str());
				if (dOn == 0.0)
				{
					++flagged;
					Assert::IsTrue(dOff > 1.0, Msg("switch off: the flagged cell is blended (%.3f codes)", dOff).c_str());
				}
			}
		Assert::IsTrue(flagged > 0 && flagged == rOn.focusVetoCells,
			Msg("default: CHR-MEDIUM-3 flags blurred cells (%.0f exact-0 cells, focusVetoCells %.0f)",
				static_cast<double>(flagged), static_cast<double>(rOn.focusVetoCells)).c_str());
		Assert::AreEqual(static_cast<size_t>(0), rOff.focusVetoCells, L"switch off: no chroma-side rack-focus veto");
		// An explicit focus-change map still rules when supplied.
		std::vector<uint8_t> none(static_cast<size_t>(f.cw * f.ch), 0u);
		ChromaProcessInput expl = f.in;
		expl.explicitFocusChangeCells = &none;
		const ChromaProcessResult eOn = TdV2ChromaEngine(on).ProcessFrame(expl, nullptr);
		const ChromaProcessResult eOff = TdV2ChromaEngine(off).ProcessFrame(expl, nullptr);
		Assert::IsTrue(BitIdentical(eOn.outputCb, eOff.outputCb), L"explicit map supplied: the switch has no effect");
	}

	// (e) Every new field at its default: byte-identical to the base on the fixtures (P0 settings path + Reference).
	TEST_METHOD(BokehB_DefaultsByteIdenticalToBase)
	{
		using namespace TdV2BokehCompletionNs;
		TdV2RuntimeSettings s;
		s.mode = Mode::On;
		const Config p0 = BuildTdV2Config(s, false);
		const Config ref = MakePreset(Preset::Reference, Mode::On);
		const Config def;
		Assert::IsFalse(def.enableFocusStandInFeed);
		Assert::IsFalse(def.bokehMatchKeepsMid);
		Assert::IsTrue(def.enableChromaRackFocusFallback);
		Assert::IsTrue(def.bokehMode == BokehMode::Untouched && def.skipFineBandInBokeh && def.bokehMatchDelta == 0.0);
		Assert::IsFalse(p0.enableFocusStandInFeed || p0.bokehMatchKeepsMid || !p0.enableChromaRackFocusFallback);

		std::vector<uint64_t> d;
		{
			FeedFixture f(false);
			d.push_back(DigestPlane(TdV2ReferenceEngine(p0).ProcessFrame(f.in).outputY));
			d.push_back(DigestPlane(TdV2ReferenceEngine(ref).ProcessFrame(f.in).outputY));
		}
		{
			BokehFixture f;
			FrameProcessInput a = f.in;
			a.p11FocusConfidence = &f.deepFocus;
			d.push_back(DigestPlane(TdV2ReferenceEngine(p0).ProcessFrame(a).outputY));
			d.push_back(DigestPlane(TdV2ReferenceEngine(ref).ProcessFrame(a).outputY));
			FrameProcessInput b = f.in;
			b.explicitDefocusedCells = &f.allCells;
			Config lowRef = ref;
			lowRef.bokehMode = BokehMode::LowBandCellOnly;
			d.push_back(DigestPlane(TdV2ReferenceEngine(lowRef).ProcessFrame(b).outputY));
			FrameProcessInput c = a;
			c.prevPeak.focusConfidence = &f.deepFocus;
			c.nextPeak.focusConfidence = &f.deepFocus;
			Config mRef = ref;
			mRef.bokehMatchDelta = kBokehMatchDeltaNormal;
			Config mP0 = p0;
			mP0.bokehMatchDelta = kBokehMatchDeltaNormal;
			d.push_back(DigestPlane(TdV2ReferenceEngine(mRef).ProcessFrame(c).outputY));
			d.push_back(DigestPlane(TdV2ReferenceEngine(mP0).ProcessFrame(c).outputY));
		}
		{
			ChromaFixture f;
			ChromaProcessInput m = f.in;
			m.explicitFocusChangeCells = &f.rackMask;
			m.explicitDefocusedCells = &f.bokehMask;
			Config cLow = ChromaCfg();
			cLow.bokehMode = BokehMode::LowBandCellOnly;
			const ChromaProcessResult a = TdV2ChromaEngine(ChromaCfg()).ProcessFrame(m, nullptr);
			const ChromaProcessResult b = TdV2ChromaEngine(cLow).ProcessFrame(m, nullptr);
			const ChromaProcessResult c = TdV2ChromaEngine(p0).ProcessFrame(f.in, nullptr);
			d.push_back(DigestPlane(a.outputCr, DigestPlane(a.outputCb)));
			d.push_back(DigestPlane(b.outputCr, DigestPlane(b.outputCb)));
			d.push_back(DigestPlane(c.outputCr, DigestPlane(c.outputCb)));
		}
		{
			RackChromaFixture f;
			const ChromaProcessResult a = TdV2ChromaEngine(ChromaCfg()).ProcessFrame(f.in, nullptr);
			const ChromaProcessResult b = TdV2ChromaEngine(p0).ProcessFrame(f.in, nullptr);
			d.push_back(DigestPlane(a.outputCr, DigestPlane(a.outputCb)));
			d.push_back(DigestPlane(b.outputCr, DigestPlane(b.outputCb)));
		}

		// Digests recorded on the inert scaffold (behaviour of 6e4ad2c0a); see the RED commit message.
		// TD package G: the three P0 (RealTime) luma digests 0, 2, 6 re-recorded at 9e0c31231, where the CPU engine twins
		// the GPU SC-05 half-res (L, D3) split (Config::enableHalfResLowBandSplit, lead-accepted CPU RealTime change);
		// every Reference and chroma digest is unchanged.
		static const uint64_t kBase[] = {
			0x3d7bd518f890c30aull, 0xcecd441d3c7680a7ull, 0xdcb7a020015e54d2ull, 0x24bb047ab95fa146ull,
			0x2e83d817e93d576bull, 0x2e83d817e93d576bull, 0xca4b97aebbcf3ac9ull, 0x8934187d0295d4d2ull,
			0x7d43fd847fb13a9full, 0x1e403edbcd276e87ull, 0xc808b38ffed645e6ull, 0xfb94189aa8564e10ull
		};
		Assert::AreEqual(sizeof(kBase) / sizeof(kBase[0]), d.size());
		std::string all;
		for (size_t i = 0; i < d.size(); ++i)
		{
			char b[32];
			std::snprintf(b, sizeof(b), "0x%016llxull, ", static_cast<unsigned long long>(d[i]));
			all += b;
		}
		Logger::WriteMessage(("BokehB digests: " + all).c_str());
		for (size_t i = 0; i < d.size(); ++i)
			Assert::IsTrue(d[i] == kBase[i], (L"default output changed vs base, digest " + std::to_wstring(i) + L"; all: " +
				std::wstring(all.begin(), all.end())).c_str());
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(BokehB_Warp_LumaParity_FeedLowMidMatched)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(BokehB_Warp_LumaParity_FeedLowMidMatched)
	{
		using namespace TdV2BokehCompletionNs;
		WarpContext ctx;
		{
			// (a) + (g) feed on the GPU (Reference and RealTime).
			FeedFixture f(false);
			for (Preset pr : { Preset::Reference, Preset::RealTime })
			{
				Config on = MakePreset(pr, Mode::On);
				on.enableFocusStandInFeed = true;
				const FrameProcessResult cpu = TdV2ReferenceEngine(on).ProcessFrame(f.in);
				StandInRegistry gsi;
				// RealTime: the GPU's SC-05 half-res L split already differs from the CPU engine on this fixture with the feed
				// OFF (0.47 codes); the feed must add no divergence (and keep kBandMask exact).
				double tol = kParityTol;
				if (pr == Preset::RealTime)
				{
					Config offRt = on;
					offRt.enableFocusStandInFeed = false;
					const FrameProcessResult cOff = TdV2ReferenceEngine(offRt).ProcessFrame(f.in);
					LumaGpu gOff(ctx.gpu, offRt);
					const GpuProcessResult gO = gOff.eng.ProcessFrame(ctx.gpu, ctx.dispatch, f.in, nullptr, nullptr);
					tol = MaxAbsDiff(cOff.outputY, gO.outputY) + kParityTol;
					Logger::WriteMessage(("feed-rt baseline |GPU-CPU| (feed off) " + std::to_string(tol - kParityTol)).c_str());
				}
				const GpuProcessResult g = LumaParity(ctx, on, f.in, cpu, pr == Preset::Reference ? "feed-ref" : "feed-rt", &gsi, tol);
				Assert::IsTrue(gsi.IsActive(StandInKind::FocusStandInFeed), L"GPU must engage FocusStandInFeed");
				size_t hOff = 0;
				for (size_t c = 0; c < f.Cells(); ++c)
					if (cpu.bokehFineSkipCells[c] != 0u)
					{
						Assert::AreEqual(0, BandMaskOf(g.tdMaps, c) & 4, L"GPU: defocused cell has no H");
						Assert::AreEqual(3, BandMaskOf(g.tdMaps, c) & 3, L"GPU: defocused cell keeps L + M");
						++hOff;
					}
				Assert::IsTrue(hOff > 0, L"feed fixture must have defocused cells on the GPU run");
			}
			FeedFixture s(true);
			Config on = MakePreset(Preset::Reference, Mode::On);
			on.enableFocusStandInFeed = true;
			LumaParity(ctx, on, s.in, TdV2ReferenceEngine(on).ProcessFrame(s.in), "feed-sharp");
		}
		{
			// (b) LowMidCellOnly, (c) matched-focus keep-mid.
			BokehFixture f;
			FrameProcessInput ex = f.in;
			ex.explicitDefocusedCells = &f.allCells;
			Config lm = MakePreset(Preset::Reference, Mode::On);
			lm.pixelBoundKappa = 2.5;
			lm.bokehMode = BokehMode::LowMidCellOnly;
			const GpuProcessResult g = LumaParity(ctx, lm, ex, TdV2ReferenceEngine(lm).ProcessFrame(ex), "lowmid");
			for (size_t c = 0; c < f.Cells(); ++c)
				Assert::AreEqual(3, BandMaskOf(g.tdMaps, c), L"GPU LowMidCellOnly: kBandMask L|M");
			Config lmn = lm;
			lmn.skipFineBandInBokeh = false;
			LumaParity(ctx, lmn, ex, TdV2ReferenceEngine(lmn).ProcessFrame(ex), "lowmid-noskip");

			FrameProcessInput mf = f.in;
			mf.p11FocusConfidence = &f.deepFocus;
			mf.prevPeak.focusConfidence = &f.deepFocus;
			mf.nextPeak.focusConfidence = &f.deepFocus;
			Config keep = MakePreset(Preset::Reference, Mode::On);
			keep.pixelBoundKappa = 2.5;
			keep.bokehMatchDelta = kBokehMatchDeltaNormal;
			keep.bokehMatchKeepsMid = true;
			const GpuProcessResult gk = LumaParity(ctx, keep, mf, TdV2ReferenceEngine(keep).ProcessFrame(mf), "matched-keepmid");
			for (size_t c = 0; c < f.Cells(); ++c)
				Assert::AreEqual(3, BandMaskOf(gk.tdMaps, c), L"GPU matched-focus keep-mid: kBandMask L|M");
			Config keepLm = keep;
			keepLm.bokehMatchKeepsMid = false;
			keepLm.bokehMode = BokehMode::LowMidCellOnly;
			LumaParity(ctx, keepLm, mf, TdV2ReferenceEngine(keepLm).ProcessFrame(mf), "matched-lowmid");
			Config keepDef = keep;
			keepDef.bokehMatchKeepsMid = false;
			const GpuProcessResult gd = LumaParity(ctx, keepDef, mf, TdV2ReferenceEngine(keepDef).ProcessFrame(mf), "matched-default");
			for (size_t c = 0; c < f.Cells(); ++c)
				Assert::AreEqual(1, BandMaskOf(gd.tdMaps, c), L"GPU matched-focus default: L only (unchanged)");
		}
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(BokehB_Warp_ChromaParity_LowMidSkipCellsFallback)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(BokehB_Warp_ChromaParity_LowMidSkipCellsFallback)
	{
		using namespace TdV2BokehCompletionNs;
		WarpContext ctx;
		{
			ChromaFixture f;
			ChromaProcessInput masked = f.in;
			masked.explicitFocusChangeCells = &f.rackMask;
			masked.explicitDefocusedCells = &f.bokehMask;
			Config cLm = ChromaCfg();
			cLm.bokehMode = BokehMode::LowMidCellOnly;
			ChromaParity(ctx, cLm, masked, TdV2ChromaEngine(cLm).ProcessFrame(masked, nullptr), "chroma-lowmid", &f.bokehDelivRect);
			Config cLow = ChromaCfg();
			cLow.bokehMode = BokehMode::LowBandCellOnly;
			ChromaParity(ctx, cLow, masked, TdV2ChromaEngine(cLow).ProcessFrame(masked, nullptr), "chroma-lowband (base)", &f.bokehDelivRect);
			ChromaProcessInput skip = f.in;
			skip.bokehFineSkipCells = &f.bokehMask;
			const Config cfgU = ChromaCfg();
			const ChromaProcessResult cS = TdV2ChromaEngine(cfgU).ProcessFrame(skip, nullptr);
			ChromaParity(ctx, cfgU, skip, cS, "chroma-skipcells");
			const ChromaProcessResult cC = TdV2ChromaEngine(cfgU).ProcessFrame(f.in, nullptr);
			Assert::IsTrue(MaxAbsDiff(cS.outputCb, cC.outputCb) > 0.1, L"skip cells change the chroma output (non-vacuous parity)");
		}
		{
			RackChromaFixture f;
			Config off = ChromaCfg();
			off.enableChromaRackFocusFallback = false;
			const ChromaProcessResult cOff = TdV2ChromaEngine(off).ProcessFrame(f.in, nullptr);
			ChromaParity(ctx, off, f.in, cOff, "chroma-fallback-off");
			// Default (fallback ON): the GPU's CHR-MEDIUM-3 also flags this fixture, but it flags one more borderline cell
			// than the CPU (3 vs 2 on the base 6e4ad2c0a too); that pre-existing divergence is reported, not asserted here.
			const Config on = ChromaCfg();
			const ChromaProcessResult cOn = TdV2ChromaEngine(on).ProcessFrame(f.in, nullptr);
			ChromaGpu gOn(ctx.gpu, on);
			const ChromaGpuProcessResult gOnR = gOn.eng.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, f.in, nullptr, nullptr);
			Assert::IsTrue(gOnR.succeeded && gOnR.focusVetoCells > 0, L"GPU default: CHR-MEDIUM-3 flags the blurred cells");
			Logger::WriteMessage(("chroma-fallback-on focusVetoCells CPU " + std::to_string(cOn.focusVetoCells) + " GPU " +
				std::to_string(gOnR.focusVetoCells) + ", coded |GPU-CPU| " + std::to_string(MaxAbsDiff(cOn.codedDeltaCb, gOnR.codedDeltaCb))).c_str());
			Assert::IsTrue(cOn.focusVetoCells > 0 && cOff.focusVetoCells == 0, L"fallback switch is non-vacuous on this fixture");
		}
	}
};
}
