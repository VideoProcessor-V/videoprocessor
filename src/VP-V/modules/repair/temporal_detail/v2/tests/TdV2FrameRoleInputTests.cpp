// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FP3 T5 (fp3-spec.md scope 6): temporal detail READS the shared frame-role product (TdV2FrameRoleInput.h) instead of owning a detector.
// A produced lead-2 record engages no P15 stand-in; an absent record or the causal (provisional) form engages StandInKind::P15FramePattern
// with its token; the shared detector's visible counters map onto TD's ledger once per change.
//
// RED on 6bd6f7e0e: TdV2FrameRoleInput.h does not exist (TD runs its own TdV2FrameRoleDetector and engages P15FramePattern on EVERY push,
// produced or not) - compile-excluded in the red phase. The records are made by the real shared detector, not written by hand (rule 13).
// Negative controls: a produced non-peak record is never a confirmed peak; a causal Peak is never confirmed; unchanged counters engage
// nothing new.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/identity/quality_pattern/FrameRoleDetector.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternView.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRoleInput.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace TdV2FrameRoleInputNs
	{
		using QualityPattern::FrameRole;
		using TdV2::StandInKind;
		using TdV2::StandInRegistry;

		QualityPattern::FrameRoleEvidence Ev(uint64_t seq, double score)
		{
			QualityPattern::FrameRoleEvidence ev;
			ev.seq = seq;
			ev.qualityScore = score;
			ev.stepMean = (1.0 - score) * 8.0;
			ev.stepP90 = ev.stepMean * 1.5;
			ev.stepMax = ev.stepMean * 2.0;
			ev.periodX = 8;
			ev.periodY = 8;
			ev.sourceBits = 10;
			return ev;
		}

		// The records the shared detector emits for the base suite's hierarchical GOP (TdV2FrameRoleTests vector) at `lead`.
		std::vector<QualityPattern::Record> RecordsOf(uint8_t lead)
		{
			const double scores[] = { 0.96, 0.76, 0.50, 0.76, 0.92, 0.74, 0.48, 0.74, 0.90 };
			QualityPattern::FrameRoleDetector det(lead);
			std::vector<QualityPattern::Record> out;
			for (size_t i = 0; i < sizeof(scores) / sizeof(scores[0]); ++i)
			{
				const QualityPattern::FrameRoleDecision d = det.PushAndClassify(Ev(100 + i, scores[i]));
				for (const QualityPattern::FrameRoleDecision& f : d.flushedBeforeCut)
					if (f.produced)
						out.push_back(f.record);
				if (d.produced)
					out.push_back(d.record);
			}
			return out;
		}

		const QualityPattern::Record* Find(const std::vector<QualityPattern::Record>& v, uint64_t seq)
		{
			for (const QualityPattern::Record& r : v)
				if (r.seq == seq)
					return &r;
			return nullptr;
		}

		TEST_CLASS(TdV2FrameRoleInputTests)
		{
		public:
			TEST_METHOD(AProducedLeadTwoRecordIsReadWithoutAnyP15StandIn)
			{
				const std::vector<QualityPattern::Record> recs = RecordsOf(2);
				const QualityPattern::Record* peak = Find(recs, 104);    // P (0.92): Peak at lead 2 (base suite)
				const QualityPattern::Record* ref = Find(recs, 101);     // refB (0.76): Reference
				Assert::IsNotNull(peak);
				Assert::IsNotNull(ref);
				Assert::AreEqual(uint8_t(FrameRole::Peak), peak->role, L"fixture: the shared detector's peak");
				StandInRegistry reg;
				const TdV2::FrameRoleInput in = TdV2::FrameRoleInputFromView(QualityPattern::Read(peak, false), &reg, peak);
				Assert::IsTrue(in.produced);
				Assert::IsTrue(in.role == FrameRole::Peak);
				Assert::IsFalse(in.provisional);
				Assert::IsTrue(in.isConfirmedPeak, L"a produced lead-2 Peak is the confirmed anchor");
				// Negative control: a produced Reference is read as such and never confirmed as a peak.
				const TdV2::FrameRoleInput r = TdV2::FrameRoleInputFromView(QualityPattern::Read(ref, false), &reg, ref);
				Assert::IsTrue(r.produced && r.role == FrameRole::Reference && !r.isConfirmedPeak && !r.provisional);
				Assert::IsFalse(reg.IsActive(StandInKind::P15FramePattern), L"the real product is bound: no P15 stand-in");
				Assert::AreEqual(uint64_t(0), reg.HitCount(StandInKind::P15FramePattern));
			}

			TEST_METHOD(AnAbsentRecordEngagesTheP15StandInWithItsToken)
			{
				StandInRegistry reg;
				const TdV2::FrameRoleInput in = TdV2::FrameRoleInputFromView(QualityPattern::Read(nullptr, false), &reg, nullptr);
				Assert::IsFalse(in.produced);
				Assert::IsTrue(in.role == FrameRole::Unknown && !in.isConfirmedPeak && !in.provisional);
				Assert::IsTrue(reg.IsActive(StandInKind::P15FramePattern));
				Assert::AreEqual(uint64_t(1), reg.HitCount(StandInKind::P15FramePattern));
				Assert::IsTrue(reg.Detail(StandInKind::P15FramePattern).find("frame pattern: not produced") != std::string::npos,
					L"the token says why");
				Assert::IsTrue(reg.Detail(StandInKind::P15FramePattern).find("no producer or no record") != std::string::npos,
					L"with the view's reason");
				// A never-written record (unit 0) is absent too.
				QualityPattern::Record z{};
				StandInRegistry reg2;
				Assert::IsFalse(TdV2::FrameRoleInputFromView(QualityPattern::Read(&z, false), &reg2, &z).produced);
				Assert::IsTrue(reg2.Detail(StandInKind::P15FramePattern).find("record never written") != std::string::npos);
				// A null ledger is allowed (nothing to keep honest) and changes nothing of the result.
				Assert::IsFalse(TdV2::FrameRoleInputFromView(QualityPattern::Read(nullptr, false), nullptr, nullptr).produced);
			}

			TEST_METHOD(TheCausalFormIsProvisionalNeverConfirmedAndEngagesTheStandIn)
			{
				const std::vector<QualityPattern::Record> causal = RecordsOf(0);
				const QualityPattern::Record* peak = nullptr;
				for (const QualityPattern::Record& r : causal)
					if (r.role == uint8_t(FrameRole::Peak))
						peak = &r;
				Assert::IsNotNull(peak, L"fixture: the causal detector marks a provisional peak (P 0.92 / 0.90 after a valley)");
				Assert::AreEqual(uint8_t(1), peak->causal);
				StandInRegistry reg;
				const TdV2::FrameRoleInput in = TdV2::FrameRoleInputFromView(QualityPattern::Read(peak, true), &reg, peak);
				Assert::IsTrue(in.produced && in.provisional);
				Assert::IsTrue(in.role == FrameRole::Peak);
				Assert::IsFalse(in.isConfirmedPeak, L"a causal peak is never the confirmed anchor");
				Assert::IsTrue(reg.IsActive(StandInKind::P15FramePattern));
				Assert::IsTrue(reg.Detail(StandInKind::P15FramePattern).find("frame pattern: provisional") != std::string::npos);
			}

			// Integrator ruling (FP3 finding 5): a record that is present but carries no inferred role (late / missing coding evidence:
			// FrameRoleDetector::PushMissingEvidence, an Unknown record without kValidRole, NOT provisional at lead 2) must not be read
			// silently: TD engages the P15 stand-in. Negative control: a present record WITH a valid role engages nothing.
			TEST_METHOD(APresentRecordWithoutAnInferredRoleEngagesTheP15StandIn)
			{
				QualityPattern::FrameRoleDetector det(2);
				det.PushAndClassify(Ev(1, 0.95));
				det.PushAndClassify(Ev(2, 0.52));
				det.PushAndClassify(Ev(3, 0.91));
				const QualityPattern::FrameRoleDecision late = det.PushMissingEvidence(4, 10);
				Assert::IsTrue(late.produced, L"fixture: the late frame has its own record");
				const QualityPattern::Record& r = late.record;
				Assert::AreEqual(uint64_t(4), r.seq);
				Assert::AreEqual(QualityPattern::kUnitVersion, r.unit);
				Assert::IsTrue((r.validityBits & QualityPattern::kValidRole) == 0, L"fixture: no inferred role");
				Assert::IsTrue((r.validityBits & QualityPattern::kProvisional) == 0 && r.causal == 0,
					L"fixture: the record alone does not say provisional (the case the view reads as available)");
				StandInRegistry reg;
				// The TD reader hands the record it read (TdV2FrameRoleInput.h: the role check needs the record's validity bits).
				const TdV2::FrameRoleInput in = TdV2::FrameRoleInputFromView(QualityPattern::Read(&r, false), &reg, &r);
				Assert::IsTrue(in.role == FrameRole::Unknown && !in.isConfirmedPeak);
				Assert::IsTrue(reg.IsActive(StandInKind::P15FramePattern), L"a role-less record is a visible stand-in, never silent");
				Assert::AreEqual(uint64_t(1), reg.HitCount(StandInKind::P15FramePattern));
				Assert::IsTrue(reg.Detail(StandInKind::P15FramePattern).find("frame pattern: no role") != std::string::npos, L"its token");
				// Negative control: the record of a frame with a valid role (a lead-2 Reference of the GOP fixture) engages nothing.
				const std::vector<QualityPattern::Record> recs = RecordsOf(2);
				const QualityPattern::Record* valid = Find(recs, 103);
				Assert::IsNotNull(valid);
				Assert::IsTrue((valid->validityBits & QualityPattern::kValidRole) != 0);
				StandInRegistry reg2;
				const TdV2::FrameRoleInput v = TdV2::FrameRoleInputFromView(QualityPattern::Read(valid, false), &reg2, valid);
				Assert::IsTrue(v.produced && v.role == FrameRole::Reference);
				Assert::IsFalse(reg2.IsActive(StandInKind::P15FramePattern));
			}

			TEST_METHOD(DetectorCountersMapOntoTheTdLedgerOncePerChange)
			{
				QualityPattern::FrameRoleDetector det(2);
				StandInRegistry reg;
				QualityPattern::DetectorCounters seen{};
				// Negative control: no degraded path yet -> nothing engaged.
				det.PushAndClassify(Ev(1, 0.9));
				TdV2::EngageFromDetectorCounters(det.Counters(), seen, &reg);
				Assert::IsFalse(reg.IsActive(StandInKind::NonFiniteClosure));
				Assert::IsFalse(reg.IsActive(StandInKind::FlashFrameAbstained));
				// A non-finite frame: the detector counts it, TD shows it once.
				det.PushAndClassify(Ev(2, std::numeric_limits<double>::quiet_NaN()));
				Assert::AreEqual(uint64_t(1), det.Counters().nonFiniteEvidence);
				TdV2::EngageFromDetectorCounters(det.Counters(), seen, &reg);
				Assert::IsTrue(reg.IsActive(StandInKind::NonFiniteClosure));
				Assert::AreEqual(uint64_t(1), reg.HitCount(StandInKind::NonFiniteClosure));
				TdV2::EngageFromDetectorCounters(det.Counters(), seen, &reg);
				Assert::AreEqual(uint64_t(1), reg.HitCount(StandInKind::NonFiniteClosure), L"unchanged counters engage nothing new");
				// A flash frame is counted by the detector and shown as FlashFrameAbstained.
				QualityPattern::FrameRoleEvidence flash = Ev(3, 0.5);
				flash.isFlash = true;
				det.PushAndClassify(flash);
				Assert::AreEqual(uint64_t(1), det.Counters().flashAbstained);
				TdV2::EngageFromDetectorCounters(det.Counters(), seen, &reg);
				Assert::IsTrue(reg.IsActive(StandInKind::FlashFrameAbstained));
				Assert::AreEqual(uint64_t(1), reg.HitCount(StandInKind::NonFiniteClosure), L"only the counter that moved is engaged");
			}
		};
	}
}
