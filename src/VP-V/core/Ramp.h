// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>

// ONE set of clamp / ramp / smoothstep / mix helpers (rule 20, ND07). Private copies existed in the light-level
// LUT, dither need, region evidence, source-identity vote, step detector, global-model fit, grain split, temporal
// detail and texture restore (DetailPulse called Bill's GrainPreserve::Smoothstep); they differ only in small rules,
// kept as explicit axes so every site stays bit-identical:
//   * Clamp01 passes NaN through (as the template copies did); Clamp01NanToZero maps NaN to 0 (the vote / step copies).
//   * Smoothstep has THREE edge rules (SmoothRule):
//     - StepWhenEqual: e0 == e1 is a step at e0; a reversed e1 < e0 ramps downwards (the light-level LUT rule);
//     - StepWhenNotAscending: any e1 <= e0 is a step at e0 (the dither-need rule, the default);
//     - Unguarded: no edge guard, the ONE no-guard smoothstep of TemporalDetail, TextureRestore and DetailPulse;
//       exactly Bill's GrainPreserve::Smoothstep law, t = max(0, min(1, q)), so a NaN ratio q gives t = 1, never NaN.
// The two guarded Smoothstep rules are a registered rule-20 VARIANT (unifying changes a reversed edge in the light-level LUT: a FIX, deferred).
// Unguarded is bit-identical to Bill's formula for every input and to the old ternary-clamp copies for every non-NaN q
// (C6-1 U25 ruling 5b: NaN-safe, DetailPulse output unchanged; NaN never propagates toward pixels).
// The GLSL built-in smoothstep is untouched.

#include <cmath>
#include <limits>

namespace RampMath
{
	template <class T> inline T Clamp01(T v)
	{
		if (v < T(0))
			return T(0);
		if (v > T(1))
			return T(1);
		return v;
	}

	// NaN -> 0 (comparisons false), otherwise the same clamp.
	template <class T> inline T Clamp01NanToZero(T x)
	{
		if (x > T(0))
			return x < T(1) ? x : T(1);
		return T(0);
	}

	// Linear ramp lo..hi; a degenerate ramp (hi <= lo) is a step at hi (never NaN).
	template <class T> inline T Ramp(T v, T lo, T hi)
	{
		if (hi > lo)
			return Clamp01((v - lo) / (hi - lo));
		return v >= hi ? T(1) : T(0);
	}

	enum class SmoothRule { StepWhenEqual, StepWhenNotAscending, Unguarded };

	template <class T> inline T Smoothstep(T e0, T e1, T x, SmoothRule rule = SmoothRule::StepWhenNotAscending)
	{
		if (rule == SmoothRule::Unguarded)
		{
			// Argument order matters: (std::min)(T(1), NaN) returns T(1), so a NaN ratio clamps to 1 (Bill's law).
			const T t = (std::max)(T(0), (std::min)(T(1), (x - e0) / (e1 - e0)));
			return t * t * (T(3) - T(2) * t);
		}
		if (rule == SmoothRule::StepWhenEqual ? (e0 == e1) : !(e1 > e0))
			return x >= e0 ? T(1) : T(0);
		const T t = Clamp01((x - e0) / (e1 - e0));
		return t * t * (T(3) - T(2) * t);
	}

	template <class T> inline T Mix(T a, T b, T t) { return a + (b - a) * t; }

	// Gate forms that CLOSE on non-finite evidence (weight 0 in both the S and the 1 - S form). The comparison-based
	// Smoothstep would pass NaN through the S form and open the 1 - S form on it. Moved here from temporal detail
	// (TD-NONFINITE; gate cb-u1 r1 SHOULD 4: one owner, U25). For ascending edges (every caller) this is the same
	// arithmetic as the unguarded temporal-detail Smoothstep, so the finite path is unchanged.
	template <class T> inline T GateS(T e0, T e1, T x) { return std::isfinite(x) ? Smoothstep(e0, e1, x) : T(0); }
	template <class T> inline T GateInv(T e0, T e1, T x) { return std::isfinite(x) ? T(1) - Smoothstep(e0, e1, x) : T(0); }

	// Finite rounded pixel span |x1 - x0| (or ordered x1 - x0 when absOrdered == false), clamped in double to
	// (INT_MAX / 2) before integer conversion so out-of-range floats (e.g. 1e20f) or NaN/Inf never trigger C++
	// [conv.fpint] UB or Windows LLP64 32-bit std::lround overflow.
	inline int ClampFiniteSpanToInt(double x0, double x1, bool absOrdered = true) noexcept
	{
		if (!std::isfinite(x0) || !std::isfinite(x1))
			return 0;
		const double raw = absOrdered ? std::fabs(x1 - x0) : (x1 - x0);
		if (!std::isfinite(raw) || !(raw > 0.0))
			return 0;
		const double maxSafe = static_cast<double>((std::numeric_limits<int>::max)() / 2);
		const double capped = (raw < maxSafe) ? raw : maxSafe;
		return static_cast<int>(std::floor(capped + 0.5));
	}

	inline int ClampFiniteFloorToInt(double v, int lo, int hi) noexcept
	{
		if (!std::isfinite(v) || hi < lo)
			return lo;
		const double dlo = static_cast<double>(lo);
		const double dhi = static_cast<double>(hi);
		const double clamped = (v < dlo) ? dlo : ((v > dhi) ? dhi : v);
		const double fl = std::floor(clamped);
		const int out = static_cast<int>((fl < dlo) ? dlo : ((fl > dhi) ? dhi : fl));
		return (out < lo) ? lo : ((out > hi) ? hi : out);
	}
}
