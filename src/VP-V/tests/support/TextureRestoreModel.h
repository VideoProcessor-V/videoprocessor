#pragma once

// CPU reference model of texture_restore (docs/VP-detail-restore.md; the algorithm and its
// constants: src/VP-V/modules/repair/texture_restore/TextureRestore.h). Mirrors the shader passes of
// TextureRestore.cpp in double precision on one luma plane in the signal's codes (the shader
// works in normalised units: every energy, floor and allowance scales with one code, so the
// results agree up to float precision). Positions in pixels, texel centres at +0.5, edges
// clamped, as in the shaders.
//
// Usage: one Model per stream; Frame() per presented source frame (with the frame's sequence
// and optionally the de-judder field), Forget() at discontinuities.

#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/core/Ramp.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace TextureRestoreModel
{
	struct Image
	{
		int w = 0, h = 0;
		std::vector<double> v;
		Image() = default;
		Image(int width, int height, double fill = 0.0) : w(width), h(height), v(static_cast<size_t>(width) * height, fill) {}
		double& at(int x, int y) { return v[static_cast<size_t>(y) * w + x]; }
		double at(int x, int y) const { return v[static_cast<size_t>(y) * w + x]; }
		double get(int x, int y) const { return at((std::max)(0, (std::min)(w - 1, x)), (std::max)(0, (std::min)(h - 1, y))); }
	};

	// The de-judder's block field: one texel per 16x16 native luma block, rgba = (vx, vy) in
	// native luma px (the content moved by +v since the previous frame), trust, error.
	struct Field
	{
		int w = 0, h = 0;
		std::vector<float> v;
		Field() = default;
		Field(int width, int height, float vx, float vy, float trust) : w(width), h(height), v(static_cast<size_t>(width) * height * 4)
		{
			for (size_t i = 0; i < v.size(); i += 4) { v[i] = vx; v[i + 1] = vy; v[i + 2] = trust; v[i + 3] = 0.0f; }
		}
		float* at(int x, int y) { return &v[(static_cast<size_t>(y) * w + x) * 4]; }
		const float* at(int x, int y) const { return &v[(static_cast<size_t>(y) * w + x) * 4]; }
	};

	struct Vec4 { double x = 0, y = 0, z = 0, w = 0; };

	struct TileGrid
	{
		int w = 0, h = 0;
		std::vector<Vec4> v;
		TileGrid() = default;
		TileGrid(int width, int height) : w(width), h(height), v(static_cast<size_t>(width) * height) {}
		Vec4& at(int x, int y) { return v[static_cast<size_t>(y) * w + x]; }
		const Vec4& at(int x, int y) const { return v[static_cast<size_t>(y) * w + x]; }
		const Vec4& get(int x, int y) const { return at((std::max)(0, (std::min)(w - 1, x)), (std::max)(0, (std::min)(h - 1, y))); }
		// Bilinear between tile centres at tile coordinates (u, v) (centre of tile i = i).
		Vec4 bilinear(double u, double vv) const
		{
			const int x0 = static_cast<int>(std::floor(u)), y0 = static_cast<int>(std::floor(vv));
			const double fx = u - x0, fy = vv - y0;
			const Vec4& a = get(x0, y0); const Vec4& b = get(x0 + 1, y0);
			const Vec4& c = get(x0, y0 + 1); const Vec4& d = get(x0 + 1, y0 + 1);
			auto mix = [&](double pa, double pb, double pc, double pd) {
				return (pa * (1.0 - fx) + pb * fx) * (1.0 - fy) + (pc * (1.0 - fx) + pd * fx) * fy;
			};
			Vec4 r;
			r.x = mix(a.x, b.x, c.x, d.x); r.y = mix(a.y, b.y, c.y, d.y);
			r.z = mix(a.z, b.z, c.z, d.z); r.w = mix(a.w, b.w, c.w, d.w);
			return r;
		}
	};

	// --- The bands (shader: STATS / APPLY passes and the half-resolution low passes) ---
	inline Image G1(const Image& y, double scale)
	{
		const int r = TextureRestore::Radius1(scale);
		std::vector<double> w(2 * r + 1);
		for (int k = -r; k <= r; ++k) w[k + r] = TextureRestore::Weight1(k, scale);
		Image across(y.w, y.h), out(y.w, y.h);
		for (int yy = 0; yy < y.h; ++yy)
			for (int x = 0; x < y.w; ++x)
			{
				double acc = 0.0;
				for (int k = -r; k <= r; ++k) acc += w[k + r] * y.get(x + k, yy);
				across.at(x, yy) = acc;
			}
		for (int yy = 0; yy < y.h; ++yy)
			for (int x = 0; x < y.w; ++x)
			{
				double acc = 0.0;
				for (int k = -r; k <= r; ++k) acc += w[k + r] * across.get(x, yy + k);
				out.at(x, yy) = acc;
			}
		return out;
	}

	inline Image Half(const Image& y)
	{
		const int hw = (y.w + 1) / 2, hh = (y.h + 1) / 2;
		Image half(hw, hh);
		for (int yy = 0; yy < hh; ++yy)
			for (int x = 0; x < hw; ++x)
				half.at(x, yy) = 0.25 * (y.get(2 * x, 2 * yy) + y.get(2 * x + 1, 2 * yy) + y.get(2 * x, 2 * yy + 1) + y.get(2 * x + 1, 2 * yy + 1));
		return half;
	}

	inline Image HalfBlur(const Image& half, double sigma)
	{
		const int r = TextureRestore::HalfRadius(sigma);
		std::vector<double> w(2 * r + 1);
		for (int k = -r; k <= r; ++k) w[k + r] = TextureRestore::HalfWeight(k, sigma);
		Image across(half.w, half.h), out(half.w, half.h);
		for (int y = 0; y < half.h; ++y)
			for (int x = 0; x < half.w; ++x)
			{
				double acc = 0.0;
				for (int k = -r; k <= r; ++k) acc += w[k + r] * half.get(x + k, y);
				across.at(x, y) = acc;
			}
		for (int y = 0; y < half.h; ++y)
			for (int x = 0; x < half.w; ++x)
			{
				double acc = 0.0;
				for (int k = -r; k <= r; ++k) acc += w[k + r] * across.get(x, y + k);
				out.at(x, y) = acc;
			}
		return out;
	}

	// The half-resolution band at full-resolution pixel (x, y): bilinear at p / 2, clamped.
	inline double LowAt(const Image& half, int x, int y)
	{
		const double hx = (x + 0.5) * 0.5 - 0.5, hy = (y + 0.5) * 0.5 - 0.5;
		const int x0 = static_cast<int>(std::floor(hx)), y0 = static_cast<int>(std::floor(hy));
		const double fx = hx - x0, fy = hy - y0;
		return (half.get(x0, y0) * (1.0 - fx) + half.get(x0 + 1, y0) * fx) * (1.0 - fy) +
			(half.get(x0, y0 + 1) * (1.0 - fx) + half.get(x0 + 1, y0 + 1) * fx) * fy;
	}

	struct Bands
	{
		Image g1, low2, low3;   // low2 / low3 at half resolution
		double scale = 1.0;
	};

	inline Bands MakeBands(const Image& y, double scale)
	{
		Bands b;
		b.scale = scale;
		b.g1 = G1(y, scale);
		const Image half = Half(y);
		b.low2 = HalfBlur(half, VpUnit::BandFromBase::kSigmaBase * scale);
		b.low3 = HalfBlur(half, VpUnit::BandFromBase::kSigmaLow * scale);
		return b;
	}

	// The band energy per pixel of an image (test measurements): D1, D2, D3 squared, summed over
	// the rectangle [x0, x1) x [y0, y1).
	struct BandEnergy { double e1 = 0, e2 = 0, e3 = 0; };
	inline BandEnergy MeasureBands(const Image& y, int x0, int y0, int x1, int y1, double scale = 1.0)
	{
		const Bands b = MakeBands(y, scale);
		BandEnergy e;
		int n = 0;
		for (int yy = y0; yy < y1; ++yy)
			for (int x = x0; x < x1; ++x)
			{
				const double l2 = LowAt(b.low2, x, yy), l3 = LowAt(b.low3, x, yy);
				const double d1 = y.at(x, yy) - b.g1.at(x, yy), d2 = b.g1.at(x, yy) - l2, d3 = l2 - l3;
				e.e1 += d1 * d1; e.e2 += d2 * d2; e.e3 += d3 * d3;
				++n;
			}
		if (n > 0) { e.e1 /= n; e.e2 /= n; e.e3 /= n; }
		return e;
	}

	// Per-tile debug of the last processed frame.
	struct TileDebug
	{
		double gG = 1, gT1 = 1, gT2 = 1, n1 = 0, n2 = 0;   // the gains texture and adapted mid-band grain floor
		double w = 0;                                       // the focus gate
		double F = 0, Fref = 0, T1 = 0, T1ref = 0, T2 = 0, T2ref = 0, N1ref = 0;
		bool restart = false;
	};

	// The RETIRED private cut / fade judge (D8 reference): kept here, no longer in the module, as the test
	// reference the shared judge's verdicts are compared against. The module reads the shared judge (SceneRestart.h); this model
	// follows it when Params::sceneReader is set and applies the retired tile law when it is null.
	namespace TileJudgeReference
	{
		constexpr double kCutShare = 0.5;          // share of tiles changed: a cut (all references restart)
		constexpr double kFadeStepShare = 0.5;     // frame mean ramp per frame (x the allowance) over two frames: a fade
	}

	// Unified P11/P10 tile-level band-energy + grain-level ingestion helper shared by Model and P11CpuModel.
	// Honors p.planeLines (via scale), p.colorDepth, p.picture (active crop bounds), and caller's blockPx:
	//  - Model::Advance passes blockPx = tilePx (= TilePx(scale), 16 at <= 2160p, 32 at 4K) so resolution-independent
	//    synthetic CPU unit tests (kH = 128) match kGrainLaw.blockPx and 4x4 sub-block calibration kGrainCal1 = 2.2.
	//  - P11CpuModel::AdvanceP11 passes blockPx = RegionEvidence::BlockSizeFor(y.h) so the GPU parity twin matches
	//    live P11 (re_s2/re_s4) block geometry in TextureRestore.cpp and P11TestMemoRig.h 1:1.
	// When PictureBounds crops out letterbox bars (hasPic == true), active-picture masking mirrors GPU GrainSplitGpu.cpp
	// (HALF/DOWN clamped to active rect, STATS/REDUCE excluding outside-active pixels and sub-blocks, NMIN 5x5 min and
	// LEVEL NLF restricted strictly to active blocks [abx0, abx1) x [aby0, aby1)) so bars never poison sp.N near crop borders.
	struct IngestedTileStats
	{
		TileGrid energy;   // (E1, E2, E3, 0) per tile (scaled by eScale)
		TileGrid grain;    // (N1, N2, 0, valid ? 1 : 0); N1 < 0 marks tiles wholly outside active picture
		double n1Share = 0.0;
		double n2Share = 0.0;
		double rhoW = 0.0;
	};

	inline IngestedTileStats IngestBandStats(const Image& y, double scale, int blockPx, const TextureRestore::Params& p,
		int tw, int th, int tilePx, double eScale = 1.0)
	{
		IngestedTileStats out;
		out.energy = TileGrid(tw, th);
		out.grain = TileGrid(tw, th);

		int pic[4] = {};
		const bool hasPic = TextureRestore::PictureBounds(p.picture, y.w, y.h, pic);
		const int ax0 = hasPic ? pic[0] : 0;
		const int ay0 = hasPic ? pic[1] : 0;
		const int ax1 = hasPic ? (pic[2] + 1) : y.w;
		const int ay1 = hasPic ? (pic[3] + 1) : y.h;

		GrainSplit::Params gsLaw = GrainSplit::DefaultParams();
		gsLaw.sourceBits = p.colorDepth;

		// B2 (ec2a75d50): cropped P10 splits anchor their block lattice at (ax0, ay0) on a ceil(aw/B) x ceil(ah/B) grid.
		const int blkOrgX = hasPic ? ax0 : 0;
		const int blkOrgY = hasPic ? ay0 : 0;
		const RegionEvidence::Grid pg = hasPic
			? RegionEvidence::MakeGrid(ax1 - ax0, ay1 - ay0, blockPx)
			: RegionEvidence::MakeGrid(y.w, y.h, blockPx);
		const size_t nb = pg.Count();
		std::vector<double> spN(nb, std::numeric_limits<double>::quiet_NaN());
		std::vector<double> spE1(nb, 0.0), spE2(nb, 0.0), spE3(nb, 0.0);

		if (!hasPic)
		{
			GrainSplit::Plane pl(y.w, y.h);
			for (int yy = 0; yy < y.h; ++yy)
				for (int xx = 0; xx < y.w; ++xx)
					pl.at(xx, yy) = y.at(xx, yy);
			const GrainSplit::Split sp = GrainSplit::Compute(pl, scale, blockPx, gsLaw);
			spN = sp.N;
			spE1 = sp.e1;
			spE2 = sp.e2;
			spE3 = sp.e3;
		}
		else
		{
			// Mirror GrainSplitGpu.cpp active-rect masking 1:1 (never replicate bar edges into zero-gradient blocks).
			const int aw = ax1 - ax0, ah = ay1 - ay0;
			GrainSplit::Plane actPl(aw, ah);
			for (int yy = 0; yy < ah; ++yy)
				for (int xx = 0; xx < aw; ++xx)
					actPl.at(xx, yy) = y.at(ax0 + xx, ay0 + yy);
			const GrainSplit::Plane g1Act = GrainSplit::Gauss(actPl, gsLaw.sigmaFine * scale);

			const int hw = static_cast<int>(VpUnit::HalfLuma::HalfDim(static_cast<uint32_t>(y.w)));
			const int hh = static_cast<int>(VpUnit::HalfLuma::HalfDim(static_cast<uint32_t>(y.h)));
			int ahx0 = 0, ahx1 = hw, ahy0 = 0, ahy1 = hh;
			if (ax0 > 0 || ax1 < y.w)
			{
				ahx0 = (std::max)(0, (std::min)(hw - 1, ax0 / 2));
				ahx1 = (std::max)(ahx0 + 1, (std::min)(hw, (ax1 + 1) / 2));
			}
			if (ay0 > 0 || ay1 < y.h)
			{
				ahy0 = (std::max)(0, (std::min)(hh - 1, ay0 / 2));
				ahy1 = (std::max)(ahy0 + 1, (std::min)(hh, (ay1 + 1) / 2));
			}
			GrainSplit::Plane yhAct(ahx1 - ahx0, ahy1 - ahy0);
			for (int j = ahy0; j < ahy1; ++j)
			{
				const int y0h = (std::max)(ay0, (std::min)(ay1 - 1, VpUnit::HalfLuma::Tap0(j, y.h)));
				const int y1h = (std::max)(ay0, (std::min)(ay1 - 1, VpUnit::HalfLuma::Tap1(j, y.h)));
				for (int i = ahx0; i < ahx1; ++i)
				{
					const int x0h = (std::max)(ax0, (std::min)(ax1 - 1, VpUnit::HalfLuma::Tap0(i, y.w)));
					const int x1h = (std::max)(ax0, (std::min)(ax1 - 1, VpUnit::HalfLuma::Tap1(i, y.w)));
					yhAct.at(i - ahx0, j - ahy0) = VpUnit::HalfLuma::MeanF(
						y.at(x0h, y0h), y.at(x1h, y0h), y.at(x0h, y1h), y.at(x1h, y1h));
				}
			}
			const GrainSplit::Plane gbhAct = GrainSplit::V3HalfBlur(yhAct, gsLaw.sigmaBase * scale);
			const GrainSplit::Plane g6hAct = GrainSplit::V3HalfBlur(yhAct, gsLaw.sigmaLow * scale);
			auto lowAtAct = [&](const GrainSplit::Plane& hAct, int px, int py) {
				const double hx = (static_cast<double>(px) + 0.5) * 0.5 - 0.5;
				const double hy = (static_cast<double>(py) + 0.5) * 0.5 - 0.5;
				const int i0 = static_cast<int>(std::floor(hx)), j0 = static_cast<int>(std::floor(hy));
				const double fx = hx - i0, fy = hy - j0;
				auto fetch = [&](int ix, int iy) {
					const int cx = (std::max)(ahx0, (std::min)(ahx1 - 1, ix)) - ahx0;
					const int cy = (std::max)(ahy0, (std::min)(ahy1 - 1, iy)) - ahy0;
					return hAct.at(cx, cy);
				};
				const double top = fetch(i0, j0) + (fetch(i0 + 1, j0) - fetch(i0, j0)) * fx;
				const double bot = fetch(i0, j0 + 1) + (fetch(i0 + 1, j0 + 1) - fetch(i0, j0 + 1)) * fx;
				return top + (bot - top) * fy;
			};

			GrainSplit::Plane d1Act(aw, ah), d2Act(aw, ah), d3Act(aw, ah), dAct(aw, ah);
			for (int yy = 0; yy < ah; ++yy)
				for (int xx = 0; xx < aw; ++xx)
				{
					const double gb = lowAtAct(gbhAct, ax0 + xx, ay0 + yy);
					const double g6 = lowAtAct(g6hAct, ax0 + xx, ay0 + yy);
					const double g1v = g1Act.at(xx, yy);
					const double d1v = actPl.at(xx, yy) - g1v;
					const double d2v = g1v - gb;
					d1Act.at(xx, yy) = d1v;
					d2Act.at(xx, yy) = d2v;
					d3Act.at(xx, yy) = gb - g6;
					dAct.at(xx, yy) = d1v + d2v;
				}

			const int abx0 = 0, aby0 = 0, abx1 = pg.gw, aby1 = pg.gh;
			std::vector<double> quiet(nb, 0.0);
			for (int by = aby0; by < aby1; ++by)
				for (int bx = abx0; bx < abx1; ++bx)
				{
					std::vector<double> e;
					double s1 = 0.0, s2 = 0.0, s3 = 0.0;
					int cnt = 0;
					for (int sj = 0; sj < gsLaw.subBlocks; ++sj)
						for (int si = 0; si < gsLaw.subBlocks; ++si)
						{
							const int sx0 = (std::max)(ax0, blkOrgX + bx * blockPx + si * blockPx / gsLaw.subBlocks);
							const int sx1 = (std::min)(ax1, blkOrgX + bx * blockPx + (si + 1) * blockPx / gsLaw.subBlocks);
							const int sy0 = (std::max)(ay0, blkOrgY + by * blockPx + sj * blockPx / gsLaw.subBlocks);
							const int sy1 = (std::min)(ay1, blkOrgY + by * blockPx + (sj + 1) * blockPx / gsLaw.subBlocks);
							if (sx1 <= sx0 || sy1 <= sy0) continue;
							double sum = 0.0;
							for (int yy = sy0; yy < sy1; ++yy)
								for (int xx = sx0; xx < sx1; ++xx)
								{
									const double dv = dAct.at(xx - ax0, yy - ay0);
									const double v1 = d1Act.at(xx - ax0, yy - ay0);
									const double v2 = d2Act.at(xx - ax0, yy - ay0);
									const double v3 = d3Act.at(xx - ax0, yy - ay0);
									sum += dv * dv;
									s1 += v1 * v1; s2 += v2 * v2; s3 += v3 * v3;
									++cnt;
								}
							e.push_back(sum / static_cast<double>((sx1 - sx0) * (sy1 - sy0)));
						}
					std::sort(e.begin(), e.end());
					const size_t nq = (std::min)(e.size(), static_cast<size_t>((std::max)(1, gsLaw.quietSubBlocks)));
					double mq = 0.0;
					for (size_t k = 0; k < nq; ++k) mq += e[k];
					const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(pg.gw) + static_cast<size_t>(bx);
					quiet[idx] = nq ? gsLaw.grainCal * mq / static_cast<double>(nq) : 0.0;
					const double invC = 1.0 / static_cast<double>((std::max)(cnt, 1));
					spE1[idx] = s1 * invC;
					spE2[idx] = s2 * invC;
					spE3[idx] = s3 * invC;
				}
			const size_t actCount = static_cast<size_t>(abx1 - abx0) * static_cast<size_t>(aby1 - aby0);
			std::vector<double> actN(actCount, 0.0), actQuiet(actCount, 0.0), actLuma(actCount, 0.0);
			size_t kAct = 0;
			for (int by = aby0; by < aby1; ++by)
				for (int bx = abx0; bx < abx1; ++bx)
				{
					double m = 1e300;
					for (int j = -gsLaw.neighbourhood; j <= gsLaw.neighbourhood; ++j)
						for (int i = -gsLaw.neighbourhood; i <= gsLaw.neighbourhood; ++i)
						{
							const int qx = (std::max)(abx0, (std::min)(abx1 - 1, bx + i));
							const int qy = (std::max)(aby0, (std::min)(aby1 - 1, by + j));
							m = (std::min)(m, quiet[static_cast<size_t>(qy) * static_cast<size_t>(pg.gw) + static_cast<size_t>(qx)]);
						}
					const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(pg.gw) + static_cast<size_t>(bx);
					actN[kAct] = m;
					actQuiet[kAct] = quiet[idx];
					const int lx = (std::max)(ax0, (std::min)(ax1 - 1, blkOrgX + bx * blockPx + blockPx / 2));
					const int ly = (std::max)(ay0, (std::min)(ay1 - 1, blkOrgY + by * blockPx + blockPx / 2));
					actLuma[kAct] = lowAtAct(gbhAct, lx, ly);
					++kAct;
				}
			GrainSplit::ApplyLevelCap(actN, actQuiet, actLuma, gsLaw, false);
			kAct = 0;
			for (int by = aby0; by < aby1; ++by)
				for (int bx = abx0; bx < abx1; ++bx)
					spN[static_cast<size_t>(by) * static_cast<size_t>(pg.gw) + static_cast<size_t>(bx)] = actN[kAct++];
		}

		float n1F = 0.0f, n2F = 0.0f, rhoF = 0.0f;
		TextureRestore::BandWhiteShares(scale, n1F, n2F, rhoF);
		out.n1Share = static_cast<double>(n1F);
		out.n2Share = static_cast<double>(n2F);
		out.rhoW = static_cast<double>(rhoF);

		for (int ty = 0; ty < th; ++ty)
			for (int tx = 0; tx < tw; ++tx)
			{
				const int t0x = (std::max)(tx * tilePx, ax0);
				const int t0y = (std::max)(ty * tilePx, ay0);
				const int t1x = (std::min)((tx + 1) * tilePx, ax1);
				const int t1y = (std::min)((ty + 1) * tilePx, ay1);
				if (t1x <= t0x || t1y <= t0y)
				{
					out.energy.at(tx, ty) = Vec4{ 0.0, 0.0, 0.0, 0.0 };
					out.grain.at(tx, ty) = Vec4{ -1.0, -1.0, 0.0, 0.0 };
					continue;
				}
				const int b0x = (std::max)(0, t0x - blkOrgX) / blockPx, b0y = (std::max)(0, t0y - blkOrgY) / blockPx;
				const int b1x = (std::max)(b0x + 1, ((std::max)(0, t1x - blkOrgX) + blockPx - 1) / blockPx);
				const int b1y = (std::max)(b0y + 1, ((std::max)(0, t1y - blkOrgY) + blockPx - 1) / blockPx);
				double e1Acc = 0.0, e2Acc = 0.0, e3Acc = 0.0, nAcc = 0.0, aAcc = 0.0;
				for (int by = b0y; by < b1y; ++by)
				{
					const int oy = (std::min)(t1y, blkOrgY + (by + 1) * blockPx) - (std::max)(t0y, blkOrgY + by * blockPx);
					for (int bx = b0x; bx < b1x; ++bx)
					{
						const int ox = (std::min)(t1x, blkOrgX + (bx + 1) * blockPx) - (std::max)(t0x, blkOrgX + bx * blockPx);
						const double area = static_cast<double>((std::max)(0, ox) * (std::max)(0, oy));
						if (!(area > 0.0)) continue;
						const int qx = (std::max)(0, (std::min)(pg.gw - 1, bx));
						const int qy = (std::max)(0, (std::min)(pg.gh - 1, by));
						const size_t idx = static_cast<size_t>(qy) * static_cast<size_t>(pg.gw) + static_cast<size_t>(qx);
						const double nbv = spN[idx];
						if (std::isfinite(nbv) && nbv >= 0.0 && std::isfinite(spE1[idx]) && std::isfinite(spE2[idx]) && std::isfinite(spE3[idx]))
						{
							e1Acc += area * (std::max)(0.0, spE1[idx]);
							e2Acc += area * (std::max)(0.0, spE2[idx]);
							e3Acc += area * (std::max)(0.0, spE3[idx]);
							nAcc += area * nbv;
							aAcc += area;
						}
					}
				}
				if (!(aAcc > 0.0))
				{
					out.energy.at(tx, ty) = Vec4{ 0.0, 0.0, 0.0, 0.0 };
					out.grain.at(tx, ty) = Vec4{ -1.0, -1.0, 0.0, 0.0 };
					continue;
				}
				const double invA = 1.0 / aAcc;
				out.energy.at(tx, ty) = Vec4{ (e1Acc * invA) * eScale, (e2Acc * invA) * eScale, (e3Acc * invA) * eScale, 0.0 };
				const double nv = (nAcc * invA) * eScale;
				out.grain.at(tx, ty) = Vec4{ nv * out.n1Share, nv * out.n2Share, 0.0, 1.0 };
			}
		return out;
	}

	// Continuous discrete Parseval + D2 order-statistic soft-grain adaptation (mirrors TextureRestore.cpp::REF_BODY 1:1).
	template <typename T>
	inline void AdaptSoftGrain(T qBest, T qE1, T qE2, T gtX, T gtY, T whiteSum, T whiteW2, T rhoW, T sigFloor, T& sN1, T& sN2, T& g2Local)
	{
		g2Local = gtY;
		if (!(qBest > T(0))) return;
		const T f1 = qE1 / qBest;
		const T f2 = qE2 / qBest;
		const T cal2Ratio = static_cast<T>(TextureRestore::kGrainCal2 / TextureRestore::kGrainCal1);
		const T excess = static_cast<T>(TextureRestore::kGrainExcess);
		const T sigLo = static_cast<T>(TextureRestore::kTextureSigLo);
		const T tSoft = (std::max)(T(0), (f2 - whiteW2) / (std::max)(T(1) - whiteW2, T(1e-6)));
		const T calD = T(1) + tSoft * (cal2Ratio - T(1));
		const T rhoEff = rhoW + tSoft * (T(1) - rhoW);
		const T denomEff = T(1) + T(2) * rhoEff * std::sqrt((std::max)(T(0), f1 * f2));
		auto smooth01 = [](T lo, T hi, T x) {
			const T t = (std::max)(T(0), (std::min)(T(1), (x - lo) / (hi - lo)));
			return t * t * (T(3) - T(2) * t);
		};
		const T gtN = (gtX + gtY) / whiteSum;
		if (gtN > T(0))
			g2Local = (std::max)(gtY, (gtN * calD / denomEff) * f2);
		const T sNSum = sN1 + sN2;
		if (sNSum > T(0))
		{
			const T sNTotal = sNSum / whiteSum;
			const T gDom = T(1) - smooth01(excess, excess + sigLo, (qBest * denomEff) / (std::max)(sNTotal * calD + sigFloor, T(1e-30)));
			const T sn1Target = (std::min)(sN1, (sNTotal * calD / denomEff) * f1);
			const T sn2Target = (std::max)(sN2, (std::max)((sNTotal * calD / denomEff) * f2, qE2));
			sN1 = sN1 + (sn1Target - sN1) * gDom;
			sN2 = sN2 + (sn2Target - sN2) * gDom;
		}
	}

	class Model
	{
	public:
		void Forget() { forget = true; }
		bool LastWasCut() const { return lastCut; }
		// U7 v3 partial reset (the module's): the last frame was a fade with its keep (no restart) and the keep applied (amplitude).
		bool LastWasFadePartial() const { return lastFadePartial; }
		double LastHistoryKeep() const { return lastHistoryKeep; }
		// cut_soft_reset (the module's): the last frame was a soft reset, and the count (SceneSoftResets()).
		bool LastWasSoftPartial() const { return lastSoftPartial; }
		unsigned long long SoftResets() const { return softResets; }
		bool LastWasRepeat() const { return lastRepeat; }
		int TileW() const { return tw; }
		int TileH() const { return th; }
		int Tile() const { return tilePx; }
		const std::vector<TileDebug>& Debug() const { return debug; }
		double RestartShare() const
		{
			if (debug.empty()) return 0.0;
			int n = 0;
			for (const TileDebug& t : debug) n += t.restart ? 1 : 0;
			return static_cast<double>(n) / debug.size();
		}

		// One presented source frame: y in the signal's codes; returns the restored luma.
		Image Frame(const Image& y, const TextureRestore::Params& p, const Field* field = nullptr)
		{
			using namespace TextureRestore;
			lastCut = false;
			lastRepeat = false;
			lastFadePartial = false;
			lastSoftPartial = false;
			lastHistoryKeep = 1.0;
			const double cap = EffectiveCap(p.cap);
			if (!(cap > 1.0))
			{
				forget = true;   // the module returns the source; the history restarts when re-enabled
				return y;
			}
			const double lines = p.planeLines > 0.0 ? p.planeLines : y.h;
			const double scale = Scale(lines);
			const int T = TilePx(scale);
			const int ntw = (y.w + T - 1) / T, nth = (y.h + T - 1) / T;
			int pb[4] = {};
			const bool hc = PictureBounds(p.picture, y.w, y.h, pb);
			const bool sameCrop = (hc == hasCrop) && (!hc || (pb[0] == picBounds[0] && pb[1] == picBounds[1] && pb[2] == picBounds[2] && pb[3] == picBounds[3]));
			const bool sameSize = have && ntw == tw && nth == th && T == tilePx && y.w == width && y.h == height && sameCrop;
			const bool repeat = have && sameSize && !forget && p.sequence != 0 && p.sequence == sequence;
			const bool restartAll = !repeat && (!have || !sameSize || forget || p.sequence == 0 || p.sequence != sequence + 1);
			tw = ntw; th = nth; tilePx = T; width = y.w; height = y.h; hasCrop = hc;
			for (int k = 0; k < 4; ++k) picBounds[k] = pb[k];
			const Bands b = MakeBands(y, scale);
			if (!repeat)
			{
				Advance(y, b, p, field, cap, restartAll);
				prevLow2 = b.low2;
			}
			lastRepeat = repeat;
			return ApplyGains(y, b, 1.0, 1.0, p.picture);
		}

		// Hunt 3 (the crossfade's path being left): the last frame's gains on a picture of
		// another geometry: its own bands at its own scale, the tile gains at the same picture
		// position. Never advances.
		Image ForeignFrame(const Image& y, const TextureRestore::Params& p) const
		{
			using namespace TextureRestore;
			if (!(EffectiveCap(p.cap) > 1.0) || !have) return y;
			const double scale = Scale(p.planeLines > 0.0 ? p.planeLines : y.h);
			return ApplyGains(y, MakeBands(y, scale), static_cast<double>(width) / y.w, static_cast<double>(height) / y.h, p.picture);
		}

	private:
		bool have = false, forget = false, lastCut = false, lastRepeat = false, lastFadePartial = false;
		bool lastSoftPartial = false;
		unsigned long long softResets = 0;
		double lastHistoryKeep = 1.0;
		uint64_t sequence = 0;
		int tw = 0, th = 0, tilePx = 16, width = 0, height = 0;
		bool hasCrop = false;
		int picBounds[4] = {};
		TileGrid ref, gains;   // ref: (N1r, T1r, T2r, Fr); gains: (gG, gT1, gT2, N1)
		Image prevLow2;        // the previous frame's L2 (half resolution)
		double m1 = 0.0, m2 = 0.0;
		int hist = 0;
		std::vector<TileDebug> debug;

		// The vector of the field block under plane position (px, py) (continuous, texel centres
		// at +0.5), in plane px; false = no field or an untrusted block.
		static bool VectorAt(const Field* field, const TextureRestore::Params& p, double px, double py, double& vx, double& vy)
		{
			vx = vy = 0.0;
			if (!field) return false;
			const double toX = p.fieldScaleX > 0.0 ? p.fieldScaleX : p.fieldScale, toY = p.fieldScale;
			const int fx = (std::max)(0, (std::min)(field->w - 1, static_cast<int>(std::floor(px * toX / 16.0))));
			const int fy = (std::max)(0, (std::min)(field->h - 1, static_cast<int>(std::floor(py * toY / 16.0))));
			const float* f = field->at(fx, fy);
			if (!(f[2] > 0.5f)) return false;
			vx = f[0] / toX;
			vy = f[1] / toY;
			return true;
		}

		// The half-resolution band at a continuous plane position: bilinear at p / 2, clamped.
		static double LowAtPos(const Image& half, double px, double py)
		{
			const double hx = px * 0.5 - 0.5, hy = py * 0.5 - 0.5;
			const int x0 = static_cast<int>(std::floor(hx)), y0 = static_cast<int>(std::floor(hy));
			const double fx = hx - x0, fy = hy - y0;
			return (half.get(x0, y0) * (1.0 - fx) + half.get(x0 + 1, y0) * fx) * (1.0 - fy) +
				(half.get(x0, y0 + 1) * (1.0 - fx) + half.get(x0 + 1, y0 + 1) * fx) * fy;
		}

		// The previous frame's tile position of tile (tx, ty)'s content (tile coordinates); false
		// = an untrusted block (with a field). Without a field the same tile.
		bool Carry(int tx, int ty, const TextureRestore::Params& p, const Field* field, double& u, double& v) const
		{
			const double T = tilePx;
			const double cx = (std::min)((tx + 0.5) * T, width - 0.5), cy = (std::min)((ty + 0.5) * T, height - 0.5);
			u = tx; v = ty;
			if (!field) return true;
			double vx, vy;
			if (!VectorAt(field, p, cx, cy, vx, vy)) return false;
			u = (cx - vx) / T - 0.5; v = (cy - vy) / T - 0.5;
			return true;
		}

		// Live P11/P10 ingest: reads GrainSplit::Compute block energies (e1, e2, e3) + grain level N via shared
		// IngestBandStats, distributes N across D1/D2 via BandWhiteShares, and measures low-band change energy from low2.
		void Advance(const Image& y, const Bands& b, const TextureRestore::Params& p, const Field* field, double cap, bool restartAll)
		{
			using namespace TextureRestore;
			// Match kGrainLaw.blockPx (tilePx = 16 at <= 2160 lines): GrainSplit's 4x4 sub-block
			// calibration (kGrainCal1 = 2.2) assumes 4x4 px sub-blocks. (P11CpuModel below uses
			// RegionEvidence::BlockSizeFor(y.h) to mirror live GPU P11 re_s2/re_s4 grid geometry.)
			const IngestedTileStats ing = IngestBandStats(y, b.scale, tilePx, p, tw, th, tilePx, 1.0);
			const double whiteSum = ing.n1Share + ing.n2Share;
			const double whiteW2 = ing.n2Share / (std::max)(whiteSum, 1e-6);
			const double whiteR21 = ing.n2Share / (std::max)(ing.n1Share, 1e-6);
			const double rhoW = ing.rhoW;

			int pic[4] = {};
			const bool hasPic = PictureBounds(p.picture, y.w, y.h, pic);
			const int ax0 = hasPic ? pic[0] : 0, ay0 = hasPic ? pic[1] : 0;
			const int ax1 = hasPic ? (pic[2] + 1) : y.w, ay1 = hasPic ? (pic[3] + 1) : y.h;

			const int T = tilePx;
			TileGrid a = ing.energy, grain = ing.grain;
			for (int ty = 0; ty < th; ++ty)
				for (int tx = 0; tx < tw; ++tx)
				{
					if (grain.at(tx, ty).x < 0.0) continue;
					const int t0x = (std::max)(tx * T, ax0), t0y = (std::max)(ty * T, ay0);
					const int t1x = (std::min)((tx + 1) * T, ax1), t1y = (std::min)((ty + 1) * T, ay1);
					const int h0x = t0x / 2, h0y = t0y / 2;
					const int h1x = (std::min)(b.low2.w, (std::max)(h0x + 1, (t1x + 1) / 2));
					const int h1y = (std::min)(b.low2.h, (std::max)(h0y + 1, (t1y + 1) / 2));
					double muAcc = 0.0, chgAcc = 0.0, lCnt = 0.0;
					for (int hy = h0y; hy < h1y; ++hy)
						for (int hx = h0x; hx < h1x; ++hx)
						{
							const double l2 = b.low2.at(hx, hy);
							muAcc += l2;
							if (!restartAll)
							{
								const double ppx = static_cast<double>(hx) * 2.0 + 1.0;
								const double ppy = static_cast<double>(hy) * 2.0 + 1.0;
								double vx = 0.0, vy = 0.0;
								VectorAt(field, p, ppx, ppy, vx, vy);
								const double dc = l2 - LowAtPos(prevLow2, ppx - vx, ppy - vy);
								chgAcc += dc * dc;
							}
							lCnt += 1.0;
						}
					const double invL = 1.0 / (std::max)(lCnt, 1.0);
					a.at(tx, ty).w = muAcc * invL;
					grain.at(tx, ty).z = chgAcc * invL;
				}
			const double allow = MeanAllowanceCodes(p.bitrateQuality, p.colorDepth);
			const double eight = EightBitStep(p.colorDepth);
			const double fg = std::pow(kGrainFloorCodes8 * eight, 2.0), ft = std::pow(kTextureFloorCodes8 * eight, 2.0);
			const double sf = std::pow(CodingNoiseCodes8(p.bitrateQuality) * eight, 2.0);   // texture evidence: above grain and coding noise
			// Mirror TextureRestore.cpp::REF_BODY: adapt Parseval white-noise band shares to spatially correlated
			// (soft/optical) grain using the quietest valid tile in the 5x5 neighbourhood (kGrainNeighbourhood).
			std::vector<double> tileQBest(static_cast<size_t>(tw) * th, -1.0);
			std::vector<double> tileQE1(static_cast<size_t>(tw) * th, 0.0);
			std::vector<double> tileQE2(static_cast<size_t>(tw) * th, 0.0);
			std::vector<double> tileG2Local(static_cast<size_t>(tw) * th, 0.0);
			std::vector<double> tileN1(static_cast<size_t>(tw) * th, 0.0);
			std::vector<double> tileN2(static_cast<size_t>(tw) * th, 0.0);
			for (int ty = 0; ty < th; ++ty)
				for (int tx = 0; tx < tw; ++tx)
				{
					double qBest = -1.0, qE1 = 0.0, qE2 = 0.0;
					for (int dy = -kGrainNeighbourhood; dy <= kGrainNeighbourhood; ++dy)
						for (int dx = -kGrainNeighbourhood; dx <= kGrainNeighbourhood; ++dx)
						{
							if (grain.get(tx + dx, ty + dy).x < 0.0) continue;
							const Vec4& s = a.get(tx + dx, ty + dy);
							const double qs = s.x + s.y;
							if (qBest < 0.0 || qs < qBest) { qBest = qs; qE1 = s.x; qE2 = s.y; }
						}
					const size_t idx = static_cast<size_t>(ty) * tw + tx;
					const Vec4& gt = grain.at(tx, ty);
					tileQBest[idx] = qBest;
					tileQE1[idx] = qE1;
					tileQE2[idx] = qE2;
					double n1Loc = gt.x, n2Loc = gt.y, g2Loc = gt.y;
					if (gt.x >= 0.0)
						AdaptSoftGrain(qBest, qE1, qE2, gt.x, gt.y, whiteSum, whiteW2, rhoW, sf, n1Loc, n2Loc, g2Loc);
					tileN1[idx] = n1Loc;
					tileN2[idx] = n2Loc;
					tileG2Local[idx] = g2Loc;
				}
			const double dec = Decay(p.sourceHz);
			// A tile's low band changed: its change energy above the coding allowance plus the
			// mid band's grain level times kLowChangeNoise (transferring carried previous-frame fine
			// grain old.x via the adapted physical band ratio sN2 / sN1 so coarse I->B grain stripping
			// never falsely restarts static tiles, plus exact fade AC allowance on confirmed fades).
			auto changed = [&](int tx, int ty, double prevGrainX, double sN1, double sN2, double fadeChgAllow = 0.0) {
				const size_t tidx = static_cast<size_t>(ty) * tw + tx;
				const Vec4& g = grain.at(tx, ty);
				const double bandRatio = (sN1 > 1e-6 * fg) ? (sN2 / sN1) : whiteR21;
				const double g2Chg = (std::max)(tileG2Local[tidx], prevGrainX * bandRatio);
				return g.z > allow * allow + kLowChangeNoise * g2Chg + fadeChgAllow;
			};
			// FRAME: cut / fade.
			bool flag = restartAll;
			double keep2 = 1.0;   // U7 v3 partial reset: the fade keep squared (1 off a fade)
			{
				double nchanged = 0.0, count = 0.0, sum = 0.0;
				for (int ty = 0; ty < th; ++ty)
					for (int tx = 0; tx < tw; ++tx)
					{
						sum += a.at(tx, ty).w;
						count += 1.0;
						if (!restartAll)
						{
							double u = tx, v = ty;
							const double prevGrainX = Carry(tx, ty, p, field, u, v)
								? (field ? ref.bilinear(u, v).x : ref.at(tx, ty).x) * dec
								: 0.0;
							const size_t tidx = static_cast<size_t>(ty) * tw + tx;
							if (changed(tx, ty, prevGrainX, tileN1[tidx], tileN2[tidx])) nchanged += 1.0;
						}
					}
				const double mean = sum / (std::max)(count, 1.0);
				if (!restartAll)
				{
					if (p.sceneReader)
					{
						// The shared judge's verdict (no record = restart, as the module). U7 v3: a fade with its keep is a partial
						// reset (the references take one more decay step, keep^2), not a restart; softReset & vectorVeto mirror TextureRestore.cpp.
						const VpDetailRestore::SceneRestartAnswer sa = VpDetailRestore::SceneRestartOf(
							p.sequence, p.sceneReader, p.softReset, p.vectorVeto, p.vectorTrustReader, p.memo);
						lastCut = sa.restart;
						flag = lastCut;
						lastFadePartial = sa.fadePartial;
						lastSoftPartial = sa.softPartial;
						softResets += sa.softPartial ? 1u : 0u;
						lastHistoryKeep = sa.historyKeep;
						if (sa.fadePartial || sa.softPartial)
							keep2 = static_cast<double>(sa.historyKeep) * sa.historyKeep;
					}
					else
					{
						const double fs = TileJudgeReference::kFadeStepShare * allow;
						const double d0 = mean - m1, d1 = m1 - m2;
						const bool fade = hist >= 2 && std::fabs(d0) > fs && std::fabs(d1) > fs && d0 * d1 > 0.0;
						const bool cut = nchanged > TileJudgeReference::kCutShare * count;
						lastCut = cut || fade;
						flag = cut || fade;
					}
				}
				if (restartAll) { m2 = mean; m1 = mean; hist = 1; }
				else { m2 = m1; m1 = mean; hist = (std::min)(hist + 1, 2); }
			}
			// REF: smoothed current statistics, references, gains.
			TileGrid newRef(tw, th), newGains(tw, th);
			debug.assign(static_cast<size_t>(tw) * th, TileDebug());
			static const double k3[3] = { 0.25, 0.5, 0.25 };
			for (int ty = 0; ty < th; ++ty)
				for (int tx = 0; tx < tw; ++tx)
				{
					if (grain.at(tx, ty).x < 0.0)
					{
						newRef.at(tx, ty) = Vec4{ 0.0, 0.0, 0.0, 0.0 };
						newGains.at(tx, ty) = Vec4{ 1.0, 1.0, 1.0, 0.0 };
						continue;
					}
					double sE1 = 0, sE2 = 0, sE3 = 0, sN1 = 0, sN2 = 0, wSum = 0;
					for (int dy = -1; dy <= 1; ++dy)
						for (int dx = -1; dx <= 1; ++dx)
						{
							const double wgt = k3[dx + 1] * k3[dy + 1];
							const Vec4& g = grain.get(tx + dx, ty + dy);
							if (g.x >= 0.0)
							{
								const Vec4& s = a.get(tx + dx, ty + dy);
								sE1 += wgt * s.x; sE2 += wgt * s.y; sE3 += wgt * s.z;
								sN1 += wgt * g.x; sN2 += wgt * g.y;
								wSum += wgt;
							}
						}
					if (wSum > 0.0) { sE1 /= wSum; sE2 /= wSum; sE3 /= wSum; sN1 /= wSum; sN2 /= wSum; }
					{
						const size_t tidx = static_cast<size_t>(ty) * tw + tx;
						const Vec4& gt = grain.at(tx, ty);
						double g2Dummy = gt.y;
						AdaptSoftGrain(tileQBest[tidx], tileQE1[tidx], tileQE2[tidx], gt.x, gt.y, whiteSum, whiteW2, rhoW, sf, sN1, sN2, g2Dummy);
					}
					const double T1 = (std::max)(0.0, sE1 - kGrainExcess * sN1);
					const double T2 = (std::max)(0.0, sE2 - kGrainExcess * sN2);
					const double F = T2 / (T2 + sE3 + ft);
					bool restart = flag;
					Vec4 old;
					if (!restart)
					{
						double u, v;
						const bool trusted = Carry(tx, ty, p, field, u, v);
						if (!trusted) restart = true;
						else
						{
							old = field ? ref.bilinear(u, v) : ref.at(tx, ty);
							old.x *= dec; old.y *= dec; old.z *= dec; old.w *= dec;
							old.x *= keep2; old.y *= keep2; old.z *= keep2;   // U7 v3: the fade keep^2 on the energies only (not F), as the module
							const double fadeK = std::sqrt(Clamp(keep2, 1e-6, 1.0));
							const double fadeRatio = (1.0 - fadeK) / fadeK;
							const double fadeChgAllow = fadeRatio * fadeRatio * sE3;
							if (changed(tx, ty, old.x, sN1, sN2, fadeChgAllow)) restart = true;
							if (F < kPullLo * old.w) restart = true;
							if (T2 + ft < kMidLossLo * (old.z + ft)) restart = true;
						}
					}
					Vec4 r;
					if (restart) { r.x = sN1; r.y = T1; r.z = T2; r.w = F; }
					else { r.x = (std::max)(sN1, old.x); r.y = (std::max)(T1, old.y); r.z = (std::max)(T2, old.z); r.w = (std::max)(F, old.w); }
					newRef.at(tx, ty) = r;
					const double bandRatio = (sN1 > 1e-6 * fg) ? (sN2 / sN1) : whiteR21;
					// P-TD E4 (mirrors the REF shader): Parseval mid-band spillover consistency * D1 grain-jump gate.
					const double dGrain = (std::max)(r.x - sN1, 0.0);
					const double midUnattenuated = RampMath::Smoothstep<double>(1.0 / kGrainExcess, 1.0,
						(dGrain * whiteR21 + ft) / (std::max)((std::max)(r.z - T2, 0.0) + ft, 1e-30), RampMath::SmoothRule::Unguarded);
					const double jumpW = midUnattenuated * RampMath::Smoothstep<double>(kGrainExcess, kGrainExcess + kTextureSigLo,
						r.x / (std::max)(sN1, fg), RampMath::SmoothRule::Unguarded);
					const double r1Sig = (std::max)(r.y - jumpW * dGrain, T1);
					const double r2Sig = (std::max)(r.z - jumpW * dGrain * whiteR21, T2);
					const double r1SpillW = RampMath::Smoothstep<double>(kGrainExcess, kGrainExcess + kTextureSigLo,
						r.x / (std::max)(r.y, 1e-30), RampMath::SmoothRule::Unguarded);
					const double r2SpillW = r1SpillW * RampMath::Smoothstep<double>(kGrainExcess, kGrainExcess + kTextureSigLo,
						(r.x * whiteR21) / (std::max)(r.z, 1e-30), RampMath::SmoothRule::Unguarded);
					const double grainCap = (std::min)(cap, 1.0 + kGrainGainBound);
					const double gT1Cap = cap + (grainCap - cap) * (jumpW * r1SpillW);
					const double gT2Cap = cap + (grainCap - cap) * (jumpW * r2SpillW);
					const double gG = Clamp(std::sqrt((r.x + fg) / ((sN1 + fg) * (1.0 + kGrainMargin))), 1.0, grainCap);
					double gT1 = Clamp(std::sqrt((r1Sig + ft) / (T1 + kTextureMargin * sN1 + ft)), 1.0, gT1Cap);
					double gT2 = Clamp(std::sqrt((r2Sig + ft) / (T2 + kTextureMargin * sN2 + ft)), 1.0, gT2Cap);
					const double w = RampMath::Smoothstep<double>(kFocusLo, kFocusHi, F, RampMath::SmoothRule::Unguarded) * RampMath::Smoothstep<double>(kFocusLo, kFocusHi, r.w, RampMath::SmoothRule::Unguarded) *
						RampMath::Smoothstep<double>(kPullLo, kPullHi, F / (std::max)(r.w, 1e-30), RampMath::SmoothRule::Unguarded) *
						RampMath::Smoothstep<double>(kMidLossLo, kMidLossHi, (T2 + ft) / (r.z + ft), RampMath::SmoothRule::Unguarded) *
						RampMath::Smoothstep<double>(kTextureSigLo, kTextureSigHi, r.z / (sN2 + sf), RampMath::SmoothRule::Unguarded) *
						RampMath::Smoothstep<double>(kTextureSigLo, kTextureSigHi, T2 / (sN2 + sf), RampMath::SmoothRule::Unguarded);
					gT1 = 1.0 + (gT1 - 1.0) * w;
					gT2 = 1.0 + (gT2 - 1.0) * w;
					Vec4& g = newGains.at(tx, ty);
					g.x = gG; g.y = gT1; g.z = gT2; g.w = sN1;
					TileDebug& d = debug[static_cast<size_t>(ty) * tw + tx];
					d.gG = gG; d.gT1 = gT1; d.gT2 = gT2; d.n1 = sN1; d.n2 = sN2; d.w = w;
					d.F = F; d.Fref = r.w; d.T1 = T1; d.T1ref = r.y; d.T2 = T2; d.T2ref = r.z; d.N1ref = r.x;
					d.restart = restart;
				}
			ref = newRef;
			gains = newGains;
			sequence = p.sequence;
			have = true;
			forget = false;
		}

		// APPLY: the pixel split and the gains, bilinear between tile centres.
		// rx, ry: decided plane px per plane px of y (hunt 3: a picture of another geometry reads
		// the tile gains at the same picture position; 1 = the decided geometry itself).
		Image ApplyGains(const Image& y, const Bands& b, double rx = 1.0, double ry = 1.0, const pl_rect2df& picture = {}) const
		{
			using namespace TextureRestore;
			Image out(y.w, y.h);
			// The shader's d1 one pixel beyond the edges is that of the clamp-extended picture
			// (its G1 window shifted, not the edge pixel's d1): the extended picture's own d1.
			Image ext(y.w + 2, y.h + 2);
			for (int yy = 0; yy < ext.h; ++yy)
				for (int x = 0; x < ext.w; ++x) ext.at(x, yy) = y.get(x - 1, yy - 1);
			const Image extG1 = G1(ext, b.scale);
			Image d1(ext.w, ext.h);
			for (size_t i = 0; i < ext.v.size(); ++i) d1.v[i] = ext.v[i] - extG1.v[i];
			const double T = tilePx;
			// W23-NX-S5-L4: mirror TextureRestore.cpp's active-picture tile clamping so bar tiles
			// (gains.w = 0) never bleed across active-picture borders.
			int tloX = 0, tloY = 0, thiX = gains.w - 1, thiY = gains.h - 1;
			if (picture.x1 > picture.x0 && picture.y1 > picture.y0 &&
				(picture.x0 > 0.0f || picture.y0 > 0.0f || picture.x1 < 1.0f || picture.y1 < 1.0f))
			{
				const int picX0 = (std::max)(0, (std::min)(y.w - 1, static_cast<int>(std::floor(picture.x0 * y.w))));
				const int picY0 = (std::max)(0, (std::min)(y.h - 1, static_cast<int>(std::floor(picture.y0 * y.h))));
				const int picX1 = (std::max)(picX0, (std::min)(y.w - 1, static_cast<int>(std::ceil(picture.x1 * y.w)) - 1));
				const int picY1 = (std::max)(picY0, (std::min)(y.h - 1, static_cast<int>(std::ceil(picture.y1 * y.h)) - 1));
				if (rx != 1.0 || ry != 1.0)
				{
					tloX = (std::max)(0, (std::min)(gains.w - 1, static_cast<int>(std::floor((picX0 + 0.5) * rx / T))));
					tloY = (std::max)(0, (std::min)(gains.h - 1, static_cast<int>(std::floor((picY0 + 0.5) * ry / T))));
					thiX = (std::max)(tloX, (std::min)(gains.w - 1, static_cast<int>(std::floor((picX1 + 0.5) * rx / T))));
					thiY = (std::max)(tloY, (std::min)(gains.h - 1, static_cast<int>(std::floor((picY1 + 0.5) * ry / T))));
				}
				else
				{
					tloX = (std::max)(0, (std::min)(gains.w - 1, picX0 / tilePx));
					tloY = (std::max)(0, (std::min)(gains.h - 1, picY0 / tilePx));
					thiX = (std::max)(tloX, (std::min)(gains.w - 1, picX1 / tilePx));
					thiY = (std::max)(tloY, (std::min)(gains.h - 1, picY1 / tilePx));
				}
			}
			for (int yy = 0; yy < y.h; ++yy)
				for (int x = 0; x < y.w; ++x)
				{
					double e1 = 0.0;
					for (int dy = -1; dy <= 1; ++dy)
						for (int dx = -1; dx <= 1; ++dx)
						{
							const double v = d1.at(x + 1 + dx, yy + 1 + dy);
							e1 += v * v;
						}
					e1 /= 9.0;
					const double dd1 = d1.at(x + 1, yy + 1);
					const double dd2 = b.g1.at(x, yy) - LowAt(b.low2, x, yy);
					const double uvx = Clamp((x + 0.5) * rx / T - 0.5, static_cast<double>(tloX), static_cast<double>(thiX));
					const double uvy = Clamp((yy + 0.5) * ry / T - 0.5, static_cast<double>(tloY), static_cast<double>(thiY));
					const int i0x = static_cast<int>(std::floor(uvx));
					const int i0y = static_cast<int>(std::floor(uvy));
					const double fx = uvx - i0x, fy = uvy - i0y;
					auto clampTile = [&](int tx, int ty) -> const Vec4& {
						return gains.at((std::max)(tloX, (std::min)(thiX, tx)), (std::max)(tloY, (std::min)(thiY, ty)));
					};
					const Vec4& a = clampTile(i0x, i0y);
					const Vec4& bT = clampTile(i0x + 1, i0y);
					const Vec4& c = clampTile(i0x, i0y + 1);
					const Vec4& d = clampTile(i0x + 1, i0y + 1);
					Vec4 g;
					g.x = (a.x * (1.0 - fx) + bT.x * fx) * (1.0 - fy) + (c.x * (1.0 - fx) + d.x * fx) * fy;
					g.y = (a.y * (1.0 - fx) + bT.y * fx) * (1.0 - fy) + (c.y * (1.0 - fx) + d.y * fx) * fy;
					g.z = (a.z * (1.0 - fx) + bT.z * fx) * (1.0 - fy) + (c.z * (1.0 - fx) + d.z * fx) * fy;
					g.w = (a.w * (1.0 - fx) + bT.w * fx) * (1.0 - fy) + (c.w * (1.0 - fx) + d.w * fx) * fy;
					const double f = Clamp(1.0 - kWienerKappa * g.w / (e1 + kEnergyEps), 0.0, 1.0);
					out.at(x, yy) = y.at(x, yy) + (g.x - 1.0) * (1.0 - f) * dd1 + (g.y - 1.0) * f * dd1 + (g.z - 1.0) * f * dd2;
				}
			return out;
		}
	};

	// Canonical float32/R16 CPU reference model mirroring shipped TextureRestore.cpp (P11_INGEST_BODY / P10 blocks +
	// REF_BODY + APPLY_BODY) promoted from TextureRestoreTests.cpp (RP-02).
	class P11CpuModel
	{
	public:
		Image Frame(const Image& y, const TextureRestore::Params& p, const Field* field = nullptr)
		{
			using namespace TextureRestore;
			const double cap = EffectiveCap(p.cap);
			if (!(cap > 1.0)) { forget = true; return y; }
			const double lines = p.planeLines > 0.0 ? p.planeLines : y.h;
			const double scale = Scale(lines);
			const int T = TilePx(scale);
			const int ntw = (y.w + T - 1) / T, nth = (y.h + T - 1) / T;
			int pb[4] = {};
			const bool hc = PictureBounds(p.picture, y.w, y.h, pb);
			const bool sameCrop = (hc == hasCrop) && (!hc || (pb[0] == picBounds[0] && pb[1] == picBounds[1] && pb[2] == picBounds[2] && pb[3] == picBounds[3]));
			const bool sameSize = have && ntw == tw && nth == th && T == tilePx && y.w == width && y.h == height && sameCrop;
			const bool repeat = have && sameSize && !forget && p.sequence != 0 && p.sequence == sequence;
			const bool restartAll = !repeat && (!have || !sameSize || forget || p.sequence == 0 || p.sequence != sequence + 1);
			tw = ntw; th = nth; tilePx = T; width = y.w; height = y.h; hasCrop = hc;
			for (int k = 0; k < 4; ++k) picBounds[k] = pb[k];
			const FloatPlane srcNorm = ToNormR16(y);
			const FloatPlane low2 = MakeLow2F(srcNorm, scale);
			if (!repeat)
			{
				AdvanceP11(y, low2, p, field, cap, scale, restartAll);
				prevLow2 = low2;
			}
			return ApplyGainsF(srcNorm, low2, scale, 1.0, 1.0, p.picture);
		}

		Image ForeignFrame(const Image& y, const TextureRestore::Params& p) const
		{
			using namespace TextureRestore;
			if (!(EffectiveCap(p.cap) > 1.0) || !have) return y;
			const double scale = Scale(p.planeLines > 0.0 ? p.planeLines : y.h);
			const FloatPlane srcNorm = ToNormR16(y);
			const FloatPlane low2 = MakeLow2F(srcNorm, scale);
			return ApplyGainsF(srcNorm, low2, scale, static_cast<double>(width) / y.w, static_cast<double>(height) / y.h, p.picture);
		}

		void Forget() { forget = true; }

	private:
		struct FloatPlane
		{
			int w = 0, h = 0;
			std::vector<float> v;
			FloatPlane() = default;
			FloatPlane(int width, int height, float fill = 0.0f) : w(width), h(height), v(static_cast<size_t>(width) * height, fill) {}
			float& at(int x, int y) { return v[static_cast<size_t>(y) * w + x]; }
			float at(int x, int y) const { return v[static_cast<size_t>(y) * w + x]; }
			float get(int x, int y) const { return at((std::max)(0, (std::min)(w - 1, x)), (std::max)(0, (std::min)(h - 1, y))); }
		};

		struct FVec4 { float x = 0.0f, y = 0.0f, z = 0.0f, w = 0.0f; };

		struct FTileGrid
		{
			int w = 0, h = 0;
			std::vector<FVec4> v;
			FTileGrid() = default;
			FTileGrid(int width, int height) : w(width), h(height), v(static_cast<size_t>(width) * height) {}
			FVec4& at(int x, int y) { return v[static_cast<size_t>(y) * w + x]; }
			const FVec4& at(int x, int y) const { return v[static_cast<size_t>(y) * w + x]; }
			const FVec4& get(int x, int y) const { return at((std::max)(0, (std::min)(w - 1, x)), (std::max)(0, (std::min)(h - 1, y))); }
			FVec4 bilinear(float u, float vv) const
			{
				const int x0 = static_cast<int>(std::floor(u)), y0 = static_cast<int>(std::floor(vv));
				const float fx = u - static_cast<float>(x0), fy = vv - static_cast<float>(y0);
				const FVec4& a = get(x0, y0); const FVec4& b = get(x0 + 1, y0);
				const FVec4& c = get(x0, y0 + 1); const FVec4& d = get(x0 + 1, y0 + 1);
				auto mixF = [&](float pa, float pb, float pc, float pd) {
					return (pa * (1.0f - fx) + pb * fx) * (1.0f - fy) + (pc * (1.0f - fx) + pd * fx) * fy;
				};
				return FVec4{ mixF(a.x, b.x, c.x, d.x), mixF(a.y, b.y, c.y, d.y),
					mixF(a.z, b.z, c.z, d.z), mixF(a.w, b.w, c.w, d.w) };
			}
		};

		bool have = false, forget = false;
		uint64_t sequence = 0;
		int tw = 0, th = 0, tilePx = 16, width = 0, height = 0;
		bool hasCrop = false;
		int picBounds[4] = {};
		FTileGrid ref, gains;
		FloatPlane prevLow2;

		static FloatPlane ToNormR16(const Image& y)
		{
			FloatPlane out(y.w, y.h);
			for (size_t i = 0; i < y.v.size(); ++i)
			{
				const uint16_t raw = static_cast<uint16_t>((std::min)(1023L, (std::max)(0L, std::lround(y.v[i]))) << 6);
				out.v[i] = static_cast<float>(raw) / 65535.0f;
			}
			return out;
		}

		static FloatPlane MakeLow2F(const FloatPlane& src, double scale)
		{
			const int hw = (src.w + 1) / 2, hh = (src.h + 1) / 2;
			FloatPlane half(hw, hh), tmp(hw, hh), low2(hw, hh);
			for (int qy = 0; qy < hh; ++qy)
				for (int qx = 0; qx < hw; ++qx)
				{
					const float acc = src.get(2 * qx, 2 * qy) + src.get(2 * qx + 1, 2 * qy) +
						src.get(2 * qx, 2 * qy + 1) + src.get(2 * qx + 1, 2 * qy + 1);
					half.at(qx, qy) = 0.25f * acc;
				}
			const double s2 = VpUnit::BandFromBase::kSigmaBase * scale;
			const int r2 = TextureRestore::HalfRadius(s2);
			std::vector<float> w2(static_cast<size_t>(2 * r2 + 1));
			for (int k = -r2; k <= r2; ++k) w2[static_cast<size_t>(k + r2)] = static_cast<float>(TextureRestore::HalfWeight(k, s2));
			for (int qy = 0; qy < hh; ++qy)
				for (int qx = 0; qx < hw; ++qx)
				{
					float acc = 0.0f;
					for (int i = -r2; i <= r2; ++i) acc += w2[static_cast<size_t>(i + r2)] * half.get(qx + i, qy);
					tmp.at(qx, qy) = acc;
				}
			for (int qy = 0; qy < hh; ++qy)
				for (int qx = 0; qx < hw; ++qx)
				{
					float acc = 0.0f;
					for (int i = -r2; i <= r2; ++i) acc += w2[static_cast<size_t>(i + r2)] * tmp.get(qx, qy + i);
					low2.at(qx, qy) = acc;
				}
			return low2;
		}

		static float LowAtPosF(const FloatPlane& half, float px, float py)
		{
			const float hx = px * 0.5f - 0.5f, hy = py * 0.5f - 0.5f;
			const int x0 = static_cast<int>(std::floor(hx)), y0 = static_cast<int>(std::floor(hy));
			const float fx = hx - static_cast<float>(x0), fy = hy - static_cast<float>(y0);
			return (half.get(x0, y0) * (1.0f - fx) + half.get(x0 + 1, y0) * fx) * (1.0f - fy) +
				(half.get(x0, y0 + 1) * (1.0f - fx) + half.get(x0 + 1, y0 + 1) * fx) * fy;
		}

		static bool VectorAtF(const Field* field, const TextureRestore::Params& p, float px, float py, float& vx, float& vy)
		{
			vx = vy = 0.0f;
			if (!field) return false;
			const float toX = static_cast<float>(p.fieldScaleX > 0.0 ? p.fieldScaleX : p.fieldScale);
			const float toY = static_cast<float>(p.fieldScale);
			const int fx = (std::max)(0, (std::min)(field->w - 1, static_cast<int>(std::floor(px * toX / 16.0f))));
			const int fy = (std::max)(0, (std::min)(field->h - 1, static_cast<int>(std::floor(py * toY / 16.0f))));
			const float* f = field->at(fx, fy);
			if (!(f[2] > 0.5f)) return false;
			vx = f[0] / toX; vy = f[1] / toY;
			return true;
		}

		void AdvanceP11(const Image& y, const FloatPlane& low2, const TextureRestore::Params& p,
			const Field* field, double cap, double scale, bool restartAll)
		{
			using namespace TextureRestore;
			const double cu = 64.0 / 65535.0;
			const double codeStep = cu * std::pow(2.0, p.colorDepth - 10);
			const double p11EScale = codeStep * codeStep;
			// Mirror live GPU P11 re_s2/re_s4 block size (RegionEvidence::BlockSizeFor(y.h), matching TextureRestore.cpp
			// and P11TestMemoRig.h 1:1; Model::Advance above uses tilePx for resolution-independent synthetic tests).
			const int p11B = RegionEvidence::BlockSizeFor(y.h);
			const IngestedTileStats ing = IngestBandStats(y, scale, p11B, p, tw, th, tilePx, p11EScale);
			const float whiteSum = static_cast<float>(ing.n1Share + ing.n2Share);
			const float whiteW2 = static_cast<float>(ing.n2Share) / (std::max)(whiteSum, 1e-6f);
			const float whiteR21 = static_cast<float>(ing.n2Share) / (std::max)(static_cast<float>(ing.n1Share), 1e-6f);
			const float rhoW = static_cast<float>(ing.rhoW);

			int pic[4] = {};
			const bool hasPic = PictureBounds(p.picture, y.w, y.h, pic);
			const int ax0 = hasPic ? pic[0] : 0, ay0 = hasPic ? pic[1] : 0;
			const int ax1 = hasPic ? (pic[2] + 1) : y.w, ay1 = hasPic ? (pic[3] + 1) : y.h;

			FTileGrid a(tw, th), grain(tw, th);
			const int T = tilePx;
			for (int ty = 0; ty < th; ++ty)
				for (int tx = 0; tx < tw; ++tx)
				{
					const Vec4& ie = ing.energy.at(tx, ty);
					const Vec4& ig = ing.grain.at(tx, ty);
					if (ig.x < 0.0)
					{
						a.at(tx, ty) = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
						grain.at(tx, ty) = FVec4{ -1.0f, -1.0f, 0.0f, 0.0f };
						continue;
					}
					const int t0x = (std::max)(tx * T, ax0), t0y = (std::max)(ty * T, ay0);
					const int t1x = (std::min)((tx + 1) * T, ax1), t1y = (std::min)((ty + 1) * T, ay1);
					const int h0x = t0x / 2, h0y = t0y / 2;
					const int h1x = (std::min)(low2.w, (std::max)(h0x + 1, (t1x + 1) / 2));
					const int h1y = (std::min)(low2.h, (std::max)(h0y + 1, (t1y + 1) / 2));
					float muAcc = 0.0f, chgAcc = 0.0f, lCnt = 0.0f;
					for (int hy = h0y; hy < h1y; ++hy)
						for (int hx = h0x; hx < h1x; ++hx)
						{
							const float l2 = low2.at(hx, hy);
							muAcc += l2;
							if (!restartAll)
							{
								const float ppx = static_cast<float>(hx) * 2.0f + 1.0f;
								const float ppy = static_cast<float>(hy) * 2.0f + 1.0f;
								float vx = 0.0f, vy = 0.0f;
								VectorAtF(field, p, ppx, ppy, vx, vy);
								const float dc = l2 - LowAtPosF(prevLow2, ppx - vx, ppy - vy);
								chgAcc += dc * dc;
							}
							lCnt += 1.0f;
						}
					const float invL = 1.0f / (std::max)(lCnt, 1.0f);
					a.at(tx, ty) = FVec4{ static_cast<float>(ie.x), static_cast<float>(ie.y), static_cast<float>(ie.z), muAcc * invL };
					grain.at(tx, ty) = FVec4{ static_cast<float>(ig.x), static_cast<float>(ig.y), chgAcc * invL, 1.0f };
				}

			const double eight = EightBitStep(p.colorDepth);
			const double allowCodes = MeanAllowanceCodes(p.bitrateQuality, p.colorDepth);
			const float allow2 = static_cast<float>(allowCodes * allowCodes * cu * cu);
			bool flag = restartAll;
			double keep2 = 1.0;
			if (!restartAll && p.sceneReader)
			{
				const VpDetailRestore::SceneRestartAnswer sa = VpDetailRestore::SceneRestartOf(
					p.sequence, p.sceneReader, p.softReset, p.vectorVeto, p.vectorTrustReader, p.memo);
				flag = sa.restart;
				if (sa.fadePartial || sa.softPartial)
					keep2 = static_cast<double>(sa.historyKeep) * sa.historyKeep;
			}
			const float fadeKeep2 = static_cast<float>(keep2);
			const float fg = static_cast<float>(std::pow(kGrainFloorCodes8 * eight * cu, 2.0));
			const float ft = static_cast<float>(std::pow(kTextureFloorCodes8 * eight * cu, 2.0));
			const float dec = static_cast<float>(Decay(p.sourceHz));
			const float sigFloor = static_cast<float>(std::pow(CodingNoiseCodes8(p.bitrateQuality) * eight * cu, 2.0));
			const float capF = static_cast<float>(cap);
			auto ssF = [](float lo, float hi, float x) {
				const float t = (std::max)(0.0f, (std::min)(1.0f, (x - lo) / (hi - lo)));
				return t * t * (3.0f - 2.0f * t);
			};
			FTileGrid newRef(tw, th), newGains(tw, th);
			for (int ty = 0; ty < th; ++ty)
				for (int tx = 0; tx < tw; ++tx)
				{
					const FVec4& gt = grain.at(tx, ty);
					if (gt.x < 0.0f)
					{
						newRef.at(tx, ty) = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
						newGains.at(tx, ty) = FVec4{ 1.0f, 1.0f, 1.0f, 0.0f };
						continue;
					}
					float sE1 = 0.0f, sE2 = 0.0f, sE3 = 0.0f, sN1 = 0.0f, sN2 = 0.0f, wSum = 0.0f;
					for (int dy = -1; dy <= 1; ++dy)
						for (int dx = -1; dx <= 1; ++dx)
						{
							const float wgt = (dx == 0 ? 0.5f : 0.25f) * (dy == 0 ? 0.5f : 0.25f);
							const FVec4& s = a.get(tx + dx, ty + dy);
							const FVec4& g = grain.get(tx + dx, ty + dy);
							if (g.x >= 0.0f)
							{
								sE1 += wgt * s.x; sE2 += wgt * s.y; sE3 += wgt * s.z;
								sN1 += wgt * g.x; sN2 += wgt * g.y;
								wSum += wgt;
							}
						}
					if (wSum > 0.0f)
					{
						sE1 /= wSum; sE2 /= wSum; sE3 /= wSum;
						sN1 /= wSum; sN2 /= wSum;
					}
					float qBest = -1.0f, qE1 = 0.0f, qE2 = 0.0f;
					for (int dy = -kGrainNeighbourhood; dy <= kGrainNeighbourhood; ++dy)
						for (int dx = -kGrainNeighbourhood; dx <= kGrainNeighbourhood; ++dx)
						{
							const FVec4& qg = grain.get(tx + dx, ty + dy);
							if (qg.x >= 0.0f)
							{
								const FVec4& qs = a.get(tx + dx, ty + dy);
								const float sum = qs.x + qs.y;
								if (qBest < 0.0f || sum < qBest) { qBest = sum; qE1 = qs.x; qE2 = qs.y; }
							}
						}
					float g2Local = gt.y;
					AdaptSoftGrain(qBest, qE1, qE2, gt.x, gt.y, whiteSum, whiteW2, rhoW, sigFloor, sN1, sN2, g2Local);
					const float T1 = (std::max)(0.0f, sE1 - static_cast<float>(kGrainExcess) * sN1);
					const float T2 = (std::max)(0.0f, sE2 - static_cast<float>(kGrainExcess) * sN2);
					const float F = T2 / (T2 + sE3 + ft);
					bool restart = flag;
					FVec4 old{};
					if (!restart)
					{
						if (field)
						{
							const float cx = (std::min)((static_cast<float>(tx) + 0.5f) * static_cast<float>(T), static_cast<float>(width) - 0.5f);
							const float cy = (std::min)((static_cast<float>(ty) + 0.5f) * static_cast<float>(T), static_cast<float>(height) - 0.5f);
							const float toX = static_cast<float>(p.fieldScaleX > 0.0 ? p.fieldScaleX : p.fieldScale);
							const float toY = static_cast<float>(p.fieldScale);
							const float lpx = cx * toX, lpy = cy * toY;
							const int fx = (std::max)(0, (std::min)(field->w - 1, static_cast<int>(std::floor(lpx / 16.0f))));
							const int fy = (std::max)(0, (std::min)(field->h - 1, static_cast<int>(std::floor(lpy / 16.0f))));
							const float* fv = field->at(fx, fy);
							if (!(fv[2] > 0.5f)) restart = true;
							else
							{
								const float uvx = (lpx - fv[0]) / toX / static_cast<float>(T) - 0.5f;
								const float uvy = (lpy - fv[1]) / toY / static_cast<float>(T) - 0.5f;
								old = ref.bilinear(uvx, uvy);
							}
						}
						else
						{
							old = ref.at(tx, ty);
						}
						if (!restart)
						{
							old.x *= dec * fadeKeep2;
							old.y *= dec * fadeKeep2;
							old.z *= dec * fadeKeep2;
							old.w *= dec;
							const float fadeK = std::sqrt((std::max)(1e-6f, (std::min)(1.0f, fadeKeep2)));
							const float fadeRatio = (1.0f - fadeK) / fadeK;
							const float fadeChgAllow = fadeRatio * fadeRatio * sE3;
							const float bandRatio = (sN1 > 1e-6f * fg) ? (sN2 / sN1) : whiteR21;
							const float g2Chg = (std::max)(g2Local, old.x * bandRatio);
							if (gt.z > allow2 + static_cast<float>(kLowChangeNoise) * g2Chg + fadeChgAllow) restart = true;
							if (F < static_cast<float>(kPullLo) * old.w) restart = true;
							if (T2 + ft < static_cast<float>(kMidLossLo) * (old.z + ft)) restart = true;
						}
					}
					const FVec4 r = restart ? FVec4{ sN1, T1, T2, F } :
						FVec4{ (std::max)(sN1, old.x), (std::max)(T1, old.y), (std::max)(T2, old.z), (std::max)(F, old.w) };
					newRef.at(tx, ty) = r;
					const float bandRatioG = (sN1 > 1e-6f * fg) ? (sN2 / sN1) : whiteR21;
					// P-TD E4 (mirrors the REF shader): Parseval mid-band spillover consistency * D1 grain-jump gate.
					const float excessF = static_cast<float>(kGrainExcess);
					const float sigHiF = static_cast<float>(kGrainExcess + kTextureSigLo);
					const float dGrain = (std::max)(r.x - sN1, 0.0f);
					const float midUnattenuated = ssF(1.0f / excessF, 1.0f,
						(dGrain * whiteR21 + ft) / (std::max)((std::max)(r.z - T2, 0.0f) + ft, 1e-30f));
					const float jumpW = midUnattenuated * ssF(excessF, sigHiF, r.x / (std::max)(sN1, fg));
					const float r1Sig = (std::max)(r.y - jumpW * dGrain, T1);
					const float r2Sig = (std::max)(r.z - jumpW * dGrain * whiteR21, T2);
					const float r1SpillW = ssF(excessF, sigHiF, r.x / (std::max)(r.y, 1e-30f));
					const float r2SpillW = r1SpillW * ssF(excessF, sigHiF, (r.x * whiteR21) / (std::max)(r.z, 1e-30f));
					const float grainCap = (std::min)(capF, 1.0f + static_cast<float>(kGrainGainBound));
					const float gT1Cap = capF + (grainCap - capF) * (jumpW * r1SpillW);
					const float gT2Cap = capF + (grainCap - capF) * (jumpW * r2SpillW);
					const float gG = (std::max)(1.0f, (std::min)(grainCap, std::sqrt((r.x + fg) / ((sN1 + fg) * (1.0f + static_cast<float>(kGrainMargin))))));
					const float gT1 = (std::max)(1.0f, (std::min)(gT1Cap, std::sqrt((r1Sig + ft) / (T1 + static_cast<float>(kTextureMargin) * sN1 + ft))));
					const float gT2 = (std::max)(1.0f, (std::min)(gT2Cap, std::sqrt((r2Sig + ft) / (T2 + static_cast<float>(kTextureMargin) * sN2 + ft))));
					const float w = ssF(static_cast<float>(kFocusLo), static_cast<float>(kFocusHi), F) *
						ssF(static_cast<float>(kFocusLo), static_cast<float>(kFocusHi), r.w) *
						ssF(static_cast<float>(kPullLo), static_cast<float>(kPullHi), F / (std::max)(r.w, 1e-30f)) *
						ssF(static_cast<float>(kMidLossLo), static_cast<float>(kMidLossHi), (T2 + ft) / (r.z + ft)) *
						ssF(static_cast<float>(kTextureSigLo), static_cast<float>(kTextureSigHi), r.z / (sN2 + sigFloor)) *
						ssF(static_cast<float>(kTextureSigLo), static_cast<float>(kTextureSigHi), T2 / (sN2 + sigFloor));
					newGains.at(tx, ty) = FVec4{ gG, 1.0f + (gT1 - 1.0f) * w, 1.0f + (gT2 - 1.0f) * w, sN1 };
				}
			ref = newRef;
			gains = newGains;
			sequence = p.sequence;
			have = true;
			forget = false;
		}

		Image ApplyGainsF(const FloatPlane& srcNorm, const FloatPlane& low2, double scale, double rx = 1.0, double ry = 1.0, const pl_rect2df& picture = {}) const
		{
			using namespace TextureRestore;
			const double cu = 64.0 / 65535.0;
			const float eps = static_cast<float>(kEnergyEps * cu * cu);
			const double fineSigma = VpUnit::BandFromBase::kSigmaFine * scale;
			const int r1 = VpUnit::BandFromBase::BandRadius(fineSigma);
			std::vector<float> w1(static_cast<size_t>(2 * r1 + 1));
			for (int k = -r1; k <= r1; ++k) w1[static_cast<size_t>(k + r1)] = static_cast<float>(VpUnit::BandFromBase::BandWeight(k, fineSigma));

			FloatPlane ext(srcNorm.w + 2, srcNorm.h + 2), across(srcNorm.w + 2, srcNorm.h + 2), g1(srcNorm.w + 2, srcNorm.h + 2), d1(srcNorm.w + 2, srcNorm.h + 2);
			for (int yy = 0; yy < ext.h; ++yy)
				for (int xx = 0; xx < ext.w; ++xx) ext.at(xx, yy) = srcNorm.get(xx - 1, yy - 1);
			for (int yy = 0; yy < ext.h; ++yy)
				for (int xx = 0; xx < ext.w; ++xx)
				{
					float acc = 0.0f;
					for (int k = -r1; k <= r1; ++k) acc += w1[static_cast<size_t>(k + r1)] * ext.get(xx + k, yy);
					across.at(xx, yy) = acc;
				}
			for (int yy = 0; yy < ext.h; ++yy)
				for (int xx = 0; xx < ext.w; ++xx)
				{
					float acc = 0.0f;
					for (int k = -r1; k <= r1; ++k) acc += w1[static_cast<size_t>(k + r1)] * across.get(xx, yy + k);
					g1.at(xx, yy) = acc;
					d1.at(xx, yy) = ext.at(xx, yy) - acc;
				}

			Image out(srcNorm.w, srcNorm.h);
			const float tf = static_cast<float>(tilePx);
			const float rxf = static_cast<float>(rx), ryf = static_cast<float>(ry);
			// W1S2-01: mirror Model::ApplyGains active-picture tile clamping so bar tiles
			// never bleed across active-picture borders.
			int tloX = 0, tloY = 0, thiX = gains.w - 1, thiY = gains.h - 1;
			if (picture.x1 > picture.x0 && picture.y1 > picture.y0 &&
				(picture.x0 > 0.0f || picture.y0 > 0.0f || picture.x1 < 1.0f || picture.y1 < 1.0f))
			{
				const int picX0 = (std::max)(0, (std::min)(srcNorm.w - 1, static_cast<int>(std::floor(picture.x0 * srcNorm.w))));
				const int picY0 = (std::max)(0, (std::min)(srcNorm.h - 1, static_cast<int>(std::floor(picture.y0 * srcNorm.h))));
				const int picX1 = (std::max)(picX0, (std::min)(srcNorm.w - 1, static_cast<int>(std::ceil(picture.x1 * srcNorm.w)) - 1));
				const int picY1 = (std::max)(picY0, (std::min)(srcNorm.h - 1, static_cast<int>(std::ceil(picture.y1 * srcNorm.h)) - 1));
				if (rx != 1.0 || ry != 1.0)
				{
					tloX = (std::max)(0, (std::min)(gains.w - 1, static_cast<int>(std::floor((picX0 + 0.5) * rx / tilePx))));
					tloY = (std::max)(0, (std::min)(gains.h - 1, static_cast<int>(std::floor((picY0 + 0.5) * ry / tilePx))));
					thiX = (std::max)(tloX, (std::min)(gains.w - 1, static_cast<int>(std::floor((picX1 + 0.5) * rx / tilePx))));
					thiY = (std::max)(tloY, (std::min)(gains.h - 1, static_cast<int>(std::floor((picY1 + 0.5) * ry / tilePx))));
				}
				else
				{
					tloX = (std::max)(0, (std::min)(gains.w - 1, picX0 / tilePx));
					tloY = (std::max)(0, (std::min)(gains.h - 1, picY0 / tilePx));
					thiX = (std::max)(tloX, (std::min)(gains.w - 1, picX1 / tilePx));
					thiY = (std::max)(tloY, (std::min)(gains.h - 1, picY1 / tilePx));
				}
			}
			for (int yy = 0; yy < srcNorm.h; ++yy)
				for (int xx = 0; xx < srcNorm.w; ++xx)
				{
					float e1 = 0.0f;
					for (int dy = -1; dy <= 1; ++dy)
						for (int dx = -1; dx <= 1; ++dx)
						{
							const float v = d1.at(xx + 1 + dx, yy + 1 + dy);
							e1 += v * v;
						}
					e1 /= 9.0f;
					const float dd1 = d1.at(xx + 1, yy + 1);
					const float yv = srcNorm.at(xx, yy);
					const float l2 = LowAtPosF(low2, static_cast<float>(xx) + 0.5f, static_cast<float>(yy) + 0.5f);
					const float dd2 = (yv - dd1) - l2;
					const float uvx = (std::max)(static_cast<float>(tloX), (std::min)(static_cast<float>(thiX), (static_cast<float>(xx) + 0.5f) * rxf / tf - 0.5f));
					const float uvy = (std::max)(static_cast<float>(tloY), (std::min)(static_cast<float>(thiY), (static_cast<float>(yy) + 0.5f) * ryf / tf - 0.5f));
					const int x0 = static_cast<int>(std::floor(uvx)), y0 = static_cast<int>(std::floor(uvy));
					const float fx = uvx - static_cast<float>(x0), fy = uvy - static_cast<float>(y0);
					auto clampTileF = [&](int tx, int ty) -> const FVec4& {
						return gains.at((std::max)(tloX, (std::min)(thiX, tx)), (std::max)(tloY, (std::min)(thiY, ty)));
					};
					const FVec4& a = clampTileF(x0, y0); const FVec4& bT = clampTileF(x0 + 1, y0);
					const FVec4& c = clampTileF(x0, y0 + 1); const FVec4& d = clampTileF(x0 + 1, y0 + 1);
					auto mixF = [&](float pa, float pb, float pc, float pd) {
						return (pa * (1.0f - fx) + pb * fx) * (1.0f - fy) + (pc * (1.0f - fx) + pd * fx) * fy;
					};
					const FVec4 g{ mixF(a.x, bT.x, c.x, d.x), mixF(a.y, bT.y, c.y, d.y),
						mixF(a.z, bT.z, c.z, d.z), mixF(a.w, bT.w, c.w, d.w) };
					const float f = (std::max)(0.0f, (std::min)(1.0f, 1.0f - static_cast<float>(kWienerKappa) * g.w / (e1 + eps)));
					const float o = yv + (g.x - 1.0f) * (1.0f - f) * dd1 + (g.y - 1.0f) * f * dd1 + (g.z - 1.0f) * f * dd2;
					const float clamped = (std::max)(0.0f, (std::min)(1.0f, o));
					out.at(xx, yy) = std::round(clamped * 65535.0f) / 64.0;
				}
			return out;
		}
	};
}
