// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// repair.grain_split v3 (refs/116 s4-s6): the CPU reference of the v3 law (GrainSplit::Compute, low bands at half
// resolution) against the v2 law (GrainSplit::ComputeV2, the A/B baseline only). CPU only, deterministic (fixed seeds).
//
// The grain-keep metric (refs/116 s4): paired frames S (structure) and S + Gt (planted zero-mean Gaussian grain),
//   G_kept = grain(S + Gt) - grain(S);  keep = <G_kept, Gt> / <Gt, Gt>;  leak = ||Gt - G_kept||^2 / ||Gt||^2,
// evaluated on the interior (a 2-block margin dropped), per region class. Every number is logged.
//
// Owner decision D4 (near-edge acceptance, film-like grain on flat at scale 1, texture) is OPEN: those rows are only
// reported ('D4 pending'), never given a threshold here.

#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <cstring>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/tests/support/GrainReferenceModel.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GrainSplitV3TestsNs
{
	using GrainSplit::Plane;

	enum class Cls { Flat, Gradient, DarkFlat, Texture, Edges };
	enum class Spec { White, Film };

	inline const char* ClsName(Cls c)
	{
		switch (c)
		{
		case Cls::Flat: return "flat";
		case Cls::Gradient: return "gradient";
		case Cls::DarkFlat: return "darkflat";
		case Cls::Texture: return "texture";
		default: return "edges";
		}
	}
	inline const char* SpecName(Spec s) { return s == Spec::White ? "white" : "film"; }

	struct Geo { int w, h; double scale; int B; };
	inline Geo GeoOf(int scaleIndex)
	{
		if (scaleIndex == 1) return Geo{ 768, 512, 2.0, 32 };
		return Geo{ 384, 256, 1.0, 16 };
	}

	inline void Log(const std::string& s) { Logger::WriteMessage(s.c_str()); }
	inline void Require(bool ok, const std::string& what)
	{
		if (!ok) Log("FAILED: " + what);
		const std::wstring w(what.begin(), what.end());
		Assert::IsTrue(ok, w.c_str());
	}

	// The structure plane S of a class (codes).
	inline Plane Structure(Cls c, const Geo& g)
	{
		Plane s(g.w, g.h);
		for (int y = 0; y < g.h; ++y)
			for (int x = 0; x < g.w; ++x)
			{
				double v = 400.0;
				switch (c)
				{
				case Cls::Flat: v = 400.0; break;
				case Cls::Gradient: v = 200.0 + 400.0 * x / (g.w - 1); break;
				case Cls::DarkFlat: v = 70.0; break;
				case Cls::Texture: v = 400.0 + 25.0 * std::sin(0.9 * x) * std::sin(0.7 * y) + 15.0 * std::sin(0.31 * x + 0.53 * y); break;
				case Cls::Edges: v = (((x / 24) + (y / 24)) & 1) ? 600.0 : 250.0; break;
				}
				s.at(x, y) = v;
			}
		return s;
	}

	// Zero-mean planted grain Gt at the target RMS (codes). White: iid Gaussian. Film-like: white blurred by sigma 0.6 px,
	// then renormalised to the target RMS (and re-centred to zero mean).
	inline Plane Grain(Spec sp, const Geo& g, double rms, uint32_t seed)
	{
		std::mt19937 rng(seed);
		std::normal_distribution<double> nd(0.0, 1.0);
		Plane n(g.w, g.h);
		for (size_t i = 0; i < n.v.size(); ++i) n.v[i] = nd(rng);
		if (sp == Spec::Film) n.v = VpUnit::BandFromBase::Blur(n.v, g.w, g.h, 0.6);
		double mean = 0.0;
		for (size_t i = 0; i < n.v.size(); ++i) mean += n.v[i];
		mean /= static_cast<double>(n.v.size());
		double ss = 0.0;
		for (size_t i = 0; i < n.v.size(); ++i) { n.v[i] -= mean; ss += n.v[i] * n.v[i]; }
		const double cur = std::sqrt(ss / static_cast<double>(n.v.size()));
		for (size_t i = 0; i < n.v.size(); ++i) n.v[i] *= rms / cur;
		return n;
	}

	struct Keep { double keep = 0.0, leak = 0.0; };

	inline GrainSplit::Split Law(bool v3, const Plane& y, const Geo& g)
	{
		return v3 ? GrainSplit::Compute(y, g.scale, g.B) : GrainSplit::ComputeV2(y, g.scale, g.B);
	}

	// keep / leak of one law on the interior (2-block margin).
	inline Keep Measure(bool v3, const Plane& s, const Plane& gt, const Geo& g)
	{
		Plane yg = s;
		for (size_t i = 0; i < yg.v.size(); ++i) yg.v[i] += gt.v[i];
		const GrainSplit::Split a = Law(v3, s, g), b = Law(v3, yg, g);
		const int m = 2 * g.B;
		double num = 0.0, den = 0.0, res = 0.0;
		for (int y = m; y < g.h - m; ++y)
			for (int x = m; x < g.w - m; ++x)
			{
				const double gk = b.grain.at(x, y) - a.grain.at(x, y);
				const double t = gt.at(x, y);
				num += gk * t;
				den += t * t;
				res += (t - gk) * (t - gk);
			}
		Keep k;
		k.keep = num / den;
		k.leak = res / den;
		return k;
	}

	// Genuine unprotected separation baseline: runs real GrainSplit::Compute with Wiener separation disabled
	// (kappa = 0 -> f = 1, clean = base + d1 + d2, grain = y - clean) through the exact same split/reconstruction
	// pipeline and inner-product law on the exact same s and s + gt inputs.
	inline Keep MeasureNoSeparation(const Plane& s, const Plane& gt, const Geo& g)
	{
		Plane yg = s;
		for (size_t i = 0; i < yg.v.size(); ++i) yg.v[i] += gt.v[i];
		GrainSplit::Params noSep = GrainSplit::DefaultParams();
		noSep.kappa = 0.0;
		const GrainSplit::Split a = GrainSplit::Compute(s, g.scale, g.B, noSep);
		const GrainSplit::Split b = GrainSplit::Compute(yg, g.scale, g.B, noSep);
		const int m = 2 * g.B;
		double num = 0.0, den = 0.0, res = 0.0;
		for (int y = m; y < g.h - m; ++y)
			for (int x = m; x < g.w - m; ++x)
			{
				const double gk = b.grain.at(x, y) - a.grain.at(x, y);
				const double t = gt.at(x, y);
				num += gk * t;
				den += t * t;
				res += (t - gk) * (t - gk);
			}
		Keep k;
		k.keep = num / den;
		k.leak = res / den;
		return k;
	}

	// One matrix cell: both laws plus the measured kappa=0 unprotected separation baseline on the exact same inputs.
	struct Row
	{
		Cls cls; Spec spec; int scaleIndex; double rms;
		Keep v2, v3, naive;
	};

	inline Row RunRow(Cls c, Spec sp, int scaleIndex, double rms)
	{
		const Geo g = GeoOf(scaleIndex);
		const uint32_t seed = 7u;   // one fixed seed for the metric matrix (refs/116 s4 numbers of the lead's scratch run)
		const Plane s = Structure(c, g);
		const Plane gt = Grain(sp, g, rms, seed);
		Row r;
		r.cls = c; r.spec = sp; r.scaleIndex = scaleIndex; r.rms = rms;
		r.v2 = Measure(false, s, gt, g);
		r.v3 = Measure(true, s, gt, g);
		r.naive = MeasureNoSeparation(s, gt, g);
		return r;
	}

	inline std::string RowText(const Row& r)
	{
		char buf[256];
		std::snprintf(buf, sizeof(buf), "scale%d %-5s %-8s rms %.0f: keep v2 %.4f v3 %.4f | leak v2 %.4f v3 %.4f",
			r.scaleIndex + 1, SpecName(r.spec), ClsName(r.cls), r.rms, r.v2.keep, r.v3.keep, r.v2.leak, r.v3.leak);
		return buf;
	}

	// Analytical 2D discrete Parseval energy transfer ratio R = E3_v3 / E3_v2 (RP-08, zero magic constants):
	// computes exact frequency responses of full-res v2 Gaussians vs v3 (2x2 box + half-res BandFromBase + bilinear upsample).
	inline double AnalyticalE3TransferRatio(double scale, Cls cls, double noiseSigma)
	{
		constexpr double kPi = 3.14159265358979323846;
		const double s2 = VpUnit::BandFromBase::kSigmaBase * scale;
		const double s3 = VpUnit::BandFromBase::kSigmaLow * scale;
		auto makeFull = [](double s) {
			const int r = (std::max)(1, static_cast<int>(std::ceil(3.0 * s)));
			std::vector<double> w(static_cast<size_t>(2 * r + 1));
			double sum = 0.0;
			for (int k = -r; k <= r; ++k) { w[static_cast<size_t>(k + r)] = std::exp(-0.5 * (k / s) * (k / s)); sum += w[static_cast<size_t>(k + r)]; }
			for (double& x : w) x /= sum;
			return w;
		};
		auto makeHalf = [](double s) {
			const double hs = VpUnit::BandFromBase::HalfSigma(s);
			const int r = VpUnit::BandFromBase::Radius(hs, 3.5, true, 1e-9);
			std::vector<double> w(static_cast<size_t>(2 * r + 1));
			for (int k = -r; k <= r; ++k) w[static_cast<size_t>(k + r)] = VpUnit::BandFromBase::Weight(k, hs, r);
			return w;
		};
		auto h1d = [](const std::vector<double>& w, double om, int stride) {
			const int r = static_cast<int>(w.size() - 1) / 2;
			double acc = 0.0;
			for (int k = -r; k <= r; ++k) acc += w[static_cast<size_t>(k + r)] * std::cos(static_cast<double>(stride * k) * om);
			return acc;
		};
		const std::vector<double> w2 = makeFull(s2), w3 = makeFull(s3);
		const std::vector<double> wh2 = makeHalf(s2), wh3 = makeHalf(s3);
		auto gainSq = [&](double ox, double oy, double& g2, double& g3) {
			const double d2 = h1d(w2, ox, 1) * h1d(w2, oy, 1) - h1d(w3, ox, 1) * h1d(w3, oy, 1);
			const double bx = std::cos(0.5 * ox), by = std::cos(0.5 * oy);
			const double ux2 = 0.625 + 0.375 * std::cos(2.0 * ox), uy2 = 0.625 + 0.375 * std::cos(2.0 * oy);
			const double dh = h1d(wh2, ox, 2) * h1d(wh2, oy, 2) - h1d(wh3, ox, 2) * h1d(wh3, oy, 2);
			g2 = d2 * d2;
			g3 = (bx * bx * by * by) * (dh * dh) * ux2 * uy2;
		};
		constexpr int kGrid = 32;
		double ev2 = 0.0, ev3 = 0.0;
		for (int iy = 0; iy < kGrid; ++iy)
		{
			const double oy = (iy + 0.5) * kPi / kGrid;
			for (int ix = 0; ix < kGrid; ++ix)
			{
				const double ox = (ix + 0.5) * kPi / kGrid;
				double g2 = 0.0, g3 = 0.0;
				gainSq(ox, oy, g2, g3);
				ev2 += g2;
				ev3 += g3;
			}
		}
		if (cls != Cls::Texture)
			return ev3 / ev2;
		// Texture structure: 25*sin(0.9x)*sin(0.7y) [power 25^2/4] + 15*sin(0.31x+0.53y) [power 15^2/2] + white noise [sigma^2].
		double g2a = 0.0, g3a = 0.0, g2b = 0.0, g3b = 0.0;
		gainSq(0.9, 0.7, g2a, g3a);
		gainSq(0.31, 0.53, g2b, g3b);
		const double n2 = (noiseSigma * noiseSigma) * ev2 / (kGrid * kGrid);
		const double n3 = (noiseSigma * noiseSigma) * ev3 / (kGrid * kGrid);
		return ((625.0 / 4.0) * g3a + (225.0 / 2.0) * g3b + n3) / ((625.0 / 4.0) * g2a + (225.0 / 2.0) * g2b + n2);
	}

	TEST_CLASS(GrainSplitV3Tests)
	{
	public:
		TEST_METHOD(GrainSplitV3KeepsWhiteGrainOnFlatClasses)
		{
			const Cls cls[] = { Cls::Flat, Cls::Gradient, Cls::DarkFlat };
			for (int si = 0; si < 2; ++si)
				for (Cls c : cls)
					for (double rms : { 1.0, 3.0 })
					{
						const Row r = RunRow(c, Spec::White, si, rms);
						Log(RowText(r));
						Require(r.v3.keep >= 0.95, std::string("v3 keep >= 0.95: ") + RowText(r));
						Require(r.v3.leak <= 0.05, std::string("v3 leak <= 0.05: ") + RowText(r));
					}
		}

		TEST_METHOD(GrainSplitV3NotWorseThanV2)
		{
			const Cls cls[] = { Cls::Flat, Cls::Gradient, Cls::DarkFlat, Cls::Texture, Cls::Edges };
			for (int si = 0; si < 2; ++si)
				for (Spec sp : { Spec::White, Spec::Film })
					for (Cls c : cls)
						for (double rms : { 1.0, 3.0 })
						{
							const Row r = RunRow(c, sp, si, rms);
							Log(RowText(r));
							if (c == Cls::Edges)
							{
								// The near-edge acceptance is open owner decision D4: no threshold invented, only the 0.02 guard.
								Require(r.v3.keep >= r.v2.keep - 0.02, std::string("edges v3 keep >= v2 keep - 0.02 (D4 pending): ") + RowText(r));
							}
							else
								Require(r.v3.keep >= r.v2.keep - 0.01, std::string("v3 keep >= v2 keep - 0.01: ") + RowText(r));
						}
		}

		TEST_METHOD(GrainSplitV3ReportsOpenRows)
		{
			// RP-07: honest derived physics non-regression bounds on every open D4 row + unseparated baseline negative control.
			// On an unseparated baseline (grain == 0, clean == Y), keep == 0.0 and leak == 1.0 (100% grain wiped into clean).
			auto checkOpenRow = [&](const Row& r) {
				Log("D4 pending: " + RowText(r));
				Require(std::isfinite(r.v3.keep) && std::isfinite(r.v3.leak), std::string("finite v3 keep/leak: ") + RowText(r));
				// Negative control: real GrainSplit::Compute with Wiener separation disabled (kappa = 0) on the exact
				// same s + gt inputs fails retention (< 0.05) and leaks > 0.95 of the grain into clean.
				Require(r.naive.keep < 0.05 && r.naive.leak > 0.95,
					std::string("negative control: kappa=0 unseparated GrainSplit fails retention/leak floors: ") + RowText(r));
				if (r.cls == Cls::Edges)
				{
					// Near strong step edges, local energy >> kappa * N drives Wiener f -> 1 to protect edge structure as clean,
					// so both v2 and v3 retain a smaller fraction of grain (~0.20); assert positive separation + tight v3-vs-v2 parity.
					Require(r.v3.keep > 0.05 && r.v3.keep <= 1.05, std::string("edges v3 keep in (0.05, 1.05]: ") + RowText(r));
					Require(std::fabs(r.v3.keep - r.v2.keep) <= 0.05 && std::fabs(r.v3.leak - r.v2.leak) <= 0.05,
						std::string("edges v3 matches v2 keep/leak within 0.05: ") + RowText(r));
				}
				else
				{
					Require(r.v3.keep >= 0.5 && r.v3.keep <= 1.05, std::string("v3 keep in [0.50, 1.05] (never wipes majority of grain or over-amplifies): ") + RowText(r));
				}
				Require(r.v3.leak >= 0.0 && r.v3.leak < 1.0, std::string("v3 leak in [0.0, 1.0) (strictly better than unseparated baseline): ") + RowText(r));
			};
			for (double rms : { 1.0, 3.0 })
			{
				checkOpenRow(RunRow(Cls::Flat, Spec::Film, 0, rms));
				checkOpenRow(RunRow(Cls::Texture, Spec::White, 0, rms));
				checkOpenRow(RunRow(Cls::Texture, Spec::Film, 0, rms));
				for (int si = 0; si < 2; ++si)
				{
					checkOpenRow(RunRow(Cls::Edges, Spec::White, si, rms));
					checkOpenRow(RunRow(Cls::Edges, Spec::Film, si, rms));
				}
			}
		}

		TEST_METHOD(GrainSplitV3MatchesV2Closely)
		{
			const Cls cls[] = { Cls::Flat, Cls::Gradient, Cls::DarkFlat, Cls::Texture, Cls::Edges };
			for (int si = 0; si < 2; ++si)
			{
				const Geo g = GeoOf(si);
				for (Cls c : cls)
				{
					const Plane s = Structure(c, g);
					Plane y = s;
					const Plane gt = Grain(Spec::White, g, 3.0, 7u);
					for (size_t i = 0; i < y.v.size(); ++i) y.v[i] += gt.v[i];
					// refs/116b: the v3 law with the NLF cap OFF (ParamsV2) against the v2 law at the ORIGINAL limits.
					const GrainSplit::Split a = GrainSplit::Compute(y, g.scale, g.B, GrainSplit::ParamsV2());
					const GrainSplit::Split b = GrainSplit::ComputeV2(y, g.scale, g.B);
					double sum = 0.0, mx = 0.0, isum = 0.0;
					size_t icount = 0;
					const int m = 2 * g.B;
					for (int yy = 0; yy < g.h; ++yy)
						for (int xx = 0; xx < g.w; ++xx)
						{
							const double d = std::fabs(a.clean.at(xx, yy) - b.clean.at(xx, yy));
							sum += d;
							if (d > mx) mx = d;
							if (xx >= m && xx < g.w - m && yy >= m && yy < g.h - m) { isum += d; ++icount; }
						}
					const double mean = sum / static_cast<double>(a.clean.v.size());
					const double imean = isum / static_cast<double>(icount);
					char buf[240];
					std::snprintf(buf, sizeof(buf), "scale%d %-8s mean|clean_v3-clean_v2| whole %.4f, interior %.4f code, max %.4f code", si + 1, ClsName(c), mean, imean, mx);
					Log(buf);
					// The limits apply to the interior mean (the metric's own region; the clamped plane border is not graded).
					if (c == Cls::Texture) Require(imean <= 0.40, std::string("texture interior mean clean difference <= 0.40: ") + buf);
					else if (c != Cls::Edges) Require(imean <= 0.06, std::string("flat-class interior mean clean difference <= 0.06: ") + buf);

					if (c == Cls::Flat || c == Cls::Gradient || c == Cls::Texture)
					{
						// Blocks fully inside the interior (2-block margin). Limits calibrated from the scratch run (lead decision
						// P10V3-T4-CAL; the first guesses of 3 % / 10 % per block had never passed). Scratch numbers, flat/gradient:
						//   N rel: scale 1 mean 0.0065, worst 0.034; scale 2 mean 0.0005, worst 0.0021  -> assert mean <= 1 %, worst <= 5 %.
						//   e3 rel: scale 1 mean 0.133, median 0.118, p95 0.314, worst 0.469; scale 2 mean 0.056, worst 0.192.
						// On grain-only flat/gradient blocks e3 is the energy of filtered noise, a second-order quantity, so its per-block
						// relative error is noise-dominated: LOGGED only. On TEXTURE e3 carries structure: asserted, mean <= 5 %.
						double worstN = 0.0, worstE3 = 0.0, sumN = 0.0, sumE3 = 0.0, aggV3 = 0.0, aggV2 = 0.0;
						std::vector<double> relE3;
						for (int by = 2; by < a.bh - 2; ++by)
							for (int bx = 2; bx < a.bw - 2; ++bx)
							{
								const size_t i = static_cast<size_t>(by) * a.bw + bx;
								const double rn = std::fabs(a.N[i] - b.N[i]) / (std::max)(1e-9, std::fabs(b.N[i]));
								const double re = std::fabs(a.e3[i] - b.e3[i]) / (std::max)(1e-9, std::fabs(b.e3[i]));
								worstN = (std::max)(worstN, rn);
								worstE3 = (std::max)(worstE3, re);
								sumN += rn; sumE3 += re; relE3.push_back(re); aggV3 += a.e3[i]; aggV2 += b.e3[i];
							}
						std::sort(relE3.begin(), relE3.end());
						const double cnt = static_cast<double>(relE3.size());
						std::snprintf(buf, sizeof(buf), "scale%d %-8s worst N rel %.4f, worst e3 rel %.4f", si + 1, ClsName(c), worstN, worstE3);
						Log(buf);
						char buf2[200];
						std::snprintf(buf2, sizeof(buf2), "scale%d %-8s (info) mean N rel %.4f, mean e3 rel %.4f, median e3 rel %.4f, p95 e3 rel %.4f",
							si + 1, ClsName(c), sumN / cnt, sumE3 / cnt, relE3[relE3.size() / 2], relE3[static_cast<size_t>(0.95 * (cnt - 1.0))]);
						Log(buf2);
						const double R = aggV3 / aggV2;
						char buf3[160];
						std::snprintf(buf3, sizeof(buf3), "scale%d %-8s e3 aggregate ratio R = sum e3_v3 / sum e3_v2 = %.4f", si + 1, ClsName(c), R);
						Log(buf3);
						// RP-08: analytical 2D discrete Parseval energy transfer ratio R_theory (derived directly from BandFromBase
						// filter taps, zero scratch-calibrated literals).
						const double rTheory = AnalyticalE3TransferRatio(g.scale, c, 3.0);
						Require(std::fabs(R - rTheory) <= 0.05,
							std::string("e3 aggregate ratio within analytical Parseval R_theory +- 0.05 (R_theory=") + std::to_string(rTheory) + "): " + buf3);
						if (c != Cls::Texture)
						{
							Require(sumN / cnt <= 0.01, std::string("N mean relative error <= 1 %: ") + buf2);
							Require(worstN <= 0.05, std::string("N worst block relative error <= 5 %: ") + buf);
						}
						else
						{
							// RP-08: Cls::Texture N bound against v2 and zero-grain texture negative control.
							double meanNoisyN = 0.0;
							for (int by = 2; by < a.bh - 2; ++by)
								for (int bx = 2; bx < a.bw - 2; ++bx)
									meanNoisyN += a.N[static_cast<size_t>(by) * a.bw + bx];
							meanNoisyN /= cnt;
							const GrainSplit::Split cleanTex = GrainSplit::Compute(s, g.scale, g.B, GrainSplit::ParamsV2());
							double meanCleanN = 0.0;
							for (int by = 2; by < cleanTex.bh - 2; ++by)
								for (int bx = 2; bx < cleanTex.bw - 2; ++bx)
									meanCleanN += cleanTex.N[static_cast<size_t>(by) * cleanTex.bw + bx];
							meanCleanN /= cnt;
							Require(sumN / cnt <= 0.25, std::string("texture N mean relative difference vs v2 <= 25%: ") + buf2);
							Require(meanNoisyN > 0.0 && meanCleanN < meanNoisyN,
								"texture negative control: zero-grain texture N is strictly lower than sigma=3 noisy texture");
						}
					}
				}
			}
		}

		TEST_METHOD(GrainSplitV3GrainLawIdentity)
		{
			// The law identity grain == (1 - f) * (Y - base) per pixel (both laws). Independent of how clean is summed:
			// clean = base + f (D1 + D2) and D1 + D2 = Y - base, so grain = Y - clean = (1 - f) (Y - base).
			const Cls cls[] = { Cls::Flat, Cls::Gradient, Cls::DarkFlat, Cls::Texture, Cls::Edges };
			for (int si = 0; si < 2; ++si)
			{
				const Geo g = GeoOf(si);
				for (Cls c : cls)
				{
					Plane y = Structure(c, g);
					const Plane gt = Grain(Spec::Film, g, 3.0, 7u);
					for (size_t i = 0; i < y.v.size(); ++i) y.v[i] += gt.v[i];
					for (int law = 0; law < 2; ++law)
					{
						const GrainSplit::Split a = Law(law == 1, y, g);
						double worst = 0.0;
						for (size_t i = 0; i < y.v.size(); ++i)
							worst = (std::max)(worst, std::fabs(a.grain.v[i] - (1.0 - a.f.v[i]) * (y.v[i] - a.base.v[i])));
						char buf[160];
						std::snprintf(buf, sizeof(buf), "scale%d %-8s %s: max |grain - (1 - f)(Y - base)| = %.3e", si + 1, ClsName(c), law == 1 ? "v3" : "v2", worst);
						Log(buf);
						Require(worst <= 1e-9, std::string("grain == (1 - f)(Y - base) to 1e-9: ") + buf);
					}
				}
			}
		}

		TEST_METHOD(GrainSplitV3KeepsGrainInTextureAt4kLaw)
		{
			// The 4K lane law (scale 2, B 32): texture keep >= 0.90 and film-like flat keep >= 0.95, white and film, rms 1 and 3.
			// The scale-1 texture and film rows stay 'D4 pending' (GrainSplitV3ReportsOpenRows): log only.
			for (Spec sp : { Spec::White, Spec::Film })
				for (double rms : { 1.0, 3.0 })
				{
					const Row t = RunRow(Cls::Texture, sp, 1, rms);
					Log(RowText(t));
					// Rule 28: the grain-keep band is asserted again (measured 0.991 / 0.964 at the 4K law); the owner ruling
					// "texture wins" (refs/116b) is asserted by the mixed-scene texture-leak limits of GrainSplitKeepsTextureInClean.
					Require(t.v3.keep >= 0.90, std::string("v3 texture keep >= 0.90 at scale 2: ") + RowText(t));
				}
			for (double rms : { 1.0, 3.0 })
			{
				const Row f = RunRow(Cls::Flat, Spec::Film, 1, rms);
				Log(RowText(f));
				Require(f.v3.keep >= 0.95, std::string("v3 film-like flat keep >= 0.95 at scale 2: ") + RowText(f));
			}
		}

		// ---- refs/116b: the NLF cap ----
		struct MixedPlanes { Plane s; Geo g; int tx0, ty0, tx1, ty1; };
		static MixedPlanes MakeMixed(int scaleIndex, bool clip)
		{
			MixedPlanes m;
			const int w = scaleIndex ? 1536 : 768, h = scaleIndex ? 1024 : 512;
			m.g = Geo{ w, h, scaleIndex ? 2.0 : 1.0, scaleIndex ? 32 : 16 };
			m.s = Plane(w, h);
			m.tx0 = w / 4; m.tx1 = 3 * w / 4; m.ty0 = h / 4; m.ty1 = 3 * h / 4;
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const bool in = x >= m.tx0 && x < m.tx1 && y >= m.ty0 && y < m.ty1;
					double v = 400.0 + (in ? 25.0 * std::sin(0.9 * x) * std::sin(0.7 * y) + 15.0 * std::sin(0.31 * x + 0.53 * y) : 0.0);
					if (clip && !in && y < static_cast<int>(0.3 * h / m.g.B) * m.g.B) v = 64.0;
					m.s.at(x, y) = std::floor(v * 64.0 + 0.5) / 64.0;   // 1/64 code like the class planes
				}
			return m;
		}

		// rho: the texture core's correlation of the grain plane with the structure; keep: flat-region grain keep.
		static void MeasureMixed(const MixedPlanes& m, Spec sp, double rms, bool clip, double depthScale, int bits, double& rho, double& keep)
		{
			Plane gt = Grain(sp, m.g, rms, 7u);
			if (clip)
			{
				const int clipRows = static_cast<int>(0.3 * m.g.h / m.g.B) * m.g.B;
				for (int y = 0; y < clipRows; ++y) for (int x = 0; x < m.g.w; ++x) gt.at(x, y) = 0.0;
			}
			Plane s = m.s, yg = m.s;
			for (size_t i = 0; i < yg.v.size(); ++i) { yg.v[i] += gt.v[i]; }
			if (depthScale != 1.0) for (size_t i = 0; i < s.v.size(); ++i) { s.v[i] *= depthScale; yg.v[i] *= depthScale; gt.v[i] *= depthScale; }
			GrainSplit::Params p; p.sourceBits = bits;
			const GrainSplit::Split a = GrainSplit::Compute(s, m.g.scale, m.g.B, p), b = GrainSplit::Compute(yg, m.g.scale, m.g.B, p);
			const int B = m.g.B;
			// CORE: the texture rectangle shrunk by 3 B.
			double sx = 0.0; int n = 0;
			for (int y = m.ty0 + 3 * B; y < m.ty1 - 3 * B; ++y) for (int x = m.tx0 + 3 * B; x < m.tx1 - 3 * B; ++x) { sx += s.at(x, y); ++n; }
			const double mean = sx / n;
			double num = 0.0, den = 0.0;
			for (int y = m.ty0 + 3 * B; y < m.ty1 - 3 * B; ++y)
				for (int x = m.tx0 + 3 * B; x < m.tx1 - 3 * B; ++x)
				{
					const double sc = s.at(x, y) - mean;
					num += (yg.at(x, y) - b.clean.at(x, y)) * sc;   // G(S + g)
					den += sc * sc;
				}
			rho = den > 0.0 ? num / den : 0.0;
			// FLAT: [2B, w-2B) x [2B, h-2B) minus the texture rectangle grown by B (and the clip band + 2 B below it).
			const int clipEnd = clip ? static_cast<int>(0.3 * m.g.h / B) * B + 2 * B : 0;
			double kn = 0.0, kd = 0.0;
			for (int y = 2 * B; y < m.g.h - 2 * B; ++y)
				for (int x = 2 * B; x < m.g.w - 2 * B; ++x)
				{
					if (x >= m.tx0 - B && x < m.tx1 + B && y >= m.ty0 - B && y < m.ty1 + B) continue;
					if (y < clipEnd) continue;
					kn += (b.grain.at(x, y) - a.grain.at(x, y)) * gt.at(x, y);
					kd += gt.at(x, y) * gt.at(x, y);
				}
			keep = kd > 0.0 ? kn / kd : 0.0;
		}

		// MUST-2 (opus gate) + owner rulings 2026-11-12: a texture leak into grain is a defect; detail preservation
		// outranks grain keep; the keep band applies to flat / gradient / dark. Limits' arithmetic: refs/116b s5.1.
		TEST_METHOD(GrainSplitKeepsTextureInClean)
		{
			for (int si = 0; si < 2; ++si)
				for (int clip = 0; clip < 2; ++clip)
				{
					const MixedPlanes m = MakeMixed(si, clip != 0);
					for (Spec sp : { Spec::White, Spec::Film })
						for (double rms : { 0.0, 1.0, 3.0 })
						{
							if (rms == 0.0 && sp == Spec::Film) continue;
							double rho = 0.0, keep = 0.0;
							MeasureMixed(m, sp, rms, clip != 0, 1.0, 10, rho, keep);
							char buf[200];
							std::snprintf(buf, sizeof(buf), "mixed%s scale%d %-5s rms %.0f: texture leak rho %.4f, flat keep %.4f", clip ? "-clip" : "", si + 1, SpecName(sp), rms, rho, keep);
							Log(buf);
							const double limit = rms >= 3.0 ? 0.10 : (rms >= 1.0 ? 0.02 : 0.001);
							Require(rho <= limit, std::string("texture leak <= limit: ") + buf);
							if (rms > 0.0 && sp == Spec::White) Require(keep >= 0.95, std::string("flat keep (white) >= 0.95: ") + buf);
							else if (rms > 0.0 && sp == Spec::Film && si == 1) Require(keep >= 0.95, std::string("flat keep (film, 4K law) >= 0.95: ") + buf);
							// film at the 1080p law: REPORT (the v3 law's own limit, refs/116 D4)
						}
				}
		}

		// Hand-made quiet + luma arrays through the table law.
		TEST_METHOD(GrainLevelTableLaw)
		{
			GrainSplit::Params p;
			double level[8]; bool valid[8];
			// (a) n blocks in bin 3 (luma 448..): quiet ramps 1..n; keys / ranks exact.
			for (int n : { 8, 9, 10, 11, 100 })
			{
				std::vector<double> q, l;
				for (int i = 0; i < n; ++i) { q.push_back(1.0 + i); l.push_back(448.0); }
				GrainSplit::GrainLevelTable(q, l, p, level, valid);
				Require(valid[3], "bin 3 has a level at n >= 8");
				const int r = (10 * n + 99) / 100;
				const double expect = GrainSplit::LevelOfKey(GrainSplit::LevelKey(static_cast<double>(r)));
				Require(level[3] == expect, "rank r = ceil(10 n / 100): level = midpoint of the r-th smallest key");
			}
			// (b) 7 blocks: no level; neighbours interpolate.
			{
				std::vector<double> q, l;
				for (int i = 0; i < 20; ++i) { q.push_back(4.0); l.push_back(64.0); }     // bin 0
				for (int i = 0; i < 7; ++i)  { q.push_back(1.0); l.push_back(448.0); }    // bin 3: too few
				for (int i = 0; i < 20; ++i) { q.push_back(16.0); l.push_back(960.0); }   // bin 7
				GrainSplit::GrainLevelTable(q, l, p, level, valid);
				Require(!valid[3] && valid[0] && valid[7], "a bin with 7 blocks has no level");
				double cap = 0.0;
				Require(GrainSplit::GrainLevelCap(level, valid, p, 448.0, cap), "cap exists");
				const double centre0 = 0.5 * 128.0, centre7 = 7.5 * 128.0, t = (448.0 - centre0) / (centre7 - centre0);
				Require(std::fabs(cap - (level[0] + (level[7] - level[0]) * t)) < 1e-9, "interpolated between the valid bin centres");
				Require(GrainSplit::GrainLevelCap(level, valid, p, 10.0, cap) && cap == level[0], "constant below the first valid bin");
				// (e) level for quiet 8.7 within one class
			}
			// (c) no valid bin: no cap.
			{
				std::vector<double> q(5, 3.0), l(5, 300.0);
				GrainSplit::GrainLevelTable(q, l, p, level, valid);
				double cap = 0.0;
				Require(!GrainSplit::GrainLevelCap(level, valid, p, 300.0, cap), "no valid bin -> no cap (N = N_local)");
			}
			// (d) a grain-free bin caps only its own range.
			{
				std::vector<double> q, l;
				for (int i = 0; i < 20; ++i) { q.push_back(0.0); l.push_back(64.0); }
				for (int i = 0; i < 20; ++i) { q.push_back(9.0); l.push_back(448.0); }
				GrainSplit::GrainLevelTable(q, l, p, level, valid);
				Require(level[0] < 0.02 && level[3] > 7.0, "bin 0 level ~ 2^-6, bin 3 level unaffected");
				double cap = 0.0;
				GrainSplit::GrainLevelCap(level, valid, p, 448.0, cap);
				Require(cap == level[3], "at bin 3's centre the cap is bin 3's own level");
			}
			// (e) quantisation: level for quiet 8.7 within one 1/8-octave class.
			{
				std::vector<double> q(20, 8.7), l(20, 64.0);
				GrainSplit::GrainLevelTable(q, l, p, level, valid);
				const double r = std::pow(2.0, 1.0 / 8.0);
				Require(level[0] >= 8.7 / r && level[0] <= 8.7 * r, "level of quiet 8.7 lies in [8.7 / 2^(1/8), 8.7 x 2^(1/8)]");
			}
		}

		// 12-bit input (owner 2026-11-12): the law's limits are in ten-bit-equivalent units scaled by the source depth.
		// A plane x4 at sourceBits 12 must give the ten-bit result x4 (linear law, class keys of 10-bit-equivalent energies).
		TEST_METHOD(GrainSplitTwelveBitInputMatchesTenBitScaled)
		{
			const MixedPlanes m = MakeMixed(0, false);
			const Plane gt = Grain(Spec::White, m.g, 3.0, 7u);
			Plane y10 = m.s, y12 = m.s;
			for (size_t i = 0; i < y10.v.size(); ++i) { y10.v[i] += gt.v[i]; y12.v[i] = 4.0 * y10.v[i]; }
			GrainSplit::Params p10, p12; p12.sourceBits = 12;
			const GrainSplit::Split a = GrainSplit::Compute(y10, m.g.scale, m.g.B, p10), b = GrainSplit::Compute(y12, m.g.scale, m.g.B, p12);
			double worst = 0.0;
			for (size_t i = 0; i < a.clean.v.size(); ++i) worst = (std::max)(worst, std::fabs(4.0 * a.clean.v[i] - b.clean.v[i]));
			char buf[160];
			std::snprintf(buf, sizeof(buf), "12-bit (x4 plane) vs 10-bit: max |4 clean10 - clean12| = %.3e codes", worst);
			Log(buf);
			Require(worst < 1e-6, std::string("12-bit equals 10-bit x4: ") + buf);
			Require(GrainSplit::DepthScale(12) == 4.0 && GrainSplit::DepthScale(10) == 1.0 && GrainSplit::DepthScale(8) == 0.25, "DepthScale = 2^(bits-10)");
		}

		TEST_METHOD(GrainSplitV3HalfLawPieces)
		{
			// V3Half of a 4 x 4 ramp v = x + 4 y:  rows  0 1 2 3 / 4 5 6 7 / 8 9 10 11 / 12 13 14 15.
			// Half (0,0) = (0 + 1 + 4 + 5) / 4 = 2.5; (1,0) = (2 + 3 + 6 + 7) / 4 = 4.5;
			//      (0,1) = (8 + 9 + 12 + 13) / 4 = 10.5; (1,1) = (10 + 11 + 14 + 15) / 4 = 12.5.
			Plane ramp(4, 4);
			for (int y = 0; y < 4; ++y)
				for (int x = 0; x < 4; ++x) ramp.at(x, y) = x + 4 * y;
			const Plane h = GrainSplit::V3Half(ramp);
			Require(h.w == 2 && h.h == 2, "4x4 halves to 2x2");
			Require(h.at(0, 0) == 2.5 && h.at(1, 0) == 4.5 && h.at(0, 1) == 10.5 && h.at(1, 1) == 12.5, "2x2 box means of the ramp");

			// Odd size 3 x 3, v = x + 3 y: ceil(3 / 2) = 2; half (1,0) clamps x = 3 to 2: (2 + 2 + 5 + 5) / 4 = 3.5.
			Plane odd(3, 3);
			for (int y = 0; y < 3; ++y)
				for (int x = 0; x < 3; ++x) odd.at(x, y) = x + 3 * y;
			const Plane ho = GrainSplit::V3Half(odd);
			Require(ho.w == 2 && ho.h == 2, "3x3 halves to 2x2 (ceil)");
			Require(ho.at(1, 0) == 3.5, "clamped odd edge: (2 + 2 + 5 + 5) / 4 = 3.5");
			// (0,0) = (0 + 1 + 3 + 4) / 4 = 2.0; (1,1): rows 2 clamped to 2 both: (8 + 8 + 8 + 8) / 4 = 8.0.
			Require(ho.at(0, 0) == 2.0 && ho.at(1, 1) == 8.0, "odd plane other cells");

			// V3LowAt on h = {2.5, 4.5 / 10.5, 12.5}: full pixel p reads half position (p + 0.5) / 2 - 0.5.
			//  x = 0: -0.25 -> index -1 clamps to 0, weight 1 on h0;  x = 1: 0.25 -> 0.75 h0 + 0.25 h1;
			//  x = 2: 0.75 -> 0.25 h0 + 0.75 h1;  x = 3: 1.25 -> index 1 and 2 (clamped to 1): h1.
			const double eps = 1e-12;
			Require(std::fabs(GrainSplit::V3LowAt(h, 0, 0) - 2.5) < eps, "corner (0,0) clamps to h(0,0) = 2.5");
			Require(std::fabs(GrainSplit::V3LowAt(h, 3, 3) - 12.5) < eps, "corner (3,3) clamps to h(1,1) = 12.5");
			Require(std::fabs(GrainSplit::V3LowAt(h, 3, 0) - 4.5) < eps, "corner (3,0) clamps to h(1,0) = 4.5");
			Require(std::fabs(GrainSplit::V3LowAt(h, 0, 3) - 10.5) < eps, "corner (0,3) clamps to h(0,1) = 10.5");
			// x = 1, y = 0 : 0.75 * 2.5 + 0.25 * 4.5 = 1.875 + 1.125 = 3.0 (y clamps).
			Require(std::fabs(GrainSplit::V3LowAt(h, 1, 0) - 3.0) < eps, "weights 0.75 / 0.25 across: 3.0");
			// x = 2, y = 0 : 0.25 * 2.5 + 0.75 * 4.5 = 0.625 + 3.375 = 4.0.
			Require(std::fabs(GrainSplit::V3LowAt(h, 2, 0) - 4.0) < eps, "weights 0.25 / 0.75 across: 4.0");
			// x = 1, y = 1 : bilinear 0.75 / 0.25 on both axes of a plane that is linear: 2.5 + 2 * 0.25 + 8 * 0.25 = 5.0.
			Require(std::fabs(GrainSplit::V3LowAt(h, 1, 1) - 5.0) < eps, "interior point (1,1) = 0.5625 a + 0.1875 b + 0.1875 c + 0.0625 d = 5.0");
			// y = 2, x = 0 : hy = 0.75: 0.25 * 2.5 + 0.75 * 10.5 = 0.625 + 7.875 = 8.5.
			Require(std::fabs(GrainSplit::V3LowAt(h, 0, 2) - 8.5) < eps, "weights 0.25 / 0.75 down: 8.5");

			// HalfSigma(5) = sqrt(25 - 0.25) / 2 = sqrt(24.75) / 2 = 4.974937 / 2 = 2.487469; 3.5 * 2.487469 = 8.70614 -> ceil 9.
			Require(std::fabs(GrainSplit::V3HalfSigma(5.0) - std::sqrt(24.75) / 2.0) < eps, "V3HalfSigma(5) = sqrt(24.75) / 2");
			Require(GrainSplit::V3HalfRadius(5.0) == static_cast<int>(std::ceil(3.5 * VpUnit::BandFromBase::HalfSigma(5.0))), "V3HalfRadius(5) == ceil(3.5 HalfSigma(5))");
			Require(GrainSplit::V3HalfRadius(5.0) == 9, "V3HalfRadius(5) == 9");
			// sigma 15 (6 x 2.5 at scale 1, the low band): HalfSigma = sqrt(224.75) / 2 = 14.99166 / 2 = 7.49583; x 3.5 = 26.235 -> 27.
			Require(GrainSplit::V3HalfRadius(15.0) == 27, "V3HalfRadius(15) == 27");
			// sigma 2.5: HalfSigma = sqrt(6.25 - 0.25) / 2 = 2.449490 / 2 = 1.224745; x 3.5 = 4.2866 -> 5.
			Require(GrainSplit::V3HalfRadius(2.5) == 5, "V3HalfRadius(2.5) == 5");
			// Weights sum to one over -r..r.
			double sum = 0.0;
			const int r = GrainSplit::V3HalfRadius(5.0);
			for (int k = -r; k <= r; ++k) sum += GrainSplit::V3HalfWeight(k, 5.0);
			Require(std::fabs(sum - 1.0) < 1e-12, "half weights are normalised");
			// A constant plane stays constant through the whole half path.
			Plane flat(40, 30, 123.0);
			const Plane fh = GrainSplit::V3HalfBlur(GrainSplit::V3Half(flat), 5.0);
			Require(std::fabs(GrainSplit::V3LowAt(fh, 17, 11) - 123.0) < 1e-9, "constant plane through half blur and low read");
		}

		TEST_METHOD(BandFromBaseUnitMoveTests)
		{
			// the band sigma table and the one band Gaussian moved into the U2 unit
			// (VpUnit::BandFromBase). Identity: the table equals the law's values and GrainSplit::DefaultParams(), and
			// BandRadius / BandWeight equal the readers' former private rules (texture_restore Radius1: ceil(3 sigma - 1e-9),
			// at least 1; detail_pulse FineRadius: ceil(3 sigma - 1e-9), no minimum) bit for bit at the fine sigma x scale over
			// the FIX's 15185-scale sweep: lines / 2160 for 1..17280 lines, 1/16 steps 1..4, eighths 1..16.
			namespace U = VpUnit::BandFromBase;
			Require(U::kSigmaFine == 1.0 && U::kSigmaBase == 2.5 && U::kSigmaLow == 6.0, "unit sigma table 1 / 2.5 / 6");
			const GrainSplit::Params law = GrainSplit::DefaultParams();
			Require(law.sigmaFine == U::kSigmaFine && law.sigmaBase == U::kSigmaBase && law.sigmaLow == U::kSigmaLow,
				"GrainSplit::DefaultParams sigmas are the unit's table");
			std::vector<double> scales;
			for (int lines = 1; lines <= 17280; ++lines) scales.push_back((std::max)(1.0, lines / 2160.0));
			for (int k = 16; k <= 64; ++k) scales.push_back(k / 16.0);
			for (int k = 8; k <= 128; ++k) scales.push_back(k / 8.0);
			std::vector<double> distinct = scales;
			std::sort(distinct.begin(), distinct.end());
			distinct.erase(std::unique(distinct.begin(), distinct.end()), distinct.end());
			int radiusDiffs = 0, weightDiffs = 0;
			for (double s : distinct)
			{
				const double sigma = U::kSigmaFine * s;
				const int now = U::BandRadius(sigma);
				const int oldTr = U::Radius(sigma, 3.0, true, 1e-9);
				const int oldDp = U::Radius(sigma, 3.0, false, 1e-9);
				if (now != oldTr || now != oldDp) ++radiusDiffs;
				for (int k = -now; k <= now; ++k)
					if (U::BandWeight(k, sigma) != U::Weight(k, sigma, oldTr)) ++weightDiffs;
			}
			char buf[160];
			std::snprintf(buf, sizeof(buf), "unit move: %d distinct scales, radius diffs %d, weight diffs %d",
				static_cast<int>(distinct.size()), radiusDiffs, weightDiffs);
			Log(buf);
			Require(distinct.size() == 15185u, std::string("the FIX sweep has 15185 distinct scales: ") + buf);
			Require(radiusDiffs == 0 && weightDiffs == 0, std::string("bit-identical radius and weights: ") + buf);
			// Spot rows of the FIX-B2-ND03 table (fine radius at 1 / 1.5 / 2 / 2.5 / 4).
			Require(U::BandRadius(1.0) == 3 && U::BandRadius(1.5) == 5 && U::BandRadius(2.0) == 6 && U::BandRadius(2.5) == 8 &&
				U::BandRadius(4.0) == 12, "FIX-B2-ND03 rows 3 / 5 / 6 / 8 / 12");
		}

		// B3 band memo oracle: BandFromHalf (shared half luma + Bill's LowWeight law) equals the consumers' private reference (GrainModel::Low)
		// bit for bit, keeps a constant plane constant and has unit DC gain, at the three consumer sigmas, odd sizes included.
		TEST_METHOD(BandFromHalfMatchesConsumerReferenceAndIsNormalised)
		{
			const double sigmas[3] = { GrainPreserve::kLowSigma, GrainPreserve::kSplitSigma, 9.0 };
			for (double sg : sigmas)
			{
				GrainModel::Image img(67, 45);
				std::mt19937 rng(7);
				for (double& x : img.v) x = static_cast<double>(rng() % 1024);
				const auto halfOf = [](const std::vector<double>& v, int w, int h, int& hw, int& hh)
				{
					hw = static_cast<int>(VpUnit::HalfLuma::HalfDim(w)); hh = static_cast<int>(VpUnit::HalfLuma::HalfDim(h));
					std::vector<double> o(static_cast<size_t>(hw) * hh);
					for (int y = 0; y < hh; ++y)
						for (int x = 0; x < hw; ++x)
						{
							const int x0 = VpUnit::HalfLuma::Tap0(x, w), x1 = VpUnit::HalfLuma::Tap1(x, w), y0 = VpUnit::HalfLuma::Tap0(y, h), y1 = VpUnit::HalfLuma::Tap1(y, h);
							o[static_cast<size_t>(y) * hw + x] = VpUnit::HalfLuma::MeanF(v[static_cast<size_t>(y0) * w + x0], v[static_cast<size_t>(y0) * w + x1], v[static_cast<size_t>(y1) * w + x0], v[static_cast<size_t>(y1) * w + x1]);
						}
					return o;
				};
				int hw = 0, hh = 0;
				const std::vector<double> band = VpUnit::BandFromBase::BandFromHalf(halfOf(img.v, img.w, img.h, hw, hh), hw, hh, sg);
				const GrainModel::Image ref = GrainModel::Low(img, sg);
				Require(hw == ref.w && hh == ref.h && band.size() == ref.v.size(), "band size is the half grid");
				double worst = 0.0;
				for (size_t i = 0; i < band.size(); ++i) worst = (std::max)(worst, std::fabs(band[i] - ref.v[i]));
				Require(worst == 0.0, "BandFromHalf == GrainModel::Low");
				int fw = 0, fh = 0;
				const std::vector<double> flat = VpUnit::BandFromBase::BandFromHalf(halfOf(std::vector<double>(67 * 45, 321.0), 67, 45, fw, fh), fw, fh, sg);
				for (double x : flat) Require(std::fabs(x - 321.0) < 1e-9, "constant plane stays constant");
			}
		}

		// GS-155 (L#3): boundary-bin zero-energy exclusion (q <= 1/12 code^2 in 10-bit-equivalent units) with BTB/WTW
		// preserved and clean midtones untouched. Every sub-case pairs a Rule 3 same-input negative control against the
		// protected GrainLevelTable / LevelBlockExcluded / ApplyLevelCap path.
		TEST_METHOD(Gs155ExcludesZeroEnergyBoundaryBlocksAndPreservesGrainyBtbWtw)
		{
			const GrainSplit::Params p;
			const int top = p.levelBins - 1;
			Require(std::fabs(GrainSplit::kLevelZeroEnergyFloor - 1.0 / 12.0) < 1e-15, "kLevelZeroEnergyFloor == 1/12 code^2");

			// Pre-fix naive NLF table (exact pre-GS-155 law: includes ALL blocks without boundary zero-energy exclusion).
			auto naiveLevelTable = [](const std::vector<double>& quiet, const std::vector<double>& blockLuma,
				const GrainSplit::Params& par, double* outLevel, bool* outValid)
			{
				const double cs = GrainSplit::DepthScale(par.sourceBits), es = cs * cs;
				std::vector<std::vector<int>> keys(static_cast<size_t>(par.levelBins));
				for (size_t i = 0; i < quiet.size(); ++i)
				{
					const int bin = GrainSplit::LevelBin(blockLuma[i] / cs, par);
					keys[static_cast<size_t>(bin)].push_back(GrainSplit::LevelKey(quiet[i] / es));
				}
				for (int j = 0; j < par.levelBins; ++j)
				{
					std::vector<int>& k = keys[static_cast<size_t>(j)];
					const int n = static_cast<int>(k.size());
					outValid[j] = n >= par.levelMinBlocks && n > 0;
					outLevel[j] = 0.0;
					if (!outValid[j]) continue;
					std::sort(k.begin(), k.end());
					const int r = (par.levelPercentile * n + 99) / 100;
					outLevel[j] = GrainSplit::LevelOfKey(k[static_cast<size_t>((std::max)(1, r) - 1)]);
				}
			};

			const double expect4 = GrainSplit::LevelOfKey(GrainSplit::LevelKey(4.0));
			const double nanVal = std::numeric_limits<double>::quiet_NaN();

			// (a) Bin 0: 50% crushed zero-energy black (luma = 0.0, quiet = 0.0 <= 1/12) + 50% grainy BTB (luma = 32.0 < 64, quiet = 4.0).
			{
				Require(GrainSplit::LevelBlockExcluded(0, 0.0, p), "bin 0 q=0 excluded");
				Require(GrainSplit::LevelBlockExcluded(0, GrainSplit::kLevelZeroEnergyFloor, p), "bin 0 q=1/12 excluded");
				Require(!GrainSplit::LevelBlockExcluded(0, GrainSplit::kLevelZeroEnergyFloor + 1e-6, p), "bin 0 q=1/12+1e-6 preserved");
				Require(!GrainSplit::LevelBlockExcluded(0, 4.0, p), "bin 0 grainy BTB q=4 preserved");
				Require(GrainSplit::LevelBlockExcluded(0, nanVal, p), "bin 0 NaN excluded (NaN-safe)");

				std::vector<double> q, l;
				for (int i = 0; i < 20; ++i) { q.push_back(0.0); l.push_back(0.0); }
				for (int i = 0; i < 20; ++i) { q.push_back(4.0); l.push_back(32.0); }

				double naiveLevel[8]{}, level[8]{};
				bool naiveValid[8]{}, valid[8]{};
				naiveLevelTable(q, l, p, naiveLevel, naiveValid);
				GrainSplit::GrainLevelTable(q, l, p, level, valid);

				char buf[200];
				std::snprintf(buf, sizeof buf, "GS-155 (a) bin 0: naive %.4f (valid %d) vs protected %.4f (valid %d)",
					naiveLevel[0], naiveValid[0] ? 1 : 0, level[0], valid[0] ? 1 : 0);
				Log(buf);
				Require(naiveValid[0] && naiveLevel[0] < 0.05, "negative control (a): pre-fix naive bin-0 percentile collapses (< 0.05)");
				Require(valid[0], "GS-155 (a): bin 0 valid from grainy BTB blocks");
				Require(level[0] > 2.5 && level[0] == expect4, "GS-155 (a): bin 0 recovers grainy BTB level (~4.0)");

				// ApplyLevelCap end-to-end check: naive cap crushes BTB N; protected ApplyLevelCap preserves BTB N.
				std::vector<double> nNaive(q.size(), 4.0), nProtected(q.size(), 4.0);
				for (size_t i = 0; i < nNaive.size(); ++i)
				{
					double cap = 0.0;
					if (GrainSplit::GrainLevelCap(naiveLevel, naiveValid, p, l[i], cap)) nNaive[i] = (std::min)(nNaive[i], cap);
				}
				GrainSplit::ApplyLevelCap(nProtected, q, l, p);
				Require(nNaive[20] < 0.05, "negative control (a): naive cap crushes grainy BTB block N (< 0.05)");
				Require(nProtected[20] > 2.5, "GS-155 (a): ApplyLevelCap preserves grainy BTB block N (> 2.5)");

				// ADR-0002 check: exclusion is strictly by energy, NEVER by pixel code value (grainy block at code 0.0 survives).
				std::vector<double> qCode0(20, 4.0), lCode0(20, 0.0);
				GrainSplit::GrainLevelTable(qCode0, lCode0, p, level, valid);
				Require(valid[0] && level[0] == expect4, "GS-155 (a) ADR-0002: grainy block at luma=0.0 is NOT excluded by code value");

				// All-crushed bin 0 + valid bin 1: bin 0 becomes invalid and extrapolates bin 1 instead of collapsing to ~0.
				std::vector<double> qAll, lAll;
				for (int i = 0; i < 20; ++i) { qAll.push_back(0.0); lAll.push_back(0.0); }
				for (int i = 0; i < 20; ++i) { qAll.push_back(4.0); lAll.push_back(192.0); }
				GrainSplit::GrainLevelTable(qAll, lAll, p, level, valid);
				double cap = 0.0;
				Require(!valid[0] && valid[1], "all-crushed bin 0 excluded -> invalid while bin 1 valid");
				Require(GrainSplit::GrainLevelCap(level, valid, p, 32.0, cap) && cap == level[1] && cap > 2.5,
					"all-crushed bin 0 extrapolates bin 1 instead of collapsing to ~0");
			}

			// (b) Top bin (levelBins - 1): 50% clipped white (luma = 1023.0, quiet = 0.0) + 50% grainy WTW (luma = 980.0 > 940, quiet = 4.0).
			{
				Require(GrainSplit::LevelBlockExcluded(top, 0.0, p), "top bin q=0 excluded");
				Require(GrainSplit::LevelBlockExcluded(top, GrainSplit::kLevelZeroEnergyFloor, p), "top bin q=1/12 excluded");
				Require(!GrainSplit::LevelBlockExcluded(top, GrainSplit::kLevelZeroEnergyFloor + 1e-6, p), "top bin q=1/12+1e-6 preserved");
				Require(!GrainSplit::LevelBlockExcluded(top, 4.0, p), "top bin grainy WTW q=4 preserved");
				Require(GrainSplit::LevelBlockExcluded(top, nanVal, p), "top bin NaN excluded (NaN-safe)");

				std::vector<double> q, l;
				for (int i = 0; i < 20; ++i) { q.push_back(0.0); l.push_back(1023.0); }
				for (int i = 0; i < 20; ++i) { q.push_back(4.0); l.push_back(980.0); }

				double naiveLevel[8]{}, level[8]{};
				bool naiveValid[8]{}, valid[8]{};
				naiveLevelTable(q, l, p, naiveLevel, naiveValid);
				GrainSplit::GrainLevelTable(q, l, p, level, valid);

				char buf[200];
				std::snprintf(buf, sizeof buf, "GS-155 (b) bin %d: naive %.4f (valid %d) vs protected %.4f (valid %d)",
					top, naiveLevel[top], naiveValid[top] ? 1 : 0, level[top], valid[top] ? 1 : 0);
				Log(buf);
				Require(naiveValid[top] && naiveLevel[top] < 0.05, "negative control (b): pre-fix naive top-bin percentile collapses (< 0.05)");
				Require(valid[top], "GS-155 (b): top bin valid from grainy WTW blocks");
				Require(level[top] > 2.5 && level[top] == expect4, "GS-155 (b): top bin recovers grainy WTW level (~4.0)");
			}

			// (c) Interior midtone bin (bin 3, luma = 400.0): 50% flat (quiet = 0.0) + 50% texture (quiet = 100.0).
			// Clean midtone protection MUST be preserved: interior bins never exclude zero-energy blocks.
			{
				for (int b = 1; b < top; ++b)
					Require(!GrainSplit::LevelBlockExcluded(b, 0.0, p), "interior bin never excludes zero-energy blocks");

				std::vector<double> q, l;
				for (int i = 0; i < 20; ++i) { q.push_back(0.0); l.push_back(400.0); }
				for (int i = 0; i < 20; ++i) { q.push_back(100.0); l.push_back(400.0); }

				// Same-input negative control for over-broad exclusion (what happens if bin 3 also excluded q <= 1/12).
				std::vector<int> overbroadKeys;
				for (size_t i = 0; i < q.size(); ++i)
					if (q[i] > GrainSplit::kLevelZeroEnergyFloor) overbroadKeys.push_back(GrainSplit::LevelKey(q[i]));
				std::sort(overbroadKeys.begin(), overbroadKeys.end());
				const int overbroadN = static_cast<int>(overbroadKeys.size());
				const int overbroadR = (p.levelPercentile * overbroadN + 99) / 100;
				const double overbroadLevel3 = GrainSplit::LevelOfKey(overbroadKeys[static_cast<size_t>((std::max)(1, overbroadR) - 1)]);
				Require(overbroadLevel3 > 90.0, "negative control (c): over-broad midtone exclusion destroys clean-frame cap (> 90)");

				double level[8]{};
				bool valid[8]{};
				GrainSplit::GrainLevelTable(q, l, p, level, valid);
				char buf[200];
				std::snprintf(buf, sizeof buf, "GS-155 (c) bin 3: over-broad %.4f vs protected %.4f (valid %d)",
					overbroadLevel3, level[3], valid[3] ? 1 : 0);
				Log(buf);
				Require(!GrainSplit::LevelBlockExcluded(3, 0.0, p), "GS-155 (c): LevelBlockExcluded(3, 0.0, p) == false");
				Require(valid[3] && level[3] < 0.05 && level[3] == GrainSplit::LevelOfKey(0),
					"GS-155 (c): interior midtone bin 3 stays at quiet floor (~2^-6), preserving clean-frame protection");
			}

			// (d) Depth scaling (12-bit, sourceBits = 12, DepthScale = 4, es = 16):
			// quiet = 16 * (1/12) = 1.3333 is excluded in boundary bins while quiet = 16 * 1.0 is preserved.
			{
				GrainSplit::Params p12;
				p12.sourceBits = 12;
				const double cs = GrainSplit::DepthScale(p12.sourceBits);
				const double es = cs * cs;
				Require(cs == 4.0 && es == 16.0, "12-bit DepthScale == 4, es == 16");

				const double qFloor12 = es * GrainSplit::kLevelZeroEnergyFloor;   // 16/12 = 1.3333 (> 1/12 in raw 12-bit units!)
				const double qGrain12 = es * 1.0;                                 // 16.0 (10-bit-equivalent q = 1.0)
				const double expect1 = GrainSplit::LevelOfKey(GrainSplit::LevelKey(1.0));

				for (int boundary = 0; boundary < 2; ++boundary)
				{
					const int binIdx = boundary == 0 ? 0 : top;
					const double luma12 = (boundary == 0 ? 32.0 : 980.0) * cs;
					std::vector<double> q12, l12;
					for (int i = 0; i < 20; ++i) { q12.push_back(qFloor12); l12.push_back(luma12); }
					for (int i = 0; i < 20; ++i) { q12.push_back(qGrain12); l12.push_back(luma12); }

					// Same-input negative control: unscaled exclusion checks raw quiet <= 1/12 instead of quiet/es <= 1/12,
					// so qFloor12 = 16/12 leaks into the bin and pulls the 10th percentile down to ~1/12 (< 0.15).
					std::vector<int> unscaledKeys;
					for (size_t i = 0; i < q12.size(); ++i)
					{
						if (q12[i] <= GrainSplit::kLevelZeroEnergyFloor) continue;   // buggy unscaled check
						unscaledKeys.push_back(GrainSplit::LevelKey(q12[i] / es));
					}
					std::sort(unscaledKeys.begin(), unscaledKeys.end());
					const int unscaledN = static_cast<int>(unscaledKeys.size());
					const int unscaledR = (p12.levelPercentile * unscaledN + 99) / 100;
					const double unscaledLevel = GrainSplit::LevelOfKey(unscaledKeys[static_cast<size_t>((std::max)(1, unscaledR) - 1)]);
					Require(unscaledLevel < 0.15, "negative control (d): unscaled floor fails to exclude 16*(1/12) in 12-bit");

					double level12[8]{};
					bool valid12[8]{};
					GrainSplit::GrainLevelTable(q12, l12, p12, level12, valid12);
					char buf[200];
					std::snprintf(buf, sizeof buf, "GS-155 (d) 12-bit bin %d: unscaled %.4f vs protected %.4f (valid %d)",
						binIdx, unscaledLevel, level12[binIdx], valid12[binIdx] ? 1 : 0);
					Log(buf);
					Require(valid12[binIdx], "GS-155 (d): 12-bit boundary bin valid from q = 16 * 1.0 blocks");
					Require(level12[binIdx] > 0.8 && level12[binIdx] == expect1,
						"GS-155 (d): 12-bit boundary bin excludes 16*(1/12) and recovers 10-bit-equivalent level 1.0");
				}
			}
		}

		// Consumer-level equivalence (moved from GrainSplitV3GpuTests per RP-12): P11 region classification from v3 vs v2 split (pure CPU).
		TEST_METHOD(V3P11RegionFlagsAgree)
		{
			enum class RegCls { Flat, Gradient, DarkFlat, Texture, Edges, Grain1, Grain3, Count };
			auto clsName = [](RegCls c) -> const char* {
				switch (c)
				{
				case RegCls::Flat: return "flat";
				case RegCls::Gradient: return "gradient";
				case RegCls::DarkFlat: return "darkflat";
				case RegCls::Texture: return "texture";
				case RegCls::Edges: return "edges";
				case RegCls::Grain1: return "grain1";
				default: return "grain3";
				}
			};
			auto makeClass = [](RegCls c, int w, int h, uint32_t seed) -> Plane {
				constexpr double kPi = 3.14159265358979323846;
				Plane p(w, h);
				std::mt19937 g(seed);
				std::normal_distribution<double> unit(0.0, 1.0);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						double v = 400.0;
						switch (c)
						{
						case RegCls::Flat: v = 400.0; break;
						case RegCls::Gradient: v = 150.0 + 0.45 * x + 0.2 * y; break;
						case RegCls::DarkFlat: v = 70.0 + 0.02 * x; break;
						case RegCls::Texture:
							v = 350.0 + 14.0 * std::sin(2.0 * kPi * x / 5.0) * std::cos(2.0 * kPi * y / 6.5) + 9.0 * std::sin(2.0 * kPi * (x + y) / 9.0);
							break;
						case RegCls::Edges:
						{
							const bool tile = (((x / 40) + (y / 36)) & 1) != 0;
							v = 300.0 + (tile ? 220.0 : 0.0) + 60.0 * std::tanh((x * 0.6 + y * 0.8 - 0.5 * w) / 0.9);
							break;
						}
						case RegCls::Grain1: v = 400.0 + 0.15 * x + 1.0 * unit(g); break;
						case RegCls::Grain3: v = 400.0 + 0.15 * x + 3.0 * unit(g); break;
						default: break;
						}
						p.at(x, y) = std::round((std::min)(1023.0, (std::max)(0.0, v)) * 64.0) / 64.0;
					}
				return p;
			};
			constexpr int kNumFlags = 8;
			static const char* const kFlagName[kNumFlags] = { "banding>=0.5", "ringing>=0.25", "texture>=flatLo", "texture>=flatHi",
				"grain>=0.5", "grain>=2", "edgeContrast>=0.5", "flags word" };
			auto classify = [](const RegionEvidence::DeriveParams& dp, const double* precursors) -> uint32_t {
				double m[RegionEvidence::kMapChannels];
				RegionEvidence::DeriveBlock<double>(dp, precursors, m);
				uint32_t bits = 0;
				bits |= (m[RegionEvidence::kBanding] >= 0.5 ? 1u : 0u) << 0;
				bits |= (m[RegionEvidence::kRinging] >= 0.25 ? 1u : 0u) << 1;
				bits |= (m[RegionEvidence::kTexture] >= dp.flatLo ? 1u : 0u) << 2;
				bits |= (m[RegionEvidence::kTexture] >= dp.flatHi ? 1u : 0u) << 3;
				bits |= (m[RegionEvidence::kGrain] >= 0.5 ? 1u : 0u) << 4;
				bits |= (m[RegionEvidence::kGrain] >= 2.0 ? 1u : 0u) << 5;
				bits |= (m[RegionEvidence::kEdgeContrast] >= 0.5 ? 1u : 0u) << 6;
				const uint32_t word = static_cast<uint32_t>(m[RegionEvidence::kFlags] + 0.5);
				return bits | (word << 8);
			};

			const int w = 512, h = 288;
			const int edges[2] = { 16, 32 };
			for (int bi = 0; bi < 2; ++bi)
			{
				const int B = edges[bi];
				const double scale = B / 16.0;
				RegionEvidence::FrameParams fp;
				fp.blockOverride = B;
				RegionEvidence::Externals ex;
				const RegionEvidence::DeriveParams dp;
				size_t blocks = 0, agree = 0;
				size_t flagDiff[kNumFlags] = {};
				for (int ci = 0; ci < static_cast<int>(RegCls::Count); ++ci)
				{
					const RegCls cls = static_cast<RegCls>(ci);
					const Plane y = makeClass(cls, w, h, 401u + static_cast<uint32_t>(ci));
					const GrainSplit::Split v3 = GrainSplit::Compute(y, scale, B);
					const GrainSplit::Split v2 = GrainSplit::ComputeV2(y, scale, B);
					const RegionEvidence::Precursors p3 = RegionEvidence::Compute(y, &v3, ex, fp);
					const RegionEvidence::Precursors p2 = RegionEvidence::Compute(y, &v2, ex, fp);
					Assert::IsTrue(p3.HaveSplit() && p2.HaveSplit(), L"both splits are present for the region path");
					Assert::AreEqual(p3.grid.Count(), p2.grid.Count(), L"same grid");
					size_t clsBlocks = 0, clsAgree = 0;
					size_t clsDiff[kNumFlags] = {};
					for (int by = 0; by < p3.grid.gh; ++by)
						for (int bx = 0; bx < p3.grid.gw; ++bx)
						{
							const uint32_t c3 = classify(dp, p3.Block(bx, by)), c2 = classify(dp, p2.Block(bx, by));
							++clsBlocks;
							if (c3 == c2) ++clsAgree;
							for (int f = 0; f < kNumFlags - 1; ++f)
								if (((c3 ^ c2) >> f) & 1u) ++clsDiff[f];
							if ((c3 >> 8) != (c2 >> 8)) ++clsDiff[kNumFlags - 1];
						}
					blocks += clsBlocks; agree += clsAgree;
					for (int f = 0; f < kNumFlags; ++f) flagDiff[f] += clsDiff[f];
					std::string line = std::string("  B ") + std::to_string(B) + " class " + clsName(cls) + ": " + std::to_string(clsAgree) + " / " +
						std::to_string(clsBlocks) + " blocks agree; disagreements per flag:";
					for (int f = 0; f < kNumFlags; ++f) line += std::string(" ") + kFlagName[f] + "=" + std::to_string(clsDiff[f]);
					Log(line);
				}
				const double pct = blocks ? 100.0 * static_cast<double>(agree) / static_cast<double>(blocks) : 0.0;
				std::string total = std::string("v3 vs v2 P11 region classes, B ") + std::to_string(B) + ": " + std::to_string(agree) + " / " + std::to_string(blocks) +
					" blocks agree (" + std::to_string(pct) + " %); disagreements per flag:";
				for (int f = 0; f < kNumFlags; ++f) total += std::string(" ") + kFlagName[f] + "=" + std::to_string(flagDiff[f]);
				Log(total);
				Assert::IsTrue(blocks > 0, L"blocks were compared");
				Require(static_cast<double>(agree) >= 0.995 * static_cast<double>(blocks), total);
			}
		}

		// GSP-04: Opt-in anisotropic horizontal scaleX scales horizontal fine/base/low taps independently of vertical scale,
		// while scaleX == 0.0 (default) and scaleX == scale remain bit-identical to isotropic Compute.
		TEST_METHOD(AnisotropicScaleXSeparatesHorizontalAndVerticalBandRadii)
		{
			const int w = 96, h = 64, B = 16;
			const GrainSplit::Params p = GrainSplit::DefaultParams();

			auto maxPlaneDiff = [](const Plane& a, const Plane& b) {
				double m = 0.0;
				for (size_t i = 0; i < a.v.size(); ++i)
					m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
				return m;
			};

			// 1. 2D textured plane: scaleX == 0.0 and scaleX == scale are bit-identical to 5-arg isotropic Compute,
			// and anisotropic Compute preserves exact clean + grain == y and base + d1 + d2 == y identities.
			Plane y2d(w, h);
			for (int yy = 0; yy < h; ++yy)
				for (int xx = 0; xx < w; ++xx)
					y2d.at(xx, yy) = 420.0 + 35.0 * std::sin(0.55 * xx) * std::cos(0.45 * yy) + ((xx >= 48) ? 90.0 : 0.0);

			const GrainSplit::Split isoDefault = GrainSplit::Compute(y2d, 1.0, B, p, false);
			const GrainSplit::Split isoZero = GrainSplit::Compute(y2d, 1.0, B, p, false, 0.0);
			const GrainSplit::Split isoEqual = GrainSplit::Compute(y2d, 1.0, B, p, false, 1.0);
			Require(isoZero.base.v == isoDefault.base.v && isoZero.d1.v == isoDefault.d1.v &&
				isoZero.clean.v == isoDefault.clean.v && isoZero.grain.v == isoDefault.grain.v &&
				isoZero.N == isoDefault.N, "scaleX=0.0 is bit-identical to default isotropic Compute");
			Require(isoEqual.base.v == isoDefault.base.v && isoEqual.d1.v == isoDefault.d1.v &&
				isoEqual.clean.v == isoDefault.clean.v && isoEqual.N == isoDefault.N,
				"scaleX==scale is bit-identical to default isotropic Compute");

			const GrainSplit::Split aniso2d = GrainSplit::Compute(y2d, 1.0, B, p, false, 2.0);
			double maxRecErr = 0.0, maxBandSumErr = 0.0;
			for (size_t i = 0; i < y2d.v.size(); ++i)
			{
				maxRecErr = (std::max)(maxRecErr, std::fabs((aniso2d.clean.v[i] + aniso2d.grain.v[i]) - y2d.v[i]));
				maxBandSumErr = (std::max)(maxBandSumErr, std::fabs((aniso2d.base.v[i] + aniso2d.d1.v[i] + aniso2d.d2.v[i]) - y2d.v[i]));
			}
			Require(maxRecErr <= 1e-11 && maxBandSumErr <= 1e-11, "anisotropic Compute preserves exact reconstruction identities");

			// 2. 1D horizontal-only signal yH(x): vertical blur is identity, so (scale=1.0, scaleX=2.0) bands match isotropic scale=2.0.
			Plane yH(w, h);
			for (int yy = 0; yy < h; ++yy)
				for (int xx = 0; xx < w; ++xx)
					yH.at(xx, yy) = 400.0 + (xx >= 48 ? 160.0 : 0.0) + 24.0 * std::sin(0.75 * xx);
			const GrainSplit::Split hAniso = GrainSplit::Compute(yH, 1.0, B, p, false, 2.0);
			const GrainSplit::Split hIso1 = GrainSplit::Compute(yH, 1.0, B, p, false);
			const GrainSplit::Split hIso2 = GrainSplit::Compute(yH, 2.0, B, p, false);
			Require(maxPlaneDiff(hAniso.base, hIso2.base) < 1e-10 && maxPlaneDiff(hAniso.d1, hIso2.d1) < 1e-10 &&
				maxPlaneDiff(hAniso.d2, hIso2.d2) < 1e-10 && maxPlaneDiff(hAniso.d3, hIso2.d3) < 1e-10,
				"horizontal-only signal: (scale=1.0, scaleX=2.0) bands match isotropic scale=2.0");
			Require(maxPlaneDiff(hAniso.base, hIso1.base) > 20.0 && maxPlaneDiff(hAniso.d1, hIso1.d1) > 20.0,
				"negative control: horizontal-only signal under scaleX=2.0 differs from isotropic scale=1.0 by >20 codes");

			// 3. 1D vertical-only signal yV(y): horizontal blur is identity, so (scale=1.0, scaleX=2.0) bands match isotropic scale=1.0.
			Plane yV(w, h);
			for (int yy = 0; yy < h; ++yy)
				for (int xx = 0; xx < w; ++xx)
					yV.at(xx, yy) = 400.0 + (yy >= 32 ? 160.0 : 0.0) + 24.0 * std::sin(0.75 * yy);
			const GrainSplit::Split vAniso = GrainSplit::Compute(yV, 1.0, B, p, false, 2.0);
			const GrainSplit::Split vIso1 = GrainSplit::Compute(yV, 1.0, B, p, false);
			const GrainSplit::Split vIso2 = GrainSplit::Compute(yV, 2.0, B, p, false);
			Require(maxPlaneDiff(vAniso.base, vIso1.base) < 1e-10 && maxPlaneDiff(vAniso.d1, vIso1.d1) < 1e-10 &&
				maxPlaneDiff(vAniso.d2, vIso1.d2) < 1e-10 && maxPlaneDiff(vAniso.d3, vIso1.d3) < 1e-10,
				"vertical-only signal: (scale=1.0, scaleX=2.0) bands match isotropic scale=1.0");
			Require(maxPlaneDiff(vAniso.base, vIso2.base) > 20.0 && maxPlaneDiff(vAniso.d1, vIso2.d1) > 20.0,
				"negative control: vertical-only signal under (scale=1.0, scaleX=2.0) differs from isotropic scale=2.0 by >20 codes");
		}

		TEST_METHOD(GrainSplitV3FlatAnd4kLawRowsBeatNoSeparationNaiveBaseline)
		{
			const Cls flatCls[] = { Cls::Flat, Cls::Gradient, Cls::DarkFlat };
			for (int si = 0; si < 2; ++si)
				for (Cls c : flatCls)
					for (double rms : { 1.0, 3.0 })
					{
						const Row r = RunRow(c, Spec::White, si, rms);
						Require(r.naive.keep < 0.05 && r.naive.leak > 0.95,
							std::string("flat-class kappa=0 naive baseline keep < 0.05 && leak > 0.95: ") + RowText(r));
						Require(r.v3.keep >= 0.95 && r.v3.leak <= 0.05,
							std::string("flat-class v3 separation beats naive baseline: ") + RowText(r));
					}
			for (Spec sp : { Spec::White, Spec::Film })
				for (double rms : { 1.0, 3.0 })
				{
					const Row t = RunRow(Cls::Texture, sp, 1, rms);
					Require(t.naive.keep < 0.05 && t.naive.leak > 0.95,
						std::string("4K-law texture kappa=0 naive baseline keep < 0.05 && leak > 0.95: ") + RowText(t));
					Require(t.v3.keep >= 0.90,
						std::string("4K-law texture v3 separation beats naive baseline: ") + RowText(t));
				}
			for (double rms : { 1.0, 3.0 })
			{
				const Row f = RunRow(Cls::Flat, Spec::Film, 1, rms);
				Require(f.naive.keep < 0.05 && f.naive.leak > 0.95,
					std::string("4K-law film flat kappa=0 naive baseline keep < 0.05 && leak > 0.95: ") + RowText(f));
				Require(f.v3.keep >= 0.95,
					std::string("4K-law film flat v3 separation beats naive baseline: ") + RowText(f));
			}
		}

		TEST_METHOD(BandFromBaseGlslAndGlslFromTapsEmitExactGaussWeightsAcrossSigmas)
		{
			auto frozenRadius = [](double sigma) {
				return (std::max)(1, static_cast<int>(std::ceil(3.0 * sigma)));
			};
			auto frozenWeight = [&](int k, double sigma) {
				const int r = frozenRadius(sigma);
				double sum = 0.0;
				for (int i = -r; i <= r; ++i)
					sum += std::exp(-0.5 * i * i / (sigma * sigma));
				return std::exp(-0.5 * k * k / (sigma * sigma)) / sum;
			};
			for (double base : { 1.0, 2.5, 6.0 })
				for (double scale : { 1.0, 1.5, 2.0, 2.5 })
				{
					const double s = base * scale;
					VpUnit::BandFromBase::Params p;
					p.sigmaRel = s;
					p.activeHeight = 1.0;
					p.factor = 3.0;
					p.minOne = true;
					p.eps = 0.0;

					const std::vector<double> taps = VpUnit::BandFromBase::Taps<double>(s, 3.0, true, 0.0);
					const std::string glslFromParams = VpUnit::BandFromBase::Glsl(p);
					const std::string glslFromTaps = VpUnit::BandFromBase::GlslFromTaps(taps);
					Require(glslFromParams == glslFromTaps, "BandFromBase::Glsl(Params) == GlslFromTaps(Taps)");

					const int r = VpUnit::BandFromBase::Radius(p);
					Require(r == frozenRadius(s) && taps.size() == static_cast<size_t>(2 * r + 1), "radius and tap count match");
					for (int k = -r; k <= r; ++k)
					{
						const double fw = frozenWeight(k, s);
						Require(std::memcmp(&fw, &taps[static_cast<size_t>(k + r)], sizeof(double)) == 0, "tap bit-identical to Frozen::GaussWeight");
					}
					const std::string expectedTab = VpvGpu::ConstArray("vpu_band_from_base_tab", 2 * r + 1,
						[&](int i) { return frozenWeight(i - r, s); });
					Require(glslFromParams.find(expectedTab) != std::string::npos, "vpu_band_from_base_tab matches Frozen::GaussWeight literals");

					VpUnit::BandFromBase::Params pPerturbed = p;
					pPerturbed.sigmaRel = s * 1.05;
					Require(VpUnit::BandFromBase::Glsl(pPerturbed) != glslFromParams, "perturbed sigma emits distinct GLSL weight table");
				}
		}
	};
}
