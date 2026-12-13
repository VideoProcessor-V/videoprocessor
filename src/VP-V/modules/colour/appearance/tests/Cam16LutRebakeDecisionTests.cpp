// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P6-CAM16 (SCO-C-1) red contract, part 2: the cache's re-bake decision on a slewing room
// (pinned API: Cam16LutCache::RebakeDecision Cam16LutCache::Decide(const Key& baked, const Key& next, bool atCut,
// int outputBits), returning Rebake or Keep). The old cache has no such decision: it re-bakes on every key change,
// so this file does not build against it (red phase: excluded, see the commit message).
//
// The quarter-code bound is derived HERE from the CPU CAM16 reference (Cam16::Forward / Cam16::Inverse), never taken
// from the production predictor. The reference LUT is the 33^3 grid the bake computes (ap_eval_core: encoded input ->
// relative linear -> XYZ -> forward on the reference side -> M x hunt scale -> inverse on the screen side -> gamut
// bisection -> encoded output), evaluated in double precision from the shader's own parameter list. One quarter of one
// output code at depth b is 1 / (4 x 2^b) of full scale (10 bits: 1/4096), derived from b, never a fixed 10.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/colour/appearance/AppearanceStage.h>
#include <VP-V/modules/colour/appearance/Cam16.h>
#include <VP-V/modules/colour/appearance/Cam16LutCache.h>
#include <VP-V/modules/colour/appearance/Cam16Uniforms.h>
#include <VP-V/modules/colour/appearance/RoomLight.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace P6Cam16RebakeDecisionTestsNs
{
	namespace
	{
		using ParameterList = AppearanceStage::ParameterList;

		std::wstring Wide(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		// One quarter of one output code at `bits` (spec: 10 bits -> 1/4096 of full scale).
		double QuarterCode(int bits)
		{
			return 0.25 / std::ldexp(1.0, bits);
		}

		bool IsPerPixelIndex(size_t idx)
		{
			return idx == 20 || idx == 21 || idx == 22 || idx == 28;
		}

		bool IsScreenSideIndex(size_t idx)
		{
			return idx >= 10 && idx <= 19;
		}

		double Get(const ParameterList& p, const std::string& name)
		{
			for (const auto& e : p)
				if (e.first && name == e.first)
					return e.second;
			Assert::Fail((L"parameter missing from the shader list: " + Wide(name)).c_str());
			return 0.0;
		}

		uint32_t FloatBits(double v)
		{
			const float f = static_cast<float>(v);
			uint32_t u = 0;
			std::memcpy(&u, &f, sizeof(u));
			return u;
		}

		// True when any BAKED uniform (all but 20, 21, 22, 28) differs as the float the shader receives.
		bool BakedDiffers(const ParameterList& a, const ParameterList& b)
		{
			Assert::AreEqual(a.size(), b.size());
			for (size_t i = 0; i < a.size(); ++i)
				if (!IsPerPixelIndex(i) && FloatBits(a[i].second) != FloatBits(b[i].second))
					return true;
			return false;
		}

		double OneFloatUlpUp(double v)
		{
			const float f = static_cast<float>(v);
			return static_cast<double>(std::nextafterf(f, f >= 0.0f ? f + 1.0f : f - 1.0f));
		}

		Cam16LutCache::Key KeyOf(const ParameterList& p, uint64_t epoch = 1u)
		{
			const Cam16LutCache::Key k = Cam16LutCache::KeyFromParameters(p, epoch);
			Assert::IsTrue(k.valid, L"a complete shader list must give a valid key");
			return k;
		}

		bool IsKeep(Cam16LutCache::RebakeDecision d)
		{
			return d == Cam16LutCache::RebakeDecision::Keep;
		}

		bool IsRebake(Cam16LutCache::RebakeDecision d)
		{
			return d == Cam16LutCache::RebakeDecision::Rebake;
		}

		// ---- CPU CAM16 reference of the baked LUT ----

		// One side of the model rebuilt from the shader's uniforms: c x z enters only as a product (c = cz, z = 1) and n
		// only through t = (1.64 - 0.29^n)^0.73, so n = ln(1.64 - t^(1/0.73)) / ln(0.29).
		Cam16::Prepared SideFromParameters(const ParameterList& p, const std::string& prefix)
		{
			Cam16::Prepared q;
			q.dc = { { Get(p, prefix + "dc_r"), Get(p, prefix + "dc_g"), Get(p, prefix + "dc_b") } };
			q.fl = Get(p, prefix + "fl");
			q.nbb = Get(p, prefix + "nbb");
			q.aw = Get(p, prefix + "aw");
			q.c = Get(p, prefix + "cz");
			q.z = 1.0;
			q.nc = Get(p, prefix + "nc");
			const double t = Get(p, prefix + "t");
			q.n = std::log(1.64 - std::pow(t, 1.0 / 0.73)) / std::log(0.29);
			return q;
		}

		// The screen side exactly as the shader receives it: FL^0.25 (flq) and the t factor are their own uniforms there,
		// so each has its own sensitivity (a per-uniform Lipschitz bound must see them apart).
		struct ScreenSide
		{
			double dc[3] = {};
			double fl = 1.0;
			double nbb = 1.0;
			double aw = 1.0;
			double cz = 1.0;
			double nc = 1.0;
			double t = 1.0;
			double flq = 1.0;
		};

		ScreenSide ScreenFromParameters(const ParameterList& p)
		{
			ScreenSide s;
			s.dc[0] = Get(p, "aps_dc_r");
			s.dc[1] = Get(p, "aps_dc_g");
			s.dc[2] = Get(p, "aps_dc_b");
			s.fl = Get(p, "aps_fl");
			s.nbb = Get(p, "aps_nbb");
			s.aw = Get(p, "aps_aw");
			s.cz = Get(p, "aps_cz");
			s.nc = Get(p, "aps_nc");
			s.t = Get(p, "aps_t");
			s.flq = Get(p, "aps_flq");
			return s;
		}

		// Cam16::Inverse (CIE 2016 inverse, Li et al. 2017) step for step, with flq and t taken as given rather than
		// recomputed from FL and n. Checked against Cam16::Inverse in P6Cam16_DecideKeepsAOneUlpSurroundSlew.
		Cam16::Vec3 InverseWithShaderUniforms(const ScreenSide& s, double J, double M, double hDeg)
		{
			const double C = M / (std::max)(s.flq, 1e-12);
			const double jr = (std::max)(J, 0.0) / 100.0;
			const double k = std::sqrt(jr) * s.t;
			const double t = (k > 1e-12 && C > 0.0) ? std::pow(C / k, 1.0 / 0.9) : 0.0;
			const double hr = hDeg * Cam16::kPi / 180.0;
			const double et = Cam16::Eccentricity(hr);
			const double aa = s.aw * std::pow(jr, 1.0 / (std::max)(s.cz, 1e-12));
			const double p1 = (t > 1e-12) ? (50000.0 / 13.0 * s.nc * s.nbb * et) / t : 0.0;
			const double p2 = aa / (std::max)(s.nbb, 1e-12) + 0.305;
			const double p3 = 21.0 / 20.0;
			const double sn = std::sin(hr);
			const double cs = std::cos(hr);
			const double qnan = std::numeric_limits<double>::quiet_NaN();
			double a = 0.0;
			double b = 0.0;
			if (t > 1e-12)
			{
				if (std::fabs(sn) >= std::fabs(cs))
				{
					const double p4 = p1 / sn;
					const double den = p4 + (2.0 + p3) * (220.0 / 1403.0) * (cs / sn) - 27.0 / 1403.0 + p3 * (6300.0 / 1403.0);
					if ((sn >= 0.0 ? den : -den) <= 1e-9)
						return { { qnan, qnan, qnan } };
					b = p2 * (2.0 + p3) * (460.0 / 1403.0) / den;
					a = b * (cs / sn);
				}
				else
				{
					const double p5 = p1 / cs;
					const double den = p5 + (2.0 + p3) * (220.0 / 1403.0) - (27.0 / 1403.0 - p3 * (6300.0 / 1403.0)) * (sn / cs);
					if ((cs >= 0.0 ? den : -den) <= 1e-9)
						return { { qnan, qnan, qnan } };
					a = p2 * (2.0 + p3) * (460.0 / 1403.0) / den;
					b = a * (sn / cs);
				}
			}
			const double ra = (460.0 * p2 + 451.0 * a + 288.0 * b) / 1403.0;
			const double ga = (460.0 * p2 - 891.0 * a - 261.0 * b) / 1403.0;
			const double ba = (460.0 * p2 - 220.0 * a - 6300.0 * b) / 1403.0;
			const Cam16::Vec3 rgb = { { Cam16::Uncompress(s.fl, ra) / (std::max)(s.dc[0], 1e-12),
				Cam16::Uncompress(s.fl, ga) / (std::max)(s.dc[1], 1e-12),
				Cam16::Uncompress(s.fl, ba) / (std::max)(s.dc[2], 1e-12) } };
			return Cam16::M16ToXyz(rgb);
		}

		// Everything of the bake that does not depend on the slewed set (aps_* and apx_hunt_scale):
		// the unscaled forward appearance of every grid point across power-law, BT.1886, sRGB, and ST.2084 PQ.
		struct ForwardGrid
		{
			int n = 0;
			double pq = 0.0;
			double refNits = 100.0;
			double gamma = 2.4;
			double trcKind = 0.0;
			double trcParam = 0.0;
			double toXyz[9] = {};
			double fromXyz[9] = {};
			Cam16::Prepared ref{};
			std::vector<Cam16::Appearance> jmh;
			std::vector<double> signature;   // the non-slewed baked uniforms this grid was built from
		};

		double GridToRel(const ForwardGrid& g, double v)
		{
			if (g.pq > 0.5)
				return DvMath::NitsFromPq(v) / (std::max)(g.refNits, 1e-6);
			if (g.trcKind > 0.5)
			{
				const double a = std::fabs(v);
				double r;
				if (g.trcKind < 1.5)
				{
					const double b = (std::max)(g.trcParam, 0.0);
					const double k = std::pow(b, 2.4);
					r = (std::pow(a + b, 2.4) - k) / (std::max)(std::pow(1.0 + b, 2.4) - k, 1e-6);
				}
				else
					r = a <= 0.04045 ? a * (1.0 / 12.92) : std::pow((a + 0.055) * (1.0 / 1.055), 2.4);
				return v < 0.0 ? -r : r;
			}
			return std::pow((std::max)(v, 0.0), (std::max)(g.gamma, 1e-6));
		}

		double GridFromRel(const ForwardGrid& g, double r)
		{
			r = (std::max)(r, 0.0);
			if (g.pq > 0.5)
				return DvMath::PqFromNits(r * (std::max)(g.refNits, 1e-6));
			if (g.trcKind > 0.5)
			{
				const double a = std::fabs(r);
				if (g.trcKind < 1.5)
				{
					const double b = (std::max)(g.trcParam, 0.0);
					const double k = std::pow(b, 2.4);
					return std::pow(a * (std::pow(1.0 + b, 2.4) - k) + k, 1.0 / 2.4) - b;
				}
				return a <= 0.0031308 ? a * 12.92 : 1.055 * std::pow(a, 1.0 / 2.4) - 0.055;
			}
			return std::pow(r, 1.0 / (std::max)(g.gamma, 1e-6));
		}

		std::vector<double> NonScreenSignature(const ParameterList& p)
		{
			std::vector<double> sig;
			for (size_t i = 0; i < p.size(); ++i)
				if (!IsPerPixelIndex(i) && !IsScreenSideIndex(i) && i != 47)
					sig.push_back(static_cast<double>(static_cast<float>(p[i].second)));
			return sig;
		}

		ForwardGrid BuildForward(const ParameterList& p)
		{
			Assert::AreEqual(size_t{ 33 }, static_cast<size_t>(Cam16LutCache::kLutSize), L"the spec's grid is 33^3");
			ForwardGrid g;
			g.n = Cam16LutCache::kLutSize;
			g.pq = static_cast<double>(static_cast<float>(Get(p, "apx_pq")));
			g.refNits = static_cast<double>(static_cast<float>(Get(p, "apx_ref_nits")));
			g.gamma = static_cast<double>(static_cast<float>(Get(p, "apx_gamma")));
			g.trcKind = static_cast<double>(static_cast<float>(Get(p, "apx_trc_kind")));
			g.trcParam = static_cast<double>(static_cast<float>(Get(p, "apx_trc_param")));
			g.signature = NonScreenSignature(p);
			static const char* const kM[9] = { "apm_00", "apm_01", "apm_02", "apm_10", "apm_11", "apm_12", "apm_20", "apm_21", "apm_22" };
			static const char* const kN[9] = { "apn_00", "apn_01", "apn_02", "apn_10", "apn_11", "apn_12", "apn_20", "apn_21", "apn_22" };
			for (int i = 0; i < 9; ++i)
			{
				g.toXyz[i] = static_cast<double>(static_cast<float>(Get(p, kM[i])));
				g.fromXyz[i] = static_cast<double>(static_cast<float>(Get(p, kN[i])));
			}
			g.ref = SideFromParameters(p, "apr_");
			const double last = static_cast<double>(g.n - 1);
			g.jmh.resize(static_cast<size_t>(g.n) * g.n * g.n);
			size_t at = 0;
			for (int b = 0; b < g.n; ++b)
				for (int gr = 0; gr < g.n; ++gr)
					for (int r = 0; r < g.n; ++r)
					{
						const double lin[3] = { GridToRel(g, r / last) * 100.0, GridToRel(g, gr / last) * 100.0,
							GridToRel(g, b / last) * 100.0 };
						const Cam16::Vec3 xyz = { { g.toXyz[0] * lin[0] + g.toXyz[1] * lin[1] + g.toXyz[2] * lin[2],
							g.toXyz[3] * lin[0] + g.toXyz[4] * lin[1] + g.toXyz[5] * lin[2],
							g.toXyz[6] * lin[0] + g.toXyz[7] * lin[1] + g.toXyz[8] * lin[2] } };
						g.jmh[at++] = Cam16::Forward(g.ref, xyz);
					}
			return g;
		}

		// The encoded RGB output of every grid point (3 values per point), the screen side and hunt scale taken from `p`.
		// Optional `inGamutOut` records `!outOfRange(lin)` (pre-bisection) per knot matching kBakePass2Body.
		std::vector<double> EvalLut(const ForwardGrid& g, const ParameterList& p, std::vector<uint8_t>* inGamutOut = nullptr)
		{
			Assert::IsTrue(NonScreenSignature(p) == g.signature, L"forward grid reused for a different reference side");
			const ScreenSide scr = ScreenFromParameters(p);
			const double hunt = static_cast<double>(static_cast<float>(Get(p, "apx_hunt_scale")));
			const double upper = g.pq > 0.5 ? 10000.0 / (std::max)(g.refNits, 1e-6) : 1.0;
			auto outOfRange = [upper](const Cam16::Vec3& c) {
				return !(c[0] >= -1e-4 && c[0] <= upper + 1e-4 && c[1] >= -1e-4 && c[1] <= upper + 1e-4 &&
					c[2] >= -1e-4 && c[2] <= upper + 1e-4);
			};
			auto oorExcess = [upper](const Cam16::Vec3& c) {
				const double hiCh = (std::max)(c[0], (std::max)(c[1], c[2])) - upper;
				const double loCh = -(std::min)(c[0], (std::min)(c[1], c[2]));
				return (std::max)(0.0, (std::max)(hiCh, loCh));
			};
			if (inGamutOut)
				inGamutOut->assign(g.jmh.size(), 0u);
			std::vector<double> out(g.jmh.size() * 3u);
			for (size_t i = 0; i < g.jmh.size(); ++i)
			{
				const Cam16::Appearance& a = g.jmh[i];
				const double scaledM = a.M * hunt;
				auto inverseLinear = [&](double m) {
					const Cam16::Vec3 x = InverseWithShaderUniforms(scr, a.J, m, a.h);
					const double* f = g.fromXyz;
					return Cam16::Vec3{ { (f[0] * x[0] + f[1] * x[1] + f[2] * x[2]) * 0.01,
						(f[3] * x[0] + f[4] * x[1] + f[5] * x[2]) * 0.01,
						(f[6] * x[0] + f[7] * x[1] + f[8] * x[2]) * 0.01 } };
				};
				Cam16::Vec3 lin = inverseLinear(scaledM);
				const bool oor = outOfRange(lin);
				if (inGamutOut)
					(*inGamutOut)[i] = oor ? 0u : 1u;
				if (oor)
				{
					// The bake's gamut step: 6 bisections on M, else the display's own per-channel clip.
					double lo = 0.0;
					double hi = scaledM;
					bool foundInRange = !outOfRange(inverseLinear(0.0));
					for (int k = 0; k < 6; ++k)
					{
						const double mid = 0.5 * (lo + hi);
						if (outOfRange(inverseLinear(mid)))
							hi = mid;
						else
						{
							lo = mid;
							foundInRange = true;
						}
					}
					const Cam16::Vec3 bisected = inverseLinear(lo);
					const bool origFinite = std::isfinite(lin[0]) && std::fabs(lin[0]) <= 1e30 &&
						std::isfinite(lin[1]) && std::fabs(lin[1]) <= 1e30 &&
						std::isfinite(lin[2]) && std::fabs(lin[2]) <= 1e30;
					const bool bisFinite = std::isfinite(bisected[0]) && std::fabs(bisected[0]) <= 1e30 &&
						std::isfinite(bisected[1]) && std::fabs(bisected[1]) <= 1e30 &&
						std::isfinite(bisected[2]) && std::fabs(bisected[2]) <= 1e30;
					if (foundInRange && bisFinite)
						lin = bisected;
					else if (origFinite && bisFinite)
					{
						const double e0 = oorExcess(bisected);
						const double e1 = oorExcess(lin);
						const double alpha = (std::min)(1.0, (std::max)(0.0, (e0 - 1e-4) / (std::max)(e1 - 1e-4, 1e-12)));
						for (int c = 0; c < 3; ++c)
						{
							const double blended = bisected[c] + (lin[c] - bisected[c]) * alpha;
							lin[c] = (std::min)(upper, (std::max)(0.0, blended));
						}
					}
					else
					{
						const Cam16::Vec3 src = origFinite ? lin : (bisFinite ? bisected : Cam16::Vec3{ { 0.0, 0.0, 0.0 } });
						for (int c = 0; c < 3; ++c)
							lin[c] = (std::min)(upper, (std::max)(0.0, src[c]));
					}
				}
				for (int c = 0; c < 3; ++c)
				{
					const double enc = GridFromRel(g, lin[c]);
					if (!std::isfinite(enc))
						Assert::Fail((L"CPU reference LUT not finite at grid point " + std::to_wstring(i)).c_str());
					out[i * 3u + static_cast<size_t>(c)] = enc;
				}
			}
			return out;
		}

		double MaxDiff(const std::vector<double>& a, const std::vector<double>& b)
		{
			Assert::AreEqual(a.size(), b.size());
			double m = 0.0;
			for (size_t i = 0; i < a.size(); ++i)
				m = (std::max)(m, std::fabs(a[i] - b[i]));
			return m;
		}

		// Marks knots that belong to at least one certified 32^3 LUT cell (exact kBakePass2Body / FillBakedProbes rule:
		// all 8 corners in-gamut AND all 10 tetrahedral interior probes in-gamut with tetrahedral error <= 0.20 / 1023.0).
		// Uncertified knots (OOR 6-step bisection cliffs or r -> 0+ cusps) bypass AP_LUT3D at runtime and evaluate live analytic uniforms.
		std::vector<uint8_t> CertifiedKnots(const ForwardGrid& g, const ParameterList& p,
			const std::vector<double>& lut, const std::vector<uint8_t>& inGamut)
		{
			const int N = g.n, C = N - 1;
			const double invSteps = 1.0 / static_cast<double>(C);
			const ScreenSide scr = ScreenFromParameters(p);
			const double hunt = static_cast<double>(static_cast<float>(Get(p, "apx_hunt_scale")));
			const double upper = g.pq > 0.5 ? 10000.0 / (std::max)(g.refNits, 1e-6) : 1.0;
			auto knotIdx = [N](int r, int gr, int b) -> size_t {
				return (static_cast<size_t>(b) * static_cast<size_t>(N) + static_cast<size_t>(gr)) * static_cast<size_t>(N) + static_cast<size_t>(r);
			};
			auto tetraInterp = [](const double corners[2][2][2][3], double dr, double dg, double db, double out[3]) {
				const double* c000 = corners[0][0][0];
				const double* c111 = corners[1][1][1];
				if (dr >= dg)
				{
					if (dg >= db)
					{
						const double* a = corners[1][0][0]; const double* b = corners[1][1][0];
						for (int i = 0; i < 3; ++i) out[i] = c000[i] + (a[i] - c000[i]) * dr + (b[i] - a[i]) * dg + (c111[i] - b[i]) * db;
					}
					else if (dr >= db)
					{
						const double* a = corners[1][0][0]; const double* b = corners[1][0][1];
						for (int i = 0; i < 3; ++i) out[i] = c000[i] + (a[i] - c000[i]) * dr + (c111[i] - b[i]) * dg + (b[i] - a[i]) * db;
					}
					else
					{
						const double* a = corners[0][0][1]; const double* b = corners[1][0][1];
						for (int i = 0; i < 3; ++i) out[i] = c000[i] + (b[i] - a[i]) * dr + (c111[i] - b[i]) * dg + (a[i] - c000[i]) * db;
					}
				}
				else
				{
					if (db >= dg)
					{
						const double* a = corners[0][0][1]; const double* b = corners[0][1][1];
						for (int i = 0; i < 3; ++i) out[i] = c000[i] + (c111[i] - b[i]) * dr + (b[i] - a[i]) * dg + (a[i] - c000[i]) * db;
					}
					else if (db >= dr)
					{
						const double* a = corners[0][1][0]; const double* b = corners[0][1][1];
						for (int i = 0; i < 3; ++i) out[i] = c000[i] + (c111[i] - b[i]) * dr + (a[i] - c000[i]) * dg + (b[i] - a[i]) * db;
					}
					else
					{
						const double* a = corners[0][1][0]; const double* b = corners[1][1][0];
						for (int i = 0; i < 3; ++i) out[i] = c000[i] + (b[i] - a[i]) * dr + (a[i] - c000[i]) * dg + (c111[i] - b[i]) * db;
					}
				}
			};
			static constexpr double kCertProbes[25][3] = {
				{ 0.5, 0.5, 0.5 },
				{ 0.75, 0.25, 0.25 }, { 0.25, 0.75, 0.25 }, { 0.25, 0.25, 0.75 },
				{ 0.75, 0.75, 0.25 }, { 0.75, 0.25, 0.75 }, { 0.25, 0.75, 0.75 },
				{ 0.5, 0.0, 0.0 }, { 0.5, 1.0, 0.0 }, { 0.5, 0.0, 1.0 }, { 0.5, 1.0, 1.0 },
				{ 0.0, 0.5, 0.0 }, { 1.0, 0.5, 0.0 }, { 0.0, 0.5, 1.0 }, { 1.0, 0.5, 1.0 },
				{ 0.0, 0.0, 0.5 }, { 1.0, 0.0, 0.5 }, { 0.0, 1.0, 0.5 }, { 1.0, 1.0, 0.5 },
				{ 0.5, 0.5, 0.0 }, { 0.5, 0.5, 1.0 }, { 0.5, 0.0, 0.5 }, { 0.5, 1.0, 0.5 },
				{ 0.0, 0.5, 0.5 }, { 1.0, 0.5, 0.5 }
			};
			constexpr double kCertTol = 0.20 / 1023.0;
			std::vector<uint8_t> cert(inGamut.size(), 0u);
			for (int cb = 0; cb < C; ++cb)
				for (int cg = 0; cg < C; ++cg)
					for (int cr = 0; cr < C; ++cr)
					{
						double corners[2][2][2][3];
						bool ok = true;
						for (int dz = 0; dz <= 1 && ok; ++dz)
							for (int dy = 0; dy <= 1 && ok; ++dy)
								for (int dx = 0; dx <= 1 && ok; ++dx)
								{
									const size_t ki = knotIdx(cr + dx, cg + dy, cb + dz);
									if (!inGamut[ki]) { ok = false; break; }
									corners[dx][dy][dz][0] = lut[ki * 3u + 0u];
									corners[dx][dy][dz][1] = lut[ki * 3u + 1u];
									corners[dx][dy][dz][2] = lut[ki * 3u + 2u];
								}
						if (!ok) continue;
						for (int pr = 0; pr < 25 && ok; ++pr)
						{
							const double f0 = kCertProbes[pr][0], f1 = kCertProbes[pr][1], f2 = kCertProbes[pr][2];
							const double linIn[3] = {
								GridToRel(g, (cr + f0) * invSteps) * 100.0,
								GridToRel(g, (cg + f1) * invSteps) * 100.0,
								GridToRel(g, (cb + f2) * invSteps) * 100.0
							};
							const Cam16::Vec3 xyz = { {
								g.toXyz[0] * linIn[0] + g.toXyz[1] * linIn[1] + g.toXyz[2] * linIn[2],
								g.toXyz[3] * linIn[0] + g.toXyz[4] * linIn[1] + g.toXyz[5] * linIn[2],
								g.toXyz[6] * linIn[0] + g.toXyz[7] * linIn[1] + g.toXyz[8] * linIn[2]
							} };
							Cam16::Appearance ap = Cam16::Forward(g.ref, xyz);
							ap.M *= hunt;
							const Cam16::Vec3 x = InverseWithShaderUniforms(scr, ap.J, ap.M, ap.h);
							const double linOut[3] = {
								(g.fromXyz[0] * x[0] + g.fromXyz[1] * x[1] + g.fromXyz[2] * x[2]) * 0.01,
								(g.fromXyz[3] * x[0] + g.fromXyz[4] * x[1] + g.fromXyz[5] * x[2]) * 0.01,
								(g.fromXyz[6] * x[0] + g.fromXyz[7] * x[1] + g.fromXyz[8] * x[2]) * 0.01
							};
							if (!(linOut[0] >= -1e-4 && linOut[0] <= upper + 1e-4 &&
								linOut[1] >= -1e-4 && linOut[1] <= upper + 1e-4 &&
								linOut[2] >= -1e-4 && linOut[2] <= upper + 1e-4))
							{
								ok = false;
								break;
							}
							double approx[3];
							tetraInterp(corners, f0, f1, f2, approx);
							for (int ch = 0; ch < 3; ++ch)
							{
								const double truth = GridFromRel(g, linOut[ch]);
								if (!std::isfinite(truth) || std::fabs(truth - approx[ch]) > kCertTol)
								{
									ok = false;
									break;
								}
							}
						}
						if (ok)
							for (int dz = 0; dz <= 1; ++dz)
								for (int dy = 0; dy <= 1; ++dy)
									for (int dx = 0; dx <= 1; ++dx)
										cert[knotIdx(cr + dx, cg + dy, cb + dz)] = 1u;
					}
			return cert;
		}

		double MaxDiffCertified(const std::vector<double>& a, const std::vector<double>& b, const std::vector<uint8_t>& cert)
		{
			Assert::AreEqual(a.size(), b.size());
			Assert::AreEqual(cert.size() * 3u, a.size());
			double m = 0.0;
			size_t count = 0;
			for (size_t i = 0; i < cert.size(); ++i)
			{
				if (!cert[i]) continue;
				++count;
				for (size_t c = 0; c < 3u; ++c)
					m = (std::max)(m, std::fabs(a[i * 3u + c] - b[i * 3u + c]));
			}
			// Non-vacuity floor: certified knot volume must cover at least twice the 177-point BakedProbes lattice
			// (2 * BakedProbes::kCount = 354 knots, strictly exceeding the prior 256-knot floor while derived from contract constants).
			Assert::IsTrue(count >= 2u * Cam16LutCache::BakedProbes::kCount,
				L"precondition: certified LUT domain must cover at least 2 * BakedProbes::kCount knots");
			return m;
		}

		// ---- scenarios ----

		// SDR source, power-law 2.4 output, BT.709, room on the sensor (anchors 8 / 20 lux), reflect 0.01 nit/lux.
		AppearanceStage::Inputs SensorRoomInputs(double lux)
		{
			AppearanceStage::Inputs in;
			in.on = true;
			in.sourceSdr = true;
			in.screenWhiteNits = 48.0;
			in.outputGamma = 2.4;
			in.room.room = RoomLight::Room::Auto;
			in.room.reflectNitsPerLux = 0.01;
			in.room.maxBlackNits = 1.0;
			in.recordAvailable = true;
			in.record.valid = true;
			in.record.smoothedLux = lux;
			return in;
		}

		AppearanceStage::Decision DecideFresh(const AppearanceStage::Inputs& in)
		{
			RoomLight::Smoother s;
			const AppearanceStage::Decision d = AppearanceStage::Decide(in, s);
			Assert::IsTrue(d.active);
			return d;
		}

		// The uniform inputs AppearanceStage::Decide packs for this frame (no trim, no L11).
		Cam16::UniformInputs UniformsOf(const AppearanceStage::Inputs& in, const AppearanceStage::Decision& d)
		{
			Cam16::UniformInputs ui;
			ui.referenceWhiteNits = d.referenceWhiteNits;
			ui.screenWhiteNits = in.screenWhiteNits;
			ui.referenceSurround = Cam16::kSurroundDim;
			ui.screenSurround = d.room.surround;
			ui.veilNits = d.room.veilNits;
			ui.strength = in.strength;
			AppearanceStage::WhiteXyz(in.rgbToXyz, ui.whiteXyz);
			return ui;
		}

		struct SurroundStep
		{
			ParameterList base;
			ParameterList next;
			Cam16::UniformInputs ui;
			double deltaF = 0.0;
		};

		// The smallest step of the surround factor F (a room slew, c and Nc held) that changes a baked uniform by at least
		// one float ulp: the finest slew the cache can ever see.
		SurroundStep SmallestSurroundFStep(double lux)
		{
			const AppearanceStage::Inputs in = SensorRoomInputs(lux);
			const AppearanceStage::Decision d = DecideFresh(in);
			const Cam16::UniformInputs ui0 = UniformsOf(in, d);
			SurroundStep s;
			s.ui = ui0;
			s.base = AppearanceStage::ShaderParameters(Cam16::PackUniforms(ui0), in, d.huntScale);
			Assert::AreEqual(d.parameters.size(), s.base.size());
			for (size_t i = 0; i < s.base.size(); ++i)
				Assert::AreEqual(d.parameters[i].second, s.base[i].second, 0.0, L"the repack must equal Decide's own list");
			const double f0 = ui0.screenSurround.F;
			for (double delta = std::nextafter(f0, 2.0) - f0; delta < 1e-3; delta *= 2.0)
			{
				Cam16::UniformInputs ui = ui0;
				ui.screenSurround.F = f0 + delta;
				ParameterList next = AppearanceStage::ShaderParameters(Cam16::PackUniforms(ui), in, d.huntScale);
				if (BakedDiffers(s.base, next))
				{
					s.next = next;
					s.deltaF = delta;
					return s;
				}
			}
			Assert::Fail(L"no F step below 1e-3 changed a baked uniform");
			return s;
		}
	}

	TEST_CLASS(P6Cam16LutRebakeDecisionTests)
	{
	public:
		// A 1-ulp slew of the surround (no cut) moves the LUT far below a quarter code: the cache keeps the baked LUT.
		TEST_METHOD(P6Cam16_DecideKeepsAOneUlpSurroundSlew)
		{
			const SurroundStep s = SmallestSurroundFStep(12.0);
			// The step really changed the baked key (so Keep is a decision, not equality), and only on the screen side.
			Assert::IsFalse(Cam16LutCache::KeyEqual(KeyOf(s.base), KeyOf(s.next)));
			for (size_t i = 0; i < s.base.size(); ++i)
				if (!IsScreenSideIndex(i))
					Assert::AreEqual(FloatBits(s.base[i].second), FloatBits(s.next[i].second),
						(L"a surround slew moved a non-screen uniform: " + Wide(s.base[i].first)).c_str());
			// The reference's inverse with the shader's uniforms equals Cam16::Inverse on the same screen conditions.
			const Cam16::Prepared truth = Cam16::Prepare(Cam16::ScreenConditions(s.ui));
			const ScreenSide side = ScreenFromParameters(s.base);
			const double jmh[4][3] = { { 50.0, 20.0, 30.0 }, { 80.0, 5.0, 200.0 }, { 20.0, 30.0, 300.0 }, { 95.0, 2.0, 100.0 } };
			for (const auto& q : jmh)
			{
				const Cam16::Vec3 want = Cam16::Inverse(truth, q[0], q[1], q[2]);
				const Cam16::Vec3 got = InverseWithShaderUniforms(side, q[0], q[1], q[2]);
				for (int c = 0; c < 3; ++c)
					Assert::AreEqual(want[c], got[c], 1e-3 * (std::max)(1.0, std::fabs(want[c])), L"reference inverse drifted");
			}
			const ForwardGrid g = BuildForward(s.base);
			const double diff = MaxDiff(EvalLut(g, s.base), EvalLut(g, s.next));
			Assert::IsTrue(diff <= QuarterCode(10), (L"precondition: 1-ulp F step moved the LUT " + std::to_wstring(diff)).c_str());
			for (int bits : { 10, 8 })
				Assert::IsTrue(IsKeep(Cam16LutCache::Decide(KeyOf(s.base), KeyOf(s.next), false, bits)),
					(L"a 1-ulp surround slew must keep the baked LUT at " + std::to_wstring(bits) + L" bits").c_str());
		}

		// A slew step whose CPU-reference LUT change is just over a quarter code (and a large one) re-bakes.
		TEST_METHOD(P6Cam16_DecideRebakesASlewStepBeyondAQuarterCode)
		{
			const AppearanceStage::Decision d0 = DecideFresh(SensorRoomInputs(12.0));
			const ForwardGrid g = BuildForward(d0.parameters);
			std::vector<uint8_t> inGamut0;
			const std::vector<double> lut0 = EvalLut(g, d0.parameters, &inGamut0);
			const std::vector<uint8_t> cert0 = CertifiedKnots(g, d0.parameters, lut0, inGamut0);

			// The first relative lux step (doubling from 1e-5) that moves the certified LUT past a 10-bit quarter code:
			// its change lies between one and about two quarter codes, the edge a too-optimistic predictor would miss.
			bool found = false;
			for (double x = 1e-5; x < 0.5 && !found; x *= 2.0)
			{
				const AppearanceStage::Decision d1 = DecideFresh(SensorRoomInputs(12.0 * (1.0 + x)));
				const double diff = MaxDiffCertified(lut0, EvalLut(g, d1.parameters), cert0);
				if (diff > QuarterCode(10))
				{
					found = true;
					Assert::IsTrue(IsRebake(Cam16LutCache::Decide(KeyOf(d0.parameters), KeyOf(d1.parameters), false, 10)),
						(L"LUT change " + std::to_wstring(diff * 4096.0) + L" quarter-codes (10 bit) must re-bake").c_str());
				}
			}
			Assert::IsTrue(found, L"precondition: some lux step must exceed a quarter code");

			// A large slew (12 -> 16 lux): beyond a quarter code even at 8 bits, so both depths re-bake.
			const AppearanceStage::Decision dBig = DecideFresh(SensorRoomInputs(16.0));
			const double big = MaxDiffCertified(lut0, EvalLut(g, dBig.parameters), cert0);
			Assert::IsTrue(big > QuarterCode(8), (L"precondition: 12 -> 16 lux moved the LUT only " + std::to_wstring(big)).c_str());
			for (int bits : { 10, 8 })
				Assert::IsTrue(IsRebake(Cam16LutCache::Decide(KeyOf(d0.parameters), KeyOf(dBig.parameters), false, bits)),
					(L"a large slew must re-bake at " + std::to_wstring(bits) + L" bits").c_str());
		}

		// At a cut any baked change re-bakes, however small; the same step without the cut keeps (negative control).
		TEST_METHOD(P6Cam16_DecideRebakesAnyBakedChangeAtACut)
		{
			const SurroundStep s = SmallestSurroundFStep(12.0);
			for (int bits : { 10, 8 })
			{
				Assert::IsTrue(IsKeep(Cam16LutCache::Decide(KeyOf(s.base), KeyOf(s.next), false, bits)),
					L"control: without the cut the 1-ulp step keeps");
				Assert::IsTrue(IsRebake(Cam16LutCache::Decide(KeyOf(s.base), KeyOf(s.next), true, bits)),
					(L"a cut with a baked change must re-bake at " + std::to_wstring(bits) + L" bits").c_str());
			}
			// Each screen-side (room-driven) uniform alone, 1 float ulp, at a cut.
			for (size_t idx = 10; idx <= 19; ++idx)
			{
				ParameterList next = s.base;
				next[idx].second = OneFloatUlpUp(s.base[idx].second);
				Assert::IsTrue(IsRebake(Cam16LutCache::Decide(KeyOf(s.base), KeyOf(next), true, 10)),
					(L"1-ulp change of " + Wide(s.base[idx].first) + L" at a cut must re-bake").c_str());
			}
		}

		// Settings edits (any baked uniform the room does not drive) re-bake at once, even at 1 float ulp.
		TEST_METHOD(P6Cam16_DecideRebakesEveryNonSlewedSettingChange)
		{
			const AppearanceStage::Decision d = DecideFresh(SensorRoomInputs(12.0));
			const ParameterList& base = d.parameters;
			size_t checked = 0;
			for (size_t idx = 0; idx < base.size(); ++idx)
			{
				// Skipped: the four per-pixel uniforms (not baked), the screen side (room-driven) and the hunt scale
				// (it follows the room when a trim runs).
				if (IsPerPixelIndex(idx) || IsScreenSideIndex(idx) || idx == 47)
					continue;
				ParameterList next = base;
				next[idx].second = OneFloatUlpUp(base[idx].second);
				Assert::IsFalse(Cam16LutCache::KeyEqual(KeyOf(base), KeyOf(next)), L"precondition: a baked uniform changed");
				for (int bits : { 10, 8 })
					Assert::IsTrue(IsRebake(Cam16LutCache::Decide(KeyOf(base), KeyOf(next), false, bits)),
						(L"settings change of " + Wide(base[idx].first) + L" (1 ulp) must re-bake at " +
							std::to_wstring(bits) + L" bits").c_str());
				++checked;
			}
			Assert::AreEqual(size_t{ 33 }, checked);   // 48 - 4 per-pixel - 10 screen side - hunt scale

			// A real settings edit: output gamma 2.4 -> 2.2.
			AppearanceStage::Inputs in = SensorRoomInputs(12.0);
			in.outputGamma = 2.2;
			const AppearanceStage::Decision dg = DecideFresh(in);
			Assert::IsTrue(IsRebake(Cam16LutCache::Decide(KeyOf(base), KeyOf(dg.parameters), false, 10)));
		}

		// Nothing baked changed: keep, also when only the per-pixel uniforms moved. A new device always re-bakes.
		TEST_METHOD(P6Cam16_DecideKeepsPerPixelOnlyChangesAndRebakesANewDevice)
		{
			const AppearanceStage::Decision d = DecideFresh(SensorRoomInputs(12.0));
			const ParameterList& base = d.parameters;
			Assert::IsTrue(IsKeep(Cam16LutCache::Decide(KeyOf(base), KeyOf(base), false, 10)), L"identical keys keep");
			ParameterList perPixel = base;
			perPixel[20].second = 0.4;
			perPixel[21].second = base[21].second * 3.0 + 0.002;
			perPixel[22].second = base[22].second + 20.0;
			perPixel[28].second = 0.1;
			for (int bits : { 10, 8 })
				Assert::IsTrue(IsKeep(Cam16LutCache::Decide(KeyOf(base), KeyOf(perPixel), false, bits)),
					L"strength / veil / screen nits / knee are applied per pixel: no re-bake");
			Assert::IsTrue(IsRebake(Cam16LutCache::Decide(KeyOf(base, 1u), KeyOf(base, 2u), false, 10)),
				L"a device epoch change must re-bake");
		}

		// 600 frames of a room slewing below 1 %/s with two cuts. Every Keep frame's true LUT stays within a quarter code
		// of the baked LUT at 10 and at 8 bits, and the re-bake count stays within the derived bar:
		//   rebakes <= ceil(sum_k L_k x TV_k / quarter code) + cuts,
		// TV_k = total variation of baked uniform k between cuts, L_k = the CPU-reference Lipschitz constant of the LUT
		// (max over the whole grid) in uniform k, maximised over frames sampled along the run. A first-order predictor
		// sum_k L_k |dk| that is at least a bound of the true change can re-bake only after accumulating more than a quarter
		// code of predicted change, hence at most that many times between cuts.
		TEST_METHOD(P6Cam16_SlewedRoomSixHundredFramesStayWithinAQuarterCodeWithFewRebakes)
		{
			const int kFrames = 600;
			const double dt = 1.0 / 60.0;   // the scenario's frame period (any works: the slew is per second; 600 frames = 10 s)
			const int kCutA = 200;
			const int kCutB = 400;
			AppearanceStage::Inputs in = SensorRoomInputs(10.0);
			RoomLight::Smoother smoother;
			std::vector<ParameterList> frames;
			std::vector<bool> cuts;
			double lastLux = 0.0;
			for (int i = 0; i < kFrames; ++i)
			{
				in.now = i * dt;
				in.record.smoothedLux = i == 0 ? 10.0 : 40.0;   // a lamp switched on: the smoother slews toward it
				in.atCut = i == kCutA || i == kCutB;
				const AppearanceStage::Decision d = AppearanceStage::Decide(in, smoother);
				Assert::IsTrue(d.active);
				if (i > 0 && !in.atCut)
				{
					// The scenario is the spec's: the applied room light slews, below 1 %/s, every frame.
					Assert::IsTrue(d.room.appliedLux > lastLux, L"precondition: the room slews every frame");
					Assert::IsTrue(d.room.appliedLux <= lastLux * std::pow(1.01, dt) * (1.0 + 1e-12),
						L"precondition: the slew stays below 1 %/s");
				}
				lastLux = d.room.appliedLux;
				frames.push_back(d.parameters);
				cuts.push_back(in.atCut);
			}

			const ForwardGrid g = BuildForward(frames[0]);   // the reference side is the same on every frame (checked)
			std::vector<uint8_t> inGamut0;
			const std::vector<double> lut0 = EvalLut(g, frames[0], &inGamut0);
			const std::vector<uint8_t> cert0 = CertifiedKnots(g, frames[0], lut0, inGamut0);

			struct Chain
			{
				int bits = 10;
				double bound = 0.0;
				size_t baked = 0;
				std::vector<double> bakedLut;
				std::vector<uint8_t> bakedCert;
				int rebakes = 0;
				int cutRebakes = 0;
				double maxKeepDiff = 0.0;
			};
			Chain chains[2];
			chains[0].bits = 10;
			chains[1].bits = 8;
			for (Chain& c : chains)
			{
				c.bound = QuarterCode(c.bits);
				c.bakedLut = lut0;
				c.bakedCert = cert0;
			}

			int exactKeyChanges = 0;          // re-bakes of the old exact-key cache (every changed baked key)
			double neverRebakeDrift = 0.0;    // a cache that never re-bakes before the first cut
			for (int i = 1; i < kFrames; ++i)
			{
				std::vector<uint8_t> inGamutI;
				const std::vector<double> lut = EvalLut(g, frames[static_cast<size_t>(i)], &inGamutI);
				if (i < kCutA)
					neverRebakeDrift = (std::max)(neverRebakeDrift, MaxDiffCertified(lut, lut0, cert0));
				if (BakedDiffers(frames[static_cast<size_t>(i) - 1u], frames[static_cast<size_t>(i)]))
					++exactKeyChanges;
				std::vector<uint8_t> certI;
				for (Chain& c : chains)
				{
					const ParameterList& baked = frames[c.baked];
					const ParameterList& next = frames[static_cast<size_t>(i)];
					const Cam16LutCache::RebakeDecision r =
						Cam16LutCache::Decide(KeyOf(baked), KeyOf(next), cuts[static_cast<size_t>(i)], c.bits);
					Assert::IsTrue(IsKeep(r) || IsRebake(r), L"Decide returned neither Keep nor Rebake");
					if (cuts[static_cast<size_t>(i)] && BakedDiffers(baked, next))
						Assert::IsTrue(IsRebake(r), (L"a cut with a baked change must re-bake (frame " + std::to_wstring(i) + L")").c_str());
					if (IsRebake(r))
					{
						if (certI.empty())
							certI = CertifiedKnots(g, next, lut, inGamutI);
						c.baked = static_cast<size_t>(i);
						c.bakedLut = lut;
						c.bakedCert = certI;
						++c.rebakes;
						if (cuts[static_cast<size_t>(i)])
							++c.cutRebakes;
					}
					else
					{
						const double diff = MaxDiffCertified(lut, c.bakedLut, c.bakedCert);
						c.maxKeepDiff = (std::max)(c.maxKeepDiff, diff);
						Assert::IsTrue(diff <= c.bound,
							(L"Keep frame " + std::to_wstring(i) + L" at " + std::to_wstring(c.bits) + L" bits is " +
								std::to_wstring(diff / c.bound) + L" quarter codes from the baked LUT").c_str());
					}
				}
			}

			// Negative control 1: the run drifts beyond a quarter code at both depths, so a cache that never re-bakes fails
			// the bound above (the Keep check has teeth).
			Assert::IsTrue(neverRebakeDrift > QuarterCode(8),
				(L"precondition: the slew before the first cut moved the LUT only " + std::to_wstring(neverRebakeDrift)).c_str());

			// The derived re-bake bar.
			std::vector<size_t> slewed;
			for (size_t k = 0; k < frames[0].size(); ++k)
			{
				if (IsPerPixelIndex(k))
					continue;
				for (size_t i = 1; i < frames.size(); ++i)
					if (FloatBits(frames[i][k].second) != FloatBits(frames[0][k].second))
					{
						slewed.push_back(k);
						break;
					}
			}
			Assert::IsFalse(slewed.empty(), L"precondition: the room moved baked uniforms");
			const size_t samples[] = { 0, 100, 199, 200, 300, 399, 400, 500, 599 };
			std::vector<std::vector<double>> sampleLuts(sizeof(samples) / sizeof(samples[0]));
			std::vector<std::vector<uint8_t>> sampleCerts(sizeof(samples) / sizeof(samples[0]));
			for (size_t si = 0; si < sizeof(samples) / sizeof(samples[0]); ++si)
			{
				std::vector<uint8_t> ig;
				sampleLuts[si] = EvalLut(g, frames[samples[si]], &ig);
				sampleCerts[si] = CertifiedKnots(g, frames[samples[si]], sampleLuts[si], ig);
			}
			double predictedTotal = 0.0;
			for (size_t k : slewed)
			{
				Assert::IsTrue(IsScreenSideIndex(k), (L"a room slew moved a non-screen uniform: " + Wide(frames[0][k].first)).c_str());
				double tv = 0.0;
				for (size_t i = 1; i < frames.size(); ++i)
					if (!cuts[i])
						tv += std::fabs(frames[i][k].second - frames[i - 1u][k].second);
				if (!(tv > 0.0))
					continue;   // moved only at the cuts: counted in the cut term
				const double h = tv / 32.0;
				double lip = 0.0;
				for (size_t si = 0; si < sizeof(samples) / sizeof(samples[0]); ++si)
				{
					ParameterList bumped = frames[samples[si]];
					bumped[k].second += h;
					// Measure the smooth partial derivative over knots that stay in-gamut under the finite-difference step `h`
					// (an OOR-crossing knot triggers the discontinuous 6-step chroma bisection cliff, which would artificially
					// inflate `lip` and loosen `bar` above `exactKeyChanges`).
					std::vector<uint8_t> bumpedInGamut;
					const std::vector<double> bumpedLut = EvalLut(g, bumped, &bumpedInGamut);
					std::vector<uint8_t> smoothMask(sampleCerts[si].size(), 0u);
					for (size_t idx = 0; idx < smoothMask.size(); ++idx)
						smoothMask[idx] = (sampleCerts[si][idx] && bumpedInGamut[idx]) ? 1u : 0u;
					lip = (std::max)(lip, MaxDiffCertified(bumpedLut, sampleLuts[si], smoothMask) / h);
				}
				predictedTotal += lip * tv;
			}
			const int cutCount = 2;
			for (const Chain& c : chains)
			{
				const int bar = static_cast<int>(std::ceil(predictedTotal / c.bound)) + cutCount;
				const std::wstring summary = std::to_wstring(c.bits) + L" bits: " + std::to_wstring(c.rebakes) + L" re-bakes (" +
					std::to_wstring(c.cutRebakes) + L" at cuts), bar " + std::to_wstring(bar) + L", old cache " +
					std::to_wstring(exactKeyChanges) + L", worst Keep " + std::to_wstring(c.maxKeepDiff / c.bound) + L" quarter codes";
				Logger::WriteMessage(summary.c_str());
				// Negative control 2: the old cache (re-bake on every changed key) exceeds the bar.
				Assert::IsTrue(bar < exactKeyChanges, (L"precondition: the bar must reject the old cache; " + summary).c_str());
				Assert::IsTrue(c.rebakes <= bar, (L"too many re-bakes; " + summary).c_str());
			}
		}

		// RA2-L1 / RA2-L2: BakedProbes caches the 177-point baked-key probe lattice for DecideCached.
		// Verifies kCount == 177, bit-identical decisions vs Decide across slewing frames, cuts, setting
		// changes, and deviceEpoch changes, fills == 1 + monotonic hits on kept slews, and fresh-cache negative control.
		TEST_METHOD(Ra2_DecideCachedMatchesUncachedAcrossSlewCutsSettingsAndEpochWithHitCount)
		{
			static_assert(Cam16LutCache::BakedProbes::kCount == 177u, "177-point CAM16 probe lattice");
			Assert::AreEqual(size_t{ 177 }, Cam16LutCache::BakedProbes::kCount,
				L"BakedProbes::kCount must equal 177 (125 + 28 + 24)");

			const int kFrames = 120;
			const double dt = 1.0 / 60.0;
			const int kCutFrame = 45;
			const int kSettingFrame = 85;
			AppearanceStage::Inputs in = SensorRoomInputs(10.0);
			RoomLight::Smoother smoother;
			std::vector<ParameterList> frames;
			std::vector<bool> cuts;
			for (int i = 0; i < kFrames; ++i)
			{
				in.now = i * dt;
				if (i == 0)
					in.record.smoothedLux = 10.0;
				else if (i == kCutFrame)
					in.record.smoothedLux = 13.0;
				else
					in.record.smoothedLux = 40.0;
				in.atCut = (i == kCutFrame);
				if (i >= kSettingFrame)
					in.outputGamma = 2.2;
				const AppearanceStage::Decision d = AppearanceStage::Decide(in, smoother);
				Assert::IsTrue(d.active);
				frames.push_back(d.parameters);
				cuts.push_back(in.atCut);
			}

			Cam16LutCache::BakedProbes cache;
			Assert::IsFalse(cache.valid, L"fresh BakedProbes starts invalid");
			Assert::AreEqual(0ull, cache.fills);
			Assert::AreEqual(0ull, cache.hits);

			size_t bakedIdx = 0;
			Cam16LutCache::Key bakedKey = KeyOf(frames[0], 1u);
			unsigned long long firstStretchKept = 0;
			unsigned long long firstStretchFills = 0;
			unsigned long long totalKeptSlewed = 0;
			unsigned long long rebakes = 0;
			bool firstStretchEnded = false;
			unsigned long long naiveTotalFills = 0;
			unsigned long long naiveTotalHits = 0;

			for (int i = 1; i < kFrames; ++i)
			{
				const Cam16LutCache::Key nextKey = KeyOf(frames[static_cast<size_t>(i)], 1u);
				const bool atCut = cuts[static_cast<size_t>(i)];
				const unsigned long long prevHits = cache.hits;
				const unsigned long long prevFills = cache.fills;

				const Cam16LutCache::RebakeDecision uncached =
					Cam16LutCache::Decide(bakedKey, nextKey, atCut, 10);
				const Cam16LutCache::RebakeDecision cached =
					Cam16LutCache::DecideCached(bakedKey, nextKey, atCut, 10, cache);
				Assert::IsTrue(cached == uncached,
					(L"DecideCached diverged from Decide at frame " + std::to_wstring(i)).c_str());

				if (i == kCutFrame && BakedDiffers(frames[bakedIdx], frames[static_cast<size_t>(i)]))
				{
					Assert::IsTrue(IsRebake(cached), L"cut with baked change must re-bake");
				}
				if (i == kSettingFrame)
				{
					Assert::IsTrue(IsRebake(cached), L"non-slewed outputGamma change must re-bake");
					Assert::AreEqual(prevHits, cache.hits, L"non-slewed setting change must not count as probe hit");
					Assert::AreEqual(prevFills, cache.fills, L"non-slewed setting change must not fill probes");
				}

				if (IsKeep(cached) && !Cam16LutCache::KeyEqual(bakedKey, nextKey))
				{
					++totalKeptSlewed;
					Assert::IsTrue(cache.valid, L"kept slewed frame must leave BakedProbes valid");
					Assert::IsTrue(Cam16LutCache::KeyEqual(cache.key, bakedKey),
						L"BakedProbes key must match bakedKey");
					if (!firstStretchEnded)
					{
						++firstStretchKept;
						firstStretchFills = cache.fills;
						if (firstStretchKept == 1ull)
						{
							Assert::AreEqual(1ull, cache.fills, L"first slewed kept frame fills once");
							Assert::AreEqual(0ull, cache.hits, L"first slewed kept frame has 0 hits");
						}
						else
						{
							Assert::AreEqual(1ull, cache.fills, L"subsequent kept frames must not refill");
							Assert::AreEqual(prevHits + 1ull, cache.hits,
								L"subsequent kept frames must increment hits monotonically");
						}
					}

					// In-test negative control: a fresh BakedProbes per frame on the exact same inputs
					// never gets a hit and refills every single frame.
					Cam16LutCache::BakedProbes naive;
					const Cam16LutCache::RebakeDecision naiveDec =
						Cam16LutCache::DecideCached(bakedKey, nextKey, atCut, 10, naive);
					Assert::IsTrue(naiveDec == cached, L"negative control decision parity");
					naiveTotalFills += naive.fills;
					naiveTotalHits += naive.hits;
				}
				else if (IsRebake(cached))
				{
					firstStretchEnded = true;
					++rebakes;
					bakedIdx = static_cast<size_t>(i);
					bakedKey = nextKey;
				}
			}

			Assert::IsTrue(firstStretchKept >= 5ull,
				L"precondition: first slewed stretch must have >= 5 kept frames");
			Assert::AreEqual(1ull, firstStretchFills,
				L"first kept slewed stretch must fill BakedProbes exactly once");
			Assert::IsTrue(totalKeptSlewed >= 10ull, L"precondition: run must have >= 10 kept slewed frames");
			Assert::IsTrue(rebakes >= 2ull, L"precondition: cut and setting change must trigger re-bakes");
			Assert::IsTrue(cache.hits >= firstStretchKept - 1ull,
				L"cached path must accumulate hits across kept slewed frames");
			Assert::IsTrue(cache.fills < totalKeptSlewed,
				L"cached fills must be strictly fewer than kept slewed frames");
			// Negative control check: fresh BakedProbes per frame has hits == 0 and fills == totalKeptSlewed.
			Assert::AreEqual(0ull, naiveTotalHits,
				L"negative control: fresh BakedProbes per frame gets zero hits");
			Assert::AreEqual(totalKeptSlewed, naiveTotalFills,
				L"negative control: fresh BakedProbes per frame refills on every kept slewed frame");

			// Explicit invalidation on bakedKey change (without Reset) and on deviceEpoch change:
			const Cam16LutCache::Key epoch1Baked = KeyOf(frames[0], 1u);
			const Cam16LutCache::Key epoch1Next = KeyOf(frames[1], 1u);
			const Cam16LutCache::Key epoch2Baked = KeyOf(frames[0], 2u);
			const Cam16LutCache::Key epoch2Next = KeyOf(frames[1], 2u);
			Cam16LutCache::BakedProbes invCache;
			Assert::IsTrue(IsKeep(Cam16LutCache::DecideCached(epoch1Baked, epoch1Next, false, 10, invCache)));
			Assert::AreEqual(1ull, invCache.fills);
			Assert::AreEqual(0ull, invCache.hits);
			Assert::IsTrue(IsKeep(Cam16LutCache::DecideCached(epoch1Baked, KeyOf(frames[2], 1u), false, 10, invCache)));
			Assert::AreEqual(1ull, invCache.fills);
			Assert::AreEqual(1ull, invCache.hits);
			// Cross-epoch call must immediately Rebake without counting a hit.
			Assert::IsTrue(IsRebake(Cam16LutCache::DecideCached(epoch1Baked, epoch2Next, false, 10, invCache)));
			Assert::AreEqual(1ull, invCache.fills);
			Assert::AreEqual(1ull, invCache.hits);
			// Same uniforms on a new deviceEpoch must NOT hit epoch 1's cached probes: forces refill.
			Assert::IsTrue(IsKeep(Cam16LutCache::DecideCached(epoch2Baked, epoch2Next, false, 10, invCache)));
			Assert::AreEqual(2ull, invCache.fills, L"deviceEpoch change on baked key must invalidate and refill");
			Assert::AreEqual(1ull, invCache.hits, L"deviceEpoch change must not reuse prior epoch probes");
			Assert::AreEqual(uint64_t{ 2 }, invCache.key.deviceEpoch);
			// Different baked key without Reset must also invalidate and refill.
			const Cam16LutCache::Key otherBaked = KeyOf(frames[10], 2u);
			const Cam16LutCache::Key otherNext = KeyOf(frames[11], 2u);
			Assert::IsTrue(IsKeep(Cam16LutCache::DecideCached(otherBaked, otherNext, false, 10, invCache)));
			Assert::AreEqual(3ull, invCache.fills, L"new baked key must invalidate and refill");
			Assert::AreEqual(1ull, invCache.hits);
			// Reset clears valid and forces refill on the exact same baked key.
			invCache.Reset();
			Assert::IsFalse(invCache.valid, L"Reset() must clear valid");
			Assert::IsFalse(invCache.key.valid, L"Reset() must clear key.valid");
			Assert::IsTrue(IsKeep(Cam16LutCache::DecideCached(otherBaked, otherNext, false, 10, invCache)));
			Assert::AreEqual(4ull, invCache.fills, L"after Reset() the next slewed frame refills");
		}

		// T2-P1-1 / T2-P1-2 / T4-P0-3: Decide == DecideCached and KeepBound <= QuarterCode(10) across
		// ST.2084 PQ (BT.2020), BT.1886 (transferKind = 1), sRGB (transferKind = 2), and slewed apx_hunt_scale.
		TEST_METHOD(T4_DecideMatches25ProbeGroundTruthAcrossPqBt1886SrgbAndSlewedHuntScale)
		{
			constexpr double kBt2020Red[2] = { 0.708, 0.292 };
			constexpr double kBt2020Green[2] = { 0.170, 0.797 };
			constexpr double kBt2020Blue[2] = { 0.131, 0.046 };

			for (int mode = 0; mode < 4; ++mode)
			{
				AppearanceStage::Inputs in = SensorRoomInputs(10.0);
				if (mode == 0)
				{
					in.signalPq = true;
					in.sourceSdr = false;
					in.sdrTargetNits = 203.0;
					in.screenWhiteNits = 100.0;
					Assert::IsTrue(AppearanceStage::RgbToXyz(kBt2020Red, kBt2020Green, kBt2020Blue, DvMath::kD65, in.rgbToXyz));
				}
				else if (mode == 1)
				{
					in.transferKind = 1;
					in.transferParam = 0.05;
				}
				else if (mode == 2)
				{
					in.transferKind = 2;
					in.transferParam = 0.0;
				}
				else
				{
					in.trimApplied = true;
					in.trimTargetNits = 100.0;
					in.trimSaturationGain = 1.28;
				}

				RoomLight::Smoother smoother;
				std::vector<ParameterList> seq;
				const double dt = 1.0 / 60.0;
				for (int f = 0; f < 90; ++f)
				{
					in.now = f * dt;
					in.record.smoothedLux = (f == 0) ? 10.0 : 40.0;
					const AppearanceStage::Decision d = AppearanceStage::Decide(in, smoother);
					Assert::IsTrue(d.active);
					seq.push_back(d.parameters);
				}

				const ForwardGrid g = BuildForward(seq[0]);
				std::vector<uint8_t> ig0;
				std::vector<double> bakedLut = EvalLut(g, seq[0], &ig0);
				std::vector<uint8_t> bakedCert = CertifiedKnots(g, seq[0], bakedLut, ig0);
				Cam16LutCache::Key bakedKey = KeyOf(seq[0]);
				Cam16LutCache::BakedProbes probeCache;
				int keptCount = 0, rebakeCount = 0;

				for (size_t i = 1; i < seq.size(); ++i)
				{
					const Cam16LutCache::Key nextKey = KeyOf(seq[i]);
					const auto dUncached = Cam16LutCache::Decide(bakedKey, nextKey, false, 10);
					const auto dCached = Cam16LutCache::DecideCached(bakedKey, nextKey, false, 10, probeCache);
					Assert::IsTrue(dUncached == dCached, L"Decide and DecideCached must agree across all transfers");
					std::vector<uint8_t> igI;
					const std::vector<double> lutI = EvalLut(g, seq[i], &igI);
					if (IsKeep(dCached))
					{
						++keptCount;
						for (size_t k = 0; k < bakedCert.size(); ++k)
							if (bakedCert[k])
								Assert::IsTrue(igI[k] != 0u, L"kept frame must never cross OOR on a certified knot");
						const double diff = MaxDiffCertified(lutI, bakedLut, bakedCert);
						Assert::IsTrue(diff <= QuarterCode(10),
							(L"mode " + std::to_wstring(mode) + L" kept drift exceeded QuarterCode(10): " + std::to_wstring(diff)).c_str());
					}
					else
					{
						++rebakeCount;
						bakedKey = nextKey;
						bakedLut = lutI;
						bakedCert = CertifiedKnots(g, seq[i], lutI, igI);
					}
				}
				Assert::IsTrue(keptCount > 0 && rebakeCount > 0, L"90-frame slew must exercise both Keep and Rebake");
			}
		}
	};
}
