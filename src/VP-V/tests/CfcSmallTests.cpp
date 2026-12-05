// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// CF-C job SMALL (conformance smalls, owner/coordinator 2026-12-05; spec p3-audit\cf-c-spec.md "Job SMALL"):
//  S1 every frame that found no free early-upload slot is counted and shown (register IN-C3, OD 11-12 14:55):
//     FallbackCatalog::EarlyUploadPoolFull(framesWithoutSlot).
//  S2 a source-resolution monitor GPU failure is shown (IN-S17): FallbackCatalog::SourceResolutionGpu(error).
//  S6 the Config delay card plans with the MEASURED rates, the standard table only as a labelled reference
//     before VP has measured a source (CF-U1): DelayBudget::LadderRates(measuredRates, reference).
// S4/S5 (headers, shader wording) are checked by tools/test_vpv_headers.py.

#include <VP-V/core/DelayBudgetLadder.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/lib/GeneralRate.h>

#include <cmath>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CfcSmallTest
{
	namespace
	{
		bool Contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

		std::string PoolFullReason(unsigned long long n)
		{
			return std::to_string(n) + " frame(s) found every early-upload slot busy and took the render upload";
		}

		// True when every adjacent pair is strictly ascending and further apart than the rate tolerance.
		bool AscendingAndDistinct(const std::vector<double>& rates)
		{
			for (size_t i = 1; i < rates.size(); ++i)
			{
				if (!(rates[i] > rates[i - 1]))
					return false;
				if (std::fabs(rates[i] - rates[i - 1]) <= GeneralRate::kRateTolerance * rates[i - 1])
					return false;
			}
			return true;
		}

		void AssertSameRates(const std::vector<double>& expected, const std::vector<double>& actual, const wchar_t* what)
		{
			Assert::AreEqual(expected.size(), actual.size(), what);
			for (size_t i = 0; i < expected.size(); ++i)
				Assert::AreEqual(expected[i], actual[i], 0.0, what);
		}
	}

	TEST_CLASS(CfcSmallEarlyUploadPoolFullTests)
	{
	public:
		TEST_METHOD(NoFrameWithoutASlotReleasesTheEntry)
		{
			const FallbackCatalog::Decision d = FallbackCatalog::EarlyUploadPoolFull(0ull);
			Assert::AreEqual(std::string("early upload pool full"), d.id);
			Assert::IsFalse(d.engaged, L"negative control: every frame found a free slot");
		}

		TEST_METHOD(OneFrameWithoutASlotEngagesAndCountsIt)
		{
			const FallbackCatalog::Decision d = FallbackCatalog::EarlyUploadPoolFull(1ull);
			Assert::AreEqual(std::string("early upload pool full"), d.id);
			Assert::IsTrue(d.engaged);
			Assert::IsTrue(Contains(d.reason, "1 frame(s)"));
			Assert::AreEqual(PoolFullReason(1ull), d.reason);
		}

		TEST_METHOD(TheReasonCarriesTheCumulativeCount)
		{
			// Above 2^32 as well: the count is a 64-bit running total since the early upload opened.
			const unsigned long long counts[] = { 2ull, 37ull, 1000ull, 5000000000ull };
			for (unsigned long long n : counts)
			{
				const FallbackCatalog::Decision d = FallbackCatalog::EarlyUploadPoolFull(n);
				Assert::IsTrue(d.engaged);
				Assert::AreEqual(PoolFullReason(n), d.reason);
				Assert::IsTrue(Contains(d.reason, std::to_string(n) + " frame(s)"));
			}
		}

		TEST_METHOD(SyncEngagesAndReleasesTheEntry)
		{
			FallbackStatus::Registry registry;
			Assert::IsTrue(FallbackCatalog::Sync(registry, FallbackCatalog::EarlyUploadPoolFull(3ull)));
			Assert::IsTrue(registry.Engaged("early upload pool full"));
			Assert::IsFalse(FallbackCatalog::Sync(registry, FallbackCatalog::EarlyUploadPoolFull(3ull)), L"the same count changes nothing");
			Assert::IsTrue(FallbackCatalog::Sync(registry, FallbackCatalog::EarlyUploadPoolFull(0ull)));
			Assert::IsFalse(registry.Engaged("early upload pool full"));
		}

		TEST_METHOD(TheShareWindowEntryKeepsItsOwnId)
		{
			// The existing "early upload frames" share-window entry stays as is (spec S1): a distinct id.
			FallbackCatalog::EarlyUploadRenderUploads share;
			share.Note(0ull, false, true, false, 1000ull);
			const FallbackCatalog::Decision window = share.Note(1000ull, false, true, false, 1000ull);   // the window closes
			Assert::AreEqual(std::string("early upload frames"), window.id);
			Assert::AreNotEqual(window.id, FallbackCatalog::EarlyUploadPoolFull(1ull).id);
		}
	};

	TEST_CLASS(CfcSmallSourceResolutionGpuTests)
	{
	public:
		// CPU only: tests FallbackCatalog::SourceResolutionGpu decision text; no GPU device is created.
		BEGIN_TEST_METHOD_ATTRIBUTE(NoErrorReleasesTheEntry)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NoErrorReleasesTheEntry)
		{
			const FallbackCatalog::Decision d = FallbackCatalog::SourceResolutionGpu(std::string());
			Assert::AreEqual(std::string("source resolution GPU"), d.id);
			Assert::IsFalse(d.engaged, L"negative control: the monitor's GPU path runs");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AnErrorEngagesNamesItAndSaysWhatRunsMeanwhile)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AnErrorEngagesNamesItAndSaysWhatRunsMeanwhile)
		{
			const std::string error = "x failed";
			const FallbackCatalog::Decision d = FallbackCatalog::SourceResolutionGpu(error);
			Assert::AreEqual(std::string("source resolution GPU"), d.id);
			Assert::IsTrue(d.engaged);
			Assert::IsTrue(Contains(d.reason, error), L"the reason names the monitor's own error");
			Assert::IsTrue(d.reason.size() > error.size(), L"the reason also says what the monitor does meanwhile");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SyncEngagesAndReleasesTheEntry)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SyncEngagesAndReleasesTheEntry)
		{
			FallbackStatus::Registry registry;
			Assert::IsTrue(FallbackCatalog::Sync(registry, FallbackCatalog::SourceResolutionGpu("x failed")));
			Assert::IsTrue(registry.Engaged("source resolution GPU"));
			Assert::IsTrue(FallbackCatalog::Sync(registry, FallbackCatalog::SourceResolutionGpu(std::string())));
			Assert::IsFalse(registry.Engaged("source resolution GPU"));
		}
	};

	TEST_CLASS(CfcSmallLadderRatesTests)
	{
	public:
		TEST_METHOD(NoMeasuredRateUsesTheLabelledReferenceTable)
		{
			bool reference = false;
			const std::vector<double> rates = DelayBudget::LadderRates(std::vector<double>(), reference);
			Assert::IsTrue(reference, L"the standard table is a reference before VP has measured a source");
			AssertSameRates(DelayBudget::StandardRates(), rates, L"empty -> StandardRates()");
		}

		TEST_METHOD(MeasuredRatesAreUsedDeduplicatedWithinTheRateTolerance)
		{
			bool reference = true;   // must be cleared: measured rates are not a reference
			const std::vector<double> rates = DelayBudget::LadderRates({ 23.976, 23.9761, 60.0 }, reference);
			Assert::IsFalse(reference, L"negative control: measured rates are not the reference table");
			Assert::AreEqual(size_t(2), rates.size(), L"23.976 and 23.9761 are one rate within GeneralRate::kRateTolerance");
			Assert::AreEqual(23.976, rates[0], GeneralRate::kRateTolerance * 23.976);
			Assert::AreEqual(60.0, rates[1], 0.0);
		}

		TEST_METHOD(MeasuredRatesAreAscendingAndDistinct)
		{
			bool reference = true;
			const std::vector<double> rates = DelayBudget::LadderRates({ 60.0, 24.0, 50.0, 24.0, 30000.0 / 1001.0 }, reference);
			Assert::IsFalse(reference);
			AssertSameRates({ 24.0, 30000.0 / 1001.0, 50.0, 60.0 }, rates, L"ascending, duplicates merged");
			Assert::IsTrue(AscendingAndDistinct(rates));
		}

		TEST_METHOD(RatesApartByMoreThanTheToleranceStaySeparate)
		{
			// Derived from the tolerance, not fitted: half of it merges, twice it does not.
			const double base = 50.0;
			const double merged = base * (1.0 + 0.5 * GeneralRate::kRateTolerance);
			const double apart = base * (1.0 + 2.0 * GeneralRate::kRateTolerance);
			bool reference = true;
			Assert::AreEqual(size_t(1), DelayBudget::LadderRates({ base, merged }, reference).size());
			Assert::IsFalse(reference);
			Assert::AreEqual(size_t(2), DelayBudget::LadderRates({ base, apart }, reference).size());
		}

		TEST_METHOD(NonFiniteAndNonPositiveRatesAreDropped)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = std::numeric_limits<double>::infinity();
			bool reference = true;
			const std::vector<double> rates = DelayBudget::LadderRates({ nan, inf, -inf, 0.0, -24.0, 25.0 }, reference);
			Assert::IsFalse(reference);
			AssertSameRates({ 25.0 }, rates, L"only the finite positive rate is kept");
		}

		TEST_METHOD(OnlyUnusableRatesFallBackToTheLabelledReference)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			bool reference = false;
			const std::vector<double> rates = DelayBudget::LadderRates({ nan, 0.0, -60.0 }, reference);
			Assert::IsTrue(reference, L"no usable measured rate is the same as none");
			AssertSameRates(DelayBudget::StandardRates(), rates, L"falls back to StandardRates()");
		}
	};
}
