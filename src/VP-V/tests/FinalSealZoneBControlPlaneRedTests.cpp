// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Final Seal Audit — Zone B (Host, Skeleton, Lanes, Queues, Input & Config Control Plane)
// Additive runtime Red-Team tests (MSVC C++14, zero source-grep).
// Do NOT register in VideoProcessor-Test.vcxproj.items.props in this patch; register locally.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/Regulator.h>
#include <VP-V/core/SlotTiming.h>
#include <VP-V/modules/control/config/config_pages/VpvTierModel.h>
#include <VP-V/modules/control/diagnostics/DiagnosticOverrides.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>

#include <array>
#include <clocale>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	class ScopedNumericLocale
	{
	public:
		explicit ScopedNumericLocale(const char* name)
		{
			const char* cur = std::setlocale(LC_NUMERIC, nullptr);
			if (cur)
				previous_ = cur;
			const char* applied = std::setlocale(LC_NUMERIC, name);
			active_ = (applied != nullptr);
		}
		~ScopedNumericLocale()
		{
			if (active_ && !previous_.empty())
				std::setlocale(LC_NUMERIC, previous_.c_str());
		}
		bool Active() const { return active_; }

	private:
		std::string previous_;
		bool active_ = false;
	};

	bool TryEnterCommaDecimalLocale(std::unique_ptr<ScopedNumericLocale>& out)
	{
		static const char* const kCandidates[] = { "de-DE", "German_Germany.1252", "de_DE.UTF-8", "fr-FR", "fr_FR.UTF-8" };
		for (size_t i = 0; i < sizeof(kCandidates) / sizeof(kCandidates[0]); ++i)
		{
			std::unique_ptr<ScopedNumericLocale> candidate(new ScopedNumericLocale(kCandidates[i]));
			if (candidate->Active())
			{
				const struct lconv* lc = std::localeconv();
				if (lc && lc->decimal_point && lc->decimal_point[0] == ',')
				{
					out = std::move(candidate);
					return true;
				}
			}
		}
		return false;
	}
}

namespace FinalSealZoneBControlPlaneRedTests
{
	TEST_CLASS(FinalSealZoneBControlPlaneRedTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(DelayBudgetRejectsNonFiniteFixedCosts)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DelayBudgetRejectsNonFiniteFixedCosts)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = std::numeric_limits<double>::infinity();

			// Negative control: valid finite inputs produce a feasible plan.
			DelayBudget::Inputs valid;
			valid.budgetMs = 250.0;
			valid.sourceFps = 24.0;
			valid.refreshHz = 60.0;
			valid.processingMs = 5.0;
			const DelayBudget::Plan ok = DelayBudget::Compute(valid);
			Assert::IsTrue(ok.feasible);
			Assert::IsTrue(ok.queueFrames > 0);

			// Each fixed-cost field carrying NaN or Inf must be rejected as infeasible (queueFrames == 0).
			const double badValues[2] = { nan, inf };
			for (size_t i = 0; i < 2; ++i)
			{
				DelayBudget::Inputs in = valid;
				in.processingMs = badValues[i];
				Assert::IsFalse(DelayBudget::Compute(in).feasible);
				Assert::AreEqual(0, DelayBudget::Compute(in).queueFrames);

				in = valid;
				in.renderAheadMs = badValues[i];
				Assert::IsFalse(DelayBudget::Compute(in).feasible);

				in = valid;
				in.captureTransferMs = badValues[i];
				Assert::IsFalse(DelayBudget::Compute(in).feasible);

				in = valid;
				in.cadenceLeadMs = badValues[i];
				Assert::IsFalse(DelayBudget::Compute(in).feasible);

				in = valid;
				in.refreshHz = badValues[i];
				Assert::IsFalse(DelayBudget::Compute(in).feasible);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RegulatorIgnoresNonFiniteFrameTimings)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RegulatorIgnoresNonFiniteFrameTimings)
		{
			VpSkeleton::RegConfig cfg;
			cfg.windowSeconds = 0.25; // short window at 41.67 ms/frame
			cfg.emaLongAlpha = 0.2;

			std::vector<VpSkeleton::RegProduct> products;
			VpSkeleton::Regulator reg;
			reg.Configure(products, 41.6667, false, cfg);

			const double inf = std::numeric_limits<double>::infinity();
			const double nan = std::numeric_limits<double>::quiet_NaN();

			// Feed valid frames, then poison with Inf and NaN, then feed valid frames again.
			uint64_t seq = 1;
			for (int i = 0; i < 12; ++i)
				reg.OnFrame(seq++, 10.0, 4.0 + static_cast<double>(i % 3), false);
			Assert::IsTrue(std::isfinite(reg.MarginMs()));

			reg.OnFrame(seq++, 10.0, inf, false);
			reg.OnFrame(seq++, nan, 4.0, false);
			reg.OnFrame(seq++, -inf, 4.0, false);

			for (int i = 0; i < 24; ++i)
				reg.OnFrame(seq++, 10.0, 5.0 + static_cast<double>(i % 2), false);

			Assert::IsTrue(std::isfinite(reg.MarginMs()));
			Assert::IsTrue(reg.MarginMs() >= 0.0);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SlotTimingRejectsOutOfBoundsAndNonFinite)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SlotTimingRejectsOutOfBoundsAndNonFinite)
		{
			SlotTiming::Accumulator acc;
			const SlotTiming::Id id = static_cast<SlotTiming::Id>(0);

			// Valid baseline sample.
			acc.Record(id, 4.0);
			Assert::AreEqual<uint64_t>(1, acc.Samples(id));

			// Out-of-range id and invalid timings must be ignored without corrupting state or writing OOB.
			acc.Record(SlotTiming::Id::Count, 9.0);
			acc.Record(id, std::numeric_limits<double>::quiet_NaN());
			acc.Record(id, std::numeric_limits<double>::infinity());
			acc.Record(id, -3.0);

			Assert::AreEqual<uint64_t>(1, acc.Samples(id));
			Assert::IsTrue(std::isfinite(acc.MeanMs(id)));
			Assert::AreEqual(4.0, acc.MeanMs(id), 1e-9);

			// Non-finite ratio / fallbackRatio must never poison Project().projectedMs.
			std::array<double, SlotTiming::kSlots> ratio{};
			ratio[0] = std::numeric_limits<double>::infinity();
			const SlotTiming::Projection p = SlotTiming::Project(acc, ratio, std::numeric_limits<double>::quiet_NaN(), 16.6);
			Assert::IsTrue(std::isfinite(p.laptopMs));
			Assert::IsTrue(std::isfinite(p.projectedMs));
			Assert::AreEqual(1, p.unmeasuredRatios);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DiagnosticOverridesParseStrictNumberClassicLocale)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DiagnosticOverridesParseStrictNumberClassicLocale)
		{
			std::unique_ptr<ScopedNumericLocale> guard;
			const bool hasComma = TryEnterCommaDecimalLocale(guard);

			double out = 0.0;
			Assert::IsTrue(VpDiagnostics::ParseStrictNumber("0.5", out));
			Assert::AreEqual(0.5, out, 1e-12);
			Assert::IsFalse(VpDiagnostics::ParseStrictNumber("0.5abc", out));
			Assert::IsFalse(VpDiagnostics::ParseStrictNumber("nan", out));
			Assert::IsFalse(VpDiagnostics::ParseStrictNumber("inf", out));

			if (hasComma && guard)
			{
				Assert::IsTrue(VpDiagnostics::ParseStrictNumber("59.94", out));
				Assert::AreEqual(59.94, out, 1e-9);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TierModelSameValueClassicLocale)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TierModelSameValueClassicLocale)
		{
			std::unique_ptr<ScopedNumericLocale> guard;
			const bool hasComma = TryEnterCommaDecimalLocale(guard);

			Assert::IsTrue(Vpv::SameValue("1.0", "1"));
			Assert::IsTrue(Vpv::SameValue("0.50", "0.5"));
			Assert::IsFalse(Vpv::SameValue("1.0", "2.0"));

			if (hasComma && guard)
			{
				Assert::IsTrue(Vpv::SameValue("59.94", "59.940"));
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CodingEvidenceDeserialiseRejectsNullWithNonZeroSize)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CodingEvidenceDeserialiseRejectsNullWithNonZeroSize)
		{
			std::vector<VpUnit::CodingEvidence::TileMeasure> tiles;
			Assert::IsFalse(VpUnit::CodingEvidence::Deserialise(nullptr, 16, tiles));
			Assert::IsTrue(tiles.empty());

			const uint8_t garbage[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
			Assert::IsFalse(VpUnit::CodingEvidence::Deserialise(garbage, sizeof(garbage), tiles));
			Assert::IsTrue(tiles.empty());
		}
	};
}
