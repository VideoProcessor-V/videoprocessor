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
#include <VP-V/modules/input/capture/CapturePayload.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>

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

		// Team 4 Item 11a / F4-M2: exercises the production IN-C3 idle-release latch helper
		// Vpv::Capture::UpdateEarlyPoolFullLatch directly (64-bit, restart, lastIncMs==0).
		BEGIN_TEST_METHOD_ATTRIBUTE(EarlyUploadPoolFullIdleReleaseWindowHandles64BitAndRestart)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EarlyUploadPoolFullIdleReleaseWindowHandles64BitAndRestart)
		{
			static constexpr uint64_t kWindow = 10000ull;
			uint64_t lastSeen = 0;
			uint64_t lastIncMs = 0;
			uint64_t shown = 0;
			uint64_t shownAtMs = 0;
			FallbackCatalog::Decision last = FallbackCatalog::EarlyUploadPoolFull(0ull);
			auto step = [&](uint64_t noSlot, uint64_t nowMs) {
				const Vpv::Capture::EarlyPoolFullLatchResult r =
					Vpv::Capture::UpdateEarlyPoolFullLatch(noSlot, nowMs, kWindow, lastSeen, lastIncMs, shown, shownAtMs);
				if (r.emit)
					last = FallbackCatalog::EarlyUploadPoolFull(r.publishedCount);
			};

			// Negative control: noSlot == 0 stays released.
			step(0ull, 1000ull);
			Assert::IsFalse(last.engaged);

			// 64-bit increment engages immediately and holds below kWindow.
			constexpr uint64_t kBig = 5000000000ull;
			step(kBig, 2000ull);
			Assert::IsTrue(last.engaged);
			Assert::IsTrue(Contains(last.reason, std::to_string(kBig)));
			step(kBig, 11999ull);
			Assert::IsTrue(last.engaged, L"must remain engaged strictly below 10000 ms");

			// Idle past kWindow releases while caller's cumulative count remains kBig.
			step(kBig, 12000ull);
			Assert::IsFalse(last.engaged, L"must release at >= 10000 ms idle");
			Assert::AreEqual(kBig, lastSeen, L"cumulative count preserved");

			// External pool restart (noSlot < lastSeen): resets safely and guards lastIncMs == 0.
			step(0ull, 13000ull);
			Assert::AreEqual(0ull, lastIncMs);
			Assert::AreEqual(0ull, shown);
			Assert::IsFalse(last.engaged);
			step(2ull, 14000ull);
			Assert::IsTrue(last.engaged, L"new increment after restart must re-engage");
			Assert::IsTrue(Contains(last.reason, "2 frame(s)"));

			// External pool restart while shown != 0 and noSlot == 0: must immediately emit clear so
			// the FallbackStatus registry latch never stays stuck engaged.
			{
				uint64_t rLastSeen = 0, rLastIncMs = 0, rShown = 0, rShownAtMs = 0;
				FallbackStatus::Registry reg;
				FallbackCatalog::Decision d = FallbackCatalog::EarlyUploadPoolFull(0ull);
				auto rStep = [&](uint64_t noSlot, uint64_t nowMs) {
					const Vpv::Capture::EarlyPoolFullLatchResult r =
						Vpv::Capture::UpdateEarlyPoolFullLatch(noSlot, nowMs, kWindow, rLastSeen, rLastIncMs, rShown, rShownAtMs);
					if (r.emit)
					{
						d = FallbackCatalog::EarlyUploadPoolFull(r.publishedCount);
						FallbackCatalog::Sync(reg, d);
					}
					return r;
				};

				const auto engage = rStep(10ull, 1000ull);
				Assert::IsTrue(engage.emit);
				Assert::AreEqual(10ull, engage.publishedCount);
				Assert::AreEqual(10ull, rShown);
				Assert::IsTrue(reg.Engaged("early upload pool full"));

				// Negative control: steady non-restart call strictly below kWindow emits nothing.
				const auto steady = rStep(10ull, 1200ull);
				Assert::IsFalse(steady.emit, L"negative control: unchanged count below kWindow must not emit");
				Assert::IsTrue(reg.Engaged("early upload pool full"));

				// Restart to zero while shown != 0 must emit clear immediately.
				const auto cleared = rStep(0ull, 1500ull);
				Assert::IsTrue(cleared.emit, L"restart to noSlot==0 while shown!=0 must emit clear");
				Assert::AreEqual(0ull, cleared.publishedCount);
				Assert::AreEqual(0ull, rLastSeen);
				Assert::AreEqual(0ull, rLastIncMs);
				Assert::AreEqual(0ull, rShown);
				Assert::AreEqual(1500ull, rShownAtMs);
				Assert::IsFalse(reg.Engaged("early upload pool full"),
					L"registry latch must clear immediately on external restart to zero");

				// Negative control: repeated zero after clear emits nothing.
				const auto quiet = rStep(0ull, 2000ull);
				Assert::IsFalse(quiet.emit, L"negative control: repeated zero after clear must not re-emit");
			}

			// External pool restart while shown != 0 and 0 < noSlot < lastSeen: must immediately update
			// state and emit the new fault count instead of swallowing it.
			{
				uint64_t rLastSeen = 0, rLastIncMs = 0, rShown = 0, rShownAtMs = 0;
				FallbackStatus::Registry reg;
				FallbackCatalog::Decision d = FallbackCatalog::EarlyUploadPoolFull(0ull);
				auto rStep = [&](uint64_t noSlot, uint64_t nowMs) {
					const Vpv::Capture::EarlyPoolFullLatchResult r =
						Vpv::Capture::UpdateEarlyPoolFullLatch(noSlot, nowMs, kWindow, rLastSeen, rLastIncMs, rShown, rShownAtMs);
					if (r.emit)
					{
						d = FallbackCatalog::EarlyUploadPoolFull(r.publishedCount);
						FallbackCatalog::Sync(reg, d);
					}
					return r;
				};

				const auto engage = rStep(10ull, 1000ull);
				Assert::IsTrue(engage.emit);
				Assert::AreEqual(10ull, rShown);
				Assert::IsTrue(reg.Engaged("early upload pool full"));

				const auto restarted = rStep(3ull, 1500ull);
				Assert::IsTrue(restarted.emit, L"restart to 0 < noSlot < lastSeen while shown!=0 must emit new fault");
				Assert::AreEqual(3ull, restarted.publishedCount);
				Assert::AreEqual(3ull, rLastSeen);
				Assert::AreEqual(3ull, rShown);
				Assert::AreEqual(1500ull, rLastIncMs);
				Assert::AreEqual(1500ull, rShownAtMs);
				Assert::IsTrue(reg.Engaged("early upload pool full"));
				Assert::IsTrue(Contains(d.reason, "3 frame(s)"),
					L"emitted reason must reflect restarted count 3");
				Assert::IsFalse(Contains(d.reason, "10 frame(s)"),
					L"emitted reason must not carry stale pre-restart count 10");

				// Idle release still honors kWindow relative to restarted timestamp (1500 ms).
				const auto hold = rStep(3ull, 11499ull);
				Assert::IsFalse(hold.emit);
				Assert::IsTrue(reg.Engaged("early upload pool full"));
				const auto release = rStep(3ull, 11500ull);
				Assert::IsTrue(release.emit);
				Assert::AreEqual(0ull, release.publishedCount);
				Assert::IsFalse(reg.Engaged("early upload pool full"));
			}
		}

		// Team 7 L4-1: NativePlanarEarly derives rawFullRange and contract.sampleRange together for P010 & P210.
		BEGIN_TEST_METHOD_ATTRIBUTE(NativePlanarEarlyContract_FullAndLimitedRange)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NativePlanarEarlyContract_FullAndLimitedRange)
		{
			struct Contract {
				VideoFrameSampleRange sampleRange = VideoFrameSampleRange::UNKNOWN;
				uint8_t colorDepth = 0;
				uint8_t bitShift = 0;
			};
			const struct Case { int nominal; int overrideMode; bool expectFull; } cases[] = {
				{ 0, 0, false },
				{ 1, 0, true },
				{ 2, 0, false },
				{ 2, 2, true },
				{ 1, 1, false },   // negative control: override=1 forces LIMITED over kNominalRangeFull
				{ 0, 2, true },
			};
			for (VideoFrameEncoding enc : { VideoFrameEncoding::P010, VideoFrameEncoding::P210 })
			{
				for (const Case& tc : cases)
				{
					bool rawFull = !tc.expectFull;
					Contract c;
					Assert::IsTrue(Vpv::Capture::ApplyNativePlanarEarlyContract(
						enc, tc.nominal, tc.overrideMode,
						VideoFrameSampleRange::FULL, VideoFrameSampleRange::LIMITED,
						rawFull, c));
					Assert::AreEqual(tc.expectFull, rawFull);
					Assert::AreEqual(
						static_cast<int>(tc.expectFull ? VideoFrameSampleRange::FULL : VideoFrameSampleRange::LIMITED),
						static_cast<int>(c.sampleRange));
				}
			}
		}

		// Team 7 L4-2: NativePlanarEarly encoding bit-layout table rejects unknown encodings without mutating contract.
		BEGIN_TEST_METHOD_ATTRIBUTE(NativePlanarEarlyContract_EncodingBitLayoutTable)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NativePlanarEarlyContract_EncodingBitLayoutTable)
		{
			const auto p010 = Vpv::Capture::DeriveNativePlanarBitLayout(VideoFrameEncoding::P010);
			Assert::IsTrue(p010.valid && p010.colorDepth == 10u && p010.bitShift == 6u);
			const auto p210 = Vpv::Capture::DeriveNativePlanarBitLayout(VideoFrameEncoding::P210);
			Assert::IsTrue(p210.valid && p210.colorDepth == 10u && p210.bitShift == 6u);
			const auto nv12 = Vpv::Capture::DeriveNativePlanarBitLayout(Vpv::FileEncoding::kNv12);
			Assert::IsTrue(nv12.valid && nv12.colorDepth == 8u && nv12.bitShift == 0u);
			const auto p016 = Vpv::Capture::DeriveNativePlanarBitLayout(Vpv::FileEncoding::kP016);
			Assert::IsTrue(p016.valid && p016.colorDepth == 16u && p016.bitShift == 0u);

			// Negative control: unknown encoding returns valid == false and leaves outContract untouched.
			struct Contract {
				VideoFrameSampleRange sampleRange = VideoFrameSampleRange::FULL;
				uint8_t colorDepth = 12u;
				uint8_t bitShift = 4u;
			} sentinel;
			bool rawFull = true;
			const auto unknownEnc = static_cast<VideoFrameEncoding>(999);
			Assert::IsFalse(Vpv::Capture::DeriveNativePlanarBitLayout(unknownEnc).valid);
			Assert::IsFalse(Vpv::Capture::ApplyNativePlanarEarlyContract(
				unknownEnc, 1, 0,
				VideoFrameSampleRange::FULL, VideoFrameSampleRange::LIMITED,
				rawFull, sentinel));
			Assert::AreEqual(static_cast<int>(VideoFrameSampleRange::FULL), static_cast<int>(sentinel.sampleRange));
			Assert::AreEqual(uint8_t(12u), sentinel.colorDepth);
			Assert::AreEqual(uint8_t(4u), sentinel.bitShift);
		}

		// Team 7 L4-4: VpvResolveNonDvSampleRangeOverride forwards NativePlanarEarly contract sample range.
		BEGIN_TEST_METHOD_ATTRIBUTE(ResolveNonDvSampleRange_ForwardsNativePlanarEarly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ResolveNonDvSampleRange_ForwardsNativePlanarEarly)
		{
			Assert::AreEqual(
				static_cast<int>(VideoFrameSampleRange::FULL),
				static_cast<int>(VpvResolveNonDvSampleRangeOverride(false, std::string(), 0u, 0u, false, false, false, true, VideoFrameSampleRange::FULL)));
			Assert::AreEqual(
				static_cast<int>(VideoFrameSampleRange::LIMITED),
				static_cast<int>(VpvResolveNonDvSampleRangeOverride(false, std::string(), 0u, 0u, false, false, false, true, VideoFrameSampleRange::LIMITED)));
			// Negative controls: UNKNOWN range or Original pathway returns UNKNOWN.
			Assert::AreEqual(
				static_cast<int>(VideoFrameSampleRange::UNKNOWN),
				static_cast<int>(VpvResolveNonDvSampleRangeOverride(false, std::string(), 0u, 0u, false, false, false, true, VideoFrameSampleRange::UNKNOWN)));
			Assert::AreEqual(
				static_cast<int>(VideoFrameSampleRange::UNKNOWN),
				static_cast<int>(VpvResolveNonDvSampleRangeOverride(true, std::string(), 0u, 0u, false, false, false, true, VideoFrameSampleRange::FULL)));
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
