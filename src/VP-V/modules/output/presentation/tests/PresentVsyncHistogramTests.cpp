// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CG-PVH: the present-vs-vsync histogram (PresentVsyncHistogram.h), driven by synthetic DXGI statistics
// sequences, no GPU. Matched 24/24, matched 60/60 and 59.94 content on a 59.95 display; a repeat, a skipped
// present, a stall, a disjoint reset, warm-up, and "no stats" that is said and never a pass. The refresh period
// is always derived from the statistics (several display rates are fed to show that nothing is fixed).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/output/presentation/PresentVsyncHistogram.h>

#include <cstdint>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using Vpv::Presentation::PresentVsyncHistogram;
using Vpv::Presentation::PresentVsyncSample;

namespace
{
	constexpr int64_t kQpcHz = 10000000;   // a QPC frequency; the unit's only clock input

	// A display of period `periodQpc` showing numbered presents: present i is shown at refresh shownRef[i].
	// The statistics read after present i report that present (PresentCount = i), its refresh, and a sync one
	// refresh later (the latest vsync the driver processed).
	struct Display
	{
		double periodQpc;
		int64_t t0 = 1000000;
		uint32_t baseRef = 100;
		PresentVsyncSample Stats(uint32_t presentId, uint32_t shownRef) const
		{
			PresentVsyncSample s;
			s.read = s.available = true;
			s.presentCount = presentId;
			s.presentRefreshCount = shownRef;
			s.syncRefreshCount = shownRef + 1;
			s.syncQpc = t0 + static_cast<int64_t>((shownRef + 1 - baseRef) * periodQpc);
			return s;
		}
		int64_t TimeOf(uint32_t ref) const { return t0 + static_cast<int64_t>((ref - baseRef) * periodQpc); }
	};

	// Feeds `count` presents, one per refresh, starting at present id 1; the lead is `leadPeriods` display periods.
	void FeedMatched(PresentVsyncHistogram& h, const Display& d, int count, double leadPeriods)
	{
		for (int i = 0; i < count; ++i)
		{
			const uint32_t id = static_cast<uint32_t>(1 + i), ref = d.baseRef + static_cast<uint32_t>(i);
			h.NoteSubmitted(id, d.TimeOf(ref) - static_cast<int64_t>(leadPeriods * d.periodQpc));
			h.Observe(d.Stats(id, ref));
		}
	}
}

namespace VpvTests
{
	TEST_CLASS(PresentVsyncHistogramTests)
	{
	public:
		TEST_METHOD(MatchedSixtyOverSixtyHoldsEveryFrameOnePeriod)
		{
			PresentVsyncHistogram h;
			const Display d{ kQpcHz / 59.950 };
			FeedMatched(h, d, 120, 1.5);
			Assert::IsTrue(h.Displayed() > 100u, L"warm-up aside, the presents are binned");
			Assert::AreEqual(h.Displayed(), h.Hold(1), L"every hold is one period");
			Assert::AreEqual(0u, h.Hold(0) + h.Hold(2) + h.Hold(3), L"no skip, repeat or stall");
			Assert::AreEqual(1.5, h.LeadPercentile(0.5), 0.01, L"lead p50 = the fed lead in periods");
			Assert::AreEqual(h.Displayed(), h.LeadBin(1), L"a 1.5 period lead lands in [1,2)");
		}

		TEST_METHOD(MatchedTwentyFourOverTwentyFourOnA24HzDisplay)
		{
			PresentVsyncHistogram h;
			const Display d{ kQpcHz / 23.976 };
			FeedMatched(h, d, 80, 2.2);
			Assert::AreEqual(h.Displayed(), h.Hold(1));
			Assert::AreEqual(h.Displayed(), h.LeadBin(2), L"2.2 periods = [2,3)");
			Assert::AreEqual(kQpcHz / 23.976, h.PeriodQpcMeasured(), 1.0, L"T is derived from the statistics");
		}

		TEST_METHOD(ThePeriodIsDerivedNotFixed)
		{
			const double rates[] = { 23.976, 47.960, 50.0, 59.950, 100.0, 143.9 };
			for (double hz : rates)
			{
				PresentVsyncHistogram h;
				const Display d{ kQpcHz / hz };
				FeedMatched(h, d, 40, 1.0);
				Assert::AreEqual(kQpcHz / hz, h.PeriodQpcMeasured(), 1.0, L"T follows the display");
				Assert::AreEqual(h.Displayed(), h.Hold(1), L"one period holds at any rate");
			}
		}

		TEST_METHOD(AClockSlipRepeatIsHoldTwo)
		{
			// 59.94 content on a 59.95 display: once in a while one present is shown for two refreshes.
			PresentVsyncHistogram h;
			const Display d{ kQpcHz / 59.950 };
			uint32_t ref = d.baseRef;
			for (uint32_t id = 1; id <= 60; ++id)
			{
				h.NoteSubmitted(id, d.TimeOf(ref) - static_cast<int64_t>(1.2 * d.periodQpc));
				h.Observe(d.Stats(id, ref));
				ref += (id == 30) ? 2u : 1u;   // present 30 stays one extra refresh
			}
			Assert::AreEqual(1u, h.Hold(2), L"one repeat (k=2)");
			Assert::AreEqual(0u, h.Hold(0), L"nothing skipped");
			Assert::AreEqual(0u, h.Hold(3), L"no 3+ hold");
			Assert::AreEqual(h.Displayed() - 1u, h.Hold(1));
		}

		TEST_METHOD(ASkippedPresentCountsInBinZeroAndTheHoldStandsForTheShownOne)
		{
			PresentVsyncHistogram h;
			const Display d{ kQpcHz / 59.950 };
			uint32_t ref = d.baseRef;
			for (uint32_t id = 1; id <= 40; ++id)
			{
				if (id == 20)
				{
					++ref;   // present 20 was replaced before it reached the screen: its refresh goes to 21
					continue;
				}
				h.NoteSubmitted(id, d.TimeOf(ref) - static_cast<int64_t>(1.2 * d.periodQpc));
				h.Observe(d.Stats(id, ref));
				++ref;
			}
			Assert::AreEqual(1u, h.Hold(0), L"one present never shown (the PresentCount jump minus one)");
			// The shown present before the gap stayed two refreshes (the dropped one did not replace it).
			Assert::AreEqual(1u, h.Hold(2));
			Assert::AreEqual(0u, h.Hold(3));
		}

		TEST_METHOD(AStallIsHoldThreePlus)
		{
			PresentVsyncHistogram h;
			const Display d{ kQpcHz / 59.950 };
			uint32_t ref = d.baseRef;
			for (uint32_t id = 1; id <= 40; ++id)
			{
				h.NoteSubmitted(id, d.TimeOf(ref) - static_cast<int64_t>(1.2 * d.periodQpc));
				h.Observe(d.Stats(id, ref));
				ref += (id == 25) ? 5u : 1u;
			}
			Assert::AreEqual(1u, h.Hold(3), L"a five-period hold is 3+");
		}

		TEST_METHOD(NoStatisticsIsSaidAndNeverAPass)
		{
			PresentVsyncHistogram h;
			PresentVsyncSample s;
			s.read = true;
			s.available = false;
			s.hr = static_cast<int32_t>(0x887A0004);
			for (int i = 0; i < 50; ++i)
				h.Observe(s);
			Assert::AreEqual(0u, h.Displayed());
			Assert::AreEqual(50u, h.Unavailable());
			const std::string line = h.Line(kQpcHz);
			Assert::IsTrue(line.find("no stats (hr=0x887A0004") != std::string::npos, L"the code is named");
			Assert::IsTrue(line.find("not a pass") != std::string::npos, L"never a silent pass");
			Assert::IsTrue(line.find("50 reads") != std::string::npos);

			PresentVsyncHistogram none;
			PresentVsyncSample off;   // no swapchain
			none.Observe(off);
			Assert::IsTrue(none.Line(kQpcHz).find("no stats") != std::string::npos, L"no swapchain is also said");
		}

		TEST_METHOD(AWindowWithSomeMissingReadsSaysHowManyLacked)
		{
			PresentVsyncHistogram h;
			const Display d{ kQpcHz / 59.950 };
			FeedMatched(h, d, 30, 1.0);
			PresentVsyncSample bad;
			bad.read = true;
			bad.hr = 7;
			h.Observe(bad);
			h.Observe(bad);
			Assert::IsTrue(h.Line(kQpcHz).find("reads without stats 2 of 32") != std::string::npos, L"the line counts the reads without statistics");
		}

		TEST_METHOD(WarmUpPresentsAreCountedNotBinned)
		{
			PresentVsyncHistogram h;
			const Display d{ kQpcHz / 59.950 };
			FeedMatched(h, d, 5, 1.0);   // fewer than kMinRefreshesForPeriod refreshes seen
			Assert::AreEqual(0u, h.Displayed(), L"T is not known yet");
			Assert::IsTrue(h.Warmup() > 0u, L"the warm-up is counted");
			Assert::AreEqual(0.0, h.PeriodQpcMeasured(), L"no period yet");
		}

		TEST_METHOD(ADisjointReadRestartsThePairing)
		{
			PresentVsyncHistogram h;
			const Display d{ kQpcHz / 59.950 };
			FeedMatched(h, d, 30, 1.0);
			const uint32_t before = h.Displayed();
			PresentVsyncSample dj;
			dj.read = true;
			dj.disjoint = true;
			h.Observe(dj);
			// The counters restart: present ids and refreshes begin again; no hold spans the discontinuity.
			PresentVsyncSample s = d.Stats(1, 5);
			h.Observe(s);
			Assert::AreEqual(before, h.Displayed(), L"nothing binned across the discontinuity");
		}

		TEST_METHOD(TheWindowReportsEveryTenSecondsAndRestarts)
		{
			PresentVsyncHistogram h;
			const Display d{ kQpcHz / 59.950 };
			FeedMatched(h, d, 40, 1.0);
			Assert::IsFalse(h.ReportDue(0, kQpcHz), L"the first call starts the window");
			Assert::IsFalse(h.ReportDue(9 * kQpcHz, kQpcHz));
			Assert::IsTrue(h.ReportDue(10 * kQpcHz, kQpcHz));
			const std::string line = h.TakeLine(10 * kQpcHz, kQpcHz);
			Assert::IsTrue(line.find("Presenter present-vs-vsync: holds k0/k1/k2/k3+ = 0/") != std::string::npos);
			Assert::IsTrue(line.find("fd=59.950 Hz") != std::string::npos, L"fd is the measured rate");
			Assert::AreEqual(0u, h.Displayed(), L"the window restarted");
			Assert::IsFalse(h.ReportDue(11 * kQpcHz, kQpcHz));
			Assert::IsTrue(h.PeriodQpcMeasured() > 0.0, L"the measured period survives the window");
		}
	};
}
