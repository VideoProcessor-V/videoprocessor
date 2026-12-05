// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Direct CPU unit tests for GrainSplit::Guard (GrainGuard.h, PROD-BUG-1 / RP-05)
// and P10gFacts / CodeToEightBitOf deduplication (PROD-BUG-8 / RP-17).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/repair/grain_split/GrainGuard.h>
#include <VP-V/modules/repair/grain_split/P10gCpu.h>
#include <VP-V/modules/repair/grain_split/P10gFacts.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GrainGuardUnitTestsNs
{
	using namespace GrainSplit::Guard;

	// DOCUMENTATION ONLY (SW-REPAIR S03 N13): the pre-fix unguarded ternary violation formula, kept to show that the planted
	// NaN input fails open without the PROD-BUG-1 fix. It is a test-local copy, so a check on it cannot fail whatever
	// production does; it is NOT the negative control. The control that can fail feeds the same planted inputs to the
	// production GrainSplit::Guard::Violation / Step against a clean baseline that must not trip
	// (NonFiniteAndNegativeSumsTripFailClosedWithNegativeControl, "production negative control").
	double UnguardedViolationBaseline(const double* o)
	{
		double v = 0.0;
		if (o[0] > 1e-9)
		{
			const double L = std::sqrt(o[1] / o[0]);
			const double a = 1.0 - L, b = -o[2] / o[0];
			const double drop = a > b ? a : b;
			const double r1 = drop / kDropTrip, r2 = (L - 1.0) / kRiseTrip;
			v = r1 > r2 ? r1 : r2;
		}
		return v;
	}
}

namespace VideoProcessorTest
{
	using namespace GrainGuardUnitTestsNs;

	TEST_CLASS(GrainGuardCpuTests)
	{
	public:
		TEST_METHOD(ExactTripReleaseAndZeroGrainBoundaries)
		{
			Assert::AreEqual(2u, kUnitVersion, L"PROD-BUG-1 bumps GrainSplit::Guard::kUnitVersion to 2");

			// 1. Zero-grain block: o[0] <= 1e-9 yields v == 0 and addBack == 0.
			{
				const double zero[kSums] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
				Assert::AreEqual(0.0, Violation(zero), 1e-12, L"zero grain yields zero violation");
				Assert::AreEqual(0.0, AddBack(zero), 1e-12, L"zero grain yields zero add-back");
				const double tiny[kSums] = { 1e-10, 1e-10, -1e-10, 0.0, 0.0, 0.0, 0.0 };
				Assert::AreEqual(0.0, Violation(tiny), 1e-12, L"sub-floor grain yields zero violation");
				Assert::AreEqual(0.0, AddBack(tiny), 1e-12, L"sub-floor grain yields zero add-back");
			}

			// 2. Drop boundary: drop = kDropTrip * (1 +- 1e-3) via L = 1 - drop.
			{
				const double dLo = kDropTrip * (1.0 - 1e-3);
				const double dHi = kDropTrip * (1.0 + 1e-3);
				const double lLo = 1.0 - dLo, lHi = 1.0 - dHi;
				const double oLo[kSums] = { 100.0, 100.0 * lLo * lLo, 0.0, 0.0, 0.0, 0.0, 0.0 };
				const double oHi[kSums] = { 100.0, 100.0 * lHi * lHi, 0.0, 0.0, 0.0, 0.0, 0.0 };
				Assert::IsTrue(Violation(oLo) < 1.0, L"drop just below kDropTrip stays < 1.0");
				Assert::IsTrue(Violation(oHi) > 1.0, L"drop just above kDropTrip trips > 1.0");
				bool on = false; double w = 1.0;
				Assert::IsFalse(Step(Violation(oLo), 0.2, 0.05, on, w), L"below-drop does not trip");
				Assert::IsFalse(on);
				Assert::IsTrue(Step(Violation(oHi), 0.2, 0.05, on, w), L"above-drop trips");
				Assert::IsTrue(on);
				Assert::IsTrue(w < 1.0, L"trip reduces weight");
			}

			// 3. Rise boundary: L - 1 = kRiseTrip * (1 +- 1e-3).
			{
				const double lLo = 1.0 + kRiseTrip * (1.0 - 1e-3);
				const double lHi = 1.0 + kRiseTrip * (1.0 + 1e-3);
				const double oLo[kSums] = { 100.0, 100.0 * lLo * lLo, 0.0, 0.0, 0.0, 0.0, 0.0 };
				const double oHi[kSums] = { 100.0, 100.0 * lHi * lHi, 0.0, 0.0, 0.0, 0.0, 0.0 };
				Assert::IsTrue(Violation(oLo) < 1.0, L"rise just below kRiseTrip stays < 1.0");
				Assert::IsTrue(Violation(oHi) > 1.0, L"rise just above kRiseTrip trips > 1.0");
			}

			// 4. Freeze boundary: lag-1 correlation increase = kFreezeTrip * (1 +- 1e-3).
			{
				const double fLo = kFreezeTrip * (1.0 - 1e-3);
				const double fHi = kFreezeTrip * (1.0 + 1e-3);
				const double oLo[kSums] = { 100.0, 100.0, 0.0, 10.0, 10.0 + 100.0 * fLo, 100.0, 100.0 };
				const double oHi[kSums] = { 100.0, 100.0, 0.0, 10.0, 10.0 + 100.0 * fHi, 100.0, 100.0 };
				Assert::IsTrue(Violation(oLo) < 1.0, L"freeze just below kFreezeTrip stays < 1.0");
				Assert::IsTrue(Violation(oHi) > 1.0, L"freeze just above kFreezeTrip trips > 1.0");
			}

			// 5. Hysteresis band around kRelease = 0.5: v = 0.6 holds on==true, v = 0.49 releases.
			{
				bool on = true; double w = 0.6;
				Assert::IsFalse(Step(0.6, 0.2, 0.05, on, w), L"already tripped does not re-emit trip");
				Assert::IsTrue(on, L"v = 0.6 holds hysteresis latched");
				Assert::AreEqual(0.6, w, 1e-12, L"weight holds steady inside hysteresis band");
				Assert::IsFalse(Step(0.49, 0.2, 0.05, on, w));
				Assert::IsFalse(on, L"v = 0.49 < kRelease releases guard");
				Assert::AreEqual(0.65, w, 1e-12, L"released guard ramps weight up by rise");
			}

			// 6. AddBack threshold and clamping.
			{
				const double oBelow[kSums] = { 100.0, 100.0, -0.5, 0.0, 0.0, 0.0, 0.0 };
				const double oMid[kSums] = { 100.0, 100.0, -25.0, 0.0, 0.0, 0.0, 0.0 };
				const double oOver[kSums] = { 100.0, 100.0, -250.0, 0.0, 0.0, 0.0, 0.0 };
				Assert::AreEqual(0.0, AddBack(oBelow), 1e-12, L"loss below kAddBackMin adds back 0");
				Assert::AreEqual(0.25, AddBack(oMid), 1e-12, L"measured loss adds back exact share");
				Assert::AreEqual(1.0, AddBack(oOver), 1e-12, L"add-back clamped to 1.0");
			}
		}

		TEST_METHOD(NonFiniteAndNegativeSumsTripFailClosedWithNegativeControl)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double posInf = std::numeric_limits<double>::infinity();
			const double negInf = -std::numeric_limits<double>::infinity();
			const double badVals[3] = { nan, posInf, negInf };

			// Documentation (S03 N13: relabelled, it is NOT the negative control; it checks a test-local copy and cannot fail):
			// the pre-fix unguarded formula on o[1] = NaN produces NaN and fails OPEN.
			{
				const double planted[kSums] = { 100.0, nan, 0.0, 0.0, 0.0, 100.0, 100.0 };
				const double badV = UnguardedViolationBaseline(planted);
				Assert::IsTrue(std::isnan(badV), L"documentation: unguarded formula propagates NaN");
				Assert::IsFalse(badV > 1.0, L"documentation: unguarded formula fails OPEN (NaN > 1.0 is false)");
			}

			// S03 N13 production negative control: a mutation of the production guard's INPUT that must trip.
			// Clean baseline kClean = { 100, 100, 0, 10, 10, 100, 100 }: L = sqrt(100 / 100) = 1, drop = max(1 - L, -0 / 100) = 0,
			// rise = L - 1 = 0, freeze = 10 / sqrt(100 * 100) - 10 / sqrt(100 * 100) = 0, so Violation(kClean) = 0 exactly (every
			// step is exact in binary floating point) and Step neither trips nor moves the weight. Then each slot alone is mutated
			// (NaN, +Inf, -Inf; -1 in the squared-energy slots 0, 1, 5, 6) and the production guard must return
			// kNonFiniteViolation and trip. This fails on a guard that ignores a slot (the mutant stays at 0: no trip), on the
			// pre-fix formula (NaN: no trip, see the documentation above) and on a guard that trips unconditionally (the clean
			// baseline trips).
			{
				const double kClean[kSums] = { 100.0, 100.0, 0.0, 10.0, 10.0, 100.0, 100.0 };
				Assert::AreEqual(0.0, Violation(kClean), 0.0, L"production control: the clean baseline's violation is exactly 0");
				bool onClean = false;
				double wClean = 1.0;
				Assert::IsFalse(Step(Violation(kClean), 0.25, 0.05, onClean, wClean), L"production control: the clean baseline does not trip");
				Assert::IsFalse(onClean, L"production control: the clean baseline leaves the guard off");
				Assert::AreEqual(1.0, wClean, 0.0, L"production control: the clean baseline keeps the weight at 1");
				for (int slot = 0; slot < kSums; ++slot)
				{
					const bool squared = slot == 0 || slot == 1 || slot == 5 || slot == 6;
					const double mutations[4] = { nan, posInf, negInf, -1.0 };
					const int count = squared ? 4 : 3;
					for (int m = 0; m < count; ++m)
					{
						double o[kSums];
						for (int i = 0; i < kSums; ++i)
							o[i] = kClean[i];
						o[slot] = mutations[m];
						const double v = Violation(o);
						Assert::AreEqual(kNonFiniteViolation, v, 0.0, L"production control: the mutated slot reaches the guard (sentinel)");
						bool on = false;
						double w = 1.0;
						Assert::IsTrue(Step(v, 0.25, 0.05, on, w), L"production control: the mutated input trips the production Step");
						Assert::IsTrue(on && w < 1.0, L"production control: the trip latches and lowers the weight");
					}
				}
			}

			// Every non-finite value in every slot o[0..6] must return finite kNonFiniteViolation (> 1.0) and trip Step fail-closed.
			for (int slot = 0; slot < kSums; ++slot)
			{
				for (double bad : badVals)
				{
					double o[kSums] = { 100.0, 100.0, -5.0, 10.0, 10.0, 100.0, 100.0 };
					o[slot] = bad;
					const double v = Violation(o);
					Assert::IsTrue(std::isfinite(v), L"Violation stays finite on planted non-finite sum");
					Assert::AreEqual(kNonFiniteViolation, v, 1e-12, L"non-finite sum returns kNonFiniteViolation");
					bool on = false; double w = 1.0;
					Assert::IsTrue(Step(v, 0.25, 0.05, on, w), L"Step trips on kNonFiniteViolation");
					Assert::IsTrue(on);
					Assert::IsTrue(std::isfinite(w) && w >= 0.0 && w < 1.0, L"weight strictly decreases and stays in [0, 1]");
				}
			}

			// Negative squared-energy sums (s[0], s[1], s[5], s[6]) must fail closed.
			for (int slot : { 0, 1, 5, 6 })
			{
				double o[kSums] = { 100.0, 100.0, 0.0, 0.0, 0.0, 100.0, 100.0 };
				o[slot] = -1.0;
				Assert::AreEqual(kNonFiniteViolation, Violation(o), 1e-12, L"negative squared sum returns kNonFiniteViolation");
			}

			// Direct Step(NaN/+Inf/-Inf) and non-finite weight fail closed cleanly.
			for (double bad : badVals)
			{
				bool on = false; double w = 0.8;
				Assert::IsTrue(Step(bad, 0.2, 0.05, on, w), L"Step(non-finite) trips fail-closed");
				Assert::IsTrue(on, L"Step(non-finite) sets on=true");
				Assert::IsTrue(std::isfinite(w) && w < 0.8 && w >= 0.0, L"Step(non-finite) reduces weight toward 0");

				bool on2 = false; double wNan = nan;
				(void)Step(0.0, 0.2, 0.05, on2, wNan);
				Assert::IsTrue(std::isfinite(wNan) && wNan >= 0.0 && wNan <= 1.0, L"non-finite weight recovers to finite [0, 1]");
			}

			// AddBack on non-finite o[0]/o[2] returns 0.0 (never NaN).
			for (double bad : badVals)
			{
				const double oA[kSums] = { bad, 100.0, -5.0, 0.0, 0.0, 0.0, 0.0 };
				const double oB[kSums] = { 100.0, 100.0, bad, 0.0, 0.0, 0.0, 0.0 };
				Assert::AreEqual(0.0, AddBack(oA), 1e-12, L"AddBack(non-finite o[0]) returns 0");
				Assert::AreEqual(0.0, AddBack(oB), 1e-12, L"AddBack(non-finite o[2]) returns 0");
			}
		}

		TEST_METHOD(P10gCodeToEightBitAndFactsContract)
		{
			// Single shared definition re-exported in both LevelCpu and LevelGpu.
			Assert::IsTrue(&GrainSplit::LevelCpu::CodeToEightBitOf == &GrainSplit::LevelGpu::CodeToEightBitOf,
				L"PROD-BUG-8: LevelCpu and LevelGpu share one canonical CodeToEightBitOf");

			// Valid depths: exact 255 / ((1 << b) - 1).
			for (int bits : { 1, 8, 10, 12, 16 })
			{
				const double want = 255.0 / static_cast<double>((1u << bits) - 1u);
				Assert::AreEqual(want, GrainSplit::CodeToEightBitOf(bits), 1e-12, L"exact depth scaling");
			}
			// Out-of-range depths fall back to 10-bit 255 / 1023.
			const double want10 = 255.0 / 1023.0;
			for (int bad : { 0, -1, 17, 99 })
			{
				Assert::AreEqual(want10, GrainSplit::CodeToEightBitOf(bad), 1e-12, L"out-of-range depth falls back to 10-bit");
			}

			// FactsOf positive and negative controls.
			auto facts = std::make_shared<GrainSplit::LevelGpu::P10gFacts>();
			facts->sourceBits = 12;
			facts->blockPx = 32;
			facts->codeToEightBit = GrainSplit::CodeToEightBitOf(12);

			VpSkeleton::AcquireResult good;
			good.status = VpSkeleton::AcquireStatus::Reused;
			good.cause = VpSkeleton::AcquireCause::None;
			good.gpu.textureSet = GrainSplit::LevelGpu::P10gFactsTag();
			good.gpu.keepAlive = facts;
			const GrainSplit::LevelGpu::P10gFacts* got = GrainSplit::LevelGpu::FactsOf(good);
			Assert::IsNotNull(got, L"FactsOf returns pointer when Ok and tag matches");
			Assert::AreEqual(12, got->sourceBits);
			Assert::AreEqual(32, got->blockPx);

			// Negative control 1: !r.Ok() -> nullptr.
			VpSkeleton::AcquireResult failed = good;
			failed.status = VpSkeleton::AcquireStatus::Unavailable;
			failed.cause = VpSkeleton::AcquireCause::FrameReleased;
			Assert::IsNull(GrainSplit::LevelGpu::FactsOf(failed), L"negative control: !Ok returns nullptr");

			// Negative control 2: wrong textureSet tag -> nullptr.
			static const char wrongTag = 0;
			VpSkeleton::AcquireResult badTag = good;
			badTag.gpu.textureSet = &wrongTag;
			Assert::IsNull(GrainSplit::LevelGpu::FactsOf(badTag), L"negative control: mismatched tag returns nullptr");
		}
	};
}
