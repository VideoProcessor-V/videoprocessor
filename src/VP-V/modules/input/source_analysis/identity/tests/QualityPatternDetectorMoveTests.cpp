// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FP3 T1 (fp3-spec.md): the frame-level P15 / P15c detector MOVED from repair/temporal_detail/v2/TdV2FrameRole.* into
// identity/quality_pattern/FrameRoleDetector.* (namespace QualityPattern, one copy owned by quality_pattern) with NO behaviour change.
//
// The goldens are NOT pasted outputs (rule 13). Each expected 64-byte record is BUILT here, field by field, from the input evidence and
// the record law of the base detector at 6bd6f7e0e (TdV2FrameRole.cpp ClassifyTargetWithLead / Abstain / ToQ88 / IsExactCopy), cited
// at each field. The roles are the ones the base suite TdV2FrameRoleTests asserts for the same vectors (it passes on the base). The
// whole record is then byte-compared (memcmp of all 64 B, spare words included) with the moved detector's output.
//
// RED on 6bd6f7e0e: FrameRoleDetector.h does not exist under quality_pattern (the detector lives in TD) - compile-excluded in the red
// phase, which is the right reason (the shared product owner has no detector). Negative controls: the same frames through a lead-0
// detector differ from the lead-2 goldens (leadUsed / causal / kProvisional bytes), and a one-bit change of a golden is detected.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/identity/quality_pattern/FrameRoleDetector.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternRecord.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace QualityPatternDetectorMoveNs
	{
		using QualityPattern::FrameRole;
		using QualityPattern::PeakValley;
		using QualityPattern::Record;

		// The evidence the base suite used (TdV2FrameRoleTests.cpp MakeEv at 6bd6f7e0e): p90 = 1.5 x mean, max = 2 x mean, an 8 px grid.
		static QualityPattern::FrameRoleEvidence MakeEv(uint64_t seq, double score, double stepMean = 1.0,
			double copy1 = 0.0, double copy2 = 0.0, bool isCut = false, bool isFade = false)
		{
			QualityPattern::FrameRoleEvidence ev;
			ev.seq = seq;
			ev.qualityScore = score;
			ev.stepMean = stepMean;
			ev.stepP90 = stepMean * 1.5;
			ev.stepMax = stepMean * 2.0;
			ev.periodX = 8;
			ev.periodY = 8;
			ev.exactCopyFracPrev1 = copy1;
			ev.exactCopyFracPrev2 = copy2;
			ev.isCut = isCut;
			ev.isFade = isFade;
			ev.sourceBits = 10;
			return ev;
		}

		// Base ToQ88 (TdV2FrameRole.cpp:2194): 0 for non-finite or <= 0, else round(v * 2^8) saturated at 65535 (Q8.8 record layout).
		static uint16_t Q88(double v)
		{
			if (!std::isfinite(v) || v <= 0.0)
				return 0;
			const double s = std::round(v * 256.0);
			return s >= 65535.0 ? uint16_t(65535) : uint16_t(s);
		}

		// The fields every ClassifyTargetWithLead record carries before any branch (TdV2FrameRole.cpp:2253-2271):
		// unit, seq, leadUsed, causal = (lead == 0), score = float(clamp01(score)) (forensic off: EffectiveScore = Clamp01(qualityScore)),
		// the three Q8.8 steps, the grid periods, validity Score | Steps | Copy (+ Grid when a period > 0) (+ Provisional when forced or
		// lead < 2). Every other byte (rank, window, phases, copy flags, spares) stays zero unless a branch below writes it.
		static Record BaseFields(const QualityPattern::FrameRoleEvidence& ev, uint8_t lead, bool provisional)
		{
			Record r;
			std::memset(&r, 0, sizeof(r));
			r.unit = QualityPattern::kUnitVersion;
			r.seq = ev.seq;
			r.leadUsed = lead;
			r.causal = lead == 0 ? 1u : 0u;
			const double sc = ev.qualityScore < 0.0 ? 0.0 : (ev.qualityScore > 1.0 ? 1.0 : ev.qualityScore);
			r.score = float(sc);
			r.stepMean = Q88(ev.stepMean);
			r.stepP90 = Q88(ev.stepP90);
			r.stepMax = Q88(ev.stepMax);
			r.gridPeriodX = ev.periodX;
			r.gridPeriodY = ev.periodY;
			r.validityBits = QualityPattern::kValidScore | QualityPattern::kValidSteps | QualityPattern::kValidCopy;
			if (ev.periodX > 0 || ev.periodY > 0)
				r.validityBits |= QualityPattern::kValidGrid;
			if (provisional || lead < 2)
				r.validityBits |= QualityPattern::kProvisional;
			return r;
		}

		// A ranked (Peak / Reference / NonReference) record (TdV2FrameRole.cpp:2362-2364, 2470-2489): rank = number of unique window
		// scores strictly above the target's by more than the 1e-9 numerical floor, windowFrames = the unique window size, + Rank + Role.
		static Record Ranked(const QualityPattern::FrameRoleEvidence& ev, uint8_t lead, const std::vector<double>& uniqueWindow,
			FrameRole role)
		{
			Record r = BaseFields(ev, lead, false);
			uint16_t better = 0;
			for (double s : uniqueWindow)
				if (s > ev.qualityScore + 1e-9)
					++better;
			r.rank = better;
			r.windowFrames = uint16_t(uniqueWindow.size());
			r.validityBits |= QualityPattern::kValidRank | QualityPattern::kValidRole;
			r.role = uint8_t(role);
			r.peakValley = uint8_t(role == FrameRole::Peak ? PeakValley::Peak : role == FrameRole::NonReference ? PeakValley::Valley : PeakValley::None);
			return r;
		}

		static void AssertSameBytes(const Record& expected, const Record& actual, const wchar_t* what)
		{
			static_assert(sizeof(Record) == 64, "the frame-pattern record is 64 B");
			Assert::AreEqual(0, std::memcmp(&expected, &actual, sizeof(Record)), what);
		}

		TEST_CLASS(QualityPatternDetectorMoveTests)
		{
		public:
			// TdV2FrameRoleTests::SyntheticGopDetectsPeaksAndValleysWithLead2 vector: hierarchical GOP, lead 2, all seven emitted records.
			TEST_METHOD(MovedDetectorReproducesTheHierarchicalGopRecordsByteForByte)
			{
				const double scores[] = { 0.96, 0.76, 0.50, 0.76, 0.92, 0.74, 0.48, 0.74, 0.90 };
				const size_t n = sizeof(scores) / sizeof(scores[0]);
				// Roles: k 0, 4 Peak; k 2, 6 NonReference; k 1, 3 Reference (asserted by the base suite). k 5 (0.74 between 0.92 and
				// 0.48) is 0.26 above its next and 0.18 below its previous unique neighbour. The margin is 0.5 x robustSigma / sqrt(N),
				// N >= 3, and each sigma term is bounded by the spread S = 0.48: MAD <= S / 2 so 1.4826 MAD <= 0.356; IQR / 1.349 <= 0.356;
				// S / 4 = 0.12. So margin <= 0.5 x 0.356 / sqrt(3) = 0.103 < 0.18: neither peak nor valley, Reference
				// (TdV2FrameRole.cpp:2384-2432, 2480-2484).
				const FrameRole roles[] = { FrameRole::Peak, FrameRole::Reference, FrameRole::NonReference, FrameRole::Reference,
					FrameRole::Peak, FrameRole::Reference, FrameRole::NonReference };

				QualityPattern::FrameRoleDetector det(2);
				std::vector<QualityPattern::FrameRoleEvidence> evs;
				size_t checked = 0;
				for (size_t i = 0; i < n; ++i)
				{
					evs.push_back(MakeEv(100 + i, scores[i], (1.0 - scores[i]) * 8.0));
					const QualityPattern::FrameRoleDecision dec = det.PushAndClassify(evs.back());
					if (i < 2)
					{
						Assert::IsFalse(dec.produced, L"lead 2 warm-up emits nothing");
						continue;
					}
					const size_t k = i - 2;   // the target is two frames behind the newest (lead 2)
					Assert::IsTrue(dec.produced);
					Assert::IsTrue(dec.flushedBeforeCut.empty());
					// The window holds every pushed frame (<= kMaxWindowFrames = 9 here), all unique (no copies, fades or flashes).
					const std::vector<double> window(scores, scores + i + 1);
					AssertSameBytes(Ranked(evs[k], 2, window, roles[k]), dec.record, L"moved detector record == base-law record (64 B)");
					++checked;
				}
				Assert::AreEqual(size_t(7), checked);
			}

			// TdV2FrameRoleTests::CadenceRepeatsNeverPromotedToPeaks vector: the 3:2 copies are ExactCopy records with kCopyOfPrev1.
			TEST_METHOD(MovedDetectorReproducesTheExactCopyRecordsByteForByte)
			{
				const QualityPattern::FrameRoleEvidence seq[] = {
					MakeEv(1, 0.95, 0.5, 0.0, 0.0), MakeEv(2, 0.95, 0.5, 1.0, 0.0), MakeEv(3, 0.50, 4.0, 0.0, 0.0),
					MakeEv(4, 0.50, 4.0, 1.0, 0.0), MakeEv(5, 0.90, 0.8, 0.0, 0.0), MakeEv(6, 0.90, 0.8, 1.0, 0.0),
					MakeEv(7, 0.52, 3.8, 0.0, 0.0) };
				QualityPattern::FrameRoleDetector det(2);
				size_t copies = 0;
				for (size_t i = 0; i < 7; ++i)
				{
					const QualityPattern::FrameRoleDecision dec = det.PushAndClassify(seq[i]);
					if (i < 2)
						continue;
					const QualityPattern::FrameRoleEvidence& t = seq[i - 2];
					if (t.exactCopyFracPrev1 >= 15.0 / 16.0)
					{
						// Copy branch (TdV2FrameRole.cpp:2284-2297): base fields + copy flags + Role, ExactCopy, no rank / window.
						Record r = BaseFields(t, 2, false);
						r.exactCopyFlags = QualityPattern::kCopyOfPrev1;
						r.role = uint8_t(FrameRole::ExactCopy);
						r.validityBits |= QualityPattern::kValidRole;
						AssertSameBytes(r, dec.record, L"exact-copy record == base-law record (64 B)");
						++copies;
					}
				}
				Assert::AreEqual(size_t(2), copies, L"seq 2 and 4 are classified inside the loop (seq 6 needs two more frames)");
			}

			// TdV2FrameRoleTests::SceneCutAndFadeResetWindowAndAbstainVisibly vector: the FadeActive abstain record of seq 6.
			TEST_METHOD(MovedDetectorReproducesTheFadeAbstainRecordByteForByte)
			{
				QualityPattern::FrameRoleDetector det(2);
				det.PushAndClassify(MakeEv(1, 0.95));
				det.PushAndClassify(MakeEv(2, 0.55));
				det.PushAndClassify(MakeEv(3, 0.90));
				det.PushAndClassify(MakeEv(4, 0.92, 0.5, 0.0, 0.0, true, false));
				det.PushAndClassify(MakeEv(5, 0.55));
				const QualityPattern::FrameRoleEvidence fade = MakeEv(6, 0.70, 2.0, 0.0, 0.0, false, true);
				det.PushAndClassify(fade);
				det.PushAndClassify(MakeEv(7, 0.65));
				const QualityPattern::FrameRoleDecision dec = det.PushAndClassify(MakeEv(8, 0.60));
				Assert::IsTrue(dec.abstain == QualityPattern::AbstainReason::FadeActive);
				Assert::IsTrue(dec.produced);
				// Fade branch (TdV2FrameRole.cpp:2278-2281 -> Abstain :2212-2240): the base fields stay, role Unknown, peakValley None.
				Record r = BaseFields(fade, 2, false);
				r.role = uint8_t(FrameRole::Unknown);
				AssertSameBytes(r, dec.record, L"fade abstain record == base-law record (64 B)");
				Assert::AreEqual(uint64_t(1), det.AbstainCount(QualityPattern::AbstainReason::FadeActive));
				Assert::AreEqual(uint64_t(1), det.AbstainCount(QualityPattern::AbstainReason::CutReset));
			}

			// TdV2FrameRoleTests::FlatQualityAndNonFiniteAbstainVisibly vector: LowRhythmContrast then NonFiniteEvidence records.
			TEST_METHOD(MovedDetectorReproducesTheFlatAndNonFiniteAbstainRecordsByteForByte)
			{
				QualityPattern::FrameRoleDetector det(2);
				det.PushAndClassify(MakeEv(1, 0.80));
				det.PushAndClassify(MakeEv(2, 0.80));
				const QualityPattern::FrameRoleEvidence first = MakeEv(1, 0.80);
				const QualityPattern::FrameRoleDecision flat = det.PushAndClassify(MakeEv(3, 0.80));
				Assert::IsTrue(flat.abstain == QualityPattern::AbstainReason::LowRhythmContrast);
				// Low-contrast branch (TdV2FrameRole.cpp:2360-2375): the rank / window are written BEFORE the spread test, then Abstain.
				Record r = BaseFields(first, 2, false);
				r.rank = 0;
				r.windowFrames = 3;
				r.validityBits |= QualityPattern::kValidRank;
				AssertSameBytes(r, flat.record, L"low-rhythm abstain record == base-law record (64 B)");

				// Non-finite (TdV2FrameRole.cpp:1852-1877): a FRESH decision (unit, seq, leadUsed = the detector lead, causal 0, no
				// provisional at lead 2); the pending seq 2 and 3 are flushed first, provisional, in order.
				const QualityPattern::FrameRoleDecision nan = det.PushAndClassify(MakeEv(4, std::numeric_limits<double>::quiet_NaN()));
				Assert::IsTrue(nan.abstain == QualityPattern::AbstainReason::NonFiniteEvidence);
				Record z;
				std::memset(&z, 0, sizeof(z));
				z.unit = QualityPattern::kUnitVersion;
				z.seq = 4;
				z.leadUsed = 2;
				AssertSameBytes(z, nan.record, L"non-finite abstain record == base-law record (64 B)");
				Assert::AreEqual(size_t(2), nan.flushedBeforeCut.size());
				Assert::AreEqual(uint64_t(2), nan.flushedBeforeCut[0].record.seq);
				Assert::AreEqual(uint64_t(3), nan.flushedBeforeCut[1].record.seq);
			}

			// Negative controls: the goldens are lead-specific (a lead-0 detector differs on the same frames) and the byte compare sees
			// a single flipped bit.
			TEST_METHOD(MoveGoldensAreLeadSpecificAndTheByteCompareSeesOneBit)
			{
				const double scores[] = { 0.96, 0.76, 0.50, 0.76, 0.92 };
				QualityPattern::FrameRoleDetector causal(0);
				std::vector<QualityPattern::FrameRoleEvidence> evs;
				size_t differing = 0, compared = 0;
				for (size_t i = 0; i < 5; ++i)
				{
					evs.push_back(MakeEv(100 + i, scores[i], (1.0 - scores[i]) * 8.0));
					const QualityPattern::FrameRoleDecision dec = causal.PushAndClassify(evs.back());
					if (!dec.produced || i < 2)
						continue;
					const std::vector<double> window(scores, scores + i + 1);
					const Record lead2 = Ranked(evs[i], 2, window, FrameRole::Reference);
					++compared;
					if (std::memcmp(&lead2, &dec.record, sizeof(Record)) != 0)
						++differing;
					Assert::AreEqual(uint8_t(0), dec.record.leadUsed);
					Assert::AreEqual(uint8_t(1), dec.record.causal);
					Assert::IsTrue((dec.record.validityBits & QualityPattern::kProvisional) != 0);
				}
				Assert::IsTrue(compared > 0);
				Assert::AreEqual(compared, differing, L"a lead-2 golden never matches a causal record");

				Record a = BaseFields(MakeEv(1, 0.5), 2, false);
				Record b = a;
				b.spare[4] ^= 1u;
				Assert::AreNotEqual(0, std::memcmp(&a, &b, sizeof(Record)), L"the compare covers the spare words");
			}
		};
	}
}
