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
		b.low2 = HalfBlur(half, TextureRestore::kSigma2 * scale);
		b.low3 = HalfBlur(half, TextureRestore::kSigma3 * scale);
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

	// The mean of the up-to-kQuietSubBlocks smallest valid values (valid = >= 0).
	inline double QuietMean(const double* e, int n)
	{
		bool taken[64] = {};
		double sum = 0.0;
		int k = 0;
		for (int pick = 0; pick < TextureRestore::kQuietSubBlocks; ++pick)
		{
			int best = -1;
			for (int i = 0; i < n; ++i)
				if (!taken[i] && e[i] >= 0.0 && (best < 0 || e[i] < e[best])) best = i;
			if (best < 0) break;
			taken[best] = true;
			sum += e[best];
			++k;
		}
		return k > 0 ? sum / k : 0.0;
	}

	// Per-tile debug of the last processed frame.
	struct TileDebug
	{
		double gG = 1, gT1 = 1, gT2 = 1, n1 = 0;   // the gains texture
		double w = 0;                               // the focus gate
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

	// Parseval energy-share derivation for white noise across D1 = Y - G(s1)Y and D2 = G(s1)Y - G(s2)Y
	// relative to D = D1 + D2 = Y - G(s2)Y (mirrors TextureRestore.cpp::BandWhiteShares).
	inline void BandWhiteShares(double scale, float& n1Share, float& n2Share)
	{
		const double s1 = VpUnit::BandFromBase::kSigmaFine * scale;
		const double s2 = VpUnit::BandFromBase::kSigmaBase * scale;
		const int r1 = VpUnit::BandFromBase::BandRadius(s1);
		const double w10 = VpUnit::BandFromBase::BandWeight(0, s1);
		double sum1Sq = 0.0;
		for (int k = -r1; k <= r1; ++k)
		{
			const double wk = VpUnit::BandFromBase::BandWeight(k, s1);
			sum1Sq += wk * wk;
		}
		const double kTwoPi = 2.0 * std::acos(-1.0);
		const double s11 = sum1Sq * sum1Sq;
		const double g20 = 1.0 / (kTwoPi * s2 * s2);
		const double s22 = 1.0 / (2.0 * kTwoPi * s2 * s2);
		const double s12 = 1.0 / (kTwoPi * (s1 * s1 + s2 * s2));
		const double a1 = (std::max)(1e-6, 1.0 - 2.0 * w10 * w10 + s11);
		const double a2 = (std::max)(1e-6, s11 - 2.0 * s12 + s22);
		const double a12 = (std::max)(1e-6, 1.0 - 2.0 * g20 + s22);
		n1Share = static_cast<float>(a1 / a12);
		n2Share = static_cast<float>(a2 / a12);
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
			const bool sameSize = have && ntw == tw && nth == th && T == tilePx && y.w == width && y.h == height;
			const bool repeat = have && sameSize && !forget && p.sequence != 0 && p.sequence == sequence;
			const bool restartAll = !repeat && (!have || !sameSize || forget || p.sequence == 0 || p.sequence != sequence + 1);
			tw = ntw; th = nth; tilePx = T; width = y.w; height = y.h;
			const Bands b = MakeBands(y, scale);
			if (!repeat)
			{
				Advance(y, b, p, field, cap, restartAll);
				prevLow2 = b.low2;
			}
			lastRepeat = repeat;
			return ApplyGains(y, b);
		}

		// Hunt 3 (the crossfade's path being left): the last frame's gains on a picture of
		// another geometry: its own bands at its own scale, the tile gains at the same picture
		// position. Never advances.
		Image ForeignFrame(const Image& y, const TextureRestore::Params& p) const
		{
			using namespace TextureRestore;
			if (!(EffectiveCap(p.cap) > 1.0) || !have) return y;
			const double scale = Scale(p.planeLines > 0.0 ? p.planeLines : y.h);
			return ApplyGains(y, MakeBands(y, scale), static_cast<double>(width) / y.w, static_cast<double>(height) / y.h);
		}

	private:
		bool have = false, forget = false, lastCut = false, lastRepeat = false, lastFadePartial = false;
		bool lastSoftPartial = false;
		unsigned long long softResets = 0;
		double lastHistoryKeep = 1.0;
		uint64_t sequence = 0;
		int tw = 0, th = 0, tilePx = 16, width = 0, height = 0;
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

		// STATS: per tile (E1, E2, E3, mu) and (quiet sub-block energy of bands 1 and 2, the
		// low band's change energy since the previous frame - along the vector where a trusted
		// one exists - , 0).
		void Stats(const Image& y, const Bands& b, const TextureRestore::Params& p, const Field* field, bool restartAll, TileGrid& a, TileGrid& raw) const
		{
			using namespace TextureRestore;
			const int T = tilePx, sb = T / kSubBlocks;
			a = TileGrid(tw, th);
			raw = TileGrid(tw, th);
			for (int ty = 0; ty < th; ++ty)
				for (int tx = 0; tx < tw; ++tx)
				{
					double sub1[kSubBlocks * kSubBlocks], sub2[kSubBlocks * kSubBlocks];
					double tot[5] = {};
					double n = 0.0;
					for (int s = 0; s < kSubBlocks * kSubBlocks; ++s)
					{
						const int sx = s % kSubBlocks, sy = s / kSubBlocks;
						double acc[5] = {};
						double cnt = 0.0;
						for (int yy = ty * T + sy * sb; yy < ty * T + sy * sb + sb; ++yy)
							for (int x = tx * T + sx * sb; x < tx * T + sx * sb + sb; ++x)
							{
								if (x >= y.w || yy >= y.h) continue;
								const double l2 = LowAt(b.low2, x, yy), l3 = LowAt(b.low3, x, yy);
								const double d1 = y.at(x, yy) - b.g1.at(x, yy), d2 = b.g1.at(x, yy) - l2, d3 = l2 - l3;
								double change = 0.0;
								if (!restartAll)
								{
									double vx, vy;
									VectorAt(field, p, x + 0.5, yy + 0.5, vx, vy);
									const double c = l2 - LowAtPos(prevLow2, x + 0.5 - vx, yy + 0.5 - vy);
									change = c * c;
								}
								acc[0] += d1 * d1; acc[1] += d2 * d2; acc[2] += d3 * d3; acc[3] += l2; acc[4] += change;
								cnt += 1.0;
							}
						for (int c = 0; c < 5; ++c) tot[c] += acc[c];
						n += cnt;
						sub1[s] = cnt > 0.0 ? acc[0] / cnt : -1.0;
						sub2[s] = cnt > 0.0 ? acc[1] / cnt : -1.0;
					}
					const double inv = 1.0 / (std::max)(n, 1.0);
					Vec4& t = a.at(tx, ty);
					t.x = tot[0] * inv; t.y = tot[1] * inv; t.z = tot[2] * inv; t.w = tot[3] * inv;
					Vec4& r = raw.at(tx, ty);
					r.x = QuietMean(sub1, kSubBlocks * kSubBlocks);
					r.y = QuietMean(sub2, kSubBlocks * kSubBlocks);
					r.z = tot[4] * inv;
				}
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

		// Live P11/P10 ingest: reads GrainSplit::Compute block energies (e1, e2, e3) + grain level N,
		// distributes N across D1/D2 via BandWhiteShares, and measures low-band change energy from low2.
		void Advance(const Image& y, const Bands& b, const TextureRestore::Params& p, const Field* field, double cap, bool restartAll)
		{
			using namespace TextureRestore;
			// Match kGrainLaw.blockPx (tilePx = 16 at <= 2160 lines): GrainSplit's 4x4 sub-block
			// calibration (kGrainCal1 = 2.2) assumes 4x4 px sub-blocks, not tiny 2x2 sub-blocks
			// from BlockSizeFor(192) = 8 which collapse correlated soft-grain N by >3x.
			const int p11B = tilePx;
			const RegionEvidence::Grid pg = RegionEvidence::MakeGrid(y.w, y.h, p11B);
			GrainSplit::Plane pl(y.w, y.h);
			for (int yy = 0; yy < y.h; ++yy)
				for (int xx = 0; xx < y.w; ++xx)
					pl.at(xx, yy) = y.at(xx, yy);
			GrainSplit::Params gsLaw = GrainSplit::DefaultParams();
			gsLaw.sourceBits = p.colorDepth;
			const GrainSplit::Split sp = GrainSplit::Compute(pl, b.scale, p11B, gsLaw);
			float n1ShareF = 0.0f, n2ShareF = 0.0f;
			BandWhiteShares(b.scale, n1ShareF, n2ShareF);
			const double n1Share = static_cast<double>(n1ShareF), n2Share = static_cast<double>(n2ShareF);

			const int T = tilePx;
			TileGrid a(tw, th), grain(tw, th);
			for (int ty = 0; ty < th; ++ty)
				for (int tx = 0; tx < tw; ++tx)
				{
					const int t0x = tx * T, t0y = ty * T;
					const int t1x = (std::min)(t0x + T, y.w), t1y = (std::min)(t0y + T, y.h);
					const int b0x = t0x / p11B, b0y = t0y / p11B;
					const int b1x = (std::max)(b0x + 1, (t1x + p11B - 1) / p11B);
					const int b1y = (std::max)(b0y + 1, (t1y + p11B - 1) / p11B);
					double e1Acc = 0.0, e2Acc = 0.0, e3Acc = 0.0, nAcc = 0.0, aAcc = 0.0;
					for (int by = b0y; by < b1y; ++by)
					{
						const int oy = (std::min)(t1y, (by + 1) * p11B) - (std::max)(t0y, by * p11B);
						for (int bx = b0x; bx < b1x; ++bx)
						{
							const int ox = (std::min)(t1x, (bx + 1) * p11B) - (std::max)(t0x, bx * p11B);
							const double area = static_cast<double>((std::max)(0, ox) * (std::max)(0, oy));
							if (!(area > 0.0)) continue;
							const int qx = (std::max)(0, (std::min)(pg.gw - 1, bx));
							const int qy = (std::max)(0, (std::min)(pg.gh - 1, by));
							const size_t idx = static_cast<size_t>(qy) * static_cast<size_t>(pg.gw) + static_cast<size_t>(qx);
							const double nb = sp.N[idx];
							if (nb >= 0.0)
							{
								e1Acc += area * (std::max)(0.0, sp.e1[idx]);
								e2Acc += area * (std::max)(0.0, sp.e2[idx]);
								e3Acc += area * (std::max)(0.0, sp.e3[idx]);
								nAcc += area * nb;
								aAcc += area;
							}
						}
					}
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
					const double invA = aAcc > 0.0 ? 1.0 / aAcc : 0.0;
					const double invL = 1.0 / (std::max)(lCnt, 1.0);
					Vec4& t = a.at(tx, ty);
					t.x = e1Acc * invA; t.y = e2Acc * invA; t.z = e3Acc * invA; t.w = muAcc * invL;
					const double nv = nAcc * invA;
					Vec4& g = grain.at(tx, ty);
					g.x = nv * n1Share; g.y = nv * n2Share; g.z = chgAcc * invL; g.w = 1.0;
				}
			const double allow = MeanAllowanceCodes(p.bitrateQuality, p.colorDepth);
			// Mirror TextureRestore.cpp::REF_BODY: adapt Parseval white-noise band shares to spatially correlated
			// (soft/optical) grain using the quietest tile in the 5x5 neighbourhood (kGrainNeighbourhood).
			std::vector<double> tileQBest(static_cast<size_t>(tw) * th, -1.0);
			std::vector<double> tileQE1(static_cast<size_t>(tw) * th, 0.0);
			std::vector<double> tileQE2(static_cast<size_t>(tw) * th, 0.0);
			std::vector<double> tileG2Local(static_cast<size_t>(tw) * th, 0.0);
			for (int ty = 0; ty < th; ++ty)
				for (int tx = 0; tx < tw; ++tx)
				{
					double qBest = -1.0, qE1 = 0.0, qE2 = 0.0;
					for (int dy = -kGrainNeighbourhood; dy <= kGrainNeighbourhood; ++dy)
						for (int dx = -kGrainNeighbourhood; dx <= kGrainNeighbourhood; ++dx)
						{
							const Vec4& s = a.get(tx + dx, ty + dy);
							const double qs = s.x + s.y;
							if (qBest < 0.0 || qs < qBest) { qBest = qs; qE1 = s.x; qE2 = s.y; }
						}
					const size_t idx = static_cast<size_t>(ty) * tw + tx;
					const Vec4& gt = grain.at(tx, ty);
					tileQBest[idx] = qBest;
					tileQE1[idx] = qE1;
					tileQE2[idx] = qE2;
					if (qBest > 0.0)
					{
						const double f2 = qE2 / qBest;
						const double whiteSum = n1Share + n2Share;
						const double cal2Ratio = kGrainCal2 / kGrainCal1;
						tileG2Local[idx] = (std::max)(gt.y, ((gt.x + gt.y) / whiteSum) * cal2Ratio * f2);
					}
					else
						tileG2Local[idx] = gt.y;
				}
			// A tile's low band changed: its change energy above the coding allowance plus the
			// mid band's grain level times kLowChangeNoise (plus exact fade AC allowance on confirmed fades).
			auto changed = [&](int tx, int ty, double fadeChgAllow = 0.0) {
				const Vec4& g = grain.at(tx, ty);
				return g.z > allow * allow + kLowChangeNoise * tileG2Local[static_cast<size_t>(ty) * tw + tx] + fadeChgAllow;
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
						if (!restartAll && changed(tx, ty)) nchanged += 1.0;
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
			const double eight = EightBitStep(p.colorDepth);
			const double fg = std::pow(kGrainFloorCodes8 * eight, 2.0), ft = std::pow(kTextureFloorCodes8 * eight, 2.0);
			const double dec = Decay(p.sourceHz);
			const double sf = std::pow(CodingNoiseCodes8(p.bitrateQuality) * eight, 2.0);   // texture evidence: above grain and coding noise
			TileGrid newRef(tw, th), newGains(tw, th);
			debug.assign(static_cast<size_t>(tw) * th, TileDebug());
			static const double k3[3] = { 0.25, 0.5, 0.25 };
			for (int ty = 0; ty < th; ++ty)
				for (int tx = 0; tx < tw; ++tx)
				{
					double sE1 = 0, sE2 = 0, sE3 = 0, sN1 = 0, sN2 = 0;
					for (int dy = -1; dy <= 1; ++dy)
						for (int dx = -1; dx <= 1; ++dx)
						{
							const double wgt = k3[dx + 1] * k3[dy + 1];
							const Vec4& s = a.get(tx + dx, ty + dy);
							const Vec4& g = grain.get(tx + dx, ty + dy);
							sE1 += wgt * s.x; sE2 += wgt * s.y; sE3 += wgt * s.z;
							sN1 += wgt * g.x; sN2 += wgt * g.y;
						}
					{
						const size_t tidx = static_cast<size_t>(ty) * tw + tx;
						const double qBest = tileQBest[tidx];
						if (qBest > 0.0)
						{
							const double qE1 = tileQE1[tidx], qE2 = tileQE2[tidx];
							const double f1 = qE1 / qBest, f2 = qE2 / qBest;
							const double whiteSum = n1Share + n2Share;
							const double cal2Ratio = kGrainCal2 / kGrainCal1;
							const double sNSum = sN1 + sN2;
							if (sNSum > 0.0)
							{
								const double w1 = sN1 / sNSum, w2 = sN2 / sNSum;
								const double covScale = (std::min)(1.0, (1.0 + 2.0 * std::sqrt(w1 * w2)) / (1.0 + 2.0 * std::sqrt(f1 * f2)));
								sN1 = (std::min)(sN1, sNSum * covScale * f1);
								const double n2Defoc = (std::min)((sNSum / whiteSum) * cal2Ratio * f2, kGrainExcess * qE2);
								const double n2Sharp = (std::min)(sNSum * covScale * f2, qE2);
								const double fRaw = sE2 / (sE2 + sE3 + ft);
								const double sharpMix = RampMath::Smoothstep<double>(kGrainExcess * kFocusHi, 2.0 * kFocusHi, fRaw, RampMath::SmoothRule::Unguarded);
								sN2 = (std::max)(sN2, n2Defoc + (n2Sharp - n2Defoc) * sharpMix);
							}
						}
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
							if (changed(tx, ty, fadeChgAllow)) restart = true;
							if (F < kPullLo * old.w) restart = true;
							if (T2 + ft < kMidLossLo * (old.z + ft)) restart = true;
						}
					}
					Vec4 r;
					if (restart) { r.x = sN1; r.y = T1; r.z = T2; r.w = F; }
					else { r.x = (std::max)(sN1, old.x); r.y = (std::max)(T1, old.y); r.z = (std::max)(T2, old.z); r.w = (std::max)(F, old.w); }
					newRef.at(tx, ty) = r;
					const double gG = Clamp(std::sqrt((r.x + fg) / ((sN1 + fg) * (1.0 + kGrainMargin))), 1.0, cap);
					double gT1 = Clamp(std::sqrt((r.y + ft) / (T1 + kTextureMargin * sN1 + ft)), 1.0, cap);
					double gT2 = Clamp(std::sqrt((r.z + ft) / (T2 + kTextureMargin * sN2 + ft)), 1.0, cap);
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
					d.gG = gG; d.gT1 = gT1; d.gT2 = gT2; d.n1 = sN1; d.w = w;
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
		Image ApplyGains(const Image& y, const Bands& b, double rx = 1.0, double ry = 1.0) const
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
					const Vec4 g = gains.bilinear((x + 0.5) * rx / T - 0.5, (yy + 0.5) * ry / T - 0.5);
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
			const bool sameSize = have && ntw == tw && nth == th && T == tilePx && y.w == width && y.h == height;
			const bool repeat = have && sameSize && !forget && p.sequence != 0 && p.sequence == sequence;
			const bool restartAll = !repeat && (!have || !sameSize || forget || p.sequence == 0 || p.sequence != sequence + 1);
			tw = ntw; th = nth; tilePx = T; width = y.w; height = y.h;
			const FloatPlane srcNorm = ToNormR16(y);
			const FloatPlane low2 = MakeLow2F(srcNorm, scale);
			if (!repeat)
			{
				AdvanceP11(y, low2, p, field, cap, scale, restartAll);
				prevLow2 = low2;
			}
			return ApplyGainsF(srcNorm, low2, scale);
		}

		Image ForeignFrame(const Image& y, const TextureRestore::Params& p) const
		{
			using namespace TextureRestore;
			if (!(EffectiveCap(p.cap) > 1.0) || !have) return y;
			const double scale = Scale(p.planeLines > 0.0 ? p.planeLines : y.h);
			const FloatPlane srcNorm = ToNormR16(y);
			const FloatPlane low2 = MakeLow2F(srcNorm, scale);
			return ApplyGainsF(srcNorm, low2, scale, static_cast<double>(width) / y.w, static_cast<double>(height) / y.h);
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
			const float p11EScale = static_cast<float>(codeStep * codeStep);
			const int p11B = RegionEvidence::BlockSizeFor(y.h);
			const RegionEvidence::Grid pg = RegionEvidence::MakeGrid(y.w, y.h, p11B);
			GrainSplit::Plane pl(y.w, y.h);
			for (int yy = 0; yy < y.h; ++yy)
				for (int xx = 0; xx < y.w; ++xx)
					pl.at(xx, yy) = y.at(xx, yy);
			const GrainSplit::Split sp = GrainSplit::Compute(pl, Scale(y.h), p11B, GrainSplit::Params());
			float n1Share = 0.0f, n2Share = 0.0f;
			BandWhiteShares(scale, n1Share, n2Share);

			FTileGrid a(tw, th), grain(tw, th);
			const int T = tilePx;
			for (int ty = 0; ty < th; ++ty)
				for (int tx = 0; tx < tw; ++tx)
				{
					const int t0x = tx * T, t0y = ty * T;
					const int t1x = (std::min)(t0x + T, y.w), t1y = (std::min)(t0y + T, y.h);
					const int b0x = t0x / p11B, b0y = t0y / p11B;
					const int b1x = (std::max)(b0x + 1, (t1x + p11B - 1) / p11B);
					const int b1y = (std::max)(b0y + 1, (t1y + p11B - 1) / p11B);
					float e1Acc = 0.0f, e2Acc = 0.0f, e3Acc = 0.0f, nAcc = 0.0f, aAcc = 0.0f;
					for (int by = b0y; by < b1y; ++by)
					{
						const int oy = (std::min)(t1y, (by + 1) * p11B) - (std::max)(t0y, by * p11B);
						for (int bx = b0x; bx < b1x; ++bx)
						{
							const int ox = (std::min)(t1x, (bx + 1) * p11B) - (std::max)(t0x, bx * p11B);
							const float area = static_cast<float>((std::max)(0, ox) * (std::max)(0, oy));
							if (!(area > 0.0f)) continue;
							const int qx = (std::max)(0, (std::min)(pg.gw - 1, bx));
							const int qy = (std::max)(0, (std::min)(pg.gh - 1, by));
							const size_t idx = static_cast<size_t>(qy) * static_cast<size_t>(pg.gw) + static_cast<size_t>(qx);
							const float s2x = static_cast<float>(sp.e1[idx]);
							const float s2y = static_cast<float>(sp.e2[idx]);
							const float s2z = static_cast<float>(sp.e3[idx]);
							const float nb = static_cast<float>(sp.N[idx]);
							if (nb >= 0.0f)
							{
								e1Acc += area * (std::max)(0.0f, s2x);
								e2Acc += area * (std::max)(0.0f, s2y);
								e3Acc += area * (std::max)(0.0f, s2z);
								nAcc += area * nb;
								aAcc += area;
							}
						}
					}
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
					const float invA = aAcc > 0.0f ? 1.0f / aAcc : 0.0f;
					const float invL = 1.0f / (std::max)(lCnt, 1.0f);
					a.at(tx, ty) = FVec4{ (e1Acc * invA) * p11EScale, (e2Acc * invA) * p11EScale, (e3Acc * invA) * p11EScale, muAcc * invL };
					const float nv = (nAcc * invA) * p11EScale;
					grain.at(tx, ty) = FVec4{ nv * n1Share, nv * n2Share, chgAcc * invL, 1.0f };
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
					if (qBest > 0.0f)
					{
						const float f1 = qE1 / qBest;
						const float f2 = qE2 / qBest;
						const float whiteSum = n1Share + n2Share;
						const float cal2Ratio = static_cast<float>(kGrainCal2) / static_cast<float>(kGrainCal1);
						g2Local = (std::max)(gt.y, ((gt.x + gt.y) / whiteSum) * cal2Ratio * f2);
						const float sNSum = sN1 + sN2;
						if (sNSum > 0.0f)
						{
							const float w1 = sN1 / sNSum;
							const float w2 = sN2 / sNSum;
							const float covScale = (std::min)(1.0f, (1.0f + 2.0f * std::sqrt(w1 * w2)) / (1.0f + 2.0f * std::sqrt(f1 * f2)));
							sN1 = (std::min)(sN1, sNSum * covScale * f1);
							const float n2Defoc = (std::min)((sNSum / whiteSum) * cal2Ratio * f2, static_cast<float>(kGrainExcess) * qE2);
							const float n2Sharp = (std::min)(sNSum * covScale * f2, qE2);
							const float fRaw = sE2 / (sE2 + sE3 + ft);
							const float sharpMix = ssF(static_cast<float>(kGrainExcess * kFocusHi), static_cast<float>(2.0 * kFocusHi), fRaw);
							sN2 = (std::max)(sN2, n2Defoc + (n2Sharp - n2Defoc) * sharpMix);
						}
					}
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
							if (gt.z > allow2 + static_cast<float>(kLowChangeNoise) * g2Local + fadeChgAllow) restart = true;
							if (F < static_cast<float>(kPullLo) * old.w) restart = true;
							if (T2 + ft < static_cast<float>(kMidLossLo) * (old.z + ft)) restart = true;
						}
					}
					const FVec4 r = restart ? FVec4{ sN1, T1, T2, F } :
						FVec4{ (std::max)(sN1, old.x), (std::max)(T1, old.y), (std::max)(T2, old.z), (std::max)(F, old.w) };
					newRef.at(tx, ty) = r;
					const float gG = (std::max)(1.0f, (std::min)(capF, std::sqrt((r.x + fg) / ((sN1 + fg) * (1.0f + static_cast<float>(kGrainMargin))))));
					const float gT1 = (std::max)(1.0f, (std::min)(capF, std::sqrt((r.y + ft) / (T1 + static_cast<float>(kTextureMargin) * sN1 + ft))));
					const float gT2 = (std::max)(1.0f, (std::min)(capF, std::sqrt((r.z + ft) / (T2 + static_cast<float>(kTextureMargin) * sN2 + ft))));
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

		Image ApplyGainsF(const FloatPlane& srcNorm, const FloatPlane& low2, double scale, double rx = 1.0, double ry = 1.0) const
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
					const float uvx = (std::max)(0.0f, (std::min)(static_cast<float>(tw - 1), (static_cast<float>(xx) + 0.5f) * rxf / tf - 0.5f));
					const float uvy = (std::max)(0.0f, (std::min)(static_cast<float>(th - 1), (static_cast<float>(yy) + 0.5f) * ryf / tf - 0.5f));
					const FVec4 g = gains.bilinear(uvx, uvy);
					const float f = (std::max)(0.0f, (std::min)(1.0f, 1.0f - static_cast<float>(kWienerKappa) * g.w / (e1 + eps)));
					const float o = yv + (g.x - 1.0f) * (1.0f - f) * dd1 + (g.y - 1.0f) * f * dd1 + (g.z - 1.0f) * f * dd2;
					const float clamped = (std::max)(0.0f, (std::min)(1.0f, o));
					out.at(xx, yy) = std::round(clamped * 65535.0f) / 64.0;
				}
			return out;
		}
	};
}
