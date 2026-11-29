// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD v2 metrics package D (design note C23, lead log DUP-5): the ONE P5 0.5-4 Hz flicker implementation in
// TdV2Metrics.h and the veto seam index. CPU only.
//
// Identity: the golden values below were produced by VERBATIM copies of the two pre-fold implementations at
// r2/td-opt 6e4ad2c0a (TdV2RealClipEvalTests.cpp ComputeFlickerBandEnergy05To4Hz and the TdV2UpgradeCpuTests.cpp
// compute05To4HzEnergy lambda) on the fixed synthetic inputs built here (scratch generator, x64 cl /O2 /fp:precise,
// recorded in C:\dev\gemini-handoff\reviews\2026-11-28_td-metrics-coder-log.md). The ME fold reproduced every value
// bit for bit there and in the test DLL; the assertion requires 0 ulp (audit LOW-2) and logs the distance.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/Ramp.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Metrics.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace TdV2MetricsFlickerSeamNs
	{
		using namespace TdV2;

		constexpr double kPiLocal = 3.14159265358979323846;

		std::wstring WFmt(const char* fmt, double a, double b = 0.0, double c = 0.0)
		{
			char buf[512];
			std::snprintf(buf, sizeof(buf), fmt, a, b, c);
			return std::wstring(buf, buf + std::strlen(buf));
		}

		uint64_t UlpDistance(double a, double b)
		{
			int64_t ia, ib;
			std::memcpy(&ia, &a, 8);
			std::memcpy(&ib, &b, 8);
			if (ia < 0) ia = static_cast<int64_t>(0x8000000000000000ull) - ia;
			if (ib < 0) ib = static_cast<int64_t>(0x8000000000000000ull) - ib;
			return ia > ib ? static_cast<uint64_t>(ia - ib) : static_cast<uint64_t>(ib - ia);
		}

		// The synthetic inputs (identical text in the golden generator).
		uint32_t LcgNext(uint32_t& s) { s = s * 1664525u + 1013904223u; return s; }

		std::vector<double> MakeSyntheticPlane(int w, int h, int t, double fps, double pumpHz, double pumpAmp, uint32_t& rng)
		{
			std::vector<double> p(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double noise = (static_cast<double>(LcgNext(rng) >> 8) / 16777216.0 - 0.5) * 4.0;
					p[static_cast<size_t>(y) * w + x] = 512.0 + 30.0 * std::sin(0.23 * x + 0.17 * y) +
						pumpAmp * std::sin(2.0 * kPiLocal * pumpHz * static_cast<double>(t) / fps + 0.05 * (x + y)) + noise;
				}
			return p;
		}

		FlickerBandReport RunMe(const std::vector<std::vector<double>>& planes, const std::vector<const double*>& refs,
			int w, int h, double fps)
		{
			std::vector<const double*> pp;
			for (const auto& p : planes) pp.push_back(p.data());
			return ComputeFlickerBandEnergyOfPlanes(pp.data(), refs.data(), planes.size(), w, h, 16, fps);
		}

		void AssertGolden(const char* name, double golden, const FlickerBandReport& r)
		{
			Assert::IsTrue(r.valid, L"flicker report invalid on a golden case");
			const uint64_t ulps = UlpDistance(golden, r.energy);
			char buf[256];
			std::snprintf(buf, sizeof(buf), "%s golden=%a me=%a ulp=%llu bins=%zu cells=%zu\n", name, golden, r.energy,
				static_cast<unsigned long long>(ulps), r.binCount, r.cellCount);
			Logger::WriteMessage(buf);
			Assert::IsTrue(ulps == 0u, std::wstring(buf, buf + std::strlen(buf)).c_str());
		}

		// A delta plane over a cw x ch cell grid of cellPx cells with cell column 0 vetoed; `profile(j)` gives the delta
		// at local column j of the first active column (column 1); further columns hold `level`.
		template <class F>
		std::vector<double> MakeVetoStripDelta(int cw, int ch, int cellPx, double level, F profile)
		{
			const int w = cw * cellPx, h = ch * cellPx;
			std::vector<double> d(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = cellPx; x < w; ++x)
					d[static_cast<size_t>(y) * w + x] = (x < 2 * cellPx) ? profile(x - cellPx) : level;
			return d;
		}

		std::vector<double> VetoColumnZero(int cw, int ch)
		{
			std::vector<double> wt(static_cast<size_t>(cw) * static_cast<size_t>(ch), 1.0);
			for (int cy = 0; cy < ch; ++cy) wt[static_cast<size_t>(cy) * cw] = 0.0;
			return wt;
		}

		TEST_CLASS(TdV2MetricsFlickerSeamTests)
		{
		public:
			// Former caller 1 (TdV2RealClipEvalTests.cpp): per-frame masters, partial edge cells, fps-derived bins.
			TEST_METHOD(FlickerFoldMatchesRealClipCallerGolden)
			{
				struct Case { const char* name; int w, h, T; double fps, pumpHz, pumpAmp; uint32_t seed; double golden; size_t bins; };
				const Case cases[] = {
					{ "RC1", 40, 24, 30, 23.976, 1.3, 5.0, 11u, 0x1.6525eb348c68fp+2, 5u }, // k = 1..5 (0.80..4.00 Hz), partial cells
					{ "RC2", 64, 48, 48, 24.0, 2.0, 3.0, 22u, 0x1.042d4ef8208abp+1, 8u },   // bins on both band edges (0.5, 4.0 Hz)
					{ "RC3", 48, 32, 16, 25.0, 3.0, 4.0, 33u, 0x1.bfb7138c91750p+1, 2u },   // 1.5625, 3.125 Hz
				};
				for (const Case& c : cases)
				{
					uint32_t rngP = c.seed, rngM = c.seed + 1000u;
					std::vector<std::vector<double>> planes, masters;
					for (int t = 0; t < c.T; ++t)
					{
						planes.push_back(MakeSyntheticPlane(c.w, c.h, t, c.fps, c.pumpHz, c.pumpAmp, rngP));
						masters.push_back(MakeSyntheticPlane(c.w, c.h, t, c.fps, c.pumpHz, 0.0, rngM));
					}
					std::vector<const double*> refs;
					for (const auto& m : masters) refs.push_back(m.data());
					const FlickerBandReport r = RunMe(planes, refs, c.w, c.h, c.fps);
					AssertGolden(c.name, c.golden, r);
					Assert::AreEqual(c.bins, r.binCount);
				}
			}

			// Former caller 2 (TdV2UpgradeCpuTests.cpp): one still master, 96 x 64, T = 48 at 24 fps = bins k = 1..8.
			TEST_METHOD(FlickerFoldMatchesUpgradeCallerGolden)
			{
				struct Case { const char* name; double pumpHz, pumpAmp; uint32_t seed; double golden; };
				const Case cases[] = {
					{ "UP1", 3.0, 2.0, 44u, 0x1.cd39b6e749050p-1 },
					{ "UP2", 0.5, 6.0, 55u, 0x1.03632db8da3a1p+3 },
				};
				for (const Case& c : cases)
				{
					uint32_t rngP = c.seed, rngM = c.seed + 1000u;
					const std::vector<double> master = MakeSyntheticPlane(96, 64, 0, 24.0, c.pumpHz, 0.0, rngM);
					std::vector<std::vector<double>> seq;
					for (int t = 0; t < 48; ++t) seq.push_back(MakeSyntheticPlane(96, 64, t, 24.0, c.pumpHz, c.pumpAmp, rngP));
					const std::vector<const double*> refs(48, master.data());
					const FlickerBandReport r = RunMe(seq, refs, 96, 64, 24.0);
					AssertGolden(c.name, c.golden, r);
					Assert::AreEqual(static_cast<size_t>(8), r.binCount, L"T = 48 at 24 fps must give exactly k = 1..8");
					Assert::AreEqual(static_cast<size_t>(24), r.cellCount);
				}
			}

			TEST_METHOD(FlickerBandFailsClosedAndCountsBins)
			{
				// A pure 2 Hz cell-mean pump in one cell: all energy sits in bin k = 4 (T = 48, 24 fps).
				const size_t T = 48, nCells = 2;
				std::vector<double> s(T * nCells, 0.0);
				for (size_t t = 0; t < T; ++t) s[t * nCells] = std::cos(2.0 * kPiLocal * 4.0 * static_cast<double>(t) / 48.0);
				const FlickerBandReport r = ComputeFlickerBandEnergy(s.data(), T, nCells, 24.0);
				Assert::IsTrue(r.valid);
				// |X_4|^2 / T^2 = (T/2)^2 / T^2 = 1/4 for the one cell, / nCells = 1/8.
				Assert::IsTrue(std::fabs(r.energy - 0.125) < 1e-12, WFmt("pure tone energy %.15g != 0.125", r.energy).c_str());
				// Out of band (T = 4 at 24 fps: only k = 1..2 = 6, 12 Hz): explicit invalid, energy 0.
				const FlickerBandReport oob = ComputeFlickerBandEnergy(s.data(), 4, nCells, 24.0);
				Assert::IsFalse(oob.valid);
				Assert::AreEqual(static_cast<size_t>(0), oob.binCount);
				Assert::AreEqual(0.0, oob.energy);
				Assert::IsFalse(ComputeFlickerBandEnergy(s.data(), T, nCells, 0.0).valid, L"fps 0 must be invalid");
				std::vector<double> bad = s;
				bad[5] = std::numeric_limits<double>::quiet_NaN();
				const FlickerBandReport nf = ComputeFlickerBandEnergy(bad.data(), T, nCells, 24.0);
				Assert::IsFalse(nf.valid);
				Assert::AreEqual(static_cast<size_t>(1), nf.nonFiniteCount);
				Assert::AreEqual(0.0, nf.energy);
			}

			TEST_METHOD(SeamHardPerCellStepGivesHighIndex)
			{
				constexpr int cw = 4, ch = 2, cp = 16;
				const std::vector<double> d = MakeVetoStripDelta(cw, ch, cp, 6.0, [](int) { return 6.0; });
				const std::vector<double> wt = VetoColumnZero(cw, ch);
				const VetoSeamReport r = EvaluateVetoSeams(d.data(), cw * cp, ch * cp, wt.data(), cp);
				Assert::IsTrue(r.valid && r.measured);
				Assert::AreEqual(1.0, r.seamIndex, L"a hard step next to flat cells must score exactly 1");
				Assert::AreEqual(static_cast<size_t>(ch * cp), r.seamPairCount, L"one horizontal seam pair per row");
				Assert::AreEqual(static_cast<size_t>(0), r.seamPairCountV);
				Assert::AreEqual(static_cast<size_t>(ch * 2 * cp * (cp - 1)), r.interiorPairCount, L"interior pairs of the feather column");
				Assert::AreEqual(static_cast<size_t>(ch), r.vetoedCellCount);
			}

			TEST_METHOD(SeamC1RampGivesLowIndexAndC0RampHalf)
			{
				constexpr int cw = 4, ch = 2, cp = 16;
				const std::vector<double> wt = VetoColumnZero(cw, ch);
				const double c = 6.0;
				// One-cell C1 ramp (RampMath::Smoothstep, the one smoothstep) at pixel centres, 0 -> c across the feather cell.
				const std::vector<double> dC1 = MakeVetoStripDelta(cw, ch, cp, c, [&](int j)
				{
					return c * RampMath::Smoothstep(0.0, 1.0, (j + 0.5) / cp);
				});
				const VetoSeamReport r1 = EvaluateVetoSeams(dC1.data(), cw * cp, ch * cp, wt.data(), cp);
				// C0 linear control: the edge step c / cp equals every interior horizontal step, so S = 0.5 exactly.
				const std::vector<double> dC0 = MakeVetoStripDelta(cw, ch, cp, c, [&](int j) { return c * (j + 1) / cp; });
				const VetoSeamReport r0 = EvaluateVetoSeams(dC0.data(), cw * cp, ch * cp, wt.data(), cp);
				char buf[160];
				std::snprintf(buf, sizeof(buf), "seam index C1 ramp=%.6g C0 ramp=%.6g\n", r1.seamIndex, r0.seamIndex);
				Logger::WriteMessage(buf);
				Assert::IsTrue(r1.valid && r1.measured && r0.valid && r0.measured);
				Assert::IsTrue(std::fabs(r0.seamIndex - 0.5) < 1e-12, WFmt("C0 ramp index %.15g != 0.5", r0.seamIndex).c_str());
				// Bound: the C1 edge step is c * S(1 / (2 cp)) ~ 3c / (4 cp^2) against interior steps ~ c / cp, so
				// S ~ 0.5 / cp^2 ~ 0.002 at cp = 16; 0.01 leaves a 5x margin and is 50x below the C0 control.
				Assert::IsTrue(r1.seamIndex < 0.01, WFmt("C1 ramp index %.6g must be < 0.01", r1.seamIndex).c_str());
				Assert::AreEqual(r0.seamPairCount, r1.seamPairCount);
			}

			// Audit MEDIUM-1: S is a same-content A/B measure. On a textured delta (DC 2 + fixed-seed uniform white noise,
			// sigma 3) the ranking hard veto > C0 ramp > C1 feather must hold, while the hard cut itself lands well below 1
			// (expectation (s^2 + m^2) / (3 s^2 + m^2) = 13 / 31 ~ 0.42; 32 seam pairs give ~0.51 here). The (0.25, 0.75)
			// window is that expectation with room for the sampling spread of 32 pairs; it pins "not 1", not a threshold.
			TEST_METHOD(SeamTexturedDeltaRanksHardOverC0OverC1AndHardCutIsWellBelowOne)
			{
				constexpr int cw = 4, ch = 2, cp = 16, w = cw * cp, h = ch * cp;
				const std::vector<double> wt = VetoColumnZero(cw, ch);
				uint32_t rng = 77u;
				std::vector<double> tex(static_cast<size_t>(w) * h);
				for (double& v : tex)
					v = 2.0 + (static_cast<double>(LcgNext(rng) >> 8) / 16777216.0 - 0.5) * 2.0 * 3.0 * std::sqrt(3.0);
				auto run = [&](int mode)
				{
					std::vector<double> d(tex.size(), 0.0); // vetoed column stays 0
					for (int y = 0; y < h; ++y)
						for (int x = cp; x < w; ++x)
						{
							const int j = x - cp;
							double g = 1.0;
							if (x < 2 * cp)
								g = (mode == 0) ? 1.0 : (mode == 1 ? (j + 1.0) / cp : RampMath::Smoothstep(0.0, 1.0, (j + 0.5) / cp));
							d[static_cast<size_t>(y) * w + x] = g * tex[static_cast<size_t>(y) * w + x];
						}
					return EvaluateVetoSeams(d.data(), w, h, wt.data(), cp);
				};
				const VetoSeamReport hard = run(0), c0 = run(1), c1 = run(2);
				char buf[200];
				std::snprintf(buf, sizeof(buf), "textured seam index hard=%.6f C0=%.6f C1=%.6g\n", hard.seamIndex, c0.seamIndex, c1.seamIndex);
				Logger::WriteMessage(buf);
				Assert::IsTrue(hard.valid && hard.measured && c0.valid && c0.measured && c1.valid && c1.measured);
				Assert::IsTrue(hard.seamIndex > c0.seamIndex && c0.seamIndex > c1.seamIndex,
					std::wstring(buf, buf + std::strlen(buf)).c_str());
				Assert::IsTrue(hard.seamIndex > 0.25 && hard.seamIndex < 0.75,
					WFmt("textured hard cut S=%.6f must sit well below 1 (A/B-only metric)", hard.seamIndex).c_str());
			}

			TEST_METHOD(SeamFlatDeltaGivesZero)
			{
				constexpr int cw = 4, ch = 2, cp = 16;
				const std::vector<double> wt = VetoColumnZero(cw, ch);
				const std::vector<double> zero(static_cast<size_t>(cw * cp) * (ch * cp), 0.0);
				const VetoSeamReport r = EvaluateVetoSeams(zero.data(), cw * cp, ch * cp, wt.data(), cp);
				Assert::IsTrue(r.valid && r.measured, L"a flat delta with a veto edge is measured");
				Assert::AreEqual(0.0, r.seamIndex);
				Assert::AreEqual(0.0, r.seamEnergy);
				const std::vector<double> constant(zero.size(), 2.5);
				const VetoSeamReport rc = EvaluateVetoSeams(constant.data(), cw * cp, ch * cp, wt.data(), cp);
				Assert::IsTrue(rc.valid && rc.measured);
				Assert::AreEqual(0.0, rc.seamIndex, L"a constant delta has no steps");
			}

			TEST_METHOD(SeamWithoutVetoedBoundaryIsNotMeasured)
			{
				constexpr int cw = 4, ch = 2, cp = 16;
				const std::vector<double> d = MakeVetoStripDelta(cw, ch, cp, 6.0, [](int) { return 6.0; });
				const std::vector<double> allActive(static_cast<size_t>(cw * ch), 0.7);
				const VetoSeamReport ra = EvaluateVetoSeams(d.data(), cw * cp, ch * cp, allActive.data(), cp);
				Assert::IsTrue(ra.valid);
				Assert::IsFalse(ra.measured, L"no vetoed cell: not measured");
				Assert::AreEqual(static_cast<size_t>(0), ra.seamPairCount);
				Assert::AreEqual(0.0, ra.seamIndex);
				const std::vector<double> allVetoed(static_cast<size_t>(cw * ch), 0.0);
				const VetoSeamReport rv = EvaluateVetoSeams(d.data(), cw * cp, ch * cp, allVetoed.data(), cp);
				Assert::IsTrue(rv.valid);
				Assert::IsFalse(rv.measured, L"all cells vetoed: no veto / active edge, not measured");
			}

			TEST_METHOD(SeamNonFiniteOrNegativeFailsClosed)
			{
				constexpr int cw = 4, ch = 2, cp = 16;
				std::vector<double> d = MakeVetoStripDelta(cw, ch, cp, 6.0, [](int) { return 6.0; });
				std::vector<double> wt = VetoColumnZero(cw, ch);
				d[37] = std::numeric_limits<double>::infinity();
				const VetoSeamReport r = EvaluateVetoSeams(d.data(), cw * cp, ch * cp, wt.data(), cp);
				Assert::IsFalse(r.valid);
				Assert::IsFalse(r.measured);
				Assert::AreEqual(static_cast<size_t>(1), r.nonFiniteCount);
				d[37] = 6.0;
				wt[3] = -0.5;
				const VetoSeamReport rw = EvaluateVetoSeams(d.data(), cw * cp, ch * cp, wt.data(), cp);
				Assert::IsFalse(rw.valid, L"a negative weight is not a weight");
				Assert::IsFalse(EvaluateVetoSeams(nullptr, cw * cp, ch * cp, wt.data(), cp).valid);
			}
		};
	}
}
