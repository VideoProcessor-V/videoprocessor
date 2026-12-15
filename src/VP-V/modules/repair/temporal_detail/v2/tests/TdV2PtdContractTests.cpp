// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-TD red tests, kind (b): CONTRACT tests on the new API names of ptd-spec.md "API CONTRACT" (12-05):
//   TdGuardPort::EvaluateQuadrature + Decision::unreachable (C6), DilateCellFractions3x3 (C7),
//   Detail::SelectP4ScratchRefSlot (C1), result fields guardUnreachableCells / noSplitCarrySkips /
//   noSplitFineBandUntouched (C6 / C8 / C8b), StandInKind NoSplitCarryAndBankSkipped / NoSplitFineBandUntouched /
//   GuardTargetUnreachable, TextureRestore::kGrainGainBound and DetailPulse::kGrainGainBound (E4).
// This file does NOT compile at c9a7edae8 by design; it is added to the test project only after blue lands
// (integrator merge). Kind (a) behavioural tests: TdV2PtdRedTests.cpp, TextureRestoreTests.cpp, DetailPulseTests.cpp.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2PtdContractNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	// Owner 12-05 (E4): grain-gain deviation bounded to +/-10 % (relayed by lead 2, ptd-spec.md DECISIONS O3).
	constexpr double kOwnerGrainGainBound = 0.10;

	static std::wstring Fmt(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0, double d = 0.0)
	{
		char buf[384];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c, d);
		Logger::WriteMessage(buf);
		std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	// Restored fine energy of (1 - f) * outH + f * inH.
	static double AddBackEnergy(double f, double vi, double vo, double c)
	{
		return (1.0 - f) * (1.0 - f) * vo + f * f * vi + 2.0 * f * (1.0 - f) * c;
	}

	// Bisection to the double-precision interval width: 64 halvings of [0, 1] reach 2^-64 < DBL_EPSILON; kBisectTol is
	// the numerical comparison guard for a law evaluated in closed form vs this bracket (strictly numerical, Rule 1).
	constexpr int kBisectSteps = 64;
	constexpr double kBisectTol = 1e-9;

	// Smallest f in [0, 1] with measure(f) >= bar for a measure increasing in f (returns 1 when bar is never met).
	template <typename Measure>
	static double MinimalFractionMeetingBar(const Measure& measure, double bar)
	{
		if (measure(1.0) < bar)
			return 1.0;
		double lo = 0.0;
		double hi = 1.0;
		for (int i = 0; i < kBisectSteps; ++i)
		{
			const double mid = 0.5 * (lo + hi);
			if (measure(mid) >= bar)
				hi = mid;
			else
				lo = mid;
		}
		return hi;
	}

	// Explicit sample-level grain/scene fixture (independent ground truth for the EvaluateQuadrature grain domain).
	// Three mean-square-orthonormal fields e1, e2, e3 (Gram-Schmidt on a fixed pseudo-random draw) build
	//   G   = sqrt(T) e1                                (own grain, Var = T)
	//   Si_ = sqrt(Si) e2                               (input scene)
	//   So_ = sqrt(So) (rho e2 + sqrt(1 - rho^2) e3)    (output scene; Cs = rho sqrt(Si So))
	//   inH = G + Si_,  outH = a G + So_                (Veff = a^2 T)
	// Every quantity below is MEASURED on the samples of r(f) = (1 - f) outH + f inH; nothing is taken from the
	// production closed forms. Output-only detail = the part of So_ orthogonal to Si_ (projection on e3).
	struct GrainSceneFixture
	{
		static constexpr size_t kSamples = 256;
		std::vector<double> g, si_, so_, inH, outH, detail;
		double vi = 0.0, vo = 0.0, c = 0.0, t = 0.0, veff = 0.0, so = 0.0;

		static double Mean(const std::vector<double>& x, const std::vector<double>& y)
		{
			double s = 0.0;
			for (size_t i = 0; i < x.size(); ++i)
				s += x[i] * y[i];
			return s / static_cast<double>(x.size());
		}

		GrainSceneFixture(double grainVar, double grainGain, double sceneIn, double sceneOut, double rho)
		{
			std::mt19937 rng(0x5EEDu);
			std::normal_distribution<double> nd(0.0, 1.0);
			std::vector<std::vector<double>> e(3, std::vector<double>(kSamples));
			for (auto& v : e)
				for (auto& x : v)
					x = nd(rng);
			for (size_t k = 0; k < e.size(); ++k)
			{
				for (size_t j = 0; j < k; ++j)
				{
					const double p = Mean(e[k], e[j]);
					for (size_t i = 0; i < kSamples; ++i)
						e[k][i] -= p * e[j][i];
				}
				const double n = std::sqrt(Mean(e[k], e[k]));
				for (auto& x : e[k])
					x /= n;
			}
			const double rhoPerp = std::sqrt((std::max)(0.0, 1.0 - rho * rho));
			g.resize(kSamples); si_.resize(kSamples); so_.resize(kSamples);
			inH.resize(kSamples); outH.resize(kSamples); detail.resize(kSamples);
			for (size_t i = 0; i < kSamples; ++i)
			{
				g[i] = std::sqrt(grainVar) * e[0][i];
				si_[i] = std::sqrt(sceneIn) * e[1][i];
				so_[i] = std::sqrt(sceneOut) * (rho * e[1][i] + rhoPerp * e[2][i]);
				inH[i] = g[i] + si_[i];
				outH[i] = grainGain * g[i] + so_[i];
				detail[i] = e[2][i];
			}
			vi = Mean(inH, inH);
			vo = Mean(outH, outH);
			c = Mean(inH, outH);
			t = Mean(g, g);
			const double k = Mean(outH, g) / t;
			veff = k * k * t;
			so = Mean(so_, so_);
		}

		std::vector<double> Restored(double f) const
		{
			std::vector<double> r(kSamples);
			for (size_t i = 0; i < kSamples; ++i)
				r[i] = (1.0 - f) * outH[i] + f * inH[i];
			return r;
		}
		double TotalEnergy(double f) const { const auto r = Restored(f); return Mean(r, r); }
		double OwnGrainEnergy(double f) const { const double p = Mean(Restored(f), g) / t; return p * p * t; }
		double OutputOnlyDetailEnergy(double f) const { const double p = Mean(Restored(f), detail); return p * p; }
		double MinimalBarFraction(double ret) const
		{
			return MinimalFractionMeetingBar([&](double f) { return OwnGrainEnergy(f); }, ret * t);
		}
		// Crossing of the measured total energy with `required` on [0, 1] (A convex, A(0) = Vo < R <= A(1)).
		double EnergyFraction(double required) const
		{
			return MinimalFractionMeetingBar([&](double f) { return TotalEnergy(f); }, required);
		}
	};

	TEST_CLASS(TdV2PtdContractTests)
	{
	public:
		// ---- C6: EvaluateQuadrature solves A(f) = R exactly on a (Vi, Vo, C) grid (unsplit: T = Vi, Veff = Vo). ----
		TEST_METHOD(PtdB_C6_EvaluateQuadratureHitsRequiredEnergyAcrossCovarianceGrid)
		{
			const double ret = TdGuardPort::kMinVarianceRetention;
			const double vis[] = { 1.0, 16.0, 100.0 };
			const double voFracs[] = { 0.0, 0.25, 0.49, 0.81, 0.95 };
			const double corrs[] = { -0.5, 0.0, 0.3, 0.7, 1.0 };
			size_t solved = 0;
			for (double vi : vis)
			{
				for (double vf : voFracs)
				{
					for (double rc : corrs)
					{
						const double vo = vf * vi;
						const double c = rc * std::sqrt(vi * vo);
						StandInRegistry si;
						const TdGuardPort::Decision d = TdGuardPort::EvaluateQuadrature(vi, vo, c, vi, vo, &si);
						Assert::IsTrue(d.violated, L"C6: Vo < 0.9604 Vi must violate");
						Assert::IsFalse(d.unreachable, L"C6: R = 0.9604 Vi <= Vi = A(1) is always reachable");
						Assert::IsTrue(d.addBackFraction >= 0.0 && d.addBackFraction <= 1.0, L"C6: f must stay in [0, 1]");
						const double r = vo + (ret * vi - vo);
						const double a = AddBackEnergy(d.addBackFraction, vi, vo, c);
						Assert::AreEqual(r, a, 1e-9 * r, Fmt("C6 grid Vi %.1f Vo %.3f C %.3f: A(f) %.12f != R", vi, vo, c, a).c_str());
						// Grain-faithful property: add-back never lifts grain above the input's fine energy.
						Assert::IsTrue(a <= (std::max)(vo, vi) * (1.0 + 1e-12), L"C6: A(f) <= max(Vo, Vi)");
						++solved;
					}
				}
			}
			Assert::IsTrue(solved == 75u, L"C6: grid must be fully evaluated");

			// a -> 0 (inH == outH up to a scalar: Vi = Vo = C): linear branch f = -c / b or 1; Vo > Vi: not violated.
			{
				const TdGuardPort::Decision same = TdGuardPort::EvaluateQuadrature(4.0, 4.0, 4.0, 4.0, 4.0, nullptr);
				Assert::IsFalse(same.violated, L"C6: Veff == T is not violated");
				const TdGuardPort::Decision hi = TdGuardPort::EvaluateQuadrature(4.0, 9.0, 6.0, 4.0, 9.0, nullptr);
				Assert::IsFalse(hi.violated, L"C6: Vo > Vi is not violated");
				Assert::AreEqual(0.0, hi.addBackFraction, 0.0, L"C6: not violated -> f = 0");
			}
			// Split case: Veff below T while T < Vi (cov-implied path): R = Vo + (0.9604 T - Veff).
			{
				const double vi = 50.0;
				const double vo = 10.0;
				const double c = 5.0;
				const double t = 30.0;
				const double veff = 6.0;
				const TdGuardPort::Decision d = TdGuardPort::EvaluateQuadrature(vi, vo, c, t, veff, nullptr);
				const double r = vo + (ret * t - veff);
				Assert::IsTrue(d.violated && !d.unreachable, L"C6 split: violated and reachable");
				Assert::AreEqual(r, AddBackEnergy(d.addBackFraction, vi, vo, c), 1e-9 * r, L"C6 split: A(f) == R");
			}
			// Restored-texture split (Vo > Vi, T <= Vi, Veff < ret * T): total-energy A(f) decreases toward Vi,
			// so EvaluateQuadrature resolves proportionally in the correlated grain-amplitude domain instead of
			// slamming f = 1.0 and wiping recovered scene detail. R > Vi stays a VISIBLE unreachable energy target
			// (A-M3a: never a silent regime switch).
			{
				StandInRegistry si;
				const double vi = 35.0;
				const double vo = 105.0;
				const double c = 45.0;
				const double t = 10.0;
				const double veff = 8.1; // sqrt(veff)/sqrt(t) = 0.90 < 0.98
				const TdGuardPort::Decision d = TdGuardPort::EvaluateQuadrature(vi, vo, c, t, veff, &si);
				// B-M6: independent truth = bisection on the coherent own-grain energy of the restored operand (no closed form).
				const double expectedF = MinimalFractionMeetingBar(
					[&](double f) { return AddBackEnergy(f, t, veff, std::sqrt(t * veff)); }, ret * t);
				Assert::IsTrue(d.violated && d.unreachable,
					L"C6 Vo>Vi split: R > Vi energy target must stay flagged unreachable, resolved by the own-grain law");
				Assert::AreEqual(expectedF, d.addBackFraction, kBisectTol, L"C6 Vo>Vi split: minimal fraction meeting the own-grain bar");
				Assert::AreEqual(ret * t, AddBackEnergy(d.addBackFraction, t, veff, std::sqrt(t * veff)), 1e-9 * ret * t,
					L"C6 Vo>Vi split: physical correlated grain energy after add-back equals ret * T");
				Assert::IsTrue(AddBackEnergy(d.addBackFraction, vi, vo, c) > vi,
					L"C6 Vo>Vi split: total post-guard energy stays above Vi (restored scene detail preserved)");
				Assert::IsTrue(d.addBackFraction < 1.0, L"C6 Vo>Vi split: must not slam f = 1.0 wipeout");
				Assert::IsTrue(si.IsActive(StandInKind::GuardTargetUnreachable), L"C6 Vo>Vi split: unreachable energy target must be visible");
			}
			// Restored-texture split with target above input energy (Vo > Vi, T > Vi): still unreachable -> f = 1 and visible flag.
			{
				StandInRegistry si;
				const TdGuardPort::Decision d = TdGuardPort::EvaluateQuadrature(35.0, 105.0, 45.0, 40.0, 8.1, &si);
				Assert::IsTrue(d.violated && d.unreachable, L"C6 Vo>Vi with T>Vi must flag unreachable");
				Assert::AreEqual(1.0, d.addBackFraction, 0.0, L"C6 Vo>Vi unreachable -> f = 1");
				Assert::IsTrue(si.IsActive(StandInKind::GuardTargetUnreachable), L"C6 Vo>Vi unreachable must be visible");
			}
			// Unreachable: R > A(1) = Vi -> f = 1 and a visible flag (no silent cap).
			{
				StandInRegistry si;
				const TdGuardPort::Decision d = TdGuardPort::EvaluateQuadrature(10.0, 1.0, 0.0, 40.0, 1.0, &si);
				Assert::IsTrue(d.violated && d.unreachable, L"C6: target above Vi must flag unreachable");
				Assert::AreEqual(1.0, d.addBackFraction, 0.0, L"C6: unreachable -> f = 1");
				Assert::IsTrue(si.IsActive(StandInKind::GuardTargetUnreachable), L"C6: unreachable must be visible");
			}
			// Non-finite: violated, f = 1 (as today), NonFiniteClosure visible.
			{
				StandInRegistry si;
				const double nan = std::numeric_limits<double>::quiet_NaN();
				const TdGuardPort::Decision d = TdGuardPort::EvaluateQuadrature(nan, 1.0, 0.0, 1.0, 1.0, &si);
				Assert::IsTrue(d.violated, L"C6: non-finite -> violated");
				Assert::AreEqual(1.0, d.addBackFraction, 0.0, L"C6: non-finite -> f = 1");
				Assert::IsTrue(si.IsActive(StandInKind::NonFiniteClosure), L"C6: non-finite must be visible");
			}
			// Wrapper: Evaluate(Vi, Vo) == EvaluateQuadrature(Vi, Vo, sqrt(Vi Vo), Vi, Vo) (exactly the old result).
			for (double vf : voFracs)
			{
				const double vi = 100.0;
				const double vo = vf * vi;
				const TdGuardPort::Decision a = TdGuardPort::Evaluate(vi, vo, nullptr);
				const TdGuardPort::Decision b = TdGuardPort::EvaluateQuadrature(vi, vo, std::sqrt(vi * vo), vi, vo, nullptr);
				Assert::AreEqual(a.violated, b.violated, L"C6 wrapper: violated");
				Assert::AreEqual(a.addBackFraction, b.addBackFraction, 1e-12, L"C6 wrapper: fraction");
			}
			// Negative control (Rule 3): the linear (correlated) fraction on decorrelated operands misses R.
			{
				const TdGuardPort::Decision lin = TdGuardPort::Evaluate(1.0, 0.49, nullptr);
				const double a = AddBackEnergy(lin.addBackFraction, 1.0, 0.49, 0.0);
				Assert::IsTrue(std::fabs(a - ret) > 1e-3, Fmt("C6 negative control: linear law on C = 0 gives %.4f", a).c_str());
			}
		}

		// ---- C6 decorrelated re-pin of TdV2ConfigMetricsTests:225 (Vi = 100, Vo = 64, C = 0). ----
		TEST_METHOD(PtdB_C6_DecorrelatedOperandsRestoreExactlyTheBar)
		{
			const double vi = 100.0;
			const double vo = 64.0;
			const TdGuardPort::Decision d = TdGuardPort::EvaluateQuadrature(vi, vo, 0.0, vi, vo, nullptr);
			const double req = TdGuardPort::kMinVarianceRetention * vi;
			Assert::IsTrue(d.violated, L"C6: 20 % RMS drop must violate");
			Assert::AreEqual(req, AddBackEnergy(d.addBackFraction, vi, vo, 0.0), 1e-9 * req, L"C6: decorrelated energy == 0.9604 Vi");
		}

		// ---- A-M3 / B-M6: grain-domain branches of EvaluateQuadrature on an explicit sample-level fixture. ----
		// Independent ground truth: the restored operand r(f) = (1 - f) outH + f inH is formed sample by sample and
		// measured directly (own grain = squared projection on the known grain field G, total energy = mean(r^2));
		// the truth fractions come from bisection on those measurements, never from the production closed forms.
		// Contract (TdV2StandIns.h): f = min(fE, fBar) where fE meets the C6 total-energy target R and fBar is the
		// minimal fraction lifting own grain to the 0.9604 T bar; R > Vi is ALWAYS flagged unreachable and visible.
		TEST_METHOD(PtdB_C6_GrainDomainBranchesMatchSampleLevelTruthWithNegativeControls)
		{
			const double ret = TdGuardPort::kMinVarianceRetention;

			// (A-M3a) Restored texture far above the input: R > Vi, grain domain. Visible unreachable + own-grain bar.
			{
				const GrainSceneFixture fx(10.0, 0.9, 25.0, 96.9, 0.4);
				StandInRegistry si;
				const TdGuardPort::Decision d = TdGuardPort::EvaluateQuadrature(fx.vi, fx.vo, fx.c, fx.t, fx.veff, &si);
				const double required = fx.vo + (ret * fx.t - fx.veff);
				Assert::IsTrue(required > fx.vi, L"fixture precondition: R > Vi (energy target unreachable)");
				Assert::IsTrue(fx.veff < fx.vo && fx.t <= fx.vi, L"fixture precondition: grain domain");
				Assert::IsTrue(d.violated, L"A-M3a: violated");
				Assert::IsTrue(d.unreachable, L"A-M3a: R > Vi must set Decision::unreachable (never a silent regime switch)");
				Assert::IsTrue(si.IsActive(StandInKind::GuardTargetUnreachable), L"A-M3a: GuardTargetUnreachable must be visible");
				const double fBar = fx.MinimalBarFraction(ret);
				Assert::AreEqual(fBar, d.addBackFraction, kBisectTol,
					Fmt("A-M3a: f %.12f must equal the sample-level minimal own-grain-bar fraction %.12f", d.addBackFraction, fBar).c_str());
				Assert::IsTrue(fx.OwnGrainEnergy(d.addBackFraction) >= ret * fx.t * (1.0 - kBisectTol), L"A-M3a: own-grain bar met");
				// Negative control (same input): the naive full add-back (f = 1) wipes every output-only detail sample
				// and overshoots the own-grain bar, while the production fraction keeps output-only detail.
				Assert::IsTrue(fx.OutputOnlyDetailEnergy(1.0) <= kBisectTol * fx.so, L"neg control: f = 1 wipes output-only detail");
				Assert::IsTrue(fx.OwnGrainEnergy(1.0) - ret * fx.t > (1.0 - ret) * fx.t * 0.5,
					L"neg control: f = 1 overshoots the own-grain bar");
				Assert::IsTrue(fx.OutputOnlyDetailEnergy(d.addBackFraction) > fx.OutputOnlyDetailEnergy(1.0) + kBisectTol * fx.so,
					L"A-M3a: production keeps output-only detail the naive f = 1 wipes");
			}

			// (A-M3b) Reachable, So < Si, decorrelated scene: the energy root overshoots the own-grain bar.
			// The pre-fix switch (Vo - Veff) > (Vi - T) does not fire here and returned the energy root.
			{
				const GrainSceneFixture fx(10.0, 0.9, 40.0, 30.0, 0.0);
				StandInRegistry si;
				const TdGuardPort::Decision d = TdGuardPort::EvaluateQuadrature(fx.vi, fx.vo, fx.c, fx.t, fx.veff, &si);
				const double required = fx.vo + (ret * fx.t - fx.veff);
				Assert::IsTrue(required <= fx.vi, L"fixture precondition: R <= Vi (energy target reachable)");
				Assert::IsTrue(fx.vo - fx.veff < fx.vi - fx.t, L"fixture precondition: So < Si (outside the pre-fix switch)");
				const double fE = fx.EnergyFraction(required);
				const double fBar = fx.MinimalBarFraction(ret);
				// Negative control (same input): the energy-law fraction over-adds own grain above the bar by more than the
				// numerical guard, and wipes more output-only detail than the minimal bar fraction.
				Assert::IsTrue(fx.OwnGrainEnergy(fE) - ret * fx.t > 100.0 * kBisectTol * fx.t,
					Fmt("neg control: energy-law f %.6f gives own grain %.6f above the bar %.6f", fE, fx.OwnGrainEnergy(fE), ret * fx.t).c_str());
				Assert::IsTrue(fx.OutputOnlyDetailEnergy(fE) < fx.OutputOnlyDetailEnergy(fBar), L"neg control: energy law wipes more detail");
				Assert::IsTrue(d.violated && !d.unreachable, L"A-M3b: violated, reachable");
				Assert::IsFalse(si.IsActive(StandInKind::GuardTargetUnreachable), L"A-M3b: reachable must not flag unreachable");
				Assert::AreEqual((std::min)(fE, fBar), d.addBackFraction, kBisectTol,
					Fmt("A-M3b: f %.12f != min(fE %.12f, fBar %.12f)", d.addBackFraction, fE, fBar).c_str());
			}

			// (A-M3b) Energy law kept where it does not overshoot: So < Si, scene fully carried (Cs = So).
			{
				const GrainSceneFixture fx(10.0, 0.9, 40.0, 30.0, std::sqrt(30.0 / 40.0));
				const TdGuardPort::Decision d = TdGuardPort::EvaluateQuadrature(fx.vi, fx.vo, fx.c, fx.t, fx.veff, nullptr);
				const double required = fx.vo + (ret * fx.t - fx.veff);
				const double fE = fx.EnergyFraction(required);
				const double fBar = fx.MinimalBarFraction(ret);
				Assert::IsTrue(fE < fBar, L"fixture precondition: energy law under the bar fraction (scene gains energy)");
				Assert::AreEqual(fE, d.addBackFraction, kBisectTol, L"A-M3b: C6 energy law kept when it does not overshoot");
				Assert::AreEqual(required, fx.TotalEnergy(d.addBackFraction), 1e-9 * required, L"A-M3b: A(f) == R on samples");
			}

			// (A-M3b) Continuity across the pre-fix switch So = Si (here Cs = So / 2 < So, so fE > fBar at the switch).
			// A continuous law changes by O(delta) between So = Si (1 -/+ delta): halving delta halves the change (ratio 1/2);
			// a jump J keeps the change at J + O(delta) (ratio -> 1). 3/4 is the midpoint of the two regimes.
			{
				const double siE = 40.0;
				const double delta = 1e-3;
				auto lawAt = [&](double soE, bool naiveSwitch) {
					const GrainSceneFixture fx(10.0, 0.9, siE, soE, 0.5 * std::sqrt(soE / siE));
					const double required = fx.vo + (ret * fx.t - fx.veff);
					Assert::IsTrue(required <= fx.vi, L"fixture precondition: continuity points are reachable");
					if (naiveSwitch)
					{
						// Negative control: the pre-fix switched law on the same input (energy root unless So > Si).
						const double fE = fx.EnergyFraction(required);
						return (fx.vo - fx.veff > fx.vi - fx.t) ? (std::min)(fE, fx.MinimalBarFraction(ret)) : fE;
					}
					return TdGuardPort::EvaluateQuadrature(fx.vi, fx.vo, fx.c, fx.t, fx.veff, nullptr).addBackFraction;
				};
				auto change = [&](double dl, bool naive) { return std::fabs(lawAt(siE * (1.0 + dl), naive) - lawAt(siE * (1.0 - dl), naive)); };
				const double naive1 = change(delta, true);
				const double naive2 = change(2.0 * delta, true);
				Assert::IsTrue(naive1 > 0.75 * naive2 + kBisectTol,
					Fmt("neg control: switched law must jump at So = Si (change %.3e vs %.3e)", naive1, naive2).c_str());
				const double prod1 = change(delta, false);
				const double prod2 = change(2.0 * delta, false);
				Assert::IsTrue(prod1 <= 0.75 * prod2 + kBisectTol,
					Fmt("A-M3b: production law must be continuous across So = Si (change %.3e vs %.3e)", prod1, prod2).c_str());
			}
		}

		// ---- C7: DilateCellFractions3x3 = clamped 3x3 max over finite, non-excluded sources. ----
		TEST_METHOD(PtdB_C7_DilateCellFractions3x3IsClampedMaxOverValidSources)
		{
			const int cw = 5;
			const int ch = 4;
			std::vector<double> frac(static_cast<size_t>(cw * ch), 0.0);
			std::vector<uint8_t> excl(frac.size(), 0u);
			frac[static_cast<size_t>(1 * cw + 2)] = 0.8;   // isolated violating cell (2, 1)
			frac[static_cast<size_t>(3 * cw + 0)] = 0.5;   // corner-adjacent cell (0, 3): clamped neighbourhood
			frac[static_cast<size_t>(3 * cw + 4)] = 0.9;   // excluded source (non-finite statistics) at (4, 3)
			excl[static_cast<size_t>(3 * cw + 4)] = 1u;
			frac[static_cast<size_t>(0 * cw + 4)] = std::numeric_limits<double>::quiet_NaN();
			const std::vector<double> out = DilateCellFractions3x3(frac, excl, cw, ch);
			Assert::AreEqual(frac.size(), out.size(), L"C7: output size");
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					double expect = 0.0;
					for (int dy = -1; dy <= 1; ++dy)
					{
						for (int dx = -1; dx <= 1; ++dx)
						{
							const int nx = (std::max)(0, (std::min)(cw - 1, cx + dx));
							const int ny = (std::max)(0, (std::min)(ch - 1, cy + dy));
							const size_t n = static_cast<size_t>(ny * cw + nx);
							if (excl[n] == 0u && std::isfinite(frac[n]))
								expect = (std::max)(expect, frac[n]);
						}
					}
					const size_t c = static_cast<size_t>(cy * cw + cx);
					Assert::IsTrue(std::isfinite(out[c]), L"C7: dilated fraction must be finite");
					Assert::AreEqual(expect, out[c], 0.0, Fmt("C7: cell (%.0f, %.0f) dilated value", cx, cy).c_str());
				}
			}
			// Property (spec): every finite, non-excluded cell keeps at least its own fraction.
			Assert::AreEqual(0.8, out[static_cast<size_t>(1 * cw + 2)], 0.0, L"C7: violating cell keeps its fraction");
			Assert::AreEqual(0.0, out[static_cast<size_t>(3 * cw + 2)], 0.0, L"C7: the excluded 0.9 source never spreads");
			// Negative control: the raw bilinear tent on the undilated field gives the isolated cell's corner pixel less.
			const double tent = SpatialBilinearWeight(frac.data(), cw, ch, 2.0 * 16.0, 1.0 * 16.0, 16);
			Assert::IsTrue(!(tent >= 0.8), L"C7 negative control: undilated tent at the cell corner is below the fraction");
		}

		// ---- C1: SelectP4ScratchRefSlot never returns the anchored carry slot. ----
		TEST_METHOD(PtdB_C1_SelectP4ScratchRefSlotAvoidsAnchoredCarryIndex)
		{
			static_assert(kMaxGpuRefs >= 2, "C1 needs a spare reference slot");
			Assert::AreEqual(0, Detail::SelectP4ScratchRefSlot(-1), L"C1: no anchor -> slot 0");
			for (int idx = 0; idx < kMaxGpuRefs; ++idx)
			{
				const int s = Detail::SelectP4ScratchRefSlot(idx);
				Assert::IsTrue(s >= 0 && s < kMaxGpuRefs, L"C1: slot in range");
				Assert::AreNotEqual(idx, s, L"C1: scratch slot must differ from anchoredCarryRefIdx");
				const int lowest = idx == 0 ? 1 : 0;
				Assert::AreEqual(lowest, s, L"C1: lowest index != anchoredCarryRefIdx");
			}
		}

		// ---- Result fields + StandInKind contract. ----
		TEST_METHOD(PtdB_ResultFieldsAndStandInKindsExistWithVisibleNames)
		{
			const FrameProcessResult a{};
			const GpuProcessResult b{};
			const ChromaProcessResult c{};
			const ChromaGpuProcessResult d{};
			Assert::IsTrue(a.guardUnreachableCells == 0u && a.noSplitCarrySkips == 0u && !a.noSplitFineBandUntouched);
			Assert::IsTrue(b.guardUnreachableCells == 0u && b.noSplitCarrySkips == 0u && !b.noSplitFineBandUntouched);
			Assert::IsTrue(c.guardUnreachableCells == 0u && c.noSplitCarrySkips == 0u && !c.noSplitFineBandUntouched);
			Assert::IsTrue(d.guardUnreachableCells == 0u && d.noSplitCarrySkips == 0u && !d.noSplitFineBandUntouched);

			const StandInKind added[] = {
				StandInKind::NoSplitCarryAndBankSkipped,
				StandInKind::NoSplitFineBandUntouched,
				StandInKind::GuardTargetUnreachable
			};
			// Appended after the last c9a7edae8 value, followed only by FP4 FaceMaskAbsent before Count.
			Assert::IsTrue(static_cast<size_t>(StandInKind::AnchorHomographyChainAbsent) < static_cast<size_t>(added[0]));
			Assert::AreEqual(static_cast<size_t>(added[0]) + 1u, static_cast<size_t>(added[1]), L"P-TD kinds contiguous");
			Assert::AreEqual(static_cast<size_t>(added[1]) + 1u, static_cast<size_t>(added[2]), L"P-TD kinds contiguous");
			Assert::AreEqual(static_cast<size_t>(added[2]) + 1u, static_cast<size_t>(StandInKind::FaceMaskAbsent),
				L"FP4 FaceMaskAbsent follows GuardTargetUnreachable");
			Assert::AreEqual(static_cast<size_t>(StandInKind::Count), static_cast<size_t>(StandInKind::FaceMaskAbsent) + 1u,
				L"FaceMaskAbsent sits directly before Count");
			std::set<std::string> keys;
			for (size_t k = 0; k < static_cast<size_t>(StandInKind::Count); ++k)
			{
				const StandInKind kind = static_cast<StandInKind>(k);
				const StandInMeta& meta = MetaOf(kind);
				Assert::IsTrue(meta.catalogKey != nullptr && meta.catalogKey[0] != '\0',
					L"Every StandInKind must define a non-empty catalogKey");
				Assert::IsTrue(keys.insert(meta.catalogKey).second,
					L"StandInKind catalogKey must be unique across all entries");
			}
			Assert::AreEqual(static_cast<size_t>(StandInKind::Count), keys.size(),
				L"Unique StandInKind catalogKey count must equal StandInKind::Count");
			StandInRegistry reg;
			for (StandInKind k : added)
			{
				const StandInMeta& m = MetaOf(k);
				Assert::IsTrue(m.kind == k, L"meta table row must match its kind");
				Assert::IsTrue(m.catalogKey != nullptr && m.statusText != nullptr && std::string(m.statusText).size() > 0);
				reg.Engage(k);
			}
			const std::string summary = reg.FormatStatusSummary();
			for (StandInKind k : added)
				Assert::IsTrue(summary.find(MetaOf(k).statusText) != std::string::npos, L"new stand-in visible in the summary");
		}

		// ---- E4: the owner's grain-gain bound is the production constant of both modules. ----
		TEST_METHOD(PtdB_E4_GrainGainBoundIsOwnerBoundInBothModules)
		{
			Assert::AreEqual(kOwnerGrainGainBound, TextureRestore::kGrainGainBound, 0.0, L"E4: TextureRestore::kGrainGainBound");
			Assert::AreEqual(kOwnerGrainGainBound, DetailPulse::kGrainGainBound, 0.0, L"E4: DetailPulse::kGrainGainBound");
			Assert::IsTrue(1.0 + TextureRestore::kGrainGainBound < TextureRestore::kCapMax, L"E4: bound below the user cap range");
			Assert::IsTrue(1.0 + DetailPulse::kGrainGainBound < DetailPulse::kCapMax, L"E4: bound below the user cap range");
		}

		// ---- C8 / C8b visibility (CPU): counters, flags and stand-in reasons on a no-split frame; silent on a split frame. ----
		TEST_METHOD(PtdB_C8_NoSplitCountersFlagsAndStandInReasonsAreVisibleCpu)
		{
			const int w = 64;
			const int h = 64;
			const int cw = w / kCanonicalBlockPx;
			const int ch = h / kCanonicalBlockPx;
			TdV2Plane pic(w, h, 0.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
					pic.at(x, y) = 460.0 + 40.0 * std::sin(x / 5.0) * std::cos(y / 7.0) + ((x * 7 + y * 13) % 9) - 4.0;
			}
			const CellMotionField still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableLongAnchor = false;
			cfg.enableCarryForward = true;
			cfg.enableAnchoredCarry = true;
			cfg.enableDpbDetailBankV2 = true;
			cfg.enableA2eEmpiricalPrior = false;
			for (bool split : { true, false })
			{
				TdV2ReferenceEngine eng(cfg);
				FrameProcessInput in;
				in.seq = 1;
				in.receivedY = pic;
				in.hasCleanSplit = split;
				if (split)
					in.cleanY = pic;
				in.activeRect = ActiveRect::Full(w, h);
				in.isConfirmedPeak = true;
				in.carryMotion = still;
				in.hasCarryMotion = true;
				StandInRegistry si;
				const FrameProcessResult r = eng.ProcessFrame(in, &si);
				if (split)
				{
					Assert::AreEqual(static_cast<size_t>(0), r.noSplitCarrySkips, L"C8: a split frame suppresses nothing");
					Assert::IsFalse(r.noSplitFineBandUntouched, L"C8b: a split frame repairs H");
					Assert::IsFalse(si.IsActive(StandInKind::NoSplitCarryAndBankSkipped), L"C8: no reason on a split frame");
					Assert::IsTrue(eng.HasCarry() && eng.HasAnchor(), L"C8 control: split seed writes carry and anchor");
				}
				else
				{
					// Seed frame writes carry AND anchor when allowed: at least 2 suppressed writes.
					Assert::IsTrue(r.noSplitCarrySkips >= 2u, L"C8: suppressed carry/anchor writes must be counted");
					Assert::IsTrue(r.noSplitFineBandUntouched, L"C8b: no-split frame must report its fine band untouched");
					Assert::IsFalse(r.realTimeLmOnlyActive, L"C8b: realTimeLmOnlyActive keeps its config meaning");
					Assert::IsTrue(si.IsActive(StandInKind::NoSplitCarryAndBankSkipped), L"C8: visible stand-in reason");
					Assert::IsTrue(si.IsActive(StandInKind::NoSplitFineBandUntouched), L"C8b: visible stand-in reason");
					Assert::IsFalse(eng.HasCarry() || eng.HasAnchor(), L"C8: nothing written");
				}
			}
		}
	};
}
}
