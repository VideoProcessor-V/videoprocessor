// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// scaling.shared: the ONE kernel table of the hybrid upscaler rebuild (refs/123 N1 / N4 B0).
// Header-only, no libplacebo, C++14. The 1-D weight expressions are the SAME expressions as
// KernelInverse::Candidates() (scaling/rebase/KernelInverse.cpp), so a table entry's phase taps equal that
// candidate's taps bit for bit (ScalerKernelTableMatchesKernelInverseTaps). B5a: KernelInverse now DRAWS its
// candidates from this table (one expression, one place). The chroma CfL model's Catmull-Rom tap weights are NOT drawn from
// here: ChromaCfl.h delegates to the motion unit's one Catmull-Rom law (VpComposed::CubicWeights, WarpSampler.h); this
// table's Cubic(0, 0.5) gives the same weights (ScalerCatmullRomTableMatchesChromaCfl) - one law, one owner per form
// (audit 2026-11-28 L1: the dead CatmullRomTapWeights copy was removed).
// Hybrid branch tokens (refs/123 N1.2 / B3; audit M4): ParseToken() maps the Config tokens of upscale_sharp
// {lanczos2, lanczos3, lanczos4, ewa_lanczossharp} and upscale_safe {catmull_rom, mitchell, hermite} (plus bilinear for tests)
// onto table entries; the one parser for both placements.
#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>
#include <vector>

namespace ScalerKernels
{
	enum class Kind { Lanczos, CatmullRom, Bicubic, Hermite, Bilinear, EwaLanczosSharp };

	// radius is used by Lanczos only (the others are fixed); B and C by Bicubic only.
	struct Spec
	{
		Kind kind = Kind::Lanczos;
		int radius = 3;
		double B = 0.0;
		double C = 0.5;
	};

	inline bool IsPolar(Kind k) { return k == Kind::EwaLanczosSharp; }

	// The radius in source texels at ratio 1 (EWA lanczossharp: libplacebo's 3.2383154841662362).
	inline double Radius(const Spec& s)
	{
		switch (s.kind)
		{
		case Kind::Lanczos: return s.radius;
		case Kind::Bilinear: return 1.0;
		case Kind::EwaLanczosSharp: return 3.2383154841662362;
		default: return 2.0;
		}
	}

	inline double Sinc(double x)
	{
		const double pi = 3.14159265358979323846;
		return std::fabs(x) < 1e-12 ? 1.0 : std::sin(pi * x) / (pi * x);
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
		switch (s.kind)
		{
		case Kind::Lanczos: return std::fabs(x) < s.radius ? Sinc(x) * Sinc(x / s.radius) : 0.0;
		case Kind::CatmullRom: return Cubic(0.0, 0.5, x);
		case Kind::Bicubic: return Cubic(s.B, s.C, x);
		case Kind::Hermite: return Cubic(0.0, 0.0, x);   // 2x^3 - 3x^2 + 1
		case Kind::Bilinear: return (std::max)(0.0, 1.0 - std::fabs(x));
		default: return 0.0;
		}
	}


	struct Entry
	{
		std::string name;   // a KernelInverse candidate name where one exists
		Spec spec;
		bool inKernelInverse = false;
	};

	// The table: the seven KernelInverse candidates (same names, same order), then hermite, ewa_lanczossharp and Mitchell
	// (bicubic B = C = 1/3, an alias-safe candidate of N1.2, appended so KernelInverse's order is unchanged).
	inline const std::vector<Entry>& Table()
	{
		static const std::vector<Entry> list = [] {
			std::vector<Entry> v;
			auto add = [&v](const char* n, Kind k, int r, double B, double C, bool inv) {
				Entry e;
				e.name = n; e.spec.kind = k; e.spec.radius = r; e.spec.B = B; e.spec.C = C; e.inKernelInverse = inv;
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

	// The hybrid's Config tokens (case and surrounding blanks ignored) -> a table spec. False (out untouched) on an unknown
	// token. "catmull_rom" is the table's Catmull-Rom entry tagged Kind::CatmullRom (libplacebo's pl_filter_catmull_rom in
	// ScalerPass); "mitchell" the B = C = 1/3 entry. The legacy duplicate "bicubic" (it mapped to Catmull-Rom) is gone.
	bool ParseToken(const std::string& token, Spec& out);

	// A soft, non-ringing alias-safe kernel of N1.2 (the upscale_safe list): Catmull-Rom, Mitchell (bicubic B = C = 1/3) or
	// hermite. The sharp kernels (Lanczos, ewa_lanczossharp) are not.
	bool IsAliasSafeKind(const Spec& s);

	constexpr const char* kDefaultAliasSafeToken = "hermite";   // THE soft default token (opus review M-2): every holder reads it
	Spec DefaultAliasSafe();   // = ParseToken(kDefaultAliasSafeToken), both placements (ScalerPass.cpp)

	// (ParseToken / IsAliasSafeKind / DefaultAliasSafe are defined in ScalerPass.cpp: no function body here compiles in a
	// Bill translation unit, tools/check_hook_gating.py tu.)

	// The 2x upscale phase filter at source offset `s` (-0.25 / +0.25: KernelInverse's two phases): taps
	// 2 * radius + 3 starting at first = -radius - 1, normalised, as KernelInverse::Make().
	struct PhaseTaps
	{
		int first = 0;
		std::vector<float> taps;
	};
	inline PhaseTaps Phase(const Spec& spec, double s)
	{
		const int radius = spec.kind == Kind::Bilinear ? 1 : spec.kind == Kind::Lanczos ? spec.radius : 2;
		PhaseTaps p;
		p.first = -radius - 1;
		const int n = 2 * radius + 3;
		std::vector<double> f(static_cast<size_t>(n));
		double sum = 0.0;
		for (int t = 0; t < n; ++t) { f[static_cast<size_t>(t)] = Weight(spec, s - (p.first + t)); sum += f[static_cast<size_t>(t)]; }
		p.taps.resize(f.size());
		for (int t = 0; t < n; ++t) p.taps[static_cast<size_t>(t)] = static_cast<float>(f[static_cast<size_t>(t)] / sum);
		return p;
	}
}
