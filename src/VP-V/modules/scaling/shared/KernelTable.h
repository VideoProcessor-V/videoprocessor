// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// scaling.shared: the ONE kernel table of the hybrid upscaler rebuild (refs/123 N1 / N4 B0).
// Header-only, no libplacebo, C++14. The 1-D weight expressions are the SAME expressions as
// KernelInverse::Candidates() (scaling/rebase/KernelInverse.cpp), so a table entry's phase taps equal that
// candidate's taps bit for bit (ScalerKernelTableMatchesKernelInverseTaps). B5a: KernelInverse now DRAWS its
// candidates from this table (one expression, one place), and the chroma CfL model's Catmull-Rom tap weights
// (ChromaCfl.h) are CatmullRomTapWeights below.
#pragma once

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace ScalerKernels
{
	enum class Kind { Lanczos, CatmullRom, Bicubic, Hermite, Bilinear, EwaLanczosSharp, KaiserSinc };

	// radius is used by Lanczos and KaiserSinc (the others are fixed); B and C by Bicubic only;
	// cut and beta by KaiserSinc only (cut = fraction of Nyquist, beta = Kaiser window shape).
	struct Spec
	{
		Kind kind = Kind::Lanczos;
		int radius = 3;
		double B = 0.0;
		double C = 0.5;
		double blur = 1.0;   // Wave-2 support dilation (1.0 = cardinal; 8.0 / 7.0 = alias-safe dilated Lanczos3)
		double cut = 1.0;    // KaiserSinc sinc cutoff fraction of Nyquist (0.95 for ks4@.95,5)
		double beta = 0.0;   // KaiserSinc Kaiser window beta (5.0 for ks4@.95,5)
	};

	inline double EffectiveBlur(const Spec& s)
	{
		return (std::isfinite(s.blur) && s.blur > 0.0) ? s.blur : 1.0;
	}

	inline bool IsPolar(Kind k) { return k == Kind::EwaLanczosSharp; }

	// The radius in source texels at ratio 1 (EWA lanczossharp: libplacebo's 3.2383154841662362), scaled by EffectiveBlur.
	inline double Radius(const Spec& s)
	{
		const double b = EffectiveBlur(s);
		switch (s.kind)
		{
		case Kind::Lanczos: return s.radius * b;
		case Kind::KaiserSinc: return s.radius * b;
		case Kind::Bilinear: return 1.0 * b;
		case Kind::EwaLanczosSharp: return 3.2383154841662362 * b;
		default: return 2.0 * b;
		}
	}

	inline double Sinc(double x)
	{
		const double pi = 3.14159265358979323846;
		return std::fabs(x) < 1e-12 ? 1.0 : std::sin(pi * x) / (pi * x);
	}

	// Modified Bessel function of the first kind, order 0: I0(x) = sum_{k>=0} ((x^2/4)^k / (k!)^2).
	// Converges to machine epsilon (~1e-16) for |x| <= 20 in < 40 iterations.
	inline double BesselI0(double x)
	{
		if (!std::isfinite(x))
			return 0.0;
		const double ax = std::fabs(x);
		const double t = 0.25 * ax * ax;
		double sum = 1.0;
		double term = 1.0;
		for (int k = 1; k <= 200; ++k)
		{
			const double kd = static_cast<double>(k);
			term *= t / (kd * kd);
			sum += term;
			if (term <= 1e-16 * sum || !std::isfinite(sum))
				break;
		}
		return sum;
	}

	// Mitchell-Netravali family; the same expression as KernelInverse's Bicubic().
	inline double Cubic(double B, double C, double x)
	{
		x = std::fabs(x);
		if (x < 1) return ((12 - 9 * B - 6 * C) * x * x * x + (-18 + 12 * B + 6 * C) * x * x + (6 - 2 * B)) / 6;
		if (x < 2) return ((-B - 6 * C) * x * x * x + (6 * B + 30 * C) * x * x + (-12 * B - 48 * C) * x + (8 * B + 24 * C)) / 6;
		return 0.0;
	}

	// The 1-D weight at distance x (source texels / support scale). EwaLanczosSharp is radial, not a 1-D
	// kernel: it has no 1-D weight here (returns 0) and is sampled by the polar pass only.
	inline double Weight(const Spec& s, double x)
	{
		const double b = EffectiveBlur(s);
		if (std::fabs(b - 1.0) > 1e-12)
			x /= b;
		switch (s.kind)
		{
		case Kind::Lanczos: return std::fabs(x) < s.radius ? Sinc(x) * Sinc(x / s.radius) : 0.0;
		case Kind::KaiserSinc:
		{
			const double r = static_cast<double>(s.radius);
			if (!(r > 0.0) || !(std::fabs(x) < r))
				return 0.0;
			const double u = x / r;
			const double arg = 1.0 - u * u;
			const double rad = arg > 0.0 ? std::sqrt(arg) : 0.0;
			const double i0b = BesselI0(s.beta);
			const double win = (i0b > 0.0 && std::isfinite(i0b)) ? (BesselI0(s.beta * rad) / i0b) : 0.0;
			return Sinc(x * s.cut) * win;
		}
		case Kind::CatmullRom: return Cubic(0.0, 0.5, x);
		case Kind::Bicubic: return Cubic(s.B, s.C, x);
		case Kind::Hermite: return Cubic(0.0, 0.0, x);   // 2x^3 - 3x^2 + 1
		case Kind::Bilinear: return (std::max)(0.0, 1.0 - std::fabs(x));
		default: return 0.0;
		}
	}

	// The four Catmull-Rom tap weights for the taps floor(u) - 1 .. floor(u) + 2 at fraction t
	// (the Cubic(0, 0.5) kernel in polynomial form). The expression is the one the chroma CfL CPU model has always
	// used (ChromaCfl.h, now calling this), kept in this exact polynomial form so its sums are bit-identical.
	inline void CatmullRomTapWeights(double t, double w[4])
	{
		const double t2 = t * t, t3 = t2 * t;
		w[0] = -0.5 * t3 + t2 - 0.5 * t;
		w[1] = 1.5 * t3 - 2.5 * t2 + 1.0;
		w[2] = -1.5 * t3 + 2.0 * t2 + 0.5 * t;
		w[3] = 0.5 * t3 - 0.5 * t2;
	}

	struct Entry
	{
		std::string name;   // a KernelInverse candidate name where one exists
		Spec spec;
		bool inKernelInverse = false;
	};

	// The table: the seven KernelInverse candidates (same names, same order), then hermite and
	// ewa_lanczossharp. Entries are drawn from KernelInverse (owner brief).
	inline const std::vector<Entry>& Table()
	{
		static const std::vector<Entry> list = [] {
			std::vector<Entry> v;
			auto add = [&v](const char* n, Kind k, int r, double B, double C, bool inv) {
				Entry e;
				e.name = n;
				e.spec.kind = k;
				e.spec.radius = r;
				e.spec.B = B;
				e.spec.C = C;
				e.inKernelInverse = inv;
				v.push_back(e);
			};
			add("bicubic C0.5 (Catmull-Rom)", Kind::Bicubic, 2, 0.0, 0.5, true);
			add("bicubic C0.6", Kind::Bicubic, 2, 0.0, 0.6, true);
			add("bicubic C0.75", Kind::Bicubic, 2, 0.0, 0.75, true);
			add("lanczos2", Kind::Lanczos, 2, 0.0, 0.0, true);
			add("lanczos3", Kind::Lanczos, 3, 0.0, 0.0, true);
			add("lanczos4", Kind::Lanczos, 4, 0.0, 0.0, true);
			add("bilinear", Kind::Bilinear, 1, 0.0, 0.0, true);
			add("hermite", Kind::Hermite, 2, 0.0, 0.0, false);
			add("ewa_lanczossharp", Kind::EwaLanczosSharp, 0, 0.0, 0.0, false);
			add("mitchell", Kind::Bicubic, 2, 1.0 / 3.0, 1.0 / 3.0, false);
			return v;
		}();
		return list;
	}

	inline int Find(const std::string& name)
	{
		const auto& t = Table();
		for (size_t i = 0; i < t.size(); ++i) if (t[i].name == name) return static_cast<int>(i);
		return -1;
	}

	// Shared Config token parser and alias-safe defaults (defined in ScalerPass.cpp to avoid header TU growth).
	bool ParseToken(const std::string& token, Spec& out);
	bool IsAliasSafeKind(const Spec& s);
	constexpr const char* kDefaultAliasSafeToken = "catmull_rom";
	constexpr double kDilatedLanczos3Blur = 8.0 / 7.0;   // (2R + 2)/(2R + 1) for R = 3: -13.8 dB 2x folded alias image
	Spec DefaultAliasSafe();
	Spec MitchellAliasSafe();
	Spec DilatedLanczos3AliasSafe();
	Spec Kaiser8Enlarge95Beta5();

	// The 2x upscale phase filter at source offset `s` (-0.25 / +0.25: KernelInverse's two phases): taps
	// 2 * radius + 3 starting at first = -radius - 1, normalised, as KernelInverse::Make().
	struct PhaseTaps
	{
		int first = 0;
		std::vector<float> taps;
	};
	inline PhaseTaps Phase(const Spec& spec, double s)
	{
		const int baseR = spec.kind == Kind::Bilinear ? 1 :
			(spec.kind == Kind::Lanczos || spec.kind == Kind::KaiserSinc) ? spec.radius : 2;
		const double b = EffectiveBlur(spec);
		const int radius = (std::fabs(b - 1.0) > 1e-12)
			? (std::max)(1, static_cast<int>(std::ceil(static_cast<double>(baseR) * b - 1e-12)))
			: baseR;
		PhaseTaps p;
		p.first = -radius - 1;
		const int n = 2 * radius + 3;
		std::vector<double> f(static_cast<size_t>(n));
		double sum = 0.0;
		for (int t = 0; t < n; ++t) {
			f[static_cast<size_t>(t)] = Weight(spec, s - (p.first + t));
			sum += f[static_cast<size_t>(t)];
		}
		p.taps.assign(f.size(), 0.0f);
		if (!(sum > 0.0) || !std::isfinite(sum)) {
			const int nearest = (std::max)(0, (std::min)(n - 1, static_cast<int>(std::llround(s)) - p.first));
			p.taps[static_cast<size_t>(nearest)] = 1.0f;
			return p;
		}
		for (int t = 0; t < n; ++t) p.taps[static_cast<size_t>(t)] = static_cast<float>(f[static_cast<size_t>(t)] / sum);
		return p;
	}
}
