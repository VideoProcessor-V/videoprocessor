// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// P10g C8 repeated-frame gate (floor design s15): a neighbour that repeats the current frame leaves B's set, independent-grain
// neighbours are never dropped, a frozen picture falls back to the L1+L2 gains, the setting parses with a visible problem text,
// and the fallback entry engages exactly while a repeat was dropped. CPU only, deterministic, synthetic frames. New tests only.

#include <VP-V/modules/repair/grain_split/GrainLevel.h>
#include <VP-V/core/FallbackCatalog.h>

#include <cmath>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GrainLevelRepeatGateNs
{
	using GrainSplit::Plane;

	inline void Log(const std::string& s) { Logger::WriteMessage(s.c_str()); }
	inline void Require(bool ok, const std::string& what)
	{
		if (!ok) Log("FAILED: " + what);
		const std::wstring w(what.begin(), what.end());
		Assert::IsTrue(ok, w.c_str());
	}

	constexpr int kW = 192, kH = 128, kB = 16;

	inline double Tex(double x, double y)
	{
		return 400.0 + 25.0 * std::sin(0.30 * x + 0.20 * y) + 15.0 * std::sin(0.17 * x - 0.23 * y) + 8.0 * std::sin(0.55 * x + 0.41 * y);
	}
	inline Plane Frame(double sigma, uint32_t seed)
	{
		Plane p(kW, kH);
		std::mt19937 rng(seed);
		std::normal_distribution<double> nd(0.0, 1.0);
		for (int y = 0; y < kH; ++y)
			for (int x = 0; x < kW; ++x) p.at(x, y) = Tex(x, y) + sigma * nd(rng);
		return p;
	}
	inline GrainSplit::Split Split(const Plane& y) { return GrainSplit::Compute(y, 1.0, kB); }

	struct Setup
	{
		GrainSplit::Split cur;
		GrainLevel::Result t1;
		std::vector<Plane> bands;   // bands[i] owned here; neighbours point into it
		GrainLevel::BlockField f;
	};

	// seeds: grain seed per neighbour; a seed equal to curSeed makes that neighbour an exact repeat of the current frame.
	inline GrainLevel::NeighbourResult Run(Setup& s, double sigma, uint32_t curSeed, const std::vector<uint32_t>& seeds, const GrainLevel::Params& p)
	{
		s.cur = Split(Frame(sigma, curSeed));
		s.f.Init(kW, kH, kB, 0.0, 0.0);
		s.bands.clear();
		for (uint32_t sd : seeds) s.bands.push_back(GrainLevel::BandD(Split(Frame(sigma, sd))));
		std::vector<GrainLevel::Neighbour> nb(seeds.size());
		for (size_t k = 0; k < seeds.size(); ++k) { nb[k].d = &s.bands[k]; nb[k].field = s.f; nb[k].epoch = 0; nb[k].offset = -static_cast<int>(k + 1); }
		GrainLevel::Estimator est; GrainLevel::Context c; c.sourceHz = 24.0; c.field = &s.f;
		est.Step(Split(Frame(sigma, 1)), c);
		s.t1 = est.Step(s.cur, c);
		GrainLevel::Window win; win.back = 8; win.ahead = 4;
		return GrainLevel::NeighbourWiener(s.cur, s.t1, nb, 0, win, p);
	}

	TEST_CLASS(GrainLevelRepeatGateTests)
	{
	public:
		TEST_METHOD(RepeatLeavesTheSetAndIndependentGrainStays)
		{
			Require(GrainLevel::Params().repeatGate, "default auto");
			Setup s;
			const GrainLevel::NeighbourResult on = Run(s, 2.0, 50, { 51, 50, 52, 53 }, GrainLevel::Params());
			GrainLevel::Params off; off.repeatGate = false;
			const GrainLevel::NeighbourResult no = Run(s, 2.0, 50, { 51, 50, 52, 53 }, off);
			Log("gate on: dropped " + std::to_string(on.droppedRepeat) + " used " + std::to_string(on.usedNeighbours) + " | off: dropped " + std::to_string(no.droppedRepeat) + " used " + std::to_string(no.usedNeighbours));
			Require(on.droppedRepeat == 1 && on.usedNeighbours == 3, "exactly the one repeat left the set");
			Require(no.droppedRepeat == 0 && no.usedNeighbours == 4, "gate off keeps all four");
		}

		TEST_METHOD(IndependentGrainNeverFires)
		{
			const double sigmas[] = { 1.0, 2.0, 4.0 };
			for (double sg : sigmas)
			{
				Setup s;
				const GrainLevel::NeighbourResult r = Run(s, sg, 60, { 61, 62, 63, 64, 65, 66, 67, 68 }, GrainLevel::Params());
				Log("sigma " + std::to_string(sg) + ": dropped " + std::to_string(r.droppedRepeat) + " used " + std::to_string(r.usedNeighbours));
				Require(r.droppedRepeat == 0 && r.usedNeighbours == 8, "no false fire on independent grain at sigma " + std::to_string(sg));
			}
		}

		TEST_METHOD(FrozenPictureFallsBackToTheLevelGains)
		{
			Setup s;
			const GrainLevel::NeighbourResult r = Run(s, 2.0, 70, { 70, 70, 70, 70 }, GrainLevel::Params());
			Require(r.droppedRepeat == 4 && r.usedNeighbours == 0, "every neighbour is a repeat");
			Require(r.fallbackPixels == r.pixels, "no pixel takes the neighbour path");
			bool gains = true;
			for (int y = 0; y < kH && gains; ++y)
				for (int x = 0; x < kW; ++x)
					if (r.cleanD.at(x, y) != s.t1.s1.at(x, y) + s.t1.s2.at(x, y)) { gains = false; break; }
			Require(gains, "the clean band is the L1+L2 gains exactly (never the repeated grain)");
		}

		TEST_METHOD(SettingParsesWithAVisibleProblem)
		{
			bool v = false; std::string problem;
			Require(GrainLevel::ParseRepeatGate("auto", v, problem) && v && problem.empty(), "auto");
			Require(GrainLevel::ParseRepeatGate(" OFF ", v, problem) && !v, "off, case and spaces tolerated");
			Require(!GrainLevel::ParseRepeatGate("on", v, problem) && v && problem.find("on") != std::string::npos, "unknown text keeps auto and names the text");
			double t = 0.0;
			Require(GrainLevel::ParseRepeatThreshold("0.005", t, problem) && t == 0.005, "default threshold");
			Require(GrainLevel::ParseRepeatThreshold("0.020", t, problem) && t == 0.020 && GrainLevel::ParseRepeatThreshold("0.001", t, problem) && t == 0.001, "range ends accepted");
			Require(!GrainLevel::ParseRepeatThreshold("0.05", t, problem) && t == 0.005 && !problem.empty(), "0.05 x N is out of range: default kept, problem text");
			Require(!GrainLevel::ParseRepeatThreshold("abc", t, problem) && t == 0.005, "non-numeric: default kept");
			Require(GrainLevel::Params().repeatFrac == 0.005, "Params default is the threshold default");
		}

		TEST_METHOD(JudgedAndOfferedAreCounted)
		{
			Setup s;
			const GrainLevel::NeighbourResult r = Run(s, 2.0, 80, { 81, 80, 82 }, GrainLevel::Params());
			Require(r.offered == 3 && r.repeatJudged == 3 && r.droppedRepeat == 1, "three offered, three judged, one repeat");
			GrainLevel::Params off; off.repeatGate = false;
			const GrainLevel::NeighbourResult q = Run(s, 2.0, 80, { 81, 80, 82 }, off);
			Require(q.offered == 3 && q.repeatJudged == 0 && q.droppedRepeat == 0, "gate off: nothing judged");
		}

		TEST_METHOD(RepeatGatePreventsPulldownDuplicateGrainFromLeakingIntoCleanDetail)
		{
			constexpr double kSigma = 3.0;
			constexpr uint32_t kCurSeed = 50u;
			// Top half flat midtone (400.0) for direct residual grain variance measurement; bottom half attenuated Tex(x, y) structure.
			auto makeMixedScene = [](double sigma, uint32_t seed) -> Plane {
				Plane p(kW, kH);
				std::mt19937 rng(seed);
				std::normal_distribution<double> nd(0.0, 1.0);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
					{
						const double baseStruct = (y < kH / 2)
							? 400.0
							: (400.0 + 0.25 * (Tex(static_cast<double>(x), static_cast<double>(y)) - 400.0));
						p.at(x, y) = baseStruct + (sigma > 0.0 ? sigma * nd(rng) : 0.0);
					}
				return p;
			};

			const Plane dTruth = GrainLevel::BandD(Split(makeMixedScene(0.0, 0u)));
			const GrainSplit::Split cur = Split(makeMixedScene(kSigma, kCurSeed));
			const Plane dCur = GrainLevel::BandD(cur);
			GrainLevel::BlockField field;
			field.Init(kW, kH, kB, 0.0, 0.0);
			GrainLevel::Estimator est;
			GrainLevel::Context ctx;
			ctx.sourceHz = 24.0;
			ctx.field = &field;
			for (uint32_t warm = 1u; warm <= 4u; ++warm)
				est.Step(Split(makeMixedScene(kSigma, warm)), ctx);
			const GrainLevel::Result t1 = est.Step(cur, ctx);
			GrainLevel::Window win;
			win.back = 8;
			win.ahead = 4;

			auto evalWindow = [&](const std::vector<uint32_t>& seeds, int expectDropped, int expectUsed, double mseRatioMax, bool checkMseReduction = true) {
				std::vector<Plane> bands;
				bands.reserve(seeds.size());
				for (uint32_t sd : seeds)
					bands.push_back(GrainLevel::BandD(Split(makeMixedScene(kSigma, sd))));
				std::vector<GrainLevel::Neighbour> nb(seeds.size());
				for (size_t k = 0; k < seeds.size(); ++k)
				{
					nb[k].d = &bands[k];
					nb[k].field = field;
					nb[k].epoch = 0;
					nb[k].offset = -static_cast<int>(k + 1);
				}
				GrainLevel::Params pOn;
				pOn.repeatGate = true;
				GrainLevel::Params pOff;
				pOff.repeatGate = false;
				// Identical (cur, t1, nb) inputs into repeatGate=true vs repeatGate=false.
				const GrainLevel::NeighbourResult on = GrainLevel::NeighbourWiener(cur, t1, nb, 0, win, pOn);
				const GrainLevel::NeighbourResult off = GrainLevel::NeighbourWiener(cur, t1, nb, 0, win, pOff);
				Require(on.droppedRepeat == expectDropped && on.usedNeighbours == expectUsed,
					"repeatGate=true drops exact duplicate neighbours");
				Require(off.droppedRepeat == 0 && off.usedNeighbours == static_cast<int>(seeds.size()),
					"repeatGate=false retains all duplicate neighbours");

				double mseOn = 0.0, mseOff = 0.0, flatVarOn = 0.0, flatVarOff = 0.0;
				double leakDotOn = 0.0, leakDotOff = 0.0, grainKeepOn = 0.0, grainKeepOff = 0.0, grainVar = 0.0;
				int countAll = 0, countFlat = 0;
				for (int y = kB; y < kH - kB; ++y)
					for (int x = kB; x < kW - kB; ++x)
					{
						const double errOn = on.cleanD.at(x, y) - dTruth.at(x, y);
						const double errOff = off.cleanD.at(x, y) - dTruth.at(x, y);
						mseOn += errOn * errOn;
						mseOff += errOff * errOff;
						++countAll;
						if (y < kH / 2 - kB)
						{
							const double gCur = dCur.at(x, y) - dTruth.at(x, y);
							const double keepOn = dCur.at(x, y) - on.cleanD.at(x, y);
							const double keepOff = dCur.at(x, y) - off.cleanD.at(x, y);
							flatVarOn += errOn * errOn;
							flatVarOff += errOff * errOff;
							leakDotOn += errOn * gCur;
							leakDotOff += errOff * gCur;
							grainKeepOn += keepOn * gCur;
							grainKeepOff += keepOff * gCur;
							grainVar += gCur * gCur;
							++countFlat;
						}
					}
				mseOn /= static_cast<double>(countAll);
				mseOff /= static_cast<double>(countAll);
				flatVarOn /= static_cast<double>(countFlat);
				flatVarOff /= static_cast<double>(countFlat);
				leakDotOn /= static_cast<double>(countFlat);
				leakDotOff /= static_cast<double>(countFlat);
				const double keepRatioOn = grainKeepOn / (std::max)(grainVar, 1e-12);
				const double keepRatioOff = grainKeepOff / (std::max)(grainVar, 1e-12);
				Log("pulldown K=" + std::to_string(seeds.size()) + " d=" + std::to_string(expectDropped)
					+ " mseOn=" + std::to_string(mseOn) + " mseOff=" + std::to_string(mseOff)
					+ " flatVarOn=" + std::to_string(flatVarOn) + " flatVarOff=" + std::to_string(flatVarOff)
					+ " leakDotOn=" + std::to_string(leakDotOn) + " leakDotOff=" + std::to_string(leakDotOff)
					+ " keepOn=" + std::to_string(keepRatioOn) + " keepOff=" + std::to_string(keepRatioOff));
				if (checkMseReduction)
				{
					Require(mseOn < mseRatioMax * mseOff, "repeatGate=true reduces cleanD MSE against ground-truth BandD");
					Require(flatVarOn < mseRatioMax * flatVarOff, "repeatGate=true lowers flat-zone residual grain variance");
				}
				Require(std::fabs(leakDotOn) < 0.10 * (kSigma * kSigma) && leakDotOff > 0.25 * (kSigma * kSigma),
					"repeatGate=true eliminates current-frame duplicate grain correlation in cleanD");
				Require(keepRatioOn > 0.85 && keepRatioOff < 0.75,
					"repeatGate=true preserves current-frame grain in dCur - cleanD while repeatGate=false strips it");
			};

			// 2:2 pulldown 8-back window (4 dup + 4 distinct): Var(M_off) = 20/64 = 0.3125 > Var(M_on) = 0.2500.
			evalWindow({ kCurSeed, 51u, kCurSeed, 52u, kCurSeed, 53u, kCurSeed, 54u }, 4, 4, 0.80, true);
			// Duplicate-dominated 8-back windows where Var(M_off) > Var(M_on) strictly holds:
			// 6 dup + 2 distinct: Var(M_off) = 38/64 = 0.59375 > Var(M_on) = 0.5000 (ratio 0.842 < 0.95).
			evalWindow({ kCurSeed, 51u, kCurSeed, kCurSeed, 52u, kCurSeed, kCurSeed, kCurSeed }, 6, 2, 0.95, true);
			// 5 dup + 3 distinct: Var(M_off) = 28/64 = 0.4375 > Var(M_on) = 0.3333 (ratio 0.762 < 0.95).
			evalWindow({ kCurSeed, 51u, kCurSeed, 52u, kCurSeed, 53u, kCurSeed, kCurSeed }, 5, 3, 0.95, true);
			// 4-neighbour window (2 dup + 2 distinct): Var(M_off) = 6/16 = 0.375 < Var(M_on) = 0.500 mathematically,
			// so assert the true repeat-gate invariants: zero curSeed grain leak into cleanD and full grain-keep of dCur - cleanD.
			evalWindow({ kCurSeed, 51u, kCurSeed, 52u }, 2, 2, 0.95, false);
		}
	};
}
