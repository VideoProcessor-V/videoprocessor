// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Real-Stream Milestone 2B (Shared kFocusMap Analytical Bokeh Gate & Chroma Focus-Map Reuse):
//   1. ShallowDofBokehKeepsLowMidRepairBlocksHighBandAndRackFocus:
//      Real FocusMap::ComputeGrid -> FocusCellsFrom -> TdHostFrameInput::InFocusConfCells() on split-frame shallow-DoF
//      scene (left sharp in-focus, right optically defocused sigma_psf=3.0 px bokeh with coarse Delta=12 banding + grain,
//      rack-focus frame, and smooth planar sky ramp), plus ungated negative control on the exact same inputs.
//   2. ChromaFocusMapReuseSavesDispatchesAndMatchesWarp:
//      Default-OFF contract check, Luma + Chroma reference-vs-WARP parity (< 1e-2 codes), Chroma focus-map reuse
//      skipping private td_v2_c1_focus_eval dispatch (dispatches strictly reduced + reusedLumaFocusMap == true),
//      and persistent VRAM budget >= actual allocated bytes on both Luma and Chroma GPU engines.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/modules/input/source_analysis/focus_map/FocusMap.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2SharedProducts.h>
#include <VP-V/modules/repair/temporal_detail/v2/tests/TdV2ChromaFp32ParityBound.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2M2bBokehNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;

	template<typename... Args>
	static std::wstring WMsg(const char* fmt, Args... args)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, args...);
		std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	struct DeterministicRng
	{
		uint64_t s = 0x2b00cafe12345678ull;
		uint64_t NextU64()
		{
			uint64_t z = (s += 0x9e3779b97f4a7c15ull);
			z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
			z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
			return z ^ (z >> 31);
		}
		double NextUniform() { return static_cast<double>(NextU64() >> 11) * (1.0 / 9007199254740992.0); }
		double NextGauss()
		{
			const double u1 = (std::max)(1e-12, NextUniform());
			const double u2 = NextUniform();
			return std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * kPi * u2);
		}
	};

	static TdV2Plane SeparableGaussBlur(const TdV2Plane& src, double sigma)
	{
		if (sigma <= 1e-6)
			return src;
		const int rad = VpUnit::BandFromBase::Radius(sigma, 3.0, true, 0.0);
		std::vector<double> w(static_cast<size_t>(2 * rad + 1), 0.0);
		for (int k = -rad; k <= rad; ++k)
			w[static_cast<size_t>(k + rad)] = VpUnit::BandFromBase::Weight(k, sigma, rad);

		TdV2Plane tmp(src.w, src.h, 0.0);
		for (int y = 0; y < src.h; ++y)
		{
			for (int x = 0; x < src.w; ++x)
			{
				double acc = 0.0;
				for (int k = -rad; k <= rad; ++k)
				{
					const int sx = (std::max)(0, (std::min)(src.w - 1, x + k));
					acc += w[static_cast<size_t>(k + rad)] * src.at(sx, y);
				}
				tmp.at(x, y) = acc;
			}
		}
		TdV2Plane dst(src.w, src.h, 0.0);
		for (int y = 0; y < src.h; ++y)
		{
			for (int x = 0; x < src.w; ++x)
			{
				double acc = 0.0;
				for (int k = -rad; k <= rad; ++k)
				{
					const int sy = (std::max)(0, (std::min)(src.h - 1, y + k));
					acc += w[static_cast<size_t>(k + rad)] * tmp.at(x, sy);
				}
				dst.at(x, y) = acc;
			}
		}
		return dst;
	}

	struct FocusStatsBundle
	{
		std::vector<float> stats;
		std::vector<float> sum2;
		std::vector<float> sum4;
	};

	static FocusStatsBundle MeasureFocusStats(const TdV2Plane& img, double grainVar, const FocusMap::Geometry& g)
	{
		FocusStatsBundle b;
		const size_t nBlk = g.Blocks();
		b.stats.assign(nBlk * RegionEvidence::kPrecursorChannels, 0.0f);

		std::vector<float> edge(static_cast<size_t>(img.w) * static_cast<size_t>(img.h), 0.0f);
		for (int y = 0; y < img.h; ++y)
		{
			const int ym = (std::max)(0, y - 1);
			const int yp = (std::min)(img.h - 1, y + 1);
			for (int x = 0; x < img.w; ++x)
			{
				const int xm = (std::max)(0, x - 1);
				const int xp = (std::min)(img.w - 1, x + 1);
				const double gx =
					-img.at(xm, ym) + img.at(xp, ym)
					- 2.0 * img.at(xm, y) + 2.0 * img.at(xp, y)
					- img.at(xm, yp) + img.at(xp, yp);
				const double gy =
					-img.at(xm, ym) - 2.0 * img.at(x, ym) - img.at(xp, ym)
					+ img.at(xm, yp) + 2.0 * img.at(x, yp) + img.at(xp, yp);
				edge[static_cast<size_t>(y) * img.w + x] = static_cast<float>(std::hypot(gx, gy));
			}
		}
		FocusMap::EdgeSums(g, reinterpret_cast<const uint8_t*>(edge.data()), b.sum2, b.sum4);

		const ThreeBandPlanes bands = DecomposeActiveBands(img, ActiveRect::Full(img.w, img.h), nullptr);
		const TdV2Plane bgLow = SeparableGaussBlur(bands.L, 12.0);
		for (int by = 0; by < g.gh; ++by)
		{
			const int y0 = by * g.block;
			const int y1 = (std::min)(img.h, y0 + g.block);
			for (int bx = 0; bx < g.gw; ++bx)
			{
				const int x0 = bx * g.block;
				const int x1 = (std::min)(img.w, x0 + g.block);
				double e1 = 0.0, e2 = 0.0, e3 = 0.0;
				int cnt = 0;
				for (int y = y0; y < y1; ++y)
				{
					for (int x = x0; x < x1; ++x)
					{
						const double vh = bands.H.at(x, y);
						const double vm = bands.M.at(x, y);
						const double vd = bands.L.at(x, y) - bgLow.at(x, y);
						e1 += vh * vh;
						e2 += vm * vm;
						e3 += vd * vd;
						++cnt;
					}
				}
				const double inv = (cnt > 0) ? (1.0 / cnt) : 0.0;
				float* dst = b.stats.data() + (static_cast<size_t>(by) * g.gw + bx) * RegionEvidence::kPrecursorChannels;
				dst[RegionEvidence::kCoverage] = 1.0f;
				dst[RegionEvidence::kStatN] = static_cast<float>(grainVar);
				dst[RegionEvidence::kE1] = static_cast<float>(e1 * inv);
				dst[RegionEvidence::kE2] = static_cast<float>(e2 * inv);
				dst[RegionEvidence::kE3] = static_cast<float>(e3 * inv);
			}
		}
		return b;
	}

	static std::vector<uint8_t> PackFocusBlocks(const std::vector<FocusMap::Block>& blocks)
	{
		std::vector<uint8_t> bytes(blocks.size() * FocusMap::kBytesPerBlock, 0u);
		for (size_t i = 0; i < blocks.size(); ++i)
			FocusMap::Pack(blocks[i], bytes.data() + i * FocusMap::kBytesPerBlock);
		return bytes;
	}

	static double ComputeMseRect(const TdV2Plane& a, const TdV2Plane& b, int x0, int y0, int x1, int y1)
	{
		double s = 0.0;
		size_t n = 0;
		for (int y = y0; y < y1; ++y)
		{
			for (int x = x0; x < x1; ++x)
			{
				const double d = a.at(x, y) - b.at(x, y);
				s += d * d;
				++n;
			}
		}
		return n > 0 ? (s / n) : 0.0;
	}

	static double ComputeMaxAbsDiffRect(const TdV2Plane& a, const TdV2Plane& b, int x0, int y0, int x1, int y1)
	{
		double mx = 0.0;
		for (int y = y0; y < y1; ++y)
			for (int x = x0; x < x1; ++x)
				mx = (std::max)(mx, std::abs(a.at(x, y) - b.at(x, y)));
		return mx;
	}

	static double GainDb(double mseBefore, double mseAfter)
	{
		return 10.0 * std::log10((mseBefore + 1e-12) / (mseAfter + 1e-12));
	}

	static CellMotionField MakeStillMotion(int cellsW, int cellsH)
	{
		CellMotionField mf;
		mf.cellsW = cellsW;
		mf.cellsH = cellsH;
		const size_t n = static_cast<size_t>(cellsW) * cellsH;
		mf.vx.assign(n, 0.0);
		mf.vy.assign(n, 0.0);
		mf.camVx.assign(n, 0.0);
		mf.camVy.assign(n, 0.0);
		mf.cls.assign(n, RegionMotionClass::Still);
		mf.valid.assign(n, 1u);
		mf.confidence.assign(n, 1.0);
		mf.fbErrorPx.assign(n, 0.0);
		return mf;
	}

	struct ShallowDofScene
	{
		int w = 192;
		int h = 128;
		int splitX = 96;
		int skyH = 32;
		double grainSigma = 3.5;
		double quantStep = 12.0;

		TdV2Plane truthCleanY;
		TdV2Plane curCleanY;
		TdV2Plane curRecY;
		TdV2Plane refPrevCleanY;
		TdV2Plane refNextCleanY;
		TdV2Plane rackFocusRefCleanY;
		TdV2Plane ownGrainY;

		TdV2Plane truthCleanCb, truthCleanCr;
		TdV2Plane curCleanCb, curCleanCr;
		TdV2Plane curRecCb, curRecCr;
		TdV2Plane refPrevCleanCb, refPrevCleanCr;
		TdV2Plane refNextCleanCb, refNextCleanCr;
	};

	static ShallowDofScene BuildShallowDofScene()
	{
		ShallowDofScene sc;
		const int W = sc.w, H = sc.h;
		TdV2Plane sharpFull(W, H, 512.0);
		TdV2Plane bokehSource(W, H, 512.0);

		for (int y = 0; y < H; ++y)
		{
			for (int x = 0; x < W; ++x)
			{
				if (y < sc.skyH)
				{
					const double sky = 480.0 + 0.12 * x + 0.12 * y;
					sharpFull.at(x, y) = sky;
					bokehSource.at(x, y) = sky;
				}
				else
				{
					const int tileX = (x / 16) % 2;
					const int tileY = (y / 16) % 2;
					const double checker = ((tileX ^ tileY) != 0) ? 90.0 : -90.0;
					const double fineTex = 28.0 * std::sin(0.9 * x + 0.4 * y) + 22.0 * std::cos(1.3 * y - 0.5 * x);
					const double midTex = 35.0 * std::sin(0.22 * x) * std::cos(0.18 * y);
					sharpFull.at(x, y) = 512.0 + checker + fineTex + midTex;

					const double bx = static_cast<double>(x - sc.splitX);
					const double by = static_cast<double>(y - sc.skyH);
					const double broadWave = 140.0 * std::sin(0.14 * bx + 0.10 * by) + 120.0 * std::cos(0.11 * by - 0.13 * bx);
					const double sharpEdges = ((((x / 8) ^ (y / 8)) & 1) != 0) ? 75.0 : -75.0;
					bokehSource.at(x, y) = 512.0 + broadWave + sharpEdges;
				}
			}
		}

		const TdV2Plane bokehBlurred = SeparableGaussBlur(bokehSource, 3.0);
		sc.truthCleanY = TdV2Plane(W, H, 512.0);
		sc.rackFocusRefCleanY = TdV2Plane(W, H, 512.0);
		for (int y = 0; y < H; ++y)
		{
			for (int x = 0; x < W; ++x)
			{
				if (y < sc.skyH || x < sc.splitX)
				{
					sc.truthCleanY.at(x, y) = sharpFull.at(x, y);
					sc.rackFocusRefCleanY.at(x, y) = sharpFull.at(x, y);
				}
				else
				{
					sc.truthCleanY.at(x, y) = bokehBlurred.at(x, y);
					sc.rackFocusRefCleanY.at(x, y) = bokehSource.at(x, y);
				}
			}
		}

		const ThreeBandPlanes truthBands = DecomposeActiveBands(sc.truthCleanY, ActiveRect::Full(W, H), nullptr);
		sc.curCleanY = TdV2Plane(W, H, 0.0);
		sc.refPrevCleanY = TdV2Plane(W, H, 0.0);
		sc.refNextCleanY = TdV2Plane(W, H, 0.0);
		sc.ownGrainY = TdV2Plane(W, H, 0.0);
		sc.curRecY = TdV2Plane(W, H, 0.0);

		DeterministicRng rng;
		for (int y = 0; y < H; ++y)
		{
			for (int x = 0; x < W; ++x)
			{
				const double tr = sc.truthCleanY.at(x, y);
				if (y < sc.skyH)
				{
					sc.curCleanY.at(x, y) = tr;
				}
				else if (x < sc.splitX)
				{
					const double atten = truthBands.L.at(x, y) + 0.55 * truthBands.M.at(x, y) + 0.35 * truthBands.H.at(x, y);
					sc.curCleanY.at(x, y) = std::round(atten / sc.quantStep) * sc.quantStep;
				}
				else
				{
					sc.curCleanY.at(x, y) = std::round(tr / sc.quantStep) * sc.quantStep;
				}
				sc.refPrevCleanY.at(x, y) = tr + 0.4 * rng.NextGauss();
				sc.refNextCleanY.at(x, y) = tr + 0.4 * rng.NextGauss();
				const double g = sc.grainSigma * rng.NextGauss();
				sc.ownGrainY.at(x, y) = g;
				sc.curRecY.at(x, y) = sc.curCleanY.at(x, y) + g;
			}
		}

		const int cW = W / 2, cH = H / 2;
		auto buildChromaFromY = [&](const TdV2Plane& yPl, double sCb, double sCr, TdV2Plane& cb, TdV2Plane& cr)
		{
			cb = TdV2Plane(cW, cH, 512.0);
			cr = TdV2Plane(cW, cH, 512.0);
			for (int cy = 0; cy < cH; ++cy)
			{
				for (int cx = 0; cx < cW; ++cx)
				{
					const double avg = 0.25 * (
						yPl.at(2 * cx, 2 * cy) + yPl.at(2 * cx + 1, 2 * cy) +
						yPl.at(2 * cx, 2 * cy + 1) + yPl.at(2 * cx + 1, 2 * cy + 1));
					cb.at(cx, cy) = 512.0 + sCb * (avg - 512.0);
					cr.at(cx, cy) = 512.0 + sCr * (avg - 512.0);
				}
			}
		};
		buildChromaFromY(sc.truthCleanY, 0.45, -0.40, sc.truthCleanCb, sc.truthCleanCr);
		buildChromaFromY(sc.refPrevCleanY, 0.45, -0.40, sc.refPrevCleanCb, sc.refPrevCleanCr);
		buildChromaFromY(sc.refNextCleanY, 0.45, -0.40, sc.refNextCleanCb, sc.refNextCleanCr);

		sc.curCleanCb = TdV2Plane(cW, cH, 512.0);
		sc.curCleanCr = TdV2Plane(cW, cH, 512.0);
		sc.curRecCb = TdV2Plane(cW, cH, 512.0);
		sc.curRecCr = TdV2Plane(cW, cH, 512.0);
		for (int cy = 0; cy < cH; ++cy)
		{
			for (int cx = 0; cx < cW; ++cx)
			{
				sc.curCleanCb.at(cx, cy) = std::round(sc.truthCleanCb.at(cx, cy) / 8.0) * 8.0;
				sc.curCleanCr.at(cx, cy) = std::round(sc.truthCleanCr.at(cx, cy) / 8.0) * 8.0;
				sc.curRecCb.at(cx, cy) = sc.curCleanCb.at(cx, cy) + 2.0 * rng.NextGauss();
				sc.curRecCr.at(cx, cy) = sc.curCleanCr.at(cx, cy) + 2.0 * rng.NextGauss();
			}
		}
		return sc;
	}
}

TEST_CLASS(TdV2BokehGateM2Tests)
{
public:
	BEGIN_TEST_METHOD_ATTRIBUTE(ShallowDofBokehKeepsLowMidRepairBlocksHighBandAndRackFocus)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ShallowDofBokehKeepsLowMidRepairBlocksHighBandAndRackFocus)
	{
		using namespace TdV2M2bBokehNs;

		// 1) Analytical BandFromBase PSF crossover constants (Rule 1: zero invented numbers).
		Assert::IsTrue(std::abs(kBokehFocusLo - (4.0 / 29.0)) < 1e-12, L"kBokehFocusLo must equal 4/29");
		Assert::IsTrue(std::abs(kBokehFocusHi - 0.5) < 1e-12, L"kBokehFocusHi must equal 0.5");

		// 2) Smooth planar sky ramp -> FocusMap confidence == 0 -> inFocusConf == 1.0 (zero false bokeh).
		const ShallowDofScene sc = BuildShallowDofScene();
		const FocusMap::Params fp{};
		StandInRegistry siFocus;
		TdV2Plane skyPlane(sc.w, 64, 0.0);
		for (int y = 0; y < skyPlane.h; ++y)
			for (int x = 0; x < skyPlane.w; ++x)
				skyPlane.at(x, y) = 420.0 + 0.12 * x + 0.12 * y;
		const FocusMap::Geometry skyFg = FocusMap::Geometry::Make(skyPlane.w, skyPlane.h);
		const FocusStatsBundle skyStats = MeasureFocusStats(skyPlane, 0.0, skyFg);
		std::vector<FocusMap::Block> skyBlocks;
		FocusMap::ComputeGrid(fp, skyFg, skyStats.stats.data(), skyStats.stats.data(), nullptr, nullptr, false,
			skyBlocks, { skyStats.sum2.data(), skyStats.sum4.data() }, { skyStats.sum2.data(), skyStats.sum4.data() });
		const std::vector<uint8_t> skyBytes = PackFocusBlocks(skyBlocks);
		const FocusCellsResult skyCells = FocusCellsFrom(skyFg, skyBytes.data(), skyBytes.size(),
			TdCellGrid::ForFrame(skyPlane.w, skyPlane.h), &siFocus);
		Assert::IsTrue(skyCells.produced && !skyCells.inFocusConf.empty(), L"Sky FocusCellsFrom must produce inFocusConf");
		for (double v : skyCells.inFocusConf)
			Assert::IsTrue(v >= 0.999999, WMsg("Planar sky ramp falsely flagged as bokeh: inFocusConf=%.6f", v).c_str());

		// 3) Real FocusMap::ComputeGrid on split-frame shallow-DoF scene (matched-focus + rack-focus).
		const int cw = (sc.w + kCanonicalBlockPx - 1) / kCanonicalBlockPx;
		const int ch = (sc.h + kCanonicalBlockPx - 1) / kCanonicalBlockPx;
		const size_t nCells = static_cast<size_t>(cw) * ch;
		const CellMotionField mf = MakeStillMotion(cw, ch);
		const FocusMap::Geometry fg = FocusMap::Geometry::Make(sc.w, sc.h);
		const FocusStatsBundle curStats = MeasureFocusStats(sc.truthCleanY, 0.0, fg);
		const FocusStatsBundle prevMatchStats = MeasureFocusStats(sc.refPrevCleanY, 0.0, fg);
		const FocusStatsBundle prevRackStats = MeasureFocusStats(sc.rackFocusRefCleanY, 0.0, fg);

		std::vector<FocusMap::Block> matchBlocks, rackBlocks;
		FocusMap::ComputeGrid(fp, fg, curStats.stats.data(), prevMatchStats.stats.data(), nullptr, nullptr, false,
			matchBlocks, { curStats.sum2.data(), curStats.sum4.data() }, { prevMatchStats.sum2.data(), prevMatchStats.sum4.data() });
		FocusMap::ComputeGrid(fp, fg, curStats.stats.data(), prevRackStats.stats.data(), nullptr, nullptr, false,
			rackBlocks, { curStats.sum2.data(), curStats.sum4.data() }, { prevRackStats.sum2.data(), prevRackStats.sum4.data() });

		const std::vector<uint8_t> matchBytes = PackFocusBlocks(matchBlocks);
		const std::vector<uint8_t> rackBytes = PackFocusBlocks(rackBlocks);
		const TdCellGrid tdGrid = TdCellGrid::ForFrame(sc.w, sc.h);
		const FocusCellsResult matchCells = FocusCellsFrom(fg, matchBytes.data(), matchBytes.size(), tdGrid, &siFocus);
		const FocusCellsResult rackCells = FocusCellsFrom(fg, rackBytes.data(), rackBytes.size(), tdGrid, &siFocus);
		Assert::IsTrue(matchCells.produced && matchCells.inFocusConf.size() == nCells, L"FocusCellsFrom must produce inFocusConf");

		TdHostFrameInput hostIn;
		hostIn.grid = tdGrid;
		hostIn.hasFocus = matchCells.produced;
		hostIn.focusChange = matchCells.focusChange;
		hostIn.inFocusConf = matchCells.inFocusConf;
		Assert::IsTrue(hostIn.InFocusConfCells() != nullptr && hostIn.InFocusConfCells()->size() == nCells,
			L"TdHostFrameInput::InFocusConfCells() must expose kFocusMap inFocusConf");

		// 4) Run M2B-gated Luma engine on matched-focus frame.
		Config cfgM2b;
		cfgM2b.mode = Mode::On;
		cfgM2b.sourceBits = 10;
		cfgM2b.preset = Preset::Reference;
		cfgM2b.enableFocusMapBokehGate = true;
		cfgM2b.enableAsymmetricBlindC = true;

		FrameProcessInput liMatch;
		liMatch.seq = 1;
		liMatch.receivedY = sc.curRecY;
		liMatch.hasCleanSplit = true;
		liMatch.cleanY = sc.curCleanY;
		liMatch.retainedGrainVar.assign(nCells, 0.0);
		liMatch.prevPeak.cleanPlane = &sc.refPrevCleanY;
		liMatch.prevPeak.motion = &mf;
		liMatch.nextPeak.cleanPlane = &sc.refNextCleanY;
		liMatch.nextPeak.motion = &mf;
		liMatch.hasStepPrior = true;
		liMatch.estimatedStepDelta = sc.quantStep;
		liMatch.explicitFocusChangeCells = &matchCells.focusChange.cells;
		liMatch.p11FocusConfidence = &matchCells.inFocusConf;

		TdV2ReferenceEngine engM2b(cfgM2b);
		const FrameProcessResult resMatch = engM2b.ProcessFrame(liMatch);

		const int lx0 = 16, ly0 = sc.skyH + 16, lx1 = sc.splitX - 16, ly1 = sc.h - 16;
		const double leftGainDb = GainDb(
			ComputeMseRect(sc.curCleanY, sc.truthCleanY, lx0, ly0, lx1, ly1),
			ComputeMseRect(resMatch.outputClean, sc.truthCleanY, lx0, ly0, lx1, ly1));
		Assert::IsTrue(leftGainDb >= 1.5, WMsg("Left in-focus half gain %.3f dB < 1.5 dB", leftGainDb).c_str());

		const int rx0 = sc.splitX + 16, ry0 = sc.skyH + 16, rx1 = sc.w - 16, ry1 = sc.h - 16;
		const ThreeBandPlanes truthB = DecomposeActiveBands(sc.truthCleanY, ActiveRect::Full(sc.w, sc.h), nullptr);
		const ThreeBandPlanes curCleanB = DecomposeActiveBands(sc.curCleanY, ActiveRect::Full(sc.w, sc.h), nullptr);
		const ThreeBandPlanes outCleanB = DecomposeActiveBands(resMatch.outputClean, ActiveRect::Full(sc.w, sc.h), nullptr);
		TdV2Plane truthLM(sc.w, sc.h), inLM(sc.w, sc.h), outLM(sc.w, sc.h);
		for (size_t i = 0; i < truthLM.v.size(); ++i)
		{
			truthLM.v[i] = truthB.L.v[i] + truthB.M.v[i];
			inLM.v[i] = curCleanB.L.v[i] + curCleanB.M.v[i];
			outLM.v[i] = outCleanB.L.v[i] + outCleanB.M.v[i];
		}
		const double rightLmGainDb = GainDb(
			ComputeMseRect(inLM, truthLM, rx0, ry0, rx1, ry1),
			ComputeMseRect(outLM, truthLM, rx0, ry0, rx1, ry1));
		Assert::IsTrue(rightLmGainDb >= 1.0, WMsg("Right bokeh L+M gain %.3f dB < 1.0 dB", rightLmGainDb).c_str());

		// Algebraic W_H == 0.0 and own grain 100% intact across bokeh interior.
		double maxBokehWH = 0.0;
		for (int cy = (sc.skyH / kCanonicalBlockPx) + 1; cy < ch - 1; ++cy)
			for (int cx = (sc.splitX / kCanonicalBlockPx) + 1; cx < cw - 1; ++cx)
				for (int k = 0; k < resMatch.lumaActiveRefCount; ++k)
					maxBokehWH = (std::max)(maxBokehWH, std::abs(resMatch.lumaCellWeights[2][k][static_cast<size_t>(cy) * cw + cx]));
		Assert::AreEqual(0.0, maxBokehWH, 0.0, L"Bokeh interior must have W_H == 0.0");

		TdV2Plane outGrain(sc.w, sc.h, 0.0);
		for (size_t i = 0; i < outGrain.v.size(); ++i)
			outGrain.v[i] = resMatch.outputY.v[i] - resMatch.outputClean.v[i];
		const double grainErr = ComputeMaxAbsDiffRect(outGrain, sc.ownGrainY, rx0, ry0, rx1, ry1);
		Assert::IsTrue(grainErr <= 1e-12, WMsg("Bokeh film grain modified: err=%.3e", grainErr).c_str());

		// 5) Rack-focus frame hard-vetoes right half (|Delta| == 0).
		FrameProcessInput liRack = liMatch;
		liRack.seq = 2;
		liRack.prevPeak.cleanPlane = &sc.rackFocusRefCleanY;
		liRack.nextPeak.cleanPlane = &sc.rackFocusRefCleanY;
		liRack.explicitFocusChangeCells = &rackCells.focusChange.cells;
		liRack.p11FocusConfidence = &rackCells.inFocusConf;
		TdV2ReferenceEngine engRack(cfgM2b);
		const FrameProcessResult resRack = engRack.ProcessFrame(liRack);
		const double rackMaxDelta = ComputeMaxAbsDiffRect(resRack.outputY, sc.curRecY, rx0, ry0, rx1, ry1);
		Assert::AreEqual(0.0, rackMaxDelta, 0.0, L"Rack-focus frame must hard-veto right half (|Delta| == 0)");

		// 6) In-test negative control: ungated TD on exact same input + sharp H-band ref injection imports >3.0 codes (capped at ~4.62 LSB under kappa=1.0) into bokeh.
		TdV2Plane refPrevSharpH = sc.refPrevCleanY;
		TdV2Plane refNextSharpH = sc.refNextCleanY;
		for (int y = sc.skyH; y < sc.h; ++y)
		{
			for (int x = sc.splitX; x < sc.w; ++x)
			{
				const double sgn = (((x ^ y) & 1) != 0) ? 24.0 : -24.0;
				refPrevSharpH.at(x, y) += sgn;
				refNextSharpH.at(x, y) += sgn;
			}
		}
		FrameProcessInput liSharpH = liMatch;
		liSharpH.prevPeak.cleanPlane = &refPrevSharpH;
		liSharpH.nextPeak.cleanPlane = &refNextSharpH;
		TdV2ReferenceEngine engSharpH(cfgM2b);
		const FrameProcessResult resSharpHM2b = engSharpH.ProcessFrame(liSharpH);
		const double m2bLeak = ComputeMaxAbsDiffRect(resSharpHM2b.outputY, resMatch.outputY, rx0, ry0, rx1, ry1);
		const double maxAnalyticalMLeak = 24.0 * std::exp(-0.5 * kPi * kPi);
		Assert::IsTrue(m2bLeak <= maxAnalyticalMLeak, WMsg("M2B bokeh H-band leak %.4f > %.4f", m2bLeak, maxAnalyticalMLeak).c_str());

		Config cfgUngated = cfgM2b;
		cfgUngated.enableFocusMapBokehGate = false;
		cfgUngated.skipFineBandInBokeh = false;
		FrameProcessInput liNeg = liMatch;
		liNeg.explicitFocusChangeCells = nullptr;
		liNeg.p11FocusConfidence = nullptr;
		TdV2ReferenceEngine engNeg(cfgUngated);
		const FrameProcessResult resNeg = engNeg.ProcessFrame(liNeg);

		FrameProcessInput liNegSharpH = liSharpH;
		liNegSharpH.explicitFocusChangeCells = nullptr;
		liNegSharpH.p11FocusConfidence = nullptr;
		TdV2ReferenceEngine engNegSharpH(cfgUngated);
		const FrameProcessResult resNegSharpH = engNegSharpH.ProcessFrame(liNegSharpH);

		const double negLeak = ComputeMaxAbsDiffRect(resNegSharpH.outputY, resNeg.outputY, rx0, ry0, rx1, ry1);
		// Analytical lower bound under kappa=1.0: uniform quantisation sigma_q = Delta / sqrt(12) for Delta = sc.quantStep.
		const double k1UniformSigmaQ = kPixelBoundKappaDefault * (sc.quantStep / std::sqrt(12.0));
		Assert::IsTrue(negLeak > 3.0, WMsg("Negative control failed: ungated leak %.4f <= 3.0", negLeak).c_str());
		Assert::IsTrue(negLeak >= k1UniformSigmaQ,
			WMsg("Analytical lower bound failed: ungated kappa=1.0 leak %.4f < %.4f", negLeak, k1UniformSigmaQ).c_str());

		// Matched-config kappa=3.0 negative-control pair: same ungated inputs with widened Owner D3 bound.
		Config cfgUngatedK3 = cfgUngated;
		cfgUngatedK3.pixelBoundKappa = kPixelBoundKappaMax;
		TdV2ReferenceEngine engNegK3(cfgUngatedK3);
		const FrameProcessResult resNegK3 = engNegK3.ProcessFrame(liNeg);
		TdV2ReferenceEngine engNegSharpHK3(cfgUngatedK3);
		const FrameProcessResult resNegSharpHK3 = engNegSharpHK3.ProcessFrame(liNegSharpH);
		const double negLeakK3 = ComputeMaxAbsDiffRect(resNegSharpHK3.outputY, resNegK3.outputY, rx0, ry0, rx1, ry1);
		// Analytical lower bound under kappa=3.0: 3 * (Delta / sqrt(12)) = 10.3923 LSB for Delta = 12.0.
		// (Hard-coded 15.0 exceeds 3 * ~4.62 ≈ 13.86 LSB observed under kappa=1.0 scaling.)
		const double k3UniformSigmaQ = kPixelBoundKappaMax * (sc.quantStep / std::sqrt(12.0));
		Assert::IsTrue(negLeakK3 > k3UniformSigmaQ,
			WMsg("Matched kappa=3.0 negative control failed: ungated leak %.4f <= %.4f", negLeakK3, k3UniformSigmaQ).c_str());
		Assert::IsTrue(negLeakK3 > negLeak,
			WMsg("Matched kappa=3.0 leak %.4f must exceed kappa=1.0 leak %.4f", negLeakK3, negLeak).c_str());

		// Isolate the M2B [4/29, 0.5] transition zone (0.25, 0.50) against the legacy [0.15, 0.25] ramp:
		// at inFocusConf = 0.30 with skipFineBandInBokeh = true on both, legacy leaves W_H == 1.0 while M2B attenuates W_H < 1.0.
		std::vector<double> midFocusConf(nCells, 0.30);
		FrameProcessInput liMidBase = liMatch;
		liMidBase.explicitFocusChangeCells = nullptr;
		liMidBase.p11FocusConfidence = &midFocusConf;
		FrameProcessInput liMidSharpH = liSharpH;
		liMidSharpH.explicitFocusChangeCells = nullptr;
		liMidSharpH.p11FocusConfidence = &midFocusConf;

		Config cfgLegacyRamp = cfgM2b;
		cfgLegacyRamp.enableFocusMapBokehGate = false;
		cfgLegacyRamp.skipFineBandInBokeh = true;
		TdV2ReferenceEngine engLegacyMidA(cfgLegacyRamp), engLegacyMidB(cfgLegacyRamp);
		const FrameProcessResult resLegacyMidA = engLegacyMidA.ProcessFrame(liMidBase);
		const FrameProcessResult resLegacyMidB = engLegacyMidB.ProcessFrame(liMidSharpH);
		const double legacyMidLeak = ComputeMaxAbsDiffRect(resLegacyMidB.outputY, resLegacyMidA.outputY, rx0, ry0, rx1, ry1);

		TdV2ReferenceEngine engM2bMidA(cfgM2b), engM2bMidB(cfgM2b);
		const FrameProcessResult resM2bMidA = engM2bMidA.ProcessFrame(liMidBase);
		const FrameProcessResult resM2bMidB = engM2bMidB.ProcessFrame(liMidSharpH);
		const double m2bMidLeak = ComputeMaxAbsDiffRect(resM2bMidB.outputY, resM2bMidA.outputY, rx0, ry0, rx1, ry1);
		Assert::IsTrue(m2bMidLeak < legacyMidLeak * 0.75,
			WMsg("M2B [4/29, 0.5] ramp must attenuate H-band at inFocusConf=0.30 vs legacy [0.15, 0.25] (m2b=%.4f, legacy=%.4f)",
			     m2bMidLeak, legacyMidLeak).c_str());
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(ChromaFocusMapReuseSavesDispatchesAndMatchesWarp)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(ChromaFocusMapReuseSavesDispatchesAndMatchesWarp)
	{
		using namespace TdV2M2bBokehNs;

		// Default-OFF contract check.
		const Config defaultCfg{};
		Assert::IsFalse(defaultCfg.enableFocusMapBokehGate, L"enableFocusMapBokehGate must default to false");

		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedPlTex() = default;
			ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~ScopedPlTex() { Reset(); }
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
			ScopedPlTex(ScopedPlTex&& o) noexcept : gpu(o.gpu), tex(o.tex) { o.gpu = nullptr; o.tex = nullptr; }
			ScopedPlTex& operator=(ScopedPlTex&& o) noexcept
			{
				if (this != &o) { Reset(); gpu = o.gpu; tex = o.tex; o.gpu = nullptr; o.tex = nullptr; }
				return *this;
			}
			void Reset()
			{
				if (gpu && tex) pl_tex_destroy(gpu, &tex);
				tex = nullptr;
			}
			operator pl_tex() const { return tex; }
		};

		struct ScopedLumaRelease
		{
			pl_gpu gpu = nullptr;
			TdV2GpuEngine* eng = nullptr;
			ScopedLumaRelease(pl_gpu g, TdV2GpuEngine& e) : gpu(g), eng(&e) {}
			~ScopedLumaRelease() { if (gpu && eng) eng->Release(gpu); }
			ScopedLumaRelease(const ScopedLumaRelease&) = delete;
			ScopedLumaRelease& operator=(const ScopedLumaRelease&) = delete;
		};

		struct ScopedChromaRelease
		{
			pl_gpu gpu = nullptr;
			TdV2ChromaGpuEngine* eng = nullptr;
			ScopedChromaRelease(pl_gpu g, TdV2ChromaGpuEngine& e) : gpu(g), eng(&e) {}
			~ScopedChromaRelease() { if (gpu && eng) eng->Release(gpu); }
			ScopedChromaRelease(const ScopedChromaRelease&) = delete;
			ScopedChromaRelease& operator=(const ScopedChromaRelease&) = delete;
		};

		struct ScopedGpuCtx
		{
			std::string capturedLog;
			pl_log log = nullptr;
			pl_d3d11 d3d = nullptr;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;

			static void OnPlLog(void* priv, enum pl_log_level level, const char* msg)
			{
				auto* out = static_cast<std::string*>(priv);
				if (out == nullptr || msg == nullptr || level > PL_LOG_WARN)
					return;
				const std::string line(msg);
				if (line.find("Spent ") != std::string::npos &&
				    line.find(" ms ") != std::string::npos &&
				    line.find("(slow!)") != std::string::npos)
				{
					return;
				}
				if (!out->empty())
					*out += '\n';
				*out += line;
			}

			ScopedGpuCtx()
			{
				pl_log_params lp = pl_log_default_params;
				lp.log_level = PL_LOG_WARN;
				lp.log_cb = &ScopedGpuCtx::OnPlLog;
				lp.log_priv = &capturedLog;
				log = pl_log_create(PL_API_VER, &lp);
				if (!log) return;
				const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
				d3d = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
				if (!d3d) return;
				gpu = d3d->gpu;
				if (!gpu) return;
				dispatch = pl_dispatch_create(log, gpu);
			}

			void AssertReady() const
			{
				Assert::IsNotNull(log, L"pl_log_create failed");
				Assert::IsNotNull(d3d, L"D3D11 pl_d3d11_create failed");
				Assert::IsNotNull(gpu, L"pl_d3d11->gpu null");
				Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
			}

			void AssertCleanLog() const
			{
				Assert::IsTrue(capturedLog.empty(),
					WMsg("Unexpected libplacebo warning/error log: %s", capturedLog.c_str()).c_str());
			}

			~ScopedGpuCtx()
			{
				if (dispatch) pl_dispatch_destroy(&dispatch);
				if (d3d) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d);
				if (log) pl_log_destroy(&log);
			}
		};

		ScopedGpuCtx ctx;
		ctx.AssertReady();
		pl_gpu gpu = ctx.gpu;
		pl_dispatch dispatch = ctx.dispatch;

		const ShallowDofScene sc = BuildShallowDofScene();
		const int cw = (sc.w + kCanonicalBlockPx - 1) / kCanonicalBlockPx;
		const int ch = (sc.h + kCanonicalBlockPx - 1) / kCanonicalBlockPx;
		const size_t nCells = static_cast<size_t>(cw) * ch;
		const CellMotionField mf = MakeStillMotion(cw, ch);

		const FocusMap::Geometry fg = FocusMap::Geometry::Make(sc.w, sc.h);
		const FocusStatsBundle curStats = MeasureFocusStats(sc.truthCleanY, 0.0, fg);
		const FocusStatsBundle prevStats = MeasureFocusStats(sc.refPrevCleanY, 0.0, fg);
		std::vector<FocusMap::Block> matchBlocks;
		FocusMap::ComputeGrid(FocusMap::Params{}, fg, curStats.stats.data(), prevStats.stats.data(), nullptr, nullptr, false,
			matchBlocks, { curStats.sum2.data(), curStats.sum4.data() }, { prevStats.sum2.data(), prevStats.sum4.data() });
		const std::vector<uint8_t> matchBytes = PackFocusBlocks(matchBlocks);
		StandInRegistry si;
		const FocusCellsResult matchCells = FocusCellsFrom(fg, matchBytes.data(), matchBytes.size(),
			TdCellGrid::ForFrame(sc.w, sc.h), &si);

		Config cfg;
		cfg.mode = Mode::On;
		cfg.sourceBits = 10;
		cfg.preset = Preset::Reference;
		cfg.enableFocusMapBokehGate = true;
		cfg.enableAsymmetricBlindC = true;

		FrameProcessInput li;
		li.seq = 1;
		li.receivedY = sc.curRecY;
		li.hasCleanSplit = true;
		li.cleanY = sc.curCleanY;
		li.retainedGrainVar.assign(nCells, 0.0);
		li.prevPeak.cleanPlane = &sc.refPrevCleanY;
		li.prevPeak.motion = &mf;
		li.nextPeak.cleanPlane = &sc.refNextCleanY;
		li.nextPeak.motion = &mf;
		li.hasStepPrior = true;
		li.estimatedStepDelta = sc.quantStep;
		li.explicitFocusChangeCells = &matchCells.focusChange.cells;
		li.p11FocusConfidence = &matchCells.inFocusConf;

		TdV2ReferenceEngine lumaRef(cfg);
		const FrameProcessResult lumaRefRes = lumaRef.ProcessFrame(li);
		TdV2GpuEngine lumaGpu(cfg);
		ScopedLumaRelease lumaGpuGuard(gpu, lumaGpu);
		const GpuProcessResult lumaGpuRes = lumaGpu.ProcessFrame(gpu, dispatch, li, nullptr);
		Assert::IsTrue(lumaGpuRes.succeeded && lumaGpuRes.dispatchCount > 0, L"Luma GPU must succeed with > 0 dispatches");
		const double lumaDiff = ComputeMaxAbsDiffRect(lumaRefRes.outputY, lumaGpuRes.outputY, 0, 0, sc.w, sc.h);
		Assert::IsTrue(lumaDiff <= 1e-3, WMsg("Luma reference vs WARP diff %.6f > 1e-3", lumaDiff).c_str());
		Assert::IsNotNull(lumaGpu.LastLumaFocusMapTex(), L"Luma GPU must export LastLumaFocusMapTex()");

		const uint64_t lumaActual = lumaGpu.AllocatedPersistentVramBytes();
		const uint64_t lumaEst = TdV2GpuEngine::EstimatedPersistentVramBytes(
			sc.w, sc.h, cfg.cellPx, cfg.preset, false, false, true, false, false, false, false, false, false, false,
			cfg.enableAsymmetricBlindC, cfg.enableFocusMapBokehGate);
		Assert::IsTrue(lumaEst >= lumaActual, WMsg("Luma VRAM est %llu < actual %llu", lumaEst, lumaActual).c_str());

		ChromaProcessInput ci;
		ci.seq = 1;
		ci.lumaW = sc.w;
		ci.lumaH = sc.h;
		ci.deliveredFormat = DeliveredChromaFormat::Yuv420;
		ci.codedSubsampling = ChromaSubsampling::Yuv420;
		ci.receivedCb = sc.curRecCb;
		ci.receivedCr = sc.curRecCr;
		ci.hasCleanSplit = true;
		ci.cleanCb = sc.curCleanCb;
		ci.cleanCr = sc.curCleanCr;
		ci.retainedGrainVarCb.assign(nCells, 0.25);
		ci.retainedGrainVarCr.assign(nCells, 0.25);
		ci.prevPeak.cleanCb = &sc.refPrevCleanCb;
		ci.prevPeak.cleanCr = &sc.refPrevCleanCr;
		ci.prevPeak.lumaMotion = &mf;
		ci.nextPeak.cleanCb = &sc.refNextCleanCb;
		ci.nextPeak.cleanCr = &sc.refNextCleanCr;
		ci.nextPeak.lumaMotion = &mf;
		ci.hasStepPrior = true;
		ci.estimatedStepDelta = 8.0;
		ci.explicitFocusChangeCells = &matchCells.focusChange.cells;
		ci.p11FocusConfidence = &matchCells.inFocusConf;

		TdV2ChromaEngine chRefStandalone(cfg);
		const ChromaProcessResult chRefNoReuse = chRefStandalone.ProcessFrame(ci);
		TdV2ChromaGpuEngine chGpuStandalone(cfg);
		ScopedChromaRelease chGpuStandaloneGuard(gpu, chGpuStandalone);
		const ChromaGpuProcessResult chGpuNoReuse = chGpuStandalone.ProcessChromaPlanes(gpu, dispatch, ci, nullptr);
		Assert::IsFalse(chRefNoReuse.reusedLumaFocusMap, L"Standalone Chroma reference must report reusedLumaFocusMap == false");
		Assert::IsFalse(chGpuNoReuse.reusedLumaFocusMap, L"Standalone Chroma GPU must report reusedLumaFocusMap == false");

		ChromaProcessInput ciReuse = ci;
		ciReuse.lumaFocusChangeCells = &lumaRefRes.lumaFocusChangeCells;
		ciReuse.lumaBokehFocusConf = &lumaRefRes.lumaBokehFocusConf;
		TdV2ChromaEngine chRefReuseEng(cfg);
		const ChromaProcessResult chRefReuse = chRefReuseEng.ProcessFrame(ciReuse);
		TdV2ChromaGpuEngine chGpuReuseEng(cfg);
		ScopedChromaRelease chGpuReuseGuard(gpu, chGpuReuseEng);
		const ChromaGpuProcessResult chGpuReuse = chGpuReuseEng.ProcessChromaPlanes(gpu, dispatch, ciReuse, nullptr);

		Assert::IsTrue(chRefReuse.reusedLumaFocusMap, L"Chroma reference must report reusedLumaFocusMap == true");
		Assert::IsTrue(chGpuReuse.reusedLumaFocusMap, L"Chroma GPU must report reusedLumaFocusMap == true");
		Assert::IsTrue(chGpuReuse.dispatchCount < chGpuNoReuse.dispatchCount,
			WMsg("Chroma reuse dispatches (%d) must be strictly < standalone (%d)",
			     chGpuReuse.dispatchCount, chGpuNoReuse.dispatchCount).c_str());

		const double chBound = Tests::TdV2ChromaParity::DerivedChromaFp32ParityBound(
			2,
			Tests::TdV2ChromaParity::ChromaStatsOf({
				&sc.curRecCb, &sc.curRecCr, &sc.curCleanCb, &sc.curCleanCr,
				&sc.refPrevCleanCb, &sc.refPrevCleanCr, &sc.refNextCleanCb, &sc.refNextCleanCr }),
			Tests::TdV2ChromaParity::ChromaPooledCellSamples(cfg, 2, 2));
		const double chNoReuseDiffCb = ComputeMaxAbsDiffRect(chRefNoReuse.outputCb, chGpuNoReuse.outputCb, 0, 0, sc.w / 2, sc.h / 2);
		const double chNoReuseDiffCr = ComputeMaxAbsDiffRect(chRefNoReuse.outputCr, chGpuNoReuse.outputCr, 0, 0, sc.w / 2, sc.h / 2);
		const double chReuseDiffCb = ComputeMaxAbsDiffRect(chRefReuse.outputCb, chGpuReuse.outputCb, 0, 0, sc.w / 2, sc.h / 2);
		const double chReuseDiffCr = ComputeMaxAbsDiffRect(chRefReuse.outputCr, chGpuReuse.outputCr, 0, 0, sc.w / 2, sc.h / 2);
		Assert::IsTrue(chNoReuseDiffCb <= chBound && chNoReuseDiffCr <= chBound,
			WMsg("Standalone Chroma parity diff (%.6f, %.6f) > %.6f", chNoReuseDiffCb, chNoReuseDiffCr, chBound).c_str());
		Assert::IsTrue(chReuseDiffCb <= chBound && chReuseDiffCr <= chBound,
			WMsg("Reuse Chroma parity diff (%.6f, %.6f) > %.6f", chReuseDiffCb, chReuseDiffCr, chBound).c_str());

		// Zero-copy live GPU handoff: feed lumaGpu.LastLumaFocusMapTex() directly into ProcessChromaGpu with NULL CPU focus spans.
		{
			const int cW = sc.w / 2, cH = sc.h / 2;
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
			Assert::IsNotNull(fmtRG32, L"RG32F format unavailable");
			Assert::IsNotNull(fmtRGBA32, L"RGBA32F format unavailable");
			auto makeUvTex = [&](const TdV2Plane& cb, const TdV2Plane& cr) -> ScopedPlTex
			{
				pl_tex_params tp{};
				tp.w = cW; tp.h = cH; tp.format = fmtRG32;
				tp.sampleable = true; tp.host_writable = true;
				ScopedPlTex t(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(t.tex, L"Failed to create RG32F chroma input texture");
				std::vector<float> buf(static_cast<size_t>(cW) * static_cast<size_t>(cH) * 2u);
				for (int y = 0; y < cH; ++y)
				{
					for (int x = 0; x < cW; ++x)
					{
						const size_t i = static_cast<size_t>(y) * static_cast<size_t>(cW) + static_cast<size_t>(x);
						buf[i * 2u + 0u] = static_cast<float>(cb.at(x, y));
						buf[i * 2u + 1u] = static_cast<float>(cr.at(x, y));
					}
				}
				pl_tex_transfer_params xp{};
				xp.tex = t.tex; xp.ptr = buf.data();
				Assert::IsTrue(pl_tex_upload(gpu, &xp), L"Failed to upload RG32F chroma input");
				return t;
			};
			ScopedPlTex recUvTex = makeUvTex(sc.curRecCb, sc.curRecCr);
			ScopedPlTex cleanUvTex = makeUvTex(sc.curCleanCb, sc.curCleanCr);
			ScopedPlTex prevUvTex = makeUvTex(sc.refPrevCleanCb, sc.refPrevCleanCr);
			ScopedPlTex nextUvTex = makeUvTex(sc.refNextCleanCb, sc.refNextCleanCr);

			pl_tex_params outDeltaP{};
			outDeltaP.w = cW; outDeltaP.h = cH; outDeltaP.format = fmtRG32;
			outDeltaP.sampleable = true; outDeltaP.storable = true; outDeltaP.host_readable = true;
			ScopedPlTex outDeltaTex(gpu, pl_tex_create(gpu, &outDeltaP));
			pl_tex_params outUvP{};
			outUvP.w = cW; outUvP.h = cH; outUvP.format = fmtRGBA32;
			outUvP.sampleable = true; outUvP.storable = true; outUvP.host_readable = true;
			ScopedPlTex outUvTex(gpu, pl_tex_create(gpu, &outUvP));
			Assert::IsNotNull(outDeltaTex.tex, L"Failed to create outCodedDeltaTex");
			Assert::IsNotNull(outUvTex.tex, L"Failed to create outDeliveredUvTex");

			ChromaGpuInput gIn;
			gIn.seq = 1;
			gIn.lumaW = sc.w;
			gIn.lumaH = sc.h;
			gIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
			gIn.codedSubsampling = ChromaSubsampling::Yuv420;
			gIn.receivedTex = recUvTex;
			gIn.cleanUvTex = cleanUvTex;
			gIn.hasCleanSplit = true;
			gIn.retainedGrainVarCb.assign(nCells, 0.25);
			gIn.retainedGrainVarCr.assign(nCells, 0.25);
			gIn.prevPeak.cleanUvTex = prevUvTex;
			gIn.prevPeak.lumaMotion = &mf;
			gIn.nextPeak.cleanUvTex = nextUvTex;
			gIn.nextPeak.lumaMotion = &mf;
			gIn.hasStepPrior = true;
			gIn.estimatedStepDelta = 8.0;
			gIn.lumaFocusMapTex = lumaGpu.LastLumaFocusMapTex();
			gIn.lumaFocusChangeCells = nullptr;
			gIn.lumaBokehFocusConf = nullptr;
			gIn.explicitFocusChangeCells = nullptr;
			gIn.p11FocusConfidence = nullptr;

			ChromaGpuOutput gOut;
			gOut.outCodedDeltaTex = outDeltaTex;
			gOut.outDeliveredUvTex = outUvTex;
			gOut.readbackCellDiagnostics = true;
			TdV2ChromaGpuEngine chGpuZeroCopy(cfg);
			ScopedChromaRelease chGpuZeroCopyGuard(gpu, chGpuZeroCopy);
			const bool okZc = chGpuZeroCopy.ProcessChromaGpu(gpu, dispatch, gIn, gOut, nullptr);
			Assert::IsTrue(okZc && gOut.succeeded, WMsg("Zero-copy ProcessChromaGpu failed: %s", gOut.lastError.c_str()).c_str());
			Assert::IsTrue(gOut.reusedLumaFocusMap, L"Zero-copy ProcessChromaGpu must report reusedLumaFocusMap == true");
			Assert::IsTrue(gOut.dispatchCount < chGpuNoReuse.dispatchCount,
				WMsg("Zero-copy reuse dispatches (%d) must be strictly < standalone (%d)",
				     gOut.dispatchCount, chGpuNoReuse.dispatchCount).c_str());

			std::vector<float> dlUv(static_cast<size_t>(cW) * static_cast<size_t>(cH) * 4u, 0.0f);
			pl_tex_transfer_params dp{};
			dp.tex = outUvTex; dp.ptr = dlUv.data();
			Assert::IsTrue(pl_tex_download(gpu, &dp), L"Failed to download zero-copy delivered UV");
			double zcDiffCb = 0.0, zcDiffCr = 0.0;
			for (int y = 0; y < cH; ++y)
			{
				for (int x = 0; x < cW; ++x)
				{
					const size_t i = static_cast<size_t>(y) * static_cast<size_t>(cW) + static_cast<size_t>(x);
					zcDiffCb = (std::max)(zcDiffCb, std::fabs(static_cast<double>(dlUv[i * 4u + 0u]) - chRefReuse.outputCb.at(x, y)));
					zcDiffCr = (std::max)(zcDiffCr, std::fabs(static_cast<double>(dlUv[i * 4u + 1u]) - chRefReuse.outputCr.at(x, y)));
				}
			}
			Assert::IsTrue(zcDiffCb <= chBound && zcDiffCr <= chBound,
				WMsg("Zero-copy GPU focus-map handoff parity diff (%.6f, %.6f) > %.6f", zcDiffCb, zcDiffCr, chBound).c_str());
		}

		const uint64_t chEst = TdV2ChromaGpuEngine::EstimatedPersistentVramBytes(
			sc.w, sc.h, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv420, cfg, true, true);
		Assert::IsTrue(chEst >= chGpuStandalone.AllocatedPersistentVramBytes(), L"Chroma standalone VRAM est < actual");
		Assert::IsTrue(chEst >= chGpuReuseEng.AllocatedPersistentVramBytes(), L"Chroma reuse VRAM est < actual");

		ctx.AssertCleanLog();
	}
};
} // namespace Tests
