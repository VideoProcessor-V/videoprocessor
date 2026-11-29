// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 package G: CPU / GPU parity of three mechanisms that differed between the engines (WARP).
//   (a) SC-05 RealTime luma band split: Config::enableHalfResLowBandSplit is read by BOTH engines. CPU and GPU agree within
//       the 1e-3-code twin tolerance with the field on (CPU twins the GPU half-res (L, D3) split) and off (GPU full-res
//       bands in RealTime), on package B's focus-feed fixture and a moving letterbox pan with an odd active rect.
//   (b) Chroma CHR-MEDIUM-2: the delivered delta at explicit-bokeh pixels is the sited upsample of the coded low-only
//       delta (the CPU definition) on the GPU too: LowBandCellOnly and LowMidCellOnly, 4:2:0 -> 4:2:2 and 4:2:0 -> 4:4:4.
//   (c) Chroma CHR-MEDIUM-3 rack-focus fallback: identical flagged-cell masks on CPU and GPU (rack fixture; a static
//       scene flags none): with chromaFocusChangeSource Own via the GPU D3 twin of the CPU E3 (cell mean of
//       D3^2), and with FollowLuma via the luma-to-chroma handoff (both chroma masks equal the luma focus-change mask).
//   (d) Reference CPU output and both GPU presets at their preset values are byte-identical to the base 169665880
//       (digests quantised to 1e-6 codes, taken on the inert scaffold).
//   (e) The ShortcutLedger SC-05 entry names the field and says both engines honour it.
// Synthetic fixtures only; every positive claim has a same-input negative control.
// TD package G2 (ParityG2_*): siting-aware chroma rack-focus cells (coded 4:2:0 L / C, 4:2:2, 4:4:4); delivered bokeh parity
// for identity, RGB and coded 4:2:2; the zero-copy luma -> chroma focus hand-off (texture, no readback); "no map" guards;
// Config::chromaFocusChangeSource (Own / LumaOrChroma / FollowLuma) on colour-only, luma-only and joint fixtures; lean reuse
// parity; the SC-05 field-off band-memo bypass.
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
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2CpuGpuParityNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;
	constexpr double kParityTol = 1e-3; // TD v2 CPU/GPU twin tolerance (1e-3 of a 10-bit code, plan s3.2 TD-S5)

	static std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	static std::wstring Msg(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0, double d = 0.0)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c, d);
		return W(buf);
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

	static double MaxAbsDiffRect(const TdV2Plane& a, const TdV2Plane& b, const ActiveRect& r)
	{
		if (a.w != b.w || a.h != b.h)
			return 1e30;
		double m = 0.0;
		for (int y = r.y0; y < r.y1; ++y)
			for (int x = r.x0; x < r.x1; ++x)
				m = (std::max)(m, std::fabs(a.at(x, y) - b.at(x, y)));
		return m;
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

	static int BandMaskOf(const std::vector<TdMapsView::Block>& maps, size_t cell)
	{
		return cell < maps.size() ? (static_cast<int>(std::lround(maps[cell].f[TdMapsView::kBandMask])) & 7) : -1;
	}

	// Digest quantised to 1e-6 codes (a last-bit floating difference between compilers does not flip it).
	static uint64_t DigestPlane(const TdV2Plane& p, uint64_t h = 1469598103934665603ull)
	{
		auto mix = [&](uint64_t v) { for (int i = 0; i < 8; ++i) { h ^= (v >> (8 * i)) & 0xffu; h *= 1099511628211ull; } };
		mix(static_cast<uint64_t>(p.w));
		mix(static_cast<uint64_t>(p.h));
		for (double v : p.v)
			mix(static_cast<uint64_t>(std::llround(v * 1e6)));
		return h;
	}

	// ---- Luma fixture 1 (package B feed fixture): left half optically defocused, right half sharp, still motion ----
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

	struct FeedFixture
	{
		int w = 128, h = 64, cw = 8, ch = 4;
		TdV2Plane scene, prev, next, valley;
		CellMotionField still;
		FrameProcessInput in;

		FeedFixture()
		{
			const TdV2Plane sharp = SharpCheckerScene(w, h);
			const TdV2Plane blurred = GaussianBlur(sharp, 3.5);
			scene = sharp;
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
	};

	// ---- Luma fixture 2: camera pan (1.5, 0.5) px/frame, distinct noisy refs, letterbox bars, ODD active-rect edges ----
	static double PanSceneSample(double x, double y)
	{
		const double base = 460.0 + 85.0 * std::sin(2.0 * kPi * x / 67.0 + 0.3) * std::cos(2.0 * kPi * y / 59.0 - 0.2);
		const double mid = 24.0 * std::sin(2.0 * kPi * (x / 11.0 + y / 15.0) + 0.7);
		const double fine = 9.0 * std::cos(2.0 * kPi * (x / 3.1 - y / 3.7) + 1.1);
		return base + mid + fine;
	}

	struct PanFixture
	{
		int w = 96, h = 64, cw = 6, ch = 4;
		ActiveRect active{ 1, 5, 95, 59 };
		TdV2Plane cur, prev, next;
		CellMotionField prevMf, nextMf;
		FrameProcessInput in;

		PanFixture()
		{
			auto render = [&](double sx, double sy, double sigma, uint32_t seed, double top, double bot)
			{
				TdV2Plane p(w, h, 0.0);
				std::mt19937 rng(seed);
				std::normal_distribution<double> nd(0.0, sigma);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						if (y < active.y0) { p.at(x, y) = top; continue; }
						if (y >= active.y1) { p.at(x, y) = bot; continue; }
						p.at(x, y) = PanSceneSample(x - sx, y - sy) + nd(rng);
					}
				return p;
			};
			cur = render(1.5, 0.5, 8.0, 7051u, 64.0, 72.0);
			prev = render(0.0, 0.0, 1.5, 7052u, 130.0, 145.0);
			next = render(3.0, 1.0, 1.5, 7053u, 135.0, 150.0);
			prevMf = CellMotionField::Uniform(cw, ch, -1.5, -0.5, -1.5, -0.5, RegionMotionClass::Camera);
			nextMf = CellMotionField::Uniform(cw, ch, +1.5, +0.5, +1.5, +0.5, RegionMotionClass::Camera);
			in.seq = 705;
			in.receivedY = cur;
			in.hasCleanSplit = true;
			in.cleanY = cur;
			in.activeRect = active;
			in.prevPeak.cleanPlane = &prev;
			in.prevPeak.motion = &prevMf;
			in.nextPeak.cleanPlane = &next;
			in.nextPeak.motion = &nextMf;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 24.0;
			in.deadZonePhi = kDeadZonePhiInter;
			in.zeroCoeffFraction = 0.35;
		}
		PanFixture(const PanFixture&) = delete;
		PanFixture& operator=(const PanFixture&) = delete;
	};

	// ---- Chroma fixture (package B / TdV2MinorsTests Low3 scene): 128x64 luma, coded 4:2:0 64x32 ----
	struct ChromaFixture
	{
		int lumaW = 128, lumaH = 64, cw = 8, ch = 4, cW = 64, cH = 32;
		TdV2Plane masterCb, masterCr, curCb, curCr, prevCb, prevCr, nextCb, nextCr;
		CellMotionField still;
		std::vector<uint8_t> bokehMask, noFocusChange;
		DeliveredChromaFormat deliv = DeliveredChromaFormat::Yuv422;
		ChromaProcessInput in;

		explicit ChromaFixture(DeliveredChromaFormat d = DeliveredChromaFormat::Yuv422) : deliv(d)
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
			bokehMask.assign(n, 0u);
			noFocusChange.assign(n, 0u);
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
			in.deliveredFormat = deliv;
			in.siting = siting;
			in.activeRect = lumaFull;
			in.receivedCb = UpsampleDeltaToDelivered(curCb, lumaW, lumaH, ChromaSubsampling::Yuv420, deliv, siting, lumaFull, nullptr);
			in.receivedCr = UpsampleDeltaToDelivered(curCr, lumaW, lumaH, ChromaSubsampling::Yuv420, deliv, siting, lumaFull, nullptr);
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

		// Delivered-grid rect of the bokeh cells cx 3..4, cy 1..2 (luma x 48..80, y 16..48).
		ActiveRect BokehDeliveredRect() const
		{
			const int sx = DeliveredSubsampleX(deliv);
			const int sy = DeliveredSubsampleY(deliv);
			return ActiveRect{ 48 / sx, 16 / sy, 80 / sx, 48 / sy };
		}
	};

	// Rack-focus chroma fixture: the current frame is optically blurred (sigma 3 on coded Cb/Cr) in the 2x2 cells
	// cx 1..2, cy 1..2 while both peaks stay sharp. `staticScene` = no blur (negative control: nothing is flagged).
	struct RackChromaFixture : ChromaFixture
	{
		RackChromaFixture(bool staticScene)
		{
			curCb = masterCb;
			curCr = masterCr;
			if (!staticScene)
			{
				const TdV2Plane bCb = GaussianBlur(masterCb, 3.0);
				const TdV2Plane bCr = GaussianBlur(masterCr, 3.0);
				for (int y = 8; y < 24; ++y)
					for (int x = 8; x < 24; ++x)
					{
						curCb.at(x, y) = bCb.at(x, y);
						curCr.at(x, y) = bCr.at(x, y);
					}
			}
			Rebuild();
			in.estimatedStepDelta = 4.0;
		}
	};

	// Luma rack-focus fixture on the chroma fixture's 128x64 grid: the current frame is optically blurred (sigma 3) in the
	// luma cells cx 1..2, cy 1..2 (luma x, y 16..48) while both peaks stay sharp.
	struct LumaRackFixture
	{
		int w = 128, h = 64, cw = 8, ch = 4;
		TdV2Plane cur, prev, next;
		CellMotionField still;
		FrameProcessInput in;
		LumaRackFixture()
		{
			const TdV2Plane sharp = SharpCheckerScene(w, h);
			const TdV2Plane blurred = GaussianBlur(sharp, 3.0);
			cur = sharp;
			for (int y = 16; y < 48; ++y)
				for (int x = 16; x < 48; ++x)
					cur.at(x, y) = blurred.at(x, y);
			cur = AddUniformNoise(cur, 1.0, 9101u);
			prev = AddUniformNoise(sharp, 1.0, 9102u);
			next = AddUniformNoise(sharp, 1.0, 9103u);
			still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			in.seq = 1u;
			in.receivedY = cur;
			in.hasCleanSplit = true;
			in.cleanY = cur;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 4.0;
			in.prevPeak.cleanPlane = &prev;
			in.prevPeak.motion = &still;
			in.nextPeak.cleanPlane = &next;
			in.nextPeak.motion = &still;
		}
		LumaRackFixture(const LumaRackFixture&) = delete;
		LumaRackFixture& operator=(const LumaRackFixture&) = delete;
	};

	static std::vector<int> ToIntMask(const std::vector<uint8_t>& m)
	{
		std::vector<int> o(m.size(), 0);
		for (size_t i = 0; i < m.size(); ++i) o[i] = m[i] != 0u ? 1 : 0;
		return o;
	}

	static Config ChromaCfg()
	{
		Config c = MakePreset(Preset::Reference, Mode::On);
		c.estimator = VarianceEstimator::A1_ThreeCorneredHat;
		c.pixelBoundKappa = 3.0;
		c.enableEmpiricalBayesShrinkage = false;
		return c;
	}

	// Cells whose coded Cb and Cr deltas are exactly zero everywhere (a rack-focus veto zeroes every band of the cell).
	static std::vector<int> ZeroDeltaCells(const TdV2Plane& dCb, const TdV2Plane& dCr, int cw, int ch, int cCellPx)
	{
		std::vector<int> m(static_cast<size_t>(cw * ch), 0);
		for (int cy = 0; cy < ch; ++cy)
			for (int cx = 0; cx < cw; ++cx)
			{
				bool zero = true;
				for (int y = cy * cCellPx; y < (cy + 1) * cCellPx && y < dCb.h && zero; ++y)
					for (int x = cx * cCellPx; x < (cx + 1) * cCellPx && x < dCb.w; ++x)
						if (dCb.at(x, y) != 0.0 || dCr.at(x, y) != 0.0) { zero = false; break; }
				m[static_cast<size_t>(cy * cw + cx)] = zero ? 1 : 0;
			}
		return m;
	}

	static std::string MaskString(const std::vector<int>& m)
	{
		std::string s;
		for (int v : m) s += (v ? '1' : '0');
		return s;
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

	static GpuProcessResult RunLumaGpu(WarpContext& ctx, const Config& cfg, const FrameProcessInput& in)
	{
		TdV2GpuEngine eng(cfg);
		GpuProcessResult gr = eng.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
		eng.Release(ctx.gpu);
		Assert::IsTrue(gr.succeeded, L"GPU ProcessFrame failed");
		return gr;
	}

	static ChromaGpuProcessResult RunChromaGpu(WarpContext& ctx, const Config& cfg, const ChromaProcessInput& in)
	{
		TdV2ChromaGpuEngine eng(cfg);
		ChromaGpuProcessResult gr = eng.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
		eng.Release(ctx.gpu);
		Assert::IsTrue(gr.succeeded, L"GPU chroma failed");
		return gr;
	}

	// Luma CPU vs GPU: |outputY| within kParityTol and kBandMask exact on every cell. Returns max |GPU - CPU|.
	static double LumaParity(WarpContext& ctx, const Config& cfg, const FrameProcessInput& in, const std::string& tag,
	                         FrameProcessResult* cpuOut = nullptr)
	{
		const FrameProcessResult cpu = TdV2ReferenceEngine(cfg).ProcessFrame(in);
		const GpuProcessResult gr = RunLumaGpu(ctx, cfg, in);
		const double dY = MaxAbsDiff(cpu.outputY, gr.outputY);
		Logger::WriteMessage((tag + ": outputY |GPU-CPU| = " + std::to_string(dY)).c_str());
		Assert::IsTrue(dY <= kParityTol, (W(tag) + Msg(": outputY |GPU-CPU| = %.6f > 1e-3", dY)).c_str());
		Assert::AreEqual(cpu.tdMaps.size(), gr.tdMaps.size());
		for (size_t c = 0; c < cpu.tdMaps.size(); ++c)
			Assert::AreEqual(BandMaskOf(cpu.tdMaps, c), BandMaskOf(gr.tdMaps, c),
				(W(tag) + Msg(": kBandMask CPU/GPU mismatch at cell %.0f", static_cast<double>(c))).c_str());
		if (cpuOut != nullptr)
			*cpuOut = cpu;
		return dY;
	}

	// ======== TD package G2 (chroma rack-focus geometry, luma hand-off, focus-change source) ========
	enum class G2Kind { Degraded, Rack, Static, Flat };

	// Coded-grid chroma fixture on the 128x64 luma grid (cells 8 x 4) for any coded subsampling, siting and delivery.
	//   Degraded: the bokeh fixture (cur = 0.25 L + 0.15 M + 0.10 H of the master; sharp peaks).
	//   Rack:     cur = master, optically blurred (sigma 3 coded px) on the coded pixels of the luma cells cx 1..2, cy 1..2.
	//   Static:   cur = master (negative control).   Flat: master = 512 everywhere (no chroma detail at all).
	struct G2ChromaFixture
	{
		int lumaW = 128, lumaH = 64, cw = 8, ch = 4, cW = 64, cH = 32;
		ChromaSubsampling coded = ChromaSubsampling::Yuv420;
		DeliveredChromaFormat deliv = DeliveredChromaFormat::Yuv422;
		SitingSpec siting = SitingSpec::Left();
		TdV2Plane masterCb, masterCr, curCb, curCr, prevCb, prevCr, nextCb, nextCr, lumaY;
		CellMotionField still;
		std::vector<uint8_t> bokehMask, noFocusChange;
		ChromaProcessInput in;

		G2ChromaFixture(ChromaSubsampling c, DeliveredChromaFormat d, SitingSpec s, G2Kind kind) : coded(c), deliv(d), siting(s)
		{
			cW = lumaW / SubsampleX(coded);
			cH = lumaH / SubsampleY(coded);
			masterCb = TdV2Plane(cW, cH, 512.0);
			masterCr = TdV2Plane(cW, cH, 512.0);
			if (kind != G2Kind::Flat)
				for (int y = 0; y < cH; ++y)
					for (int x = 0; x < cW; ++x)
					{
						const double l = 28.0 * std::sin(2.0 * kPi * x / 28.0 + 0.3) * std::cos(2.0 * kPi * y / 22.0);
						const double m = 18.0 * std::sin(2.0 * kPi * (x / 5.5 + y / 6.5) + 0.8);
						const double hh = 15.0 * std::cos(2.0 * kPi * (x / 2.4 - y / 2.7) + 1.2);
						masterCb.at(x, y) = 512.0 + l + m + hh;
						masterCr.at(x, y) = 512.0 - 0.85 * l + 0.9 * m - hh;
					}
			curCb = masterCb;
			curCr = masterCr;
			if (kind == G2Kind::Degraded)
			{
				const ThreeBandPlanes bCb = DecomposeActiveBands(masterCb, ActiveRect::Full(cW, cH));
				const ThreeBandPlanes bCr = DecomposeActiveBands(masterCr, ActiveRect::Full(cW, cH));
				for (size_t i = 0; i < masterCb.v.size(); ++i)
				{
					curCb.v[i] = 512.0 + 0.25 * (bCb.L.v[i] - 512.0) + 0.15 * bCb.M.v[i] + 0.10 * bCb.H.v[i];
					curCr.v[i] = 512.0 + 0.25 * (bCr.L.v[i] - 512.0) + 0.15 * bCr.M.v[i] + 0.10 * bCr.H.v[i];
				}
			}
			else if (kind == G2Kind::Rack)
			{
				const TdV2Plane bCb = GaussianBlur(masterCb, 3.0);
				const TdV2Plane bCr = GaussianBlur(masterCr, 3.0);
				for (int y = 16 / SubsampleY(coded); y < 48 / SubsampleY(coded); ++y)
					for (int x = 16 / SubsampleX(coded); x < 48 / SubsampleX(coded); ++x)
					{
						curCb.at(x, y) = bCb.at(x, y);
						curCr.at(x, y) = bCr.at(x, y);
					}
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
			lumaY = TdV2Plane(lumaW, lumaH, 0.0);
			for (int y = 0; y < lumaH; ++y)
				for (int x = 0; x < lumaW; ++x)
					lumaY.at(x, y) = 500.0 + 40.0 * std::sin(2.0 * kPi * x / 37.0) * std::cos(2.0 * kPi * y / 29.0);
			still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			const size_t n = static_cast<size_t>(cw * ch);
			bokehMask.assign(n, 0u);
			noFocusChange.assign(n, 0u);
			bokehMask[static_cast<size_t>(1 * cw + 3)] = 1u;
			bokehMask[static_cast<size_t>(1 * cw + 4)] = 1u;
			bokehMask[static_cast<size_t>(2 * cw + 3)] = 1u;
			bokehMask[static_cast<size_t>(2 * cw + 4)] = 1u;
			Rebuild();
			in.estimatedStepDelta = (kind == G2Kind::Degraded) ? 40.0 : 4.0;
		}
		G2ChromaFixture(const G2ChromaFixture&) = delete;
		G2ChromaFixture& operator=(const G2ChromaFixture&) = delete;

		void Rebuild()
		{
			const ActiveRect lumaFull = ActiveRect::Full(lumaW, lumaH);
			in = ChromaProcessInput{};
			in.seq = 50;
			in.lumaW = lumaW;
			in.lumaH = lumaH;
			in.gridStatus = ChromaGridStatus::Identified;
			in.codedSubsampling = coded;
			in.deliveredFormat = deliv;
			in.siting = siting;
			in.activeRect = lumaFull;
			if (deliv == DeliveredChromaFormat::Rgb444)
			{
				const TdV2Plane d444Cb = UpsampleDeltaToDelivered(curCb, lumaW, lumaH, coded, DeliveredChromaFormat::Yuv444, siting, lumaFull, nullptr);
				const TdV2Plane d444Cr = UpsampleDeltaToDelivered(curCr, lumaW, lumaH, coded, DeliveredChromaFormat::Yuv444, siting, lumaFull, nullptr);
				const YCbCrMatrixSpec mat = YCbCrMatrixSpec::Bt709();
				const double kR = 2.0 * (1.0 - mat.kr);
				const double kB = 2.0 * (1.0 - mat.kb);
				in.receivedR = TdV2Plane(lumaW, lumaH, 0.0);
				in.receivedG = TdV2Plane(lumaW, lumaH, 0.0);
				in.receivedB = TdV2Plane(lumaW, lumaH, 0.0);
				for (size_t i = 0; i < lumaY.v.size(); ++i)
				{
					const double yv = lumaY.v[i];
					const double cb0 = d444Cb.v[i] - 512.0;
					const double cr0 = d444Cr.v[i] - 512.0;
					in.receivedR.v[i] = yv + kR * cr0;
					in.receivedB.v[i] = yv + kB * cb0;
					in.receivedG.v[i] = yv - (mat.kr * kR / mat.kg) * cr0 - (mat.kb * kB / mat.kg) * cb0;
				}
			}
			else
			{
				in.receivedY = lumaY;
				in.receivedCb = UpsampleDeltaToDelivered(curCb, lumaW, lumaH, coded, deliv, siting, lumaFull, nullptr);
				in.receivedCr = UpsampleDeltaToDelivered(curCr, lumaW, lumaH, coded, deliv, siting, lumaFull, nullptr);
			}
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

		ActiveRect BokehDeliveredRect() const
		{
			const int sx = DeliveredSubsampleX(deliv);
			const int sy = DeliveredSubsampleY(deliv);
			return ActiveRect{ 48 / sx, 16 / sy, 80 / sx, 48 / sy };
		}
	};

	// The luma cell of every coded pixel by the siting rule (CH :5014, CG td_coded_to_luma_cell); a cell is "zero" when the
	// coded Cb and Cr deltas are exactly zero on every pixel it owns (a rack-focus veto zeroes every band of the cell).
	static std::vector<int> ZeroDeltaCellsSited(const TdV2Plane& dCb, const TdV2Plane& dCr, int cw, int ch, int cellPx,
	                                            const SitingSpec& s, int subX, int subY)
	{
		std::vector<int> m(static_cast<size_t>(cw * ch), 1);
		for (int y = 0; y < dCb.h; ++y)
		{
			const int cy = (std::max)(0, (std::min)(ch - 1, (std::max)(0, static_cast<int>(std::floor(s.CodedToLumaY(y, subY)))) / cellPx));
			for (int x = 0; x < dCb.w; ++x)
			{
				const int cx = (std::max)(0, (std::min)(cw - 1, (std::max)(0, static_cast<int>(std::floor(s.CodedToLumaX(x, subX)))) / cellPx));
				if (dCb.at(x, y) != 0.0 || dCr.at(x, y) != 0.0)
					m[static_cast<size_t>(cy * cw + cx)] = 0;
			}
		}
		return m;
	}

	static size_t CountOnes(const std::vector<uint8_t>& m)
	{
		size_t n = 0;
		for (uint8_t v : m) n += v != 0u ? 1u : 0u;
		return n;
	}

	static std::string MaskOf(const std::vector<uint8_t>& m) { return MaskString(ToIntMask(m)); }

	// Luma fixture on the 128x64 grid: sharp checker scene; `rack` blurs (sigma 3) the luma cells cx 1..2, cy 1..2 in the
	// current frame while both peaks stay sharp.
	struct G2LumaFixture
	{
		int w = 128, h = 64, cw = 8, ch = 4;
		TdV2Plane cur, prev, next;
		CellMotionField still;
		FrameProcessInput in;
		explicit G2LumaFixture(bool rack)
		{
			const TdV2Plane sharp = SharpCheckerScene(w, h);
			cur = sharp;
			if (rack)
			{
				const TdV2Plane blurred = GaussianBlur(sharp, 3.0);
				for (int y = 16; y < 48; ++y)
					for (int x = 16; x < 48; ++x)
						cur.at(x, y) = blurred.at(x, y);
			}
			cur = AddUniformNoise(cur, 1.0, 9101u);
			prev = AddUniformNoise(sharp, 1.0, 9102u);
			next = AddUniformNoise(sharp, 1.0, 9103u);
			still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			in.seq = 1u;
			in.receivedY = cur;
			in.hasCleanSplit = true;
			in.cleanY = cur;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 4.0;
			in.prevPeak.cleanPlane = &prev;
			in.prevPeak.motion = &still;
			in.nextPeak.cleanPlane = &next;
			in.nextPeak.motion = &still;
		}
		G2LumaFixture(const G2LumaFixture&) = delete;
		G2LumaFixture& operator=(const G2LumaFixture&) = delete;
	};

	static pl_tex G2PlaneTex(pl_gpu gpu, const TdV2Plane& p, bool storable)
	{
		pl_tex_params tp{};
		tp.w = p.w;
		tp.h = p.h;
		tp.format = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		tp.sampleable = true;
		tp.storable = storable;
		tp.host_writable = true;
		tp.host_readable = true;
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t, L"G2: pl_tex_create failed");
		std::vector<float> buf(p.v.size());
		for (size_t i = 0; i < p.v.size(); ++i) buf[i] = static_cast<float>(p.v[i]);
		pl_tex_transfer_params x{};
		x.tex = t;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_upload(gpu, &x), L"G2: pl_tex_upload failed");
		return t;
	}

	// The zero-copy luma path (ProcessFrameGpu, readbackCellDiagnostics false = the production 4K path). The engine stays
	// alive so its hand-off textures (lumaCellDiagFlagsTex, weights, diagC) can feed the chroma engine on the same GPU.
	struct G2LumaZeroCopy
	{
		pl_gpu gpu = nullptr;
		TdV2GpuEngine eng;
		pl_tex rec = nullptr, prev = nullptr, next = nullptr, outY = nullptr, memo = nullptr;
		GpuFrameOutput out;
		TdV2Plane outputY;
		bool ok = false;
		G2LumaZeroCopy(WarpContext& ctx, const Config& cfg, const FrameProcessInput& fin, StandInRegistry* st = nullptr,
		               const TdV2Plane* memoPlane = nullptr, bool readback = false)
			: gpu(ctx.gpu), eng(cfg)
		{
			const int w = fin.cleanY.w, h = fin.cleanY.h;
			rec = G2PlaneTex(gpu, fin.cleanY, false);
			prev = G2PlaneTex(gpu, *fin.prevPeak.cleanPlane, false);
			next = G2PlaneTex(gpu, *fin.nextPeak.cleanPlane, false);
			outY = G2PlaneTex(gpu, TdV2Plane(w, h, 0.0), true);
			if (memoPlane != nullptr)
				memo = G2PlaneTex(gpu, *memoPlane, false);
			GpuFrameInput gIn;
			gIn.seq = fin.seq;
			gIn.w = w;
			gIn.h = h;
			gIn.receivedYTex = rec;
			gIn.cleanYTex = rec;
			gIn.hasCleanSplit = true;
			gIn.hasStepPrior = fin.hasStepPrior;
			gIn.estimatedStepDelta = fin.estimatedStepDelta;
			gIn.prevPeak.cleanTex = prev;
			gIn.prevPeak.motion = fin.prevPeak.motion;
			gIn.nextPeak.cleanTex = next;
			gIn.nextPeak.motion = fin.nextPeak.motion;
			gIn.curLowBandTex = memo;
			out = GpuFrameOutput{};
			out.outputYTex = outY;
			out.readbackCellDiagnostics = readback;
			ok = eng.ProcessFrameGpu(gpu, ctx.dispatch, gIn, out, nullptr, st) && out.succeeded;
			if (ok)
				ok = Detail::DownloadPlaneR32F(gpu, outY, w, h, outputY);
		}
		~G2LumaZeroCopy()
		{
			eng.Release(gpu);
			for (pl_tex* t : { &rec, &prev, &next, &outY, &memo })
				if (*t != nullptr) pl_tex_destroy(gpu, t);
		}
		G2LumaZeroCopy(const G2LumaZeroCopy&) = delete;
		G2LumaZeroCopy& operator=(const G2LumaZeroCopy&) = delete;
	};

	static ChromaGpuProcessResult RunChromaGpuG2(WarpContext& ctx, const Config& cfg, const ChromaProcessInput& in,
	                                           StandInRegistry* st, const TdV2ChromaGpuEngine::LumaHandOffTextures* lt)
	{
		TdV2ChromaGpuEngine eng(cfg);
		ChromaGpuProcessResult gr = eng.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, st, lt);
		eng.Release(ctx.gpu);
		Assert::IsTrue(gr.succeeded, L"G2: GPU chroma failed");
		return gr;
	}

	static const char* SourceName(ChromaFocusChangeSource s)
	{
		return s == ChromaFocusChangeSource::Own ? "Own" : (s == ChromaFocusChangeSource::LumaOrChroma ? "LumaOrChroma" : "FollowLuma");
	}

	// TD pkg G2 audit SHOULD-3 a: re-generate a G2ChromaFixture on a w x h luma frame (cells and coded dims follow, ceil) with an
	// offset luma active rect; same patterns, rack region and refs as the constructor.
	static void G2Resize(G2ChromaFixture& f, int w, int h, const ActiveRect& lumaActive, G2Kind kind)
	{
		f.lumaW = w;
		f.lumaH = h;
		f.cw = (w + 15) / 16;
		f.ch = (h + 15) / 16;
		const int sx = SubsampleX(f.coded), sy = SubsampleY(f.coded);
		f.cW = (w + sx - 1) / sx;
		f.cH = (h + sy - 1) / sy;
		f.masterCb = TdV2Plane(f.cW, f.cH, 512.0);
		f.masterCr = TdV2Plane(f.cW, f.cH, 512.0);
		if (kind != G2Kind::Flat)
			for (int y = 0; y < f.cH; ++y)
				for (int x = 0; x < f.cW; ++x)
				{
					const double l = 28.0 * std::sin(2.0 * kPi * x / 28.0 + 0.3) * std::cos(2.0 * kPi * y / 22.0);
					const double m = 18.0 * std::sin(2.0 * kPi * (x / 5.5 + y / 6.5) + 0.8);
					const double hh = 15.0 * std::cos(2.0 * kPi * (x / 2.4 - y / 2.7) + 1.2);
					f.masterCb.at(x, y) = 512.0 + l + m + hh;
					f.masterCr.at(x, y) = 512.0 - 0.85 * l + 0.9 * m - hh;
				}
		f.curCb = f.masterCb;
		f.curCr = f.masterCr;
		if (kind == G2Kind::Rack)
		{
			const TdV2Plane bCb = GaussianBlur(f.masterCb, 3.0);
			const TdV2Plane bCr = GaussianBlur(f.masterCr, 3.0);
			for (int y = 16 / sy; y < 48 / sy; ++y)
				for (int x = 16 / sx; x < 48 / sx; ++x)
				{
					f.curCb.at(x, y) = bCb.at(x, y);
					f.curCr.at(x, y) = bCr.at(x, y);
				}
		}
		f.prevCb = f.masterCb; f.prevCr = f.masterCr; f.nextCb = f.masterCb; f.nextCr = f.masterCr;
		{
			std::mt19937 r1(7031u), r2(7032u);
			std::normal_distribution<double> nd(0.0, 0.35);
			for (size_t i = 0; i < f.prevCb.v.size(); ++i)
			{
				f.prevCb.v[i] += nd(r1); f.prevCr.v[i] += nd(r1);
				f.nextCb.v[i] += nd(r2); f.nextCr.v[i] += nd(r2);
			}
		}
		f.lumaY = TdV2Plane(w, h, 0.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				f.lumaY.at(x, y) = 500.0 + 40.0 * std::sin(2.0 * kPi * x / 37.0) * std::cos(2.0 * kPi * y / 29.0);
		f.still = CellMotionField::Uniform(f.cw, f.ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		const size_t n = static_cast<size_t>(f.cw * f.ch);
		f.bokehMask.assign(n, 0u);
		f.noFocusChange.assign(n, 0u);
		f.Rebuild();
		f.in.activeRect = lumaActive;
		f.in.estimatedStepDelta = 4.0;
	}
}

TEST_CLASS(TdV2CpuGpuParityTests)
{
public:
	// (a) SC-05: one field, both engines, field on and off, two fixtures.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG_Warp_RealTimeLumaHalfResSplitBothEngines)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG_Warp_RealTimeLumaHalfResSplitBothEngines)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		FeedFixture feed;
		PanFixture pan;
		struct Case { const char* name; const FrameProcessInput* in; };
		const Case cases[] = { { "feed", &feed.in }, { "pan", &pan.in } };
		for (const Case& cs : cases)
		{
			Config on = MakePreset(Preset::RealTime, Mode::On);
			Assert::IsTrue(on.enableHalfResLowBandSplit, L"MakePreset(RealTime) must set enableHalfResLowBandSplit");
			Assert::IsTrue(HalfResLowBandSplitActive(on), L"SC-05 must be active in RealTime");
			Config off = on;
			off.enableHalfResLowBandSplit = false;
			Assert::IsFalse(HalfResLowBandSplitActive(off), L"SC-05 must be inactive with the field false");
			FrameProcessResult cpuOn, cpuOff;
			LumaParity(ctx, on, *cs.in, std::string(cs.name) + " RealTime field on", &cpuOn);
			LumaParity(ctx, off, *cs.in, std::string(cs.name) + " RealTime field off", &cpuOff);
			// Non-vacuity: the field changes the CPU output well beyond the parity tolerance (the split is real on both).
			const double dField = MaxAbsDiff(cpuOn.outputY, cpuOff.outputY);
			Logger::WriteMessage((std::string(cs.name) + ": CPU RealTime |on - off| = " + std::to_string(dField)).c_str());
			Assert::IsTrue(dField > 20.0 * kParityTol, (W(cs.name) + Msg(": field on/off CPU difference %.6f is vacuous", dField)).c_str());
		}
	}

	// (a) CPU twin unit: L and D3 of the CPU half-res split reconstruct the full-res split within the band, and the field
	// never touches Reference (MakePreset(Reference) false; Reference + field true is still full-res).
	TEST_METHOD(ParityG_Cpu_HalfResSplitNeverInReference)
	{
		using namespace TdV2CpuGpuParityNs;
		PanFixture pan;
		Config ref = MakePreset(Preset::Reference, Mode::On);
		Assert::IsFalse(ref.enableHalfResLowBandSplit, L"MakePreset(Reference) must clear enableHalfResLowBandSplit");
		Config refForced = ref;
		refForced.enableHalfResLowBandSplit = true;
		Assert::IsFalse(HalfResLowBandSplitActive(refForced), L"Reference never splits at half resolution");
		const FrameProcessResult a = TdV2ReferenceEngine(ref).ProcessFrame(pan.in);
		const FrameProcessResult b = TdV2ReferenceEngine(refForced).ProcessFrame(pan.in);
		Assert::IsTrue(MaxAbsDiff(a.outputY, b.outputY) == 0.0, L"Reference output must not depend on the field");
		// The split itself: M + L and H are unchanged sums; L differs from full-res L (non-trivial operator).
		const ThreeBandPlanes full = DecomposeActiveBands(pan.cur, pan.active);
		const ThreeBandPlanes half = DecomposeActiveBands(pan.cur, pan.active, nullptr, true);
		double dSum = 0.0, dH = 0.0, dL = 0.0;
		for (int y = pan.active.y0; y < pan.active.y1; ++y)
			for (int x = pan.active.x0; x < pan.active.x1; ++x)
			{
				dSum = (std::max)(dSum, std::fabs((half.L.at(x, y) + half.M.at(x, y)) - (full.L.at(x, y) + full.M.at(x, y))));
				dH = (std::max)(dH, std::fabs(half.H.at(x, y) - full.H.at(x, y)));
				dL = (std::max)(dL, std::fabs(half.L.at(x, y) - full.L.at(x, y)));
			}
		Assert::IsTrue(dSum < 1e-9 && dH == 0.0, Msg("L + M and H must match full-res (dSum %.3g, dH %.3g)", dSum, dH).c_str());
		Assert::IsTrue(dL > 1e-2, Msg("half-res L must differ from full-res L (%.6f)", dL).c_str());
	}

	// (b) CHR-MEDIUM-2: delivered planes at explicit-bokeh pixels, both bokeh modes, 4:2:2 and 4:4:4 delivery.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG_Warp_ChromaBokehDeliveredUpsample)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG_Warp_ChromaBokehDeliveredUpsample)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		for (DeliveredChromaFormat d : { DeliveredChromaFormat::Yuv422, DeliveredChromaFormat::Yuv444 })
		{
			ChromaFixture f(d);
			ChromaProcessInput masked = f.in;
			masked.explicitFocusChangeCells = &f.noFocusChange;
			masked.explicitDefocusedCells = &f.bokehMask;
			const ActiveRect br = f.BokehDeliveredRect();
			for (BokehMode mode : { BokehMode::LowBandCellOnly, BokehMode::LowMidCellOnly })
			{
				Config c = ChromaCfg();
				c.bokehMode = mode;
				const std::string tag = std::string(d == DeliveredChromaFormat::Yuv422 ? "422 " : "444 ") +
					(mode == BokehMode::LowBandCellOnly ? "LowBand" : "LowMid");
				const ChromaProcessResult cpu = TdV2ChromaEngine(c).ProcessFrame(masked, nullptr);
				const ChromaGpuProcessResult gr = RunChromaGpu(ctx, c, masked);
				const double cCb = MaxAbsDiff(cpu.codedDeltaCb, gr.codedDeltaCb);
				const double cCr = MaxAbsDiff(cpu.codedDeltaCr, gr.codedDeltaCr);
				const double bCb = MaxAbsDiffRect(cpu.outputCb, gr.outputCb, br);
				const double bCr = MaxAbsDiffRect(cpu.outputCr, gr.outputCr, br);
				const double aCb = MaxAbsDiff(cpu.outputCb, gr.outputCb);
				const double aCr = MaxAbsDiff(cpu.outputCr, gr.outputCr);
				Logger::WriteMessage((tag + ": coded " + std::to_string((std::max)(cCb, cCr)) + " bokeh-rect delivered " +
					std::to_string((std::max)(bCb, bCr)) + " all delivered " + std::to_string((std::max)(aCb, aCr))).c_str());
				Assert::IsTrue(cCb <= kParityTol && cCr <= kParityTol, (W(tag) + Msg(": coded |GPU-CPU| Cb %.6f Cr %.6f", cCb, cCr)).c_str());
				Assert::IsTrue(bCb <= kParityTol && bCr <= kParityTol, (W(tag) + Msg(": bokeh delivered |GPU-CPU| Cb %.6f Cr %.6f", bCb, bCr)).c_str());
				Assert::IsTrue(aCb <= kParityTol && aCr <= kParityTol, (W(tag) + Msg(": delivered |GPU-CPU| Cb %.6f Cr %.6f", aCb, aCr)).c_str());
				// Non-vacuity: the bokeh cells are repaired (L-only or L+M delta is non-zero inside the bokeh rect).
				double inRect = 0.0;
				for (int y = br.y0; y < br.y1; ++y)
					for (int x = br.x0; x < br.x1; ++x)
						inRect = (std::max)(inRect, std::fabs(cpu.outputCb.at(x, y) - masked.receivedCb.at(x, y)));
				Assert::IsTrue(inRect > 0.05, (W(tag) + Msg(": bokeh rect delta %.6f is vacuous", inRect)).c_str());
			}
		}
	}

	// (c) CHR-MEDIUM-3: identical flagged-cell masks on the rack fixture; a static scene flags none.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG_Warp_ChromaRackFocusMasks)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG_Warp_ChromaRackFocusMasks)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		for (int s = 0; s < 2; ++s)
		{
			RackChromaFixture f(s == 1);
			const Config c = ChromaCfg();
			const ChromaProcessResult cpu = TdV2ChromaEngine(c).ProcessFrame(f.in, nullptr);
			const ChromaGpuProcessResult gr = RunChromaGpu(ctx, c, f.in);
			const std::vector<int> mc = ZeroDeltaCells(cpu.codedDeltaCb, cpu.codedDeltaCr, f.cw, f.ch, 8);
			const std::vector<int> mg = ZeroDeltaCells(gr.codedDeltaCb, gr.codedDeltaCr, f.cw, f.ch, 8);
			const std::string tag = s == 0 ? "rack" : "static";
			Logger::WriteMessage((tag + ": CPU mask " + MaskString(mc) + " (" + std::to_string(cpu.focusVetoCells) + ") GPU mask " +
				MaskString(mg) + " (" + std::to_string(gr.focusVetoCells) + ")").c_str());
			Assert::AreEqual(cpu.focusVetoCells, gr.focusVetoCells, (W(tag) + L": focusVetoCells CPU/GPU mismatch").c_str());
			Assert::AreEqual(MaskString(mc), MaskString(mg), (W(tag) + L": flagged-cell mask CPU/GPU mismatch").c_str());
			if (s == 0)
				Assert::IsTrue(cpu.focusVetoCells > 0, L"rack: the rack fixture must flag at least one cell");
			else
				Assert::AreEqual(static_cast<size_t>(0), cpu.focusVetoCells, L"static: a static scene flags no cell");
			// Negative control: the switch off removes every flag on both engines.
			Config offC = c;
			offC.enableChromaRackFocusFallback = false;
			const ChromaProcessResult cpuOff = TdV2ChromaEngine(offC).ProcessFrame(f.in, nullptr);
			const ChromaGpuProcessResult gOff = RunChromaGpu(ctx, offC, f.in);
			Assert::AreEqual(static_cast<size_t>(0), cpuOff.focusVetoCells, L"switch off: CPU flags no cell");
			Assert::AreEqual(static_cast<size_t>(0), gOff.focusVetoCells, L"switch off: GPU flags no cell");
		}
	}

	// (c, option b; TD pkg G2: Config::chromaFocusChangeSource FollowLuma replaces G's bool) the caller hands the luma
	// focus-change cells to both chroma engines as lumaFocusChangeCells; the CPU and GPU chroma masks equal the luma mask.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG_Warp_ChromaFollowsLumaFocusChange)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG_Warp_ChromaFollowsLumaFocusChange)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		Assert::IsTrue(Config{}.chromaFocusChangeSource == ChromaFocusChangeSource::Own, L"chromaFocusChangeSource must default to Own");
		LumaRackFixture lf;
		const Config lc = MakePreset(Preset::Reference, Mode::On);
		const FrameProcessResult lcpu = TdV2ReferenceEngine(lc).ProcessFrame(lf.in);
		const GpuProcessResult lgpu = RunLumaGpu(ctx, lc, lf.in);
		Assert::AreEqual(lcpu.focusChangeCells.size(), lgpu.focusChangeCells.size(), L"luma focusChangeCells size CPU/GPU");
		const std::string lumaMask = MaskString(ToIntMask(lcpu.focusChangeCells));
		Logger::WriteMessage(("luma focus-change mask CPU " + lumaMask + " GPU " + MaskString(ToIntMask(lgpu.focusChangeCells))).c_str());
		Assert::AreEqual(lumaMask, MaskString(ToIntMask(lgpu.focusChangeCells)), L"luma focus-change mask CPU/GPU mismatch");
		size_t nLuma = 0;
		for (uint8_t v : lcpu.focusChangeCells) nLuma += v != 0u ? 1u : 0u;
		Assert::IsTrue(nLuma > 0, L"the luma rack fixture must flag at least one cell");

		RackChromaFixture cf(false);
		Config c = ChromaCfg();
		c.chromaFocusChangeSource = ChromaFocusChangeSource::FollowLuma;
		ChromaProcessInput cin = cf.in;
		cin.lumaFocusChangeCells = &lcpu.focusChangeCells;
		ChromaProcessInput gin = cf.in;
		gin.lumaFocusChangeCells = &lgpu.focusChangeCells;
		const ChromaProcessResult cpu = TdV2ChromaEngine(c).ProcessFrame(cin, nullptr);
		const ChromaGpuProcessResult gr = RunChromaGpu(ctx, c, gin);
		const std::string mc = MaskString(ZeroDeltaCells(cpu.codedDeltaCb, cpu.codedDeltaCr, cf.cw, cf.ch, 8));
		const std::string mg = MaskString(ZeroDeltaCells(gr.codedDeltaCb, gr.codedDeltaCr, cf.cw, cf.ch, 8));
		Logger::WriteMessage(("chroma follows luma: CPU " + mc + " (" + std::to_string(cpu.focusVetoCells) + ") GPU " + mg +
			" (" + std::to_string(gr.focusVetoCells) + ")").c_str());
		Assert::AreEqual(lumaMask, mc, L"CPU chroma mask must equal the luma focus-change mask");
		Assert::AreEqual(lumaMask, mg, L"GPU chroma mask must equal the luma focus-change mask");
		Assert::AreEqual(nLuma, cpu.focusVetoCells, L"CPU chroma focusVetoCells must equal the luma cell count");
		Assert::AreEqual(nLuma, gr.focusVetoCells, L"GPU chroma focusVetoCells must equal the luma cell count");
	}

	// (d) Byte identity to the base: Reference CPU, GPU Reference and GPU RealTime (field at its preset value).
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG_Warp_BaseDigestsUnchanged)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG_Warp_BaseDigestsUnchanged)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		FeedFixture feed;
		PanFixture pan;
		const FrameProcessInput* ins[2] = { &feed.in, &pan.in };
		// Taken on the inert scaffold (outputs identical to 169665880).
		const uint64_t kCpuRef[2] = { 14901641634397978791ull, 13936242831763391134ull };
		const uint64_t kGpuRef[2] = { 2543170664911440455ull, 4487112711488982397ull };
		const uint64_t kGpuRt[2] = { 3881762496325506238ull, 14710344460074913108ull };
		std::string got;
		bool ok = true;
		for (int i = 0; i < 2; ++i)
		{
			const Config ref = MakePreset(Preset::Reference, Mode::On);
			const Config rt = MakePreset(Preset::RealTime, Mode::On);
			const uint64_t cRef = DigestPlane(TdV2ReferenceEngine(ref).ProcessFrame(*ins[i]).outputY);
			const uint64_t gRef = DigestPlane(RunLumaGpu(ctx, ref, *ins[i]).outputY);
			const uint64_t gRt = DigestPlane(RunLumaGpu(ctx, rt, *ins[i]).outputY);
			got += std::to_string(cRef) + "ull " + std::to_string(gRef) + "ull " + std::to_string(gRt) + "ull | ";
			ok = ok && cRef == kCpuRef[i] && gRef == kGpuRef[i] && gRt == kGpuRt[i];
		}
		// Chroma (GPU, explicit bokeh LowMid 4:2:2 and the rack fixture): codedDelta digests unchanged (the coded grid is
		// untouched by package G; only the delivered upsample at bokeh pixels changes).
		{
			ChromaFixture f;
			ChromaProcessInput masked = f.in;
			masked.explicitFocusChangeCells = &f.noFocusChange;
			masked.explicitDefocusedCells = &f.bokehMask;
			Config c = ChromaCfg();
			c.bokehMode = BokehMode::LowMidCellOnly;
			const ChromaGpuProcessResult gr = RunChromaGpu(ctx, c, masked);
			const uint64_t d = DigestPlane(gr.codedDeltaCr, DigestPlane(gr.codedDeltaCb));
			const uint64_t kChromaCoded = 10312235877742941818ull;
			got += "chroma " + std::to_string(d) + "ull";
			ok = ok && d == kChromaCoded;
		}
		Logger::WriteMessage(("digests " + got).c_str());
		Assert::IsTrue(ok, W("digest mismatch vs base: " + got).c_str());
	}

	// (e) Ledger wording.
	TEST_METHOD(ParityG_Ledger_Sc05NamesFieldAndBothEngines)
	{
		size_t n = 0;
		const TdV2::ShortcutEntry* l = TdV2::ShortcutLedger(n);
		const TdV2::ShortcutEntry* sc05 = nullptr;
		for (size_t i = 0; i < n; ++i)
			if (std::strcmp(l[i].id, "SC-05") == 0)
				sc05 = &l[i];
		Assert::IsNotNull(sc05, L"SC-05 ledger entry missing");
		const std::string d = sc05->description;
		Assert::IsTrue(d.find("enableHalfResLowBandSplit") != std::string::npos, L"SC-05 must name enableHalfResLowBandSplit");
		Assert::IsTrue(d.find("BOTH the CPU reference engine and the GPU engine") != std::string::npos,
			L"SC-05 must say both engines honour the field");
		Assert::IsFalse(sc05->activeInReference);
		Assert::IsTrue(sc05->activeInRealTime);
	}

	// ======== TD package G2 ========

	// (G2-1, M1) Chroma rack-focus cells use the siting-aware coded -> luma-cell rule on BOTH engines: identical masks for
	// coded 4:2:0 (Left, Center), 4:2:2 and 4:4:4, rack and static fixtures; the CPU never flags outside the blurred cells.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG2_Warp_ChromaRackGeometryAllSubsamplings)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG2_Warp_ChromaRackGeometryAllSubsamplings)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		struct Case { const char* name; ChromaSubsampling coded; DeliveredChromaFormat deliv; SitingSpec siting; };
		const Case cases[] = {
			{ "420L", ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv422, SitingSpec::Left() },
			{ "420C", ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv422, SitingSpec::Center() },
			{ "422L", ChromaSubsampling::Yuv422, DeliveredChromaFormat::Yuv422, SitingSpec::Left() },
			{ "444", ChromaSubsampling::Yuv444, DeliveredChromaFormat::Yuv444, SitingSpec::Left() } };
		struct FieldCheck { std::string tag, zeroMask; ChromaProcessResult cpu; ChromaGpuProcessResult gpu; int cells; };
		std::vector<FieldCheck> fieldChecks;
		for (const Case& cs : cases)
		{
			for (int s = 0; s < 2; ++s)
			{
				G2ChromaFixture f(cs.coded, cs.deliv, cs.siting, s == 0 ? G2Kind::Rack : G2Kind::Static);
				const Config c = ChromaCfg();
				const ChromaProcessResult cpu = TdV2ChromaEngine(c).ProcessFrame(f.in, nullptr);
				const ChromaGpuProcessResult gr = RunChromaGpu(ctx, c, f.in);
				const int sx = SubsampleX(cs.coded), sy = SubsampleY(cs.coded);
				const std::string mc = MaskString(ZeroDeltaCellsSited(cpu.codedDeltaCb, cpu.codedDeltaCr, f.cw, f.ch, 16, cs.siting, sx, sy));
				const std::string mg = MaskString(ZeroDeltaCellsSited(gr.codedDeltaCb, gr.codedDeltaCr, f.cw, f.ch, 16, cs.siting, sx, sy));
				const std::string tag = std::string(cs.name) + (s == 0 ? " rack" : " static");
				Logger::WriteMessage((tag + ": CPU " + mc + " (" + std::to_string(cpu.focusVetoCells) + ") GPU " + mg + " (" +
					std::to_string(gr.focusVetoCells) + ") effective CPU " + MaskOf(cpu.focusChangeCells) + " GPU " +
					MaskOf(gr.focusChangeCells)).c_str());
				Assert::AreEqual(mc, mg, (W(tag) + L": zero-delta cell mask CPU/GPU mismatch").c_str());
				Assert::AreEqual(cpu.focusVetoCells, gr.focusVetoCells, (W(tag) + L": focusVetoCells CPU/GPU mismatch").c_str());
				if (s == 0)
				{
					Assert::IsTrue(cpu.focusVetoCells > 0, (W(tag) + L": the rack fixture must flag at least one cell").c_str());
					for (int cy = 0; cy < f.ch; ++cy)
						for (int cx = 0; cx < f.cw; ++cx)
							if (mc[static_cast<size_t>(cy * f.cw + cx)] == '1' && cpu.focusVetoCells > 0)
								Assert::IsTrue(cx >= 1 && cx <= 2 && cy >= 1 && cy <= 2,
									(W(tag) + Msg(": CPU flags cell (%.0f, %.0f) outside the blurred cells", cx, cy)).c_str());
				}
				else
				{
					Assert::AreEqual(static_cast<size_t>(0), cpu.focusVetoCells, (W(tag) + L": a static scene flags no cell").c_str());
				}
				fieldChecks.push_back({ tag, mc, cpu, gr, f.cw * f.ch });
			}
		}
		// The effective mask (new result field) is reported by both engines, equal, and is the vetoed cell set.
		for (const FieldCheck& fc : fieldChecks)
		{
			const std::wstring tag = W(fc.tag);
			Assert::AreEqual(static_cast<size_t>(fc.cells), fc.cpu.focusChangeCells.size(), (tag + L": CPU focusChangeCells size").c_str());
			Assert::AreEqual(MaskOf(fc.cpu.focusChangeCells), MaskOf(fc.gpu.focusChangeCells), (tag + L": effective mask CPU/GPU").c_str());
			Assert::AreEqual(fc.cpu.focusVetoCells, CountOnes(fc.cpu.focusChangeCells), (tag + L": effective mask count").c_str());
			for (size_t i = 0; i < fc.cpu.focusChangeCells.size(); ++i)
				if (fc.cpu.focusChangeCells[i] != 0u)
					Assert::AreEqual('1', fc.zeroMask[i], (tag + L": a flagged cell must have a zero coded delta").c_str());
		}
	}

	// (G2-2, M2 / CHR-MEDIUM-2) Delivered parity at explicit-bokeh pixels for the remaining shader paths: 4:2:0 -> 4:2:0
	// identity, RGB delivery (kPassChromaApplyRgb) and a coded 4:2:2 source (4:2:2 identity and 4:4:4), both bokeh modes.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG2_Warp_ChromaBokehIdentityRgbCoded422)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG2_Warp_ChromaBokehIdentityRgbCoded422)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		struct Case { const char* name; ChromaSubsampling coded; DeliveredChromaFormat deliv; };
		const Case cases[] = {
			{ "420->420", ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv420 },
			{ "420->RGB", ChromaSubsampling::Yuv420, DeliveredChromaFormat::Rgb444 },
			{ "422->422", ChromaSubsampling::Yuv422, DeliveredChromaFormat::Yuv422 },
			{ "422->444", ChromaSubsampling::Yuv422, DeliveredChromaFormat::Yuv444 } };
		for (const Case& cs : cases)
		{
			G2ChromaFixture f(cs.coded, cs.deliv, SitingSpec::Left(), G2Kind::Degraded);
			ChromaProcessInput masked = f.in;
			masked.explicitFocusChangeCells = &f.noFocusChange;
			masked.explicitDefocusedCells = &f.bokehMask;
			const ActiveRect br = f.BokehDeliveredRect();
			const bool rgb = cs.deliv == DeliveredChromaFormat::Rgb444;
			for (BokehMode mode : { BokehMode::LowBandCellOnly, BokehMode::LowMidCellOnly })
			{
				Config c = ChromaCfg();
				c.bokehMode = mode;
				const std::string tag = std::string(cs.name) + (mode == BokehMode::LowBandCellOnly ? " LowBand" : " LowMid");
				const ChromaProcessResult cpu = TdV2ChromaEngine(c).ProcessFrame(masked, nullptr);
				const ChromaGpuProcessResult gr = RunChromaGpu(ctx, c, masked);
				const double cd = (std::max)(MaxAbsDiff(cpu.codedDeltaCb, gr.codedDeltaCb), MaxAbsDiff(cpu.codedDeltaCr, gr.codedDeltaCr));
				double bd = 0.0, ad = 0.0, inRect = 0.0;
				if (rgb)
				{
					for (const auto& pr : { std::make_pair(&cpu.outputR, &gr.outputR), std::make_pair(&cpu.outputG, &gr.outputG), std::make_pair(&cpu.outputB, &gr.outputB) })
					{
						bd = (std::max)(bd, MaxAbsDiffRect(*pr.first, *pr.second, br));
						ad = (std::max)(ad, MaxAbsDiff(*pr.first, *pr.second));
					}
					for (int y = br.y0; y < br.y1; ++y)
						for (int x = br.x0; x < br.x1; ++x)
							inRect = (std::max)(inRect, std::fabs(cpu.outputR.at(x, y) - masked.receivedR.at(x, y)));
				}
				else
				{
					bd = (std::max)(MaxAbsDiffRect(cpu.outputCb, gr.outputCb, br), MaxAbsDiffRect(cpu.outputCr, gr.outputCr, br));
					ad = (std::max)(MaxAbsDiff(cpu.outputCb, gr.outputCb), MaxAbsDiff(cpu.outputCr, gr.outputCr));
					for (int y = br.y0; y < br.y1; ++y)
						for (int x = br.x0; x < br.x1; ++x)
							inRect = (std::max)(inRect, std::fabs(cpu.outputCb.at(x, y) - masked.receivedCb.at(x, y)));
				}
				Logger::WriteMessage((tag + ": coded " + std::to_string(cd) + " bokeh-rect delivered " + std::to_string(bd) +
					" all delivered " + std::to_string(ad) + " bokeh repair " + std::to_string(inRect)).c_str());
				Assert::IsTrue(cd <= kParityTol, (W(tag) + Msg(": coded |GPU-CPU| %.6f", cd)).c_str());
				Assert::IsTrue(bd <= kParityTol, (W(tag) + Msg(": bokeh delivered |GPU-CPU| %.6f", bd)).c_str());
				Assert::IsTrue(ad <= kParityTol, (W(tag) + Msg(": delivered |GPU-CPU| %.6f", ad)).c_str());
				Assert::IsTrue(inRect > 0.05, (W(tag) + Msg(": bokeh rect delta %.6f is vacuous", inRect)).c_str());
			}
		}
	}

	// (G2-3, H1 a) The luma focus-change cells reach the chroma engine on the GPU as a texture with no readback: the
	// zero-copy luma path exports lumaCellDiagFlagsTex, and chroma FollowLuma masks from it equal the readback path (the
	// CPU vector from the diag readback) and the CPU engines (= the luma mask).
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG2_Warp_LumaFocusHandOffZeroCopy)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG2_Warp_LumaFocusHandOffZeroCopy)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		G2LumaFixture lf(true);
		const Config lc = MakePreset(Preset::Reference, Mode::On);
		const FrameProcessResult lcpu = TdV2ReferenceEngine(lc).ProcessFrame(lf.in);
		const GpuProcessResult lgpu = RunLumaGpu(ctx, lc, lf.in);
		const std::string lumaMask = MaskOf(lcpu.focusChangeCells);
		Assert::AreEqual(lumaMask, MaskOf(lgpu.focusChangeCells), L"luma focus-change mask CPU/GPU (readback)");
		Assert::IsTrue(CountOnes(lcpu.focusChangeCells) > 0, L"the luma rack fixture must flag at least one cell");
		G2LumaZeroCopy zc(ctx, lc, lf.in);
		Assert::IsTrue(zc.ok, L"zero-copy luma ProcessFrameGpu failed");
		Assert::IsNotNull(zc.out.lumaCellDiagFlagsTex, L"zero-copy luma must export lumaCellDiagFlagsTex (H1: no readback hand-off)");
		Assert::AreEqual(lf.cw, zc.out.lumaCellDiagFlagsTex->params.w, L"lumaCellDiagFlagsTex width = cellsW");
		Assert::AreEqual(lf.ch, zc.out.lumaCellDiagFlagsTex->params.h, L"lumaCellDiagFlagsTex height = cellsH");

		G2ChromaFixture cf(ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv422, SitingSpec::Left(), G2Kind::Static);
		Config c = ChromaCfg();
		c.chromaFocusChangeSource = ChromaFocusChangeSource::FollowLuma;
		ChromaProcessInput cin = cf.in;
		cin.lumaFocusChangeCells = &lcpu.focusChangeCells;
		const ChromaProcessResult cpu = TdV2ChromaEngine(c).ProcessFrame(cin, nullptr);
		ChromaProcessInput rin = cf.in;
		rin.lumaFocusChangeCells = &lgpu.focusChangeCells;
		const ChromaGpuProcessResult gRead = RunChromaGpuG2(ctx, c, rin, nullptr, nullptr);
		TdV2ChromaGpuEngine::LumaHandOffTextures lt;
		lt.cellDiagFlags = zc.out.lumaCellDiagFlagsTex;
		const ChromaGpuProcessResult gZero = RunChromaGpuG2(ctx, c, cf.in, nullptr, &lt);
		Logger::WriteMessage(("hand-off: luma " + lumaMask + " CPU " + MaskOf(cpu.focusChangeCells) + " GPU readback " +
			MaskOf(gRead.focusChangeCells) + " GPU zero-copy " + MaskOf(gZero.focusChangeCells)).c_str());
		Assert::AreEqual(lumaMask, MaskOf(cpu.focusChangeCells), L"CPU chroma FollowLuma mask = luma mask");
		Assert::AreEqual(lumaMask, MaskOf(gRead.focusChangeCells), L"GPU chroma FollowLuma (readback vector) mask = luma mask");
		Assert::AreEqual(lumaMask, MaskOf(gZero.focusChangeCells), L"GPU chroma FollowLuma (zero-copy texture) mask = luma mask");
		Assert::AreEqual(MaskString(ZeroDeltaCellsSited(gRead.codedDeltaCb, gRead.codedDeltaCr, cf.cw, cf.ch, 16, cf.siting, 2, 2)),
			MaskString(ZeroDeltaCellsSited(gZero.codedDeltaCb, gZero.codedDeltaCr, cf.cw, cf.ch, 16, cf.siting, 2, 2)),
			L"zero-copy and readback chroma deltas veto the same cells");
		Assert::IsTrue(MaxAbsDiff(gRead.codedDeltaCb, gZero.codedDeltaCb) == 0.0 && MaxAbsDiff(gRead.codedDeltaCr, gZero.codedDeltaCr) == 0.0,
			L"zero-copy and readback hand-offs must give identical chroma deltas");
		Assert::IsFalse(cpu.ownFocusDetectorRan || gRead.ownFocusDetectorRan || gZero.ownFocusDetectorRan, L"FollowLuma runs no chroma D3 detector");
	}

	// (G2-4, H1 b) "No map" guards on both engines: an empty or wrong-size explicit map, or a missing / empty / wrong-size
	// luma map (vector or texture) where the mode needs one, runs the chroma's own detector and engages a visible stand-in.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG2_Warp_FocusMapGuards)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG2_Warp_FocusMapGuards)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		G2ChromaFixture f(ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv422, SitingSpec::Left(), G2Kind::Rack);
		const Config own = ChromaCfg();
		const ChromaProcessResult ref = TdV2ChromaEngine(own).ProcessFrame(f.in, nullptr);
		const std::string ownMask = MaskOf(ref.focusChangeCells);
		Assert::IsTrue(ref.focusVetoCells > 0, L"guards: the own detector must flag the rack fixture");
		const std::vector<uint8_t> empty;
		const std::vector<uint8_t> shortMap(static_cast<size_t>(f.cw * f.ch - 1), 1u);
		struct Case { const char* name; ChromaFocusChangeSource src; const std::vector<uint8_t>* expl; const std::vector<uint8_t>* luma; bool needsLuma; };
		const Case cases[] = {
			{ "explicit empty", ChromaFocusChangeSource::Own, &empty, nullptr, false },
			{ "explicit short", ChromaFocusChangeSource::Own, &shortMap, nullptr, false },
			{ "FollowLuma no luma", ChromaFocusChangeSource::FollowLuma, nullptr, nullptr, true },
			{ "FollowLuma luma empty", ChromaFocusChangeSource::FollowLuma, nullptr, &empty, true },
			{ "FollowLuma luma short", ChromaFocusChangeSource::FollowLuma, nullptr, &shortMap, true },
			{ "LumaOrChroma luma empty", ChromaFocusChangeSource::LumaOrChroma, nullptr, &empty, true } };
		for (const Case& cs : cases)
		{
			Config c = own;
			c.chromaFocusChangeSource = cs.src;
			ChromaProcessInput in = f.in;
			in.explicitFocusChangeCells = cs.expl;
			in.lumaFocusChangeCells = cs.luma;
			StandInRegistry sc, sg;
			const ChromaProcessResult cpu = TdV2ChromaEngine(c).ProcessFrame(in, &sc);
			const ChromaGpuProcessResult gr = RunChromaGpuG2(ctx, c, in, &sg, nullptr);
			const std::string tag = cs.name;
			Logger::WriteMessage((tag + ": CPU " + MaskOf(cpu.focusChangeCells) + " (" + std::to_string(cpu.focusVetoCells) + ") GPU " +
				MaskOf(gr.focusChangeCells) + " (" + std::to_string(gr.focusVetoCells) + ") own " + ownMask).c_str());
			Assert::AreEqual(ref.focusVetoCells, cpu.focusVetoCells, (W(tag) + L": CPU flagged-cell count must equal its own detector").c_str());
			Assert::AreEqual(ref.focusVetoCells, gr.focusVetoCells, (W(tag) + L": GPU flagged-cell count must equal the own detector").c_str());
			Assert::AreEqual(ownMask, MaskOf(cpu.focusChangeCells), (W(tag) + L": CPU must fall back to its own detector").c_str());
			Assert::AreEqual(ownMask, MaskOf(gr.focusChangeCells), (W(tag) + L": GPU must fall back to its own detector").c_str());
			Assert::IsTrue(cpu.ownFocusDetectorRan && gr.ownFocusDetectorRan, (W(tag) + L": own detector must run on both").c_str());
			Assert::IsTrue(sc.IsActive(StandInKind::ChromaFocusMapAbsent), (W(tag) + L": CPU stand-in ChromaFocusMapAbsent").c_str());
			Assert::IsTrue(sg.IsActive(StandInKind::ChromaFocusMapAbsent), (W(tag) + L": GPU stand-in ChromaFocusMapAbsent").c_str());
		}
		// A wrong-size luma texture is "no map" too (zero-copy guard).
		{
			Config c = own;
			c.chromaFocusChangeSource = ChromaFocusChangeSource::FollowLuma;
			pl_tex bad = G2PlaneTex(ctx.gpu, TdV2Plane(f.cw + 1, f.ch, 1.0), false);
			TdV2ChromaGpuEngine::LumaHandOffTextures lt;
			lt.cellDiagFlags = bad;
			StandInRegistry sg;
			const ChromaGpuProcessResult gr = RunChromaGpuG2(ctx, c, f.in, &sg, &lt);
			pl_tex_destroy(ctx.gpu, &bad);
			Assert::AreEqual(ref.focusVetoCells, gr.focusVetoCells, L"wrong-size luma texture: GPU flagged-cell count = own detector");
			Assert::AreEqual(ownMask, MaskOf(gr.focusChangeCells), L"wrong-size luma texture: GPU own detector");
			Assert::IsTrue(sg.IsActive(StandInKind::ChromaFocusMapAbsent), L"wrong-size luma texture: stand-in");
		}
		// Control: a valid map engages no ChromaFocusMapAbsent.
		{
			StandInRegistry sc;
			ChromaProcessInput in = f.in;
			in.explicitFocusChangeCells = &f.noFocusChange;
			const ChromaProcessResult cpu = TdV2ChromaEngine(own).ProcessFrame(in, &sc);
			Assert::IsFalse(sc.IsActive(StandInKind::ChromaFocusMapAbsent), L"valid explicit map: no stand-in");
			Assert::AreEqual(static_cast<size_t>(0), cpu.focusVetoCells, L"valid all-zero explicit map replaces detection");
		}
	}

	// (G2-5, items 4 + 5) Config::chromaFocusChangeSource on the three rack fixtures and a static control: identical CPU /
	// GPU (readback and zero-copy) masks in every case and mode; Own and LumaOrChroma flag the colour-only change, FollowLuma
	// does NOT (asserted: the known limit of the speed option); LumaOrChroma and FollowLuma flag the luma-only change;
	// all modes flag the joint change; the static control flags nothing.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG2_Warp_FocusChangeSourceModes)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG2_Warp_FocusChangeSourceModes)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		Assert::IsTrue(Config{}.chromaFocusChangeSource == ChromaFocusChangeSource::Own, L"chromaFocusChangeSource must default to Own");
		struct Fx { const char* name; bool lumaRack; G2Kind chroma; bool expOwn, expLoc, expFl; };
		const Fx fixtures[] = {
			{ "(i) colour-only", false, G2Kind::Rack, true, true, false },
			{ "(ii) luma-only", true, G2Kind::Flat, false, true, true },
			{ "(iii) joint", true, G2Kind::Rack, true, true, true },
			{ "static", false, G2Kind::Static, false, false, false } };
		const Config lc = MakePreset(Preset::Reference, Mode::On);
		struct Res { std::string tag; ChromaFocusChangeSource src; std::vector<uint8_t> luma; ChromaProcessResult cpu; ChromaGpuProcessResult gRead, gZero; };
		std::vector<Res> all;
		for (const Fx& fx : fixtures)
		{
			G2LumaFixture lf(fx.lumaRack);
			const FrameProcessResult lcpu = TdV2ReferenceEngine(lc).ProcessFrame(lf.in);
			const GpuProcessResult lgpu = RunLumaGpu(ctx, lc, lf.in);
			Assert::AreEqual(MaskOf(lcpu.focusChangeCells), MaskOf(lgpu.focusChangeCells), (W(fx.name) + L": luma mask CPU/GPU").c_str());
			G2LumaZeroCopy zc(ctx, lc, lf.in);
			Assert::IsTrue(zc.ok, L"zero-copy luma failed");
			G2ChromaFixture cf(ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv422, SitingSpec::Left(), fx.chroma);
			for (ChromaFocusChangeSource src : { ChromaFocusChangeSource::Own, ChromaFocusChangeSource::LumaOrChroma, ChromaFocusChangeSource::FollowLuma })
			{
				Config c = ChromaCfg();
				c.chromaFocusChangeSource = src;
				ChromaProcessInput cin = cf.in;
				cin.lumaFocusChangeCells = &lcpu.focusChangeCells;
				const ChromaProcessResult cpu = TdV2ChromaEngine(c).ProcessFrame(cin, nullptr);
				ChromaProcessInput rin = cf.in;
				rin.lumaFocusChangeCells = &lgpu.focusChangeCells;
				const ChromaGpuProcessResult gRead = RunChromaGpuG2(ctx, c, rin, nullptr, nullptr);
				TdV2ChromaGpuEngine::LumaHandOffTextures lt;
				lt.cellDiagFlags = zc.out.lumaCellDiagFlagsTex;
				const ChromaGpuProcessResult gZero = RunChromaGpuG2(ctx, c, cf.in, nullptr, &lt);
				const std::string tag = std::string(fx.name) + " " + SourceName(src);
				Logger::WriteMessage((tag + ": luma " + MaskOf(lcpu.focusChangeCells) + " CPU " + MaskOf(cpu.focusChangeCells) +
					" GPU readback " + MaskOf(gRead.focusChangeCells) + " GPU zero-copy " + MaskOf(gZero.focusChangeCells)).c_str());
				// Behaviour on the existing counters first (CPU / GPU paths and the expected flagging per mode).
				Assert::AreEqual(cpu.focusVetoCells, gRead.focusVetoCells, (W(tag) + L": focusVetoCells CPU / GPU readback").c_str());
				Assert::AreEqual(cpu.focusVetoCells, gZero.focusVetoCells, (W(tag) + L": focusVetoCells CPU / GPU zero-copy").c_str());
				const bool expect = src == ChromaFocusChangeSource::Own ? fx.expOwn : (src == ChromaFocusChangeSource::LumaOrChroma ? fx.expLoc : fx.expFl);
				if (expect)
					Assert::IsTrue(cpu.focusVetoCells > 0, (W(tag) + L": must flag at least one cell").c_str());
				else
					Assert::AreEqual(static_cast<size_t>(0), cpu.focusVetoCells, (W(tag) + L": must flag no cell").c_str());
				all.push_back({ tag, src, lcpu.focusChangeCells, cpu, gRead, gZero });
			}
		}
		// Then the per-cell masks and the detector flag (TD pkg G2 result fields).
		for (const Res& r : all)
		{
			const std::wstring tag = W(r.tag);
			Assert::AreEqual(r.luma.size(), r.cpu.focusChangeCells.size(), (tag + L": CPU mask size").c_str());
			Assert::AreEqual(MaskOf(r.cpu.focusChangeCells), MaskOf(r.gRead.focusChangeCells), (tag + L": CPU / GPU readback mask").c_str());
			Assert::AreEqual(MaskOf(r.cpu.focusChangeCells), MaskOf(r.gZero.focusChangeCells), (tag + L": CPU / GPU zero-copy mask").c_str());
			Assert::AreEqual(r.cpu.focusVetoCells, CountOnes(r.cpu.focusChangeCells), (tag + L": mask count").c_str());
			const bool d3Expected = r.src != ChromaFocusChangeSource::FollowLuma;
			Assert::AreEqual(d3Expected, r.cpu.ownFocusDetectorRan, (tag + L": CPU own detector ran").c_str());
			Assert::AreEqual(d3Expected, r.gZero.ownFocusDetectorRan, (tag + L": GPU own detector ran").c_str());
			if (r.src == ChromaFocusChangeSource::LumaOrChroma)
				for (size_t i = 0; i < r.luma.size(); ++i)
					if (r.luma[i] != 0u)
						Assert::IsTrue(r.cpu.focusChangeCells[i] != 0u, (tag + L": LumaOrChroma must contain every luma cell").c_str());
		}
	}

	// (G2-6, M5 second part) Lean luma reuse (chromaReuseLumaWeights + enableLeanChromaLumaReuse): CPU and GPU identical,
	// the luma veto applied (FollowLuma, no D3 passes) and visible (ChromaFocusOwnDetectorOff) on both engines.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG2_Warp_LeanReuseFollowsLumaBothEngines)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG2_Warp_LeanReuseFollowsLumaBothEngines)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		Config lc = MakePreset(Preset::Reference, Mode::On);
		lc.chromaReuseLumaWeights = true;
		lc.enableLeanChromaLumaReuse = true;
		Config c = ChromaCfg();
		c.chromaReuseLumaWeights = true;
		c.enableLeanChromaLumaReuse = true;
		for (int fx = 0; fx < 2; ++fx)
		{
			const bool colourOnly = fx == 0;
			const std::string tag = colourOnly ? "lean (i) colour-only" : "lean (iii) joint";
			G2LumaFixture lf(!colourOnly);
			const FrameProcessResult lcpu = TdV2ReferenceEngine(lc).ProcessFrame(lf.in);
			TdV2GpuEngine leng(lc);
			const GpuProcessResult lgpu = leng.ProcessFrame(ctx.gpu, ctx.dispatch, lf.in, nullptr, nullptr);
			Assert::IsTrue(lgpu.succeeded, L"lean: luma GPU failed");
			G2ChromaFixture cf(ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv422, SitingSpec::Left(), G2Kind::Rack);
			ChromaProcessInput cin = cf.in;
			cin.lumaCellWeights = &lcpu.lumaCellWeights;
			cin.lumaRefRoles = lcpu.lumaRefRoles;
			cin.lumaActiveRefCount = lcpu.lumaActiveRefCount;
			cin.lumaFocusChangeCells = &lcpu.focusChangeCells;
			StandInRegistry sc, sg;
			const ChromaProcessResult cpu = TdV2ChromaEngine(c).ProcessFrame(cin, &sc);
			ChromaProcessInput gin = cf.in;
			gin.lumaRefRoles = lcpu.lumaRefRoles;
			gin.lumaActiveRefCount = lcpu.lumaActiveRefCount;
			TdV2ChromaGpuEngine::LumaHandOffTextures lt;
			lt.cellWeights = leng.LastLumaCellWeightsTex();
			lt.cellDiagC = leng.LastLumaCellDiagCTex();
			lt.cellDiagFlags = leng.LastLumaCellDiagFlagsTex();
			const ChromaGpuProcessResult gr = RunChromaGpuG2(ctx, c, gin, &sg, &lt);
			leng.Release(ctx.gpu);
			Logger::WriteMessage((tag + ": luma " + MaskOf(lcpu.focusChangeCells) + " CPU " + MaskOf(cpu.focusChangeCells) + " (" +
				std::to_string(cpu.focusVetoCells) + ") GPU " + MaskOf(gr.focusChangeCells) + " (" + std::to_string(gr.focusVetoCells) +
				") GPU lean " + std::to_string(gr.usedLeanLumaReuse)).c_str());
			Assert::IsTrue(gr.usedLeanLumaReuse, (W(tag) + L": precondition - the GPU must take the lean path").c_str());
			Assert::AreEqual(MaskOf(cpu.focusChangeCells), MaskOf(gr.focusChangeCells), (W(tag) + L": lean mask CPU / GPU").c_str());
			Assert::AreEqual(cpu.focusVetoCells, gr.focusVetoCells, (W(tag) + L": lean focusVetoCells CPU / GPU").c_str());
			Assert::AreEqual(MaskOf(lcpu.focusChangeCells), MaskOf(cpu.focusChangeCells), (W(tag) + L": lean chroma follows the luma cells").c_str());
			Assert::IsFalse(cpu.ownFocusDetectorRan || gr.ownFocusDetectorRan, (W(tag) + L": lean runs no chroma D3 detector").c_str());
			Assert::IsTrue(sc.IsActive(StandInKind::ChromaFocusOwnDetectorOff), (W(tag) + L": CPU stand-in ChromaFocusOwnDetectorOff").c_str());
			Assert::IsTrue(sg.IsActive(StandInKind::ChromaFocusOwnDetectorOff), (W(tag) + L": GPU stand-in ChromaFocusOwnDetectorOff").c_str());
			if (!colourOnly)
				Assert::IsTrue(CountOnes(cpu.focusChangeCells) > 0, (W(tag) + L": the joint rack must be vetoed under lean").c_str());
			else
				Assert::AreEqual(static_cast<size_t>(0), CountOnes(cpu.focusChangeCells), (W(tag) + L": colour-only is not seen under lean (known limit)").c_str());
		}
	}

	// (G2-7, M6) SC-05 field off in RealTime + a half-res band memo bypasses the memo (native bands, visible BandMemoW2)
	// instead of failing the frame; the opposite mismatch (field on + a full-res memo) bypasses as before.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG2_Warp_BandMemoMismatchBypassBothDirections)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG2_Warp_BandMemoMismatchBypassBothDirections)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		FeedFixture f;
		const TdV2Plane memoFull = DecomposeActiveBands(f.valley, ActiveRect::Full(f.w, f.h)).L;
		TdV2Plane memoHalf((f.w + 1) / 2, (f.h + 1) / 2, 0.0);
		for (int y = 0; y < memoHalf.h; ++y)
			for (int x = 0; x < memoHalf.w; ++x)
				memoHalf.at(x, y) = memoFull.at((std::min)(f.w - 1, 2 * x), (std::min)(f.h - 1, 2 * y));
		for (int dir = 0; dir < 2; ++dir)
		{
			Config c = MakePreset(Preset::RealTime, Mode::On);
			c.enableHalfResLowBandSplit = (dir == 1);
			const TdV2Plane& memo = (dir == 0) ? memoHalf : memoFull;
			const std::string tag = dir == 0 ? "field off + half memo" : "field on + full memo";
			G2LumaZeroCopy base(ctx, c, f.in);
			Assert::IsTrue(base.ok, (W(tag) + L": baseline failed").c_str());
			StandInRegistry st;
			G2LumaZeroCopy withMemo(ctx, c, f.in, &st, &memo);
			Assert::IsTrue(withMemo.ok, (W(tag) + L": a mismatched memo must be bypassed, not fail the frame").c_str());
			Assert::IsFalse(withMemo.out.usedExternalBandMemo, (W(tag) + L": the mismatched memo must not be used").c_str());
			Assert::IsTrue(st.IsActive(StandInKind::BandMemoW2), (W(tag) + L": visible BandMemoW2").c_str());
			const double d = MaxAbsDiff(base.outputY, withMemo.outputY);
			Assert::IsTrue(d == 0.0, (W(tag) + Msg(": bypass output must equal the native bands (%.6g)", d)).c_str());
		}
	}

	// ======== TD package G2 audit SHOULD fixes (G2-parity2-audit.md SHOULD-1..3) ========

	// (SHOULD-1) TdV2GpuEngine::LastLumaCellDiagFlagsTex() returns the flags written by the LAST frame and null after an
	// abstain frame (resync, flash), so stale luma focus cells never reach chroma; the per-frame output field agrees.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG2_Warp_LumaDiagFlagsAccessorFreshPerFrame)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG2_Warp_LumaDiagFlagsAccessorFreshPerFrame)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		G2LumaFixture lf(true);
		const Config lc = MakePreset(Preset::Reference, Mode::On);
		TdV2GpuEngine eng(lc);
		const GpuProcessResult r1 = eng.ProcessFrame(ctx.gpu, ctx.dispatch, lf.in, nullptr, nullptr);
		Assert::IsTrue(r1.succeeded, L"frame 1 failed");
		Assert::IsNotNull(eng.LastLumaCellDiagFlagsTex(), L"frame 1 wrote diag flags: the accessor must return them");
		for (int k = 0; k < 2; ++k)
		{
			FrameProcessInput ab = lf.in;
			ab.seq = lf.in.seq + 1u + static_cast<uint64_t>(k);
			if (k == 0) ab.isResync = true; else ab.isFlash = true;
			const GpuProcessResult r2 = eng.ProcessFrame(ctx.gpu, ctx.dispatch, ab, nullptr, nullptr);
			Assert::IsTrue(r2.succeeded, L"abstain frame failed");
			Assert::IsNull(eng.LastLumaCellDiagFlagsTex(),
				k == 0 ? L"after a resync frame the accessor must not return the previous frame's flags"
				       : L"after a flash frame the accessor must not return the previous frame's flags");
			const GpuProcessResult r3 = eng.ProcessFrame(ctx.gpu, ctx.dispatch, lf.in, nullptr, nullptr);
			Assert::IsTrue(r3.succeeded, L"recovery frame failed");
			Assert::IsNotNull(eng.LastLumaCellDiagFlagsTex(), L"a processed frame sets the accessor again");
		}
		eng.Release(ctx.gpu);
		// Zero-copy: the per-frame output field is null on a resync frame too.
		G2LumaZeroCopy zc(ctx, lc, lf.in);
		Assert::IsTrue(zc.ok && zc.out.lumaCellDiagFlagsTex != nullptr, L"zero-copy frame 1 must export the flags");
		Assert::IsTrue(zc.eng.LastLumaCellDiagFlagsTex() == zc.out.lumaCellDiagFlagsTex, L"accessor = this frame's output field");
	}

	// (SHOULD-2) Under Own no luma map is wanted: a wrong-size luma texture is ignored WITHOUT a ChromaFocusMapAbsent stand-in on
	// the GPU, exactly like the CPU (same mask, same registry state); under FollowLuma the same texture does engage it.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG2_Warp_OwnIgnoresLumaTextureSilentlyLikeCpu)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG2_Warp_OwnIgnoresLumaTextureSilentlyLikeCpu)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		G2ChromaFixture f(ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv422, SitingSpec::Left(), G2Kind::Rack);
		pl_tex bad = G2PlaneTex(ctx.gpu, TdV2Plane(f.cw + 1, f.ch, 1.0), false);
		TdV2ChromaGpuEngine::LumaHandOffTextures lt;
		lt.cellDiagFlags = bad;
		const Config own = ChromaCfg();
		StandInRegistry sc, sg;
		const ChromaProcessResult cpu = TdV2ChromaEngine(own).ProcessFrame(f.in, &sc);
		const ChromaGpuProcessResult gr = RunChromaGpuG2(ctx, own, f.in, &sg, &lt);
		Config fl = own;
		fl.chromaFocusChangeSource = ChromaFocusChangeSource::FollowLuma;
		StandInRegistry sf;
		const ChromaGpuProcessResult gf = RunChromaGpuG2(ctx, fl, f.in, &sf, &lt);
		pl_tex_destroy(ctx.gpu, &bad);
		Assert::AreEqual(MaskOf(cpu.focusChangeCells), MaskOf(gr.focusChangeCells), L"Own: CPU / GPU mask");
		Assert::IsFalse(sc.IsActive(StandInKind::ChromaFocusMapAbsent), L"Own: the CPU engages no ChromaFocusMapAbsent");
		Assert::IsFalse(sg.IsActive(StandInKind::ChromaFocusMapAbsent), L"Own: the GPU must not claim a missing luma map it does not use");
		Assert::IsTrue(sf.IsActive(StandInKind::ChromaFocusMapAbsent), L"FollowLuma: the wrong-size texture is a visible missing map");
	}

	// (SHOULD-3 a) Border cells: an odd 122x58 frame with an odd-edged offset active rect, coded 4:2:0 Center and 4:2:2 Left;
	// CPU and GPU zero-delta masks, counters and effective masks are identical (the siting rule incl. the clamped last cells).
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG2_Warp_ChromaRackBordersOddSizeOffsetActive)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG2_Warp_ChromaRackBordersOddSizeOffsetActive)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		struct Case { const char* name; ChromaSubsampling coded; SitingSpec siting; };
		const Case cases[] = { { "420C odd", ChromaSubsampling::Yuv420, SitingSpec::Center() },
		                       { "422L odd", ChromaSubsampling::Yuv422, SitingSpec::Left() } };
		const ActiveRect act{ 3, 5, 119, 55 };
		size_t flaggedTotal = 0;
		for (const Case& cs : cases)
		{
			for (int s = 0; s < 2; ++s)
			{
				G2ChromaFixture f(cs.coded, DeliveredChromaFormat::Yuv422, cs.siting, s == 0 ? G2Kind::Rack : G2Kind::Static);
				G2Resize(f, 122, 58, act, s == 0 ? G2Kind::Rack : G2Kind::Static);
				const Config c = ChromaCfg();
				const ChromaProcessResult cpu = TdV2ChromaEngine(c).ProcessFrame(f.in, nullptr);
				const ChromaGpuProcessResult gr = RunChromaGpu(ctx, c, f.in);
				const int sx = SubsampleX(cs.coded), sy = SubsampleY(cs.coded);
				const std::string mc = MaskString(ZeroDeltaCellsSited(cpu.codedDeltaCb, cpu.codedDeltaCr, f.cw, f.ch, 16, cs.siting, sx, sy));
				const std::string mg = MaskString(ZeroDeltaCellsSited(gr.codedDeltaCb, gr.codedDeltaCr, f.cw, f.ch, 16, cs.siting, sx, sy));
				const std::string tag = std::string(cs.name) + (s == 0 ? " rack" : " static");
				Logger::WriteMessage((tag + ": cells " + std::to_string(f.cw) + "x" + std::to_string(f.ch) + " coded " +
					std::to_string(f.cW) + "x" + std::to_string(f.cH) + " CPU " + mc + " (" + std::to_string(cpu.focusVetoCells) +
					") GPU " + mg + " (" + std::to_string(gr.focusVetoCells) + ") effective CPU " + MaskOf(cpu.focusChangeCells) +
					" GPU " + MaskOf(gr.focusChangeCells)).c_str());
				Assert::AreEqual(mc, mg, (W(tag) + L": zero-delta cell mask CPU/GPU").c_str());
				Assert::AreEqual(cpu.focusVetoCells, gr.focusVetoCells, (W(tag) + L": focusVetoCells CPU/GPU").c_str());
				Assert::AreEqual(MaskOf(cpu.focusChangeCells), MaskOf(gr.focusChangeCells), (W(tag) + L": effective mask CPU/GPU").c_str());
				if (s == 0)
					flaggedTotal += cpu.focusVetoCells;
				else
					Assert::AreEqual(static_cast<size_t>(0), cpu.focusVetoCells, (W(tag) + L": a static scene flags no cell").c_str());
			}
		}
		Assert::IsTrue(flaggedTotal > 0, L"odd-size rack fixtures must flag at least one cell (non-vacuity)");
	}

	// (SHOULD-3 b) Config::chromaFocusChangeSource on a coded 4:2:2 source: identical CPU / GPU readback / GPU zero-copy masks in
	// every mode; Own + LumaOrChroma flag the colour-only change, FollowLuma does not; LumaOrChroma / FollowLuma flag luma-only.
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG2_Warp_FocusChangeSourceModesCoded422)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG2_Warp_FocusChangeSourceModesCoded422)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		struct Fx { const char* name; bool lumaRack; G2Kind chroma; bool expOwn, expLoc, expFl; };
		const Fx fixtures[] = {
			{ "422 (i) colour-only", false, G2Kind::Rack, true, true, false },
			{ "422 (ii) luma-only", true, G2Kind::Flat, false, true, true },
			{ "422 (iii) joint", true, G2Kind::Rack, true, true, true } };
		const Config lc = MakePreset(Preset::Reference, Mode::On);
		for (const Fx& fx : fixtures)
		{
			G2LumaFixture lf(fx.lumaRack);
			const FrameProcessResult lcpu = TdV2ReferenceEngine(lc).ProcessFrame(lf.in);
			const GpuProcessResult lgpu = RunLumaGpu(ctx, lc, lf.in);
			G2LumaZeroCopy zc(ctx, lc, lf.in);
			Assert::IsTrue(zc.ok, L"zero-copy luma failed");
			G2ChromaFixture cf(ChromaSubsampling::Yuv422, DeliveredChromaFormat::Yuv422, SitingSpec::Left(), fx.chroma);
			for (ChromaFocusChangeSource src : { ChromaFocusChangeSource::Own, ChromaFocusChangeSource::LumaOrChroma, ChromaFocusChangeSource::FollowLuma })
			{
				Config c = ChromaCfg();
				c.chromaFocusChangeSource = src;
				ChromaProcessInput cin = cf.in;
				cin.lumaFocusChangeCells = &lcpu.focusChangeCells;
				const ChromaProcessResult cpu = TdV2ChromaEngine(c).ProcessFrame(cin, nullptr);
				ChromaProcessInput rin = cf.in;
				rin.lumaFocusChangeCells = &lgpu.focusChangeCells;
				const ChromaGpuProcessResult gRead = RunChromaGpuG2(ctx, c, rin, nullptr, nullptr);
				TdV2ChromaGpuEngine::LumaHandOffTextures lt;
				lt.cellDiagFlags = zc.out.lumaCellDiagFlagsTex;
				const ChromaGpuProcessResult gZero = RunChromaGpuG2(ctx, c, cf.in, nullptr, &lt);
				const std::string tag = std::string(fx.name) + " " + SourceName(src);
				Logger::WriteMessage((tag + ": luma " + MaskOf(lcpu.focusChangeCells) + " CPU " + MaskOf(cpu.focusChangeCells) +
					" GPU readback " + MaskOf(gRead.focusChangeCells) + " GPU zero-copy " + MaskOf(gZero.focusChangeCells)).c_str());
				Assert::AreEqual(MaskOf(cpu.focusChangeCells), MaskOf(gRead.focusChangeCells), (W(tag) + L": CPU / GPU readback mask").c_str());
				Assert::AreEqual(MaskOf(cpu.focusChangeCells), MaskOf(gZero.focusChangeCells), (W(tag) + L": CPU / GPU zero-copy mask").c_str());
				Assert::AreEqual(cpu.focusVetoCells, gRead.focusVetoCells, (W(tag) + L": focusVetoCells CPU / GPU").c_str());
				const bool expect = src == ChromaFocusChangeSource::Own ? fx.expOwn : (src == ChromaFocusChangeSource::LumaOrChroma ? fx.expLoc : fx.expFl);
				if (expect)
					Assert::IsTrue(cpu.focusVetoCells > 0, (W(tag) + L": must flag at least one cell").c_str());
				else
					Assert::AreEqual(static_cast<size_t>(0), cpu.focusVetoCells, (W(tag) + L": must flag no cell").c_str());
			}
		}
	}
};
}
