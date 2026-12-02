// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Shared synthetic master, coding attenuation, and deterministic Box-Muller grain helpers
// for TemporalDetailModelTests.cpp and TemporalDetailGpuTests.cpp (RP-21).
#pragma once

#include <VP-V/core/Ramp.h>
#include <VP-V/modules/repair/temporal_detail/TemporalDetailModel.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <random>
#include <vector>

namespace TemporalDetailTestSynth
{
	constexpr double kPi = 3.14159265358979323846;

	inline double Pulse(double t)
	{
		const double m = t - 64.0 * std::floor(t / 64.0);
		return 1.0 - RampMath::Smoothstep<double>(13.0, 16.0, std::fabs(m - 32.0), RampMath::SmoothRule::Unguarded);
	}

	inline double Master(double x, double y, double ox = 0.0, double oy = 0.0)
	{
		x += ox; y += oy;
		struct S { double fx, fy, ph, a; };
		static const S fine[] = { { 1 / 4.5, 0.05, 0.3, 10 }, { 0.04, 1 / 5.3, 1.1, 9 }, { 0.7 / 6.1, 0.7 / 6.1, 2.0, 8 } };
		static const S mid[] = { { 1 / 11.0, 0.02, 0.7, 14 }, { 0.03, 1 / 14.0, 2.5, 12 }, { 0.7 / 18.0, -0.7 / 18.0, 1.3, 10 } };
		const double env = 1.0 - Pulse(x) * Pulse(y);
		double t = 0.0;
		for (const S& s : fine) t += s.a * std::sin(2 * kPi * (s.fx * x + s.fy * y) + s.ph);
		for (const S& s : mid) t += s.a * std::sin(2 * kPi * (s.fx * x + s.fy * y) + s.ph);
		const double level = 110.0 + 25.0 * std::sin(2 * kPi * x / 97.0 + 0.5) * std::cos(2 * kPi * y / 131.0);
		const double edges = 14.0 * std::tanh((x * 0.8 + y * 0.6 - 40.0) / 1.0) + 10.0 * std::tanh((x - y * 0.7 - 140.0) / 1.3);
		return level + env * t + edges;
	}

	inline TemporalDetail::Plane Sample(double dx, double dy, double ox, double oy, int w, int h)
	{
		TemporalDetail::Plane p(w, h);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x) p.at(x, y) = Master(x - dx, y - dy, ox, oy);
		return p;
	}

	inline TemporalDetail::Plane Code(const TemporalDetail::Plane& truth, const std::function<double(int, int)>& q)
	{
		const TemporalDetail::Plane g1 = TemporalDetail::Detail::Gauss(truth, 1.0);
		TemporalDetail::Plane o(truth.w, truth.h);
		for (int y = 0; y < truth.h; ++y)
			for (int x = 0; x < truth.w; ++x)
				o.at(x, y) = truth.at(x, y) - (1.0 - q(x, y)) * (truth.at(x, y) - g1.at(x, y));
		return o;
	}

	inline TemporalDetail::Plane Code(const TemporalDetail::Plane& truth, double q)
	{
		if (q >= 1.0) return truth;
		return Code(truth, [q](int, int) { return q; });
	}

	struct Noise
	{
		std::mt19937 g;
		explicit Noise(uint32_t seed) : g(seed) {}
		double Uniform() { return (static_cast<double>(g()) + 0.5) / 4294967296.0; }
		double Next() { return std::sqrt(-2.0 * std::log(Uniform())) * std::cos(2.0 * kPi * Uniform()); }
	};

	inline void AddGrain(TemporalDetail::Plane& p, Noise& n, double sigma)
	{
		for (double& v : p.v) v += sigma * n.Next();
	}

	inline double QualityOf(char c)
	{
		switch (c) { case 'I': return 1.0; case 'P': return 0.8; case 'B': return 0.3; case 'b': return 0.55; default: return 1.0; }
	}

	inline TemporalDetail::Plane Quantised(const TemporalDetail::Plane& p)
	{
		TemporalDetail::Plane q(p.w, p.h);
		for (size_t i = 0; i < q.v.size(); ++i) q.v[i] = (std::min)(65535.0, (std::max)(0.0, std::round(p.v[i] * 64.0))) / 64.0;
		return q;
	}
}
