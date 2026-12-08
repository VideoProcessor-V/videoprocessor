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

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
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
			// slamming unreachable f = 1.0 and wiping recovered scene detail.
			{
				StandInRegistry si;
				const double vi = 35.0;
				const double vo = 105.0;
				const double c = 45.0;
				const double t = 10.0;
				const double veff = 8.1; // sqrt(veff)/sqrt(t) = 0.90 < 0.98
				const TdGuardPort::Decision d = TdGuardPort::EvaluateQuadrature(vi, vo, c, t, veff, &si);
				const double expectedF = (std::sqrt(ret * t) - std::sqrt(veff)) / (std::sqrt(t) - std::sqrt(veff));
				Assert::IsTrue(d.violated && !d.unreachable, L"C6 Vo>Vi split: violated but reachable in grain domain");
				Assert::AreEqual(expectedF, d.addBackFraction, 1e-12, L"C6 Vo>Vi split: exact grain-amplitude fraction");
				Assert::AreEqual(ret * t, AddBackEnergy(d.addBackFraction, t, veff, std::sqrt(t * veff)), 1e-9 * ret * t,
					L"C6 Vo>Vi split: physical correlated grain energy after add-back equals ret * T");
				Assert::IsTrue(AddBackEnergy(d.addBackFraction, vi, vo, c) > vi,
					L"C6 Vo>Vi split: total post-guard energy stays above Vi (restored scene detail preserved)");
				Assert::IsTrue(d.addBackFraction < 1.0, L"C6 Vo>Vi split: must not slam f = 1.0 wipeout");
				Assert::IsFalse(si.IsActive(StandInKind::GuardTargetUnreachable), L"C6 Vo>Vi split: must not falsely flag unreachable");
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
				if (kind == StandInKind::ChromaGridDetector)
					continue;
				keys.insert(MetaOf(kind).catalogKey);
			}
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
