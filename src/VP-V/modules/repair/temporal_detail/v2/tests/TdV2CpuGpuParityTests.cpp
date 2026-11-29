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
//       scene flags none): with chromaFollowsLumaFocusChange false via the GPU D3 twin of the CPU E3 (cell mean of
//       D3^2), and with it true via the luma-to-chroma handoff (both chroma masks equal the luma focus-change mask).
//   (d) Reference CPU output and both GPU presets at their preset values are byte-identical to the base 169665880
//       (digests quantised to 1e-6 codes, taken on the inert scaffold).
//   (e) The ShortcutLedger SC-05 entry names the field and says both engines honour it.
// Synthetic fixtures only; every positive claim has a same-input negative control.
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

	// (c, option b) Config::chromaFollowsLumaFocusChange: the caller hands the luma focus-change cells to both chroma
	// engines as explicitFocusChangeCells; the CPU and GPU chroma masks equal the luma mask (no chroma-side detector).
	BEGIN_TEST_METHOD_ATTRIBUTE(ParityG_Warp_ChromaFollowsLumaFocusChange)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ParityG_Warp_ChromaFollowsLumaFocusChange)
	{
		using namespace TdV2CpuGpuParityNs;
		WarpContext ctx;
		Assert::IsFalse(Config{}.chromaFollowsLumaFocusChange, L"chromaFollowsLumaFocusChange must default to false");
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
		c.chromaFollowsLumaFocusChange = true;
		// The caller contract (test fixture = caller): pass the luma cells only while the fallback switch is on.
		ChromaProcessInput cin = cf.in;
		if (c.chromaFollowsLumaFocusChange && c.enableChromaRackFocusFallback)
			cin.explicitFocusChangeCells = &lcpu.focusChangeCells;
		ChromaProcessInput gin = cf.in;
		if (c.chromaFollowsLumaFocusChange && c.enableChromaRackFocusFallback)
			gin.explicitFocusChangeCells = &lgpu.focusChangeCells;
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
};
}
