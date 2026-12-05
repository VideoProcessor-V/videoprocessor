// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P6-SCALING-TESTS (test sweep #2 area 4, S04 N1 + N8): ONE shared, test-side oracle of the upscale form's hybrid blend
// weight, used by AdaptiveScalingOneAxisMotionTests (SC-02) and AdaptiveMotionUpgradeTests (SC-03 block a).
//
// Why: both retention tests normalised by wEff regressed from the module's OWN output, so a module blending at the wrong
// weight (pure sharp, pure alias-safe) still landed near retention 1.0. This header computes the EXPECTED weight from the
// settings and published inputs only (w_base, the edge term from the test's own source picture, the grain term from the
// published N_b, the motion term from the test's own field) by re-implementing the production law in double precision.
// It never calls the production functions (HybridBlend::Weight / GrainBlockTerm / EdgeRamp, AdaptiveDownscale::MotionTarget,
// GrainLevelEnergyScale) and never reads a module texture.
//
// The production law re-implemented here (c9a7edae8):
//   w   = clamp(w_base x eg, 0, 1) x clamp(m, 0, 1),  eg = 1 - (1 - e)(1 - g)
//         scaling/shared/HybridBlend.h:57-63 (Weight) and :79-87 (WeightGlsl), used at AdaptiveDownscale.cpp:354.
//   e   = smoothstep(edge_lo, edge_hi, 0.25 |Sobel(Y8)|) of the measured source picture, bilinear at the output pixel's source
//         position: Sobel input/source_analysis/regions/BusyEdgeGlsl.h:126-132 (taps clamped to the picture, Y8 = 255 dot(rgb, Kw)
//         in the measure domain, MeasureDomain.h:164-172), the 0.25 and ramp AdaptiveDownscale.cpp:39-46 (hb_edge_ramp,
//         HybridBlend.h:105-115: hi <= lo is a step at lo), the bilinear read AdaptiveDownscale.cpp:246 (linear, clamp).
//   g   = floor + (1 - floor)(1 - smoothstep(grain_lo, grain_hi, sqrt(N_b) x sqrt(20) sqrt(2/pi) x code_to_8bit x slope))
//         HybridBlend.h:119-127 (GrainBlockTerm / hb_grain_block), scale AdaptiveDownscale.h:150 and :301, slope 1 in the
//         gamma measure domain (gd_mode 0, AdaptiveDownscale.cpp:1488; HybridBlend.h GrainDomainSlope mode 0), bilinear
//         between block centres AdaptiveDownscale.cpp:248-286 (a uniform N_b field gives one g).
//   m   = 1 - s (1 - M) with M the motion map, bilinear between block centres (AdaptiveDownscale.cpp:307-337); M per block =
//         floor + (1 - floor) conf (1 - max(smoothstep(lo, hi, shear), smoothstep(2 hi, 4 hi, speed))) (AdaptiveDownscale.cpp:
//         157-197); vectors invalid: m = 1 - s (1 - floor) (HybridBlend.h:50-55 via AdaptiveDownscale.cpp:1484); s = 0: m = 1.
//
// The weight fit and its tolerance (FitBandWeight): adapt - safe = w (sharp - safe) per pixel (BLEND_BODY :358-359 on a grey
// picture), so the through-origin regression slope of (adapt - safe) on d = (sharp - safe) is sum(w d^2) / sum(d^2). The
// expected value uses the SAME d^2 weights with the oracle's per-pixel w, so the per-pixel spread of w is not an error term.
// tolerance = 3 SE + model bound + fp32 bound, all derived in the helpers below (no fitted constant).
#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <vector>

namespace HybridWeightOracle
{
	// The settings the weight depends on (AdaptiveDownscale::Settings / Upscale fields, copied by the caller).
	struct Law
	{
		double wBase = 1.0;
		double edgeLo = 8.0;
		double edgeHi = 40.0;
		double grainLo = 2.0;
		double grainHi = 8.0;
		double grainFloor = 0.4;
		double codeToEightBit = 255.0 / 1023.0;   // GrainLevelSource::codeToEightBit default (10-bit analysis codes)
	};

	inline double Unit(double x)
	{
		return std::isfinite(x) ? (std::max)(0.0, (std::min)(1.0, x)) : 0.0;
	}

	// The Hermite ramp of hb_edge_ramp / ad_smoothstep_safe; hi <= lo is a step at lo.
	inline double Smoothstep(double lo, double hi, double x)
	{
		if (!(hi > lo))
			return x < lo ? 0.0 : 1.0;
		const double t = Unit((x - lo) / (hi - lo));
		return t * t * (3.0 - 2.0 * t);
	}

	// The grain term of one published block variance N_b (10-bit analysis codes^2), gamma measure domain (slope 1).
	inline double GrainTerm(double nb, const Law& law)
	{
		// One Gaussian sigma in mean-|Laplacian| units: the Laplacian 4e - (b + d + f + h) of white noise has std sqrt(20) sigma,
		// E|x| = sqrt(2 / pi) std. Derived here from that physics, not read from kEdgeEnergyPerSigma.
		const double perSigma = std::sqrt(20.0) * std::sqrt(2.0 / 3.14159265358979323846);
		const double fl = Unit(law.grainFloor);
		if (!(nb >= 0.0))
			return fl;
		const double energy = std::sqrt(nb) * perSigma * law.codeToEightBit;
		return fl + (1.0 - fl) * (1.0 - Smoothstep(law.grainLo, law.grainHi, energy));
	}

	inline double Weight(double wBase, double e, double g, double m)
	{
		const double eg = 1.0 - (1.0 - Unit(e)) * (1.0 - Unit(g));
		return Unit(wBase * eg) * Unit(m);
	}

	// Motion term with absent / invalid vectors: the floor blended by the strength.
	inline double MotionFloorTerm(double motionFloor, double strength)
	{
		return 1.0 - Unit(strength) * (1.0 - Unit(motionFloor));
	}

	// Edge term per source pixel from the measure luma in 8-bit reference codes (row-major w x h).
	inline std::vector<double> EdgeTermMap(const std::vector<double>& lumaCode8, int w, int h, const Law& law)
	{
		std::vector<double> e(static_cast<size_t>(w) * h, 0.0);
		auto tap = [&](int x, int y) -> double {
			const int cx = (std::max)(0, (std::min)(w - 1, x));
			const int cy = (std::max)(0, (std::min)(h - 1, y));
			return lumaCode8[static_cast<size_t>(cy) * w + cx];
		};
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				const double a = tap(x - 1, y - 1), b = tap(x, y - 1), c = tap(x + 1, y - 1);
				const double d = tap(x - 1, y), f = tap(x + 1, y);
				const double i0 = tap(x - 1, y + 1), j = tap(x, y + 1), k = tap(x + 1, y + 1);
				const double gx = (c + 2.0 * f + k) - (a + 2.0 * d + i0);
				const double gy = (i0 + 2.0 * j + k) - (a + 2.0 * b + c);
				const double grad = 0.25 * std::sqrt(gx * gx + gy * gy);
				e[static_cast<size_t>(y) * w + x] = Smoothstep(law.edgeLo, law.edgeHi, grad);
			}
		return e;
	}

	// Bilinear read of a per-source-pixel map at source position (sx, sy) in pixels (texel centres at i + 0.5), clamp to edge.
	inline double SampleBilinear(const std::vector<double>& map, int w, int h, double sx, double sy)
	{
		const double tx = sx - 0.5, ty = sy - 0.5;
		const int x0 = static_cast<int>(std::floor(tx)), y0 = static_cast<int>(std::floor(ty));
		const double fx = tx - x0, fy = ty - y0;
		auto at = [&](int x, int y) -> double {
			const int cx = (std::max)(0, (std::min)(w - 1, x));
			const int cy = (std::max)(0, (std::min)(h - 1, y));
			return map[static_cast<size_t>(cy) * w + cx];
		};
		const double top = at(x0, y0) + fx * (at(x0 + 1, y0) - at(x0, y0));
		const double bot = at(x0, y0 + 1) + fx * (at(x0 + 1, y0 + 1) - at(x0, y0 + 1));
		return top + fy * (bot - top);
	}

	// One block of the test's own motion field (source pixels per frame, confidence 0..1).
	struct FieldBlock
	{
		double vx = 0.0;
		double vy = 0.0;
		double conf = 0.0;
	};

	struct MotionLaw
	{
		double strength = 0.0;
		double speedLo = 0.1;
		double speedHi = 0.4;
		double floor = 0.0;
		double cropHeight = 0.0;     // source crop height (pixels)
		double frameSeconds = 0.0;
		double blockPx = 16.0;
		bool frameTrusted = true;    // frame trust >= min trusted share
	};

	// The motion map's per-block target for a field constant over time (the first map is reset to the target; later maps
	// mix the advected previous value toward it, AdaptiveDownscale.cpp:198-220). That is the target on every frame only when
	// every block's advection footprint (the weighted 2 x 2 block centres around c - v) holds the same target; that precondition is
	// checked here and reported in `why` (false = the steady state is not the target and this oracle does not apply).
	inline bool SteadyMotionMap(const std::vector<FieldBlock>& f, int bw, int bh, const MotionLaw& m, std::vector<double>& out,
		std::wstring& why)
	{
		out.assign(static_cast<size_t>(bw) * bh, 1.0);
		auto at = [&](int x, int y) -> const FieldBlock& {
			const int cx = (std::max)(0, (std::min)(bw - 1, x));
			const int cy = (std::max)(0, (std::min)(bh - 1, y));
			return f[static_cast<size_t>(cy) * bw + cx];
		};
		const double fl = Unit(m.floor);
		const double denom = (std::max)(m.cropHeight, 1e-3) * (std::max)(m.frameSeconds, 1e-6);
		for (int by = 0; by < bh; ++by)
			for (int bx = 0; bx < bw; ++bx)
			{
				const FieldBlock& c = at(bx, by);
				const double conf = m.frameTrusted ? Unit(c.conf) : 0.0;
				double maxDv = 0.0;
				const int nx[4] = { -1, 1, 0, 0 };
				const int ny[4] = { 0, 0, -1, 1 };
				for (int n = 0; n < 4; ++n)
				{
					const FieldBlock& o = at(bx + nx[n], by + ny[n]);
					const double nc = Unit(o.conf);
					if (nc > 0.0)
						maxDv = (std::max)(maxDv, nc * std::hypot(o.vx - c.vx, o.vy - c.vy));
				}
				const double speed = std::hypot(c.vx, c.vy) / denom;
				const double shear = maxDv / denom;
				const double ramp = (std::max)(Smoothstep(m.speedLo, m.speedHi, shear), Smoothstep(2.0 * m.speedHi, 4.0 * m.speedHi, speed));
				out[static_cast<size_t>(by) * bw + bx] = fl + (1.0 - fl) * conf * (1.0 - ramp);
			}
		for (int by = 0; by < bh; ++by)
			for (int bx = 0; bx < bw; ++bx)
			{
				const FieldBlock& c = at(bx, by);
				const double own = out[static_cast<size_t>(by) * bw + bx];
				const double px = (bx + 0.5) * m.blockPx - c.vx, py = (by + 0.5) * m.blockPx - c.vy;
				const double gx = px / m.blockPx - 0.5, gy = py / m.blockPx - 0.5;
				const int x0 = static_cast<int>(std::floor(gx)), y0 = static_cast<int>(std::floor(gy));
				const double tx = gx - x0, ty = gy - y0;
				for (int dy = 0; dy <= 1; ++dy)
					for (int dx = 0; dx <= 1; ++dx)
					{
						// A tap with zero bilinear weight does not reach the advected value.
						if ((dx == 1 ? tx : 1.0 - tx) * (dy == 1 ? ty : 1.0 - ty) == 0.0)
							continue;
						const int cx = (std::max)(0, (std::min)(bw - 1, x0 + dx));
						const int cy = (std::max)(0, (std::min)(bh - 1, y0 + dy));
						if (out[static_cast<size_t>(cy) * bw + cx] != own)
						{
							why = L"motion oracle precondition: block (" + std::to_wstring(bx) + L"," + std::to_wstring(by) +
								L") advects across a different target, so its steady state is not its target";
							return false;
						}
					}
			}
		return true;
	}

	// The motion term at source position (sx, sy): the map bilinear between block centres, then 1 - s (1 - M).
	inline double MotionTermAt(const std::vector<double>& map, int bw, int bh, const MotionLaw& m, double sx, double sy)
	{
		const double gx = sx / m.blockPx - 0.5, gy = sy / m.blockPx - 0.5;
		const int x0 = static_cast<int>(std::floor(gx)), y0 = static_cast<int>(std::floor(gy));
		const double tx = gx - x0, ty = gy - y0;
		double acc = 0.0;
		for (int dy = 0; dy <= 1; ++dy)
			for (int dx = 0; dx <= 1; ++dx)
			{
				const int cx = (std::max)(0, (std::min)(bw - 1, x0 + dx));
				const int cy = (std::max)(0, (std::min)(bh - 1, y0 + dy));
				const double wt = (dx == 1 ? tx : 1.0 - tx) * (dy == 1 ? ty : 1.0 - ty);
				acc += wt * map[static_cast<size_t>(cy) * bw + cx];
			}
		return 1.0 - Unit(m.strength) * (1.0 - Unit(acc));
	}

	// Model bound on |w_module - w_oracle| per pixel (the edge term is the only GPU-stored input that is not fp32):
	//   - the edge texture is Ensure(edge, 1 component, >= 16-bit float) (AdaptiveDownscale.cpp:825): worst case binary16, e in
	//     [0, 1] rounded to <= 2^-12 absolute (half the binary16 spacing 2^-11 in [0.5, 1)); bilinear weights at the 2x quarter-
	//     texel phases are exact in the 8-bit sub-texel filter, so the read adds no error beyond the stored values';
	//   - the fp32 Sobel: |G| sums 16 taps of |coefficient| total 16 x the largest code; with the fp32 measure luma (3 products,
	//     2 adds, x 255) and the sum, gamma_24 = 24 u / (1 - 24 u) relative bounds the absolute error by gamma_24 x 16 x maxCode;
	//     grad = 0.25 |G|; the ramp slope is at most 1.5 / (hi - lo) (0 for a step: the step is taken on |G| >= 0 = lo exactly);
	//   - dw / de = w_base (1 - g) m <= w_base (1 - g);
	//   - the weight's own fp32 chain (ramp, grain term, eg, clamp, motion bilinear and term: < 32 roundings of unit-range
	//     values, the motion map itself is rgba32f, AdaptiveDownscale.cpp:1177) adds <= 32 u.
	inline double ModelBound(const Law& law, double g, double maxLumaCode8)
	{
		const double u = std::ldexp(1.0, -24);
		const double gamma24 = 24.0 * u / (1.0 - 24.0 * u);
		const double sobelAbs = gamma24 * 16.0 * maxLumaCode8;
		const double slope = law.edgeHi > law.edgeLo ? 1.5 / (law.edgeHi - law.edgeLo) : 0.0;
		const double de = std::ldexp(1.0, -12) + slope * 0.25 * sobelAbs;
		return Unit(law.wBase) * (1.0 - Unit(g)) * de + 32.0 * u;
	}

	struct BandWeightFit
	{
		double measured = 0.0;       // sum((adapt - safe) d) / sum(d^2), d = sharp - safe
		double expected = 0.0;       // sum(w_oracle d^2) / sum(d^2)
		double standardError = 0.0;  // SE of the through-origin slope
		double fpBound = 0.0;        // fp32 output rounding propagated into the slope
		double modelBound = 0.0;     // caller's derived bound on |w_module - w_oracle| per pixel
		double tolerance = 0.0;      // 3 SE + fpBound + modelBound
		double sumD2 = 0.0;
		int count = 0;
		bool Within() const { return std::fabs(measured - expected) <= tolerance; }
		std::wstring Describe() const
		{
			return L"wEff=" + std::to_wstring(measured) + L" expected=" + std::to_wstring(expected) + L" tol=" + std::to_wstring(tolerance) +
				L" (3 SE=" + std::to_wstring(3.0 * standardError) + L", fp32=" + std::to_wstring(fpBound) + L", model=" +
				std::to_wstring(modelBound) + L", n=" + std::to_wstring(count) + L")";
		}
	};

	// The weight one band of an RGBA32F output applied (red channel; grey pictures), against the oracle's expectation.
	// `expectedAt(x, y)` is the oracle weight at output pixel (x, y). Standard error of the through-origin slope b:
	// SE = sqrt(sum(r^2) / (n - 1) / sum(d^2)), r = (adapt - safe) - b d. fp32 bound: each of adapt, safe and sharp is an fp32 store
	// of a value |v| <= maxAbs after a short fp32 chain (the blend's 3-term luma dots and the mix: <= 8 roundings), so each
	// difference carries <= 2 x 8 u maxAbs; propagated into the slope: 16 u maxAbs x (sum|d| / sum d^2) x (1 + |b|).
	inline BandWeightFit FitBandWeight(const std::vector<float>& adapt, const std::vector<float>& safe, const std::vector<float>& sharp,
		int ow, int x0, int x1, int y0, int y1, const std::function<double(int, int)>& expectedAt, double modelBound)
	{
		BandWeightFit r;
		double num = 0.0, den = 0.0, expNum = 0.0, sumAbsD = 0.0, maxAbs = 0.0;
		for (int y = y0; y < y1; ++y)
			for (int x = x0; x < x1; ++x)
			{
				const size_t idx = (static_cast<size_t>(y) * ow + x) * 4u;
				const double d = static_cast<double>(sharp[idx]) - safe[idx];
				const double das = static_cast<double>(adapt[idx]) - safe[idx];
				num += das * d;
				den += d * d;
				expNum += expectedAt(x, y) * d * d;
				sumAbsD += std::fabs(d);
				maxAbs = (std::max)(maxAbs, (std::max)(std::fabs(static_cast<double>(adapt[idx])),
					(std::max)(std::fabs(static_cast<double>(safe[idx])), std::fabs(static_cast<double>(sharp[idx])))));
				++r.count;
			}
		r.sumD2 = den;
		if (r.count < 2 || !(den > 0.0))
			return r;
		r.measured = num / den;
		r.expected = expNum / den;
		double ssr = 0.0;
		for (int y = y0; y < y1; ++y)
			for (int x = x0; x < x1; ++x)
			{
				const size_t idx = (static_cast<size_t>(y) * ow + x) * 4u;
				const double d = static_cast<double>(sharp[idx]) - safe[idx];
				const double res = (static_cast<double>(adapt[idx]) - safe[idx]) - r.measured * d;
				ssr += res * res;
			}
		r.standardError = std::sqrt(ssr / (r.count - 1) / den);
		const double u = std::ldexp(1.0, -24);
		r.fpBound = 16.0 * u * maxAbs * (sumAbsD / den) * (1.0 + std::fabs(r.measured));
		r.modelBound = modelBound;
		r.tolerance = 3.0 * r.standardError + r.fpBound + r.modelBound;
		return r;
	}
}
