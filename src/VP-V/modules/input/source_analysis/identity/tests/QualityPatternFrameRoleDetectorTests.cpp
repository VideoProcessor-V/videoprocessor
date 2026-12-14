// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FP3 (moved with the detector from repair/temporal_detail/v2/tests/TdV2FrameRoleTests.cpp; quality_pattern owns the one copy):
// adversarial verification of the picture-only P15/P15c frame-role detector QualityPattern::FrameRoleDetector (64-byte Record):
//   - Synthetic GOP cadence (hierarchical + flat-bottom I-B-B-P)
//   - 3:2 pulldown exact-copy protection (never promoted to Peak)
//   - Cut/fade reset & visible abstention
//   - Causal short-queue provisional mode
//   - Strict no-duplicate seq emission across warmup, CutReset, and double flush
//   - Flat-bottom I-B-B-P stability under tiny noise jitter (with naive MAD-only negative control!)
//   - Invalid sourceBits fail-closed with AbstainReason::NonFiniteEvidence
// Every assertion of the base is kept; the StandInRegistry engagements are now the detector's own visible counters (exact counts).
// The TD-owned P16 stand-in tests stay in TdV2FrameRoleTests.cpp. CPU only.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/RobustStats.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/FrameRoleDetector.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <random>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace QualityPatternFrameRoleNs
	{
		using namespace QualityPattern;
		using QualityPattern::FrameRole;
		using QualityPattern::PeakValley;

		static FrameRoleEvidence MakeEv(uint64_t seq, double score, double stepMean = 1.0,
		                                double copy1 = 0.0, double copy2 = 0.0,
		                                bool isCut = false, bool isFade = false, int sourceBits = 10)
		{
			FrameRoleEvidence ev;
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
			ev.sourceBits = sourceBits;
			return ev;
		}

		TEST_CLASS(QualityPatternFrameRoleDetectorTests)
		{
		public:
			TEST_METHOD(SyntheticGopDetectsPeaksAndValleysWithLead2)
			{
				// Hierarchical GOP: I(0.96), refB(0.76), B(0.50), refB(0.76), P(0.92), refB(0.74), B(0.48), refB(0.74), P(0.90)
				const double scores[] = { 0.96, 0.76, 0.50, 0.76, 0.92, 0.74, 0.48, 0.74, 0.90 };
				const size_t n = sizeof(scores) / sizeof(scores[0]);

				FrameRoleDetector det(2);
				std::vector<FrameRoleDecision> decisions;
				for (size_t i = 0; i < n; ++i)
				{
					const auto dec = det.PushAndClassify(MakeEv(100 + i, scores[i], (1.0 - scores[i]) * 8.0));
					if (i >= 2)
						decisions.push_back(dec);
				}

				// decisions[k] corresponds to input index k (seq 100 + k), for k = 0..6.
				Assert::AreEqual(static_cast<size_t>(7), decisions.size());
				// Verify exact 64-byte QualityPattern::Record header & non-provisional P15 flags.
				Assert::AreEqual(QualityPattern::kUnitVersion, decisions[4].record.unit);
				Assert::AreEqual(static_cast<uint8_t>(2), decisions[4].record.leadUsed);
				Assert::AreEqual(static_cast<uint8_t>(0), decisions[4].record.causal);
				Assert::IsTrue((decisions[4].record.validityBits & QualityPattern::kProvisional) == 0);
				Assert::IsTrue((decisions[4].record.validityBits & QualityPattern::kValidRole) != 0);

				// k = 0 (I=0.96) -> Peak; k = 1 (refB=0.76) -> Reference; k = 2 (B=0.50) -> NonReference/Valley;
				// k = 3 (refB=0.76) -> Reference; k = 4 (P=0.92) -> Peak; k = 6 (B=0.48) -> NonReference/Valley.
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Peak), decisions[0].record.role);
				Assert::AreEqual(static_cast<uint8_t>(PeakValley::Peak), decisions[0].record.peakValley);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Reference), decisions[1].record.role);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::NonReference), decisions[2].record.role);
				Assert::AreEqual(static_cast<uint8_t>(PeakValley::Valley), decisions[2].record.peakValley);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Reference), decisions[3].record.role);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Peak), decisions[4].record.role);
				Assert::AreEqual(static_cast<uint8_t>(PeakValley::Peak), decisions[4].record.peakValley);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::NonReference), decisions[6].record.role);
				Assert::AreEqual(static_cast<uint8_t>(PeakValley::Valley), decisions[6].record.peakValley);

				// Also verify flat-bottom I-B-B-P cadence classifies both B-frames as valleys and P as peak.
				FrameRoleDetector detIbbp(2);
				const double ibbp[] = { 0.95, 0.55, 0.55, 0.88, 0.55, 0.55, 0.88 };
				std::vector<FrameRoleDecision> dIbbp;
				for (size_t i = 0; i < 7; ++i)
				{
					const auto dec = detIbbp.PushAndClassify(MakeEv(200 + i, ibbp[i]));
					if (i >= 2) dIbbp.push_back(dec);
				}
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::NonReference), dIbbp[1].record.role);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::NonReference), dIbbp[2].record.role);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Peak), dIbbp[3].record.role);
				// FP3: the detector no longer takes a StandInRegistry; every push is counted visibly (Counters().pushes) and a TD reader maps it
				// onto StandInKind::P15FramePattern (TdV2FrameRoleInputTests). The base engaged the stand-in on EVERY push: exact counts here.
				Assert::AreEqual(static_cast<uint64_t>(n), det.Counters().pushes);
				Assert::AreEqual(static_cast<uint64_t>(7), detIbbp.Counters().pushes);
			}

			TEST_METHOD(CadenceRepeatsNeverPromotedToPeaks)
			{
				// 3:2 pulldown style stream: high-score peak followed by exact duplicate, then valley + duplicate, then peak.
				FrameRoleDetector det(2);

				const FrameRoleEvidence seq[] = {
					MakeEv(1, 0.95, 0.5, 0.0, 0.0),   // unique Peak
					MakeEv(2, 0.95, 0.5, 1.0, 0.0),   // exact copy of seq 1 -> MUST be ExactCopy, NEVER Peak!
					MakeEv(3, 0.50, 4.0, 0.0, 0.0),   // unique Valley
					MakeEv(4, 0.50, 4.0, 1.0, 0.0),   // exact copy of seq 3 -> MUST be ExactCopy
					MakeEv(5, 0.90, 0.8, 0.0, 0.0),   // unique Peak
					MakeEv(6, 0.90, 0.8, 1.0, 0.0),   // exact copy of seq 5
					MakeEv(7, 0.52, 3.8, 0.0, 0.0)    // unique Valley
				};

				std::vector<FrameRoleDecision> out;
				for (size_t i = 0; i < 7; ++i)
				{
					const auto dec = det.PushAndClassify(seq[i]);
					if (i >= 2)
						out.push_back(dec);
				}

				// out[1] is seq 2 (duplicate of high-score Peak): MUST be ExactCopy with kCopyOfPrev1!
				Assert::AreEqual(static_cast<uint64_t>(2), out[1].record.seq);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::ExactCopy), out[1].record.role,
					L"Cadence repeat of a peak frame must NEVER be promoted to Peak");
				Assert::IsTrue((out[1].record.exactCopyFlags & QualityPattern::kCopyOfPrev1) != 0);

				// out[2] is seq 3 (unique valley) and out[4] is seq 5 (unique peak), unaffected by intermediate duplicates!
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::NonReference), out[2].record.role);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::ExactCopy), out[3].record.role);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Peak), out[4].record.role);
			}

			TEST_METHOD(SceneCutAndFadeResetWindowAndAbstainVisibly)
			{
				FrameRoleDetector det(2);

				// Feed pre-cut sequence.
				det.PushAndClassify(MakeEv(1, 0.95));
				det.PushAndClassify(MakeEv(2, 0.55));
				det.PushAndClassify(MakeEv(3, 0.90));
				Assert::AreEqual(static_cast<size_t>(3), det.WindowSize());

				// Cut arrives at seq 4 -> flushes window to size 1 and abstains with CutReset.
				const auto cutDec = det.PushAndClassify(MakeEv(4, 0.92, 0.5, 0.0, 0.0, true, false));
				Assert::AreEqual(static_cast<uint8_t>(AbstainReason::CutReset), static_cast<uint8_t>(cutDec.abstain));
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Unknown), cutDec.record.role);
				Assert::IsFalse(cutDec.produced, L"Lead-2 cut frame must buffer cleanly without premature emission");
				Assert::AreEqual(static_cast<size_t>(1), det.WindowSize(), L"Cut must flush pre-cut history");
				Assert::AreEqual(static_cast<uint64_t>(1), det.AbstainCount(AbstainReason::CutReset));

				// Next frame at seq 5 still has insufficient post-cut window (lead=2 needs 3 frames).
				const auto post1 = det.PushAndClassify(MakeEv(5, 0.55));
				Assert::AreEqual(static_cast<uint8_t>(AbstainReason::InsufficientWindow), static_cast<uint8_t>(post1.abstain));
				Assert::IsFalse(post1.produced, L"Post-cut warmup must not prematurely emit");

				// Fade frame at seq 6 (classified when seq 8 arrives) -> abstains visibly with FadeActive.
				det.PushAndClassify(MakeEv(6, 0.70, 2.0, 0.0, 0.0, false, true));
				det.PushAndClassify(MakeEv(7, 0.65));
				const auto fadeDec = det.PushAndClassify(MakeEv(8, 0.60));
				Assert::AreEqual(static_cast<uint64_t>(6), fadeDec.record.seq);
				Assert::AreEqual(static_cast<uint8_t>(AbstainReason::FadeActive), static_cast<uint8_t>(fadeDec.abstain));
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Unknown), fadeDec.record.role);
				Assert::AreEqual(static_cast<uint64_t>(1), det.AbstainCount(AbstainReason::FadeActive));
			}

			TEST_METHOD(NoDuplicateSeqEmittedAcrossWarmupCutResetAndFlush)
			{
				// H10 Adversarial EXACTLY-ONCE Delivery Proof (Rule 3 & Rule 4):
				// Every unique pushed seq (1..14) MUST be emitted with produced == true EXACTLY ONCE
				// (zero duplicates AND zero silently dropped pre-cut or stream-end sequences 4, 5, 9, 10, 13!)
				// across initial warmup, steady-state GOP, multiple CutResets (flushedBeforeCut),
				// post-cut warmups, and FlushEndOfStream(), with DroppedRecordCount() == 0!
				FrameRoleDetector det(2);
				std::map<uint64_t, int> emitCount;
				std::map<uint64_t, int> naiveNoFlushEmitCount;

				auto recordEmit = [&](const FrameRoleDecision& d)
				{
					if (d.produced)
						++emitCount[d.record.seq];
				};

				const FrameRoleEvidence stream[] = {
					MakeEv(1,  0.95),                         // warmup 1 -> produced == false
					MakeEv(2,  0.55),                         // warmup 2 -> produced == false
					MakeEv(3,  0.90),                         // emits seq 1
					MakeEv(4,  0.52),                         // emits seq 2
					MakeEv(5,  0.91),                         // emits seq 3  (buffered: 4, 5)
					MakeEv(6,  0.94, 0.5, 0.0, 0.0, true),    // CutReset #1 -> flushedBeforeCut emits 4, 5; seq 6 buffered
					MakeEv(7,  0.54),                         // post-cut warmup -> produced == false
					MakeEv(8,  0.89),                         // emits seq 6 (post-cut anchor!)
					MakeEv(9,  0.53),                         // emits seq 7
					MakeEv(10, 0.90),                         // emits seq 8  (buffered: 9, 10)
					MakeEv(11, 0.93, 0.5, 0.0, 0.0, true),    // CutReset #2 -> flushedBeforeCut emits 9, 10; seq 11 buffered
					MakeEv(12, 0.51),                         // post-cut warmup -> produced == false
					MakeEv(13, 0.88),                         // emits seq 11
					MakeEv(14, 0.52)                          // emits seq 12 (buffered: 13, 14)
				};

				for (size_t i = 0; i < sizeof(stream) / sizeof(stream[0]); ++i)
				{
					const auto dec = det.PushAndClassify(stream[i]);
					if (i == 0 || i == 1 || i == 5 || i == 6 || i == 10 || i == 11)
					{
						Assert::IsFalse(dec.produced,
							L"Warmup and lead-2 CutReset calls must keep produced == false to prevent duplicate seq");
					}
					if (i == 5 || i == 10)
					{
						Assert::AreEqual(static_cast<size_t>(2), dec.flushedBeforeCut.size(),
							L"CutReset with lead=2 must flush both pending pre-cut buffered frames in flushedBeforeCut");
						for (const auto& fl : dec.flushedBeforeCut)
						{
							Assert::IsTrue(fl.produced, L"Every flushedBeforeCut record must have produced == true");
							Assert::IsTrue((fl.record.validityBits & QualityPattern::kProvisional) != 0,
								L"Pre-cut flushed records with reduced lead must be visibly marked kProvisional");
							recordEmit(fl);
						}
					}
					else
					{
						Assert::IsTrue(dec.flushedBeforeCut.empty(),
							L"Non-cut frames must not populate flushedBeforeCut");
					}
					recordEmit(dec);
					if (dec.produced)
						++naiveNoFlushEmitCount[dec.record.seq];
				}

				// Stream end: FlushEndOfStream() must emit remaining buffered frames (13 and 14) as provisional,
				// and a second call must return empty (zero duplicates)!
				const auto eosFlushed = det.FlushEndOfStream();
				Assert::AreEqual(static_cast<size_t>(2), eosFlushed.size(),
					L"FlushEndOfStream must flush both trailing buffered frames (13 and 14)");
				for (const auto& ef : eosFlushed)
				{
					Assert::IsTrue(ef.produced, L"FlushEndOfStream records must have produced == true");
					Assert::IsTrue((ef.record.validityBits & QualityPattern::kProvisional) != 0,
						L"End-of-stream flushed records must be visibly marked kProvisional");
					recordEmit(ef);
				}
				const auto eosFlushedAgain = det.FlushEndOfStream();
				Assert::IsTrue(eosFlushedAgain.empty(),
					L"Second repeated FlushEndOfStream must return empty with zero duplicate seqs");

				// Mandatory Same-Input Negative Control (Rule 3):
				// Prove that ignoring flushedBeforeCut and FlushEndOfStream (pre-H10 behavior) silently loses 5+ frames!
				const size_t naiveMissingCount = 14u - naiveNoFlushEmitCount.size();
				Assert::IsTrue(naiveMissingCount >= 5u,
					L"Negative control: without flushedBeforeCut + FlushEndOfStream, >= 5 frames (4,5,9,10,13,14) are lost");
				Assert::AreEqual(0, naiveNoFlushEmitCount[4]);
				Assert::AreEqual(0, naiveNoFlushEmitCount[5]);
				Assert::AreEqual(0, naiveNoFlushEmitCount[9]);
				Assert::AreEqual(0, naiveNoFlushEmitCount[10]);
				Assert::AreEqual(0, naiveNoFlushEmitCount[13]);

				// STRICT EXACTLY-ONCE invariant across EVERY pushed sequence 1..14!
				Assert::AreEqual(static_cast<size_t>(14), emitCount.size(),
					L"All 14 pushed sequences must be emitted with zero dropped records");
				for (uint64_t s = 1; s <= 14; ++s)
				{
					Assert::AreEqual(1, emitCount[s],
						L"Every pushed sequence (including pre-cut 4,5,9,10 and stream-end 13,14) MUST be emitted EXACTLY ONCE");
				}
				Assert::AreEqual(static_cast<uint64_t>(0), det.DroppedRecordCount(),
					L"Clean cut+EOS flush must record DroppedRecordCount() == 0");

				// Explicit Reset() drop-counter visibility test (Rule 4):
				// Calling Reset() while buffered un-emitted frames sit in window_ MUST increment DroppedRecordCount() visibly!
				{
					FrameRoleDetector detDrop(2);
					Assert::AreEqual(static_cast<uint64_t>(0), detDrop.DroppedRecordCount());
					detDrop.PushAndClassify(MakeEv(100, 0.95)); // buffered
					detDrop.PushAndClassify(MakeEv(101, 0.55)); // buffered
					Assert::AreEqual(static_cast<uint64_t>(0), detDrop.DroppedRecordCount());
					detDrop.Reset();
					Assert::AreEqual(static_cast<uint64_t>(2), detDrop.DroppedRecordCount(),
						L"Reset() with 2 buffered un-emitted frames MUST visibly increment DroppedRecordCount() by 2");

					// Push 4 frames: seqs 200 & 201 emitted, seqs 202 & 203 still buffered -> Reset() adds 2 more drops.
					detDrop.PushAndClassify(MakeEv(200, 0.95));
					detDrop.PushAndClassify(MakeEv(201, 0.55));
					detDrop.PushAndClassify(MakeEv(202, 0.90)); // emits 200
					detDrop.PushAndClassify(MakeEv(203, 0.52)); // emits 201
					detDrop.Reset();
					Assert::AreEqual(static_cast<uint64_t>(4), detDrop.DroppedRecordCount(),
						L"Second Reset() with 2 buffered un-emitted frames must accumulate DroppedRecordCount() == 4");
				}

				// Also verify lead == 0 (causal P15c) emits cut frame once, FlushEndOfStream is empty, and DroppedRecordCount == 0.
				FrameRoleDetector detCausal(0);
				std::map<uint64_t, int> causalEmit;
				const auto c0 = detCausal.PushAndClassify(MakeEv(50, 0.95, 0.5, 0.0, 0.0, true));
				Assert::IsTrue(c0.produced, L"Lead-0 CutReset emits immediately once");
				++causalEmit[c0.record.seq];
				const auto cFlush = detCausal.FlushEndOfStream();
				Assert::IsTrue(cFlush.empty(), L"Lead-0 FlushEndOfStream right after CutReset must not duplicate seq");
				Assert::AreEqual(1, causalEmit[50]);
				Assert::AreEqual(static_cast<uint64_t>(0), detCausal.DroppedRecordCount());

				// Direct ClassifyLatestCausal coverage (R4 L1 + Opus LOW-2 monotonic flush):
				// flushes older buffered seq 101 into flushedBeforeCut BEFORE emitting latest seq 102 provisionally once
				// (strictly monotonic {101, 102}), suppresses repeat duplicates, and leaves FlushEndOfStream empty!
				{
					FrameRoleDetector detLatest(2);
					Assert::IsFalse(detLatest.PushAndClassify(MakeEv(101, 0.94)).produced);
					Assert::IsFalse(detLatest.PushAndClassify(MakeEv(102, 0.52)).produced);
					const auto lc1 = detLatest.ClassifyLatestCausal();
					Assert::AreEqual(static_cast<size_t>(1), lc1.flushedBeforeCut.size(),
						L"ClassifyLatestCausal must flush older buffered seq 101 before emitting seq 102");
					Assert::IsTrue(lc1.flushedBeforeCut[0].produced,
						L"Flushed older seq 101 must be produced");
					Assert::AreEqual(static_cast<uint64_t>(101), lc1.flushedBeforeCut[0].record.seq,
						L"Flushed older record must be seq 101 (strictly monotonic before 102)");
					Assert::IsTrue((lc1.flushedBeforeCut[0].record.validityBits & QualityPattern::kProvisional) != 0,
						L"Flushed older seq 101 must set kProvisional visibly");
					Assert::IsTrue(lc1.produced, L"ClassifyLatestCausal must emit latest buffered frame once");
					Assert::IsTrue((lc1.record.validityBits & QualityPattern::kProvisional) != 0,
						L"ClassifyLatestCausal must set kProvisional visibly");
					Assert::AreEqual(static_cast<uint64_t>(102), lc1.record.seq);
					const auto lc2 = detLatest.ClassifyLatestCausal();
					Assert::IsFalse(lc2.produced,
						L"Repeated ClassifyLatestCausal must not duplicate already-emitted seq 102");
					Assert::IsTrue(lc2.flushedBeforeCut.empty(),
						L"Repeated ClassifyLatestCausal must not re-flush already-emitted seq 101");
					const auto lcEos = detLatest.FlushEndOfStream();
					Assert::IsTrue(lcEos.empty(),
						L"FlushEndOfStream after monotonic ClassifyLatestCausal must be empty (0 remaining un-emitted frames)");
					Assert::IsFalse(detLatest.ClassifyLatestCausal().produced,
						L"ClassifyLatestCausal after FlushEndOfStream must return produced == false");
					Assert::AreEqual(static_cast<uint64_t>(0), detLatest.DroppedRecordCount());
				}
			}

			TEST_METHOD(FlatBottomIbbpStabilityUnderTinyNoiseJitter)
			{
				// Flat-bottom I-B-B-P sequence where 2/3 of frames are B-frames (~0.55), so exact MAD == 0!
				// Add tiny picture-score jitter +/-0.002 (exceeding 10-bit quantScoreFloor = 0.5/1023 ~= 0.00049,
				// yet tiny relative to the 0.35 I-vs-B contrast).
				const double jitteredIbbp[] = {
					0.940, 0.552, 0.548, 0.900,   // I, B+, B-, P
					0.548, 0.552, 0.900,          // B-, B+, P
					0.551, 0.549, 0.905,          // B+, B-, P
					0.549, 0.551, 0.900           // B-, B+, P
				};
				const size_t n = sizeof(jitteredIbbp) / sizeof(jitteredIbbp[0]);

				// Mandatory In-Test Negative Control (Rule 3):
				// Prove that on the exact same bimodal flat-bottom I-B-B-P window, a naive MAD-only margin
				// collapses below the 0.004 jitter gap between B+ (0.552) and B- (0.548), causing a naive
				// MAD-only detector to FALSELY flip B+ out of Valley!
				{
					std::vector<double> w0(jitteredIbbp, jitteredIbbp + 5); // {0.94, 0.552, 0.548, 0.90, 0.548}
					const double med = RobustStats::Median(w0, RobustStats::MedianRule::MeanOfMiddle);
					const double mad = RobustStats::MadAbout(w0, med, RobustStats::MedianRule::MeanOfMiddle);
					const double naiveMargin = (std::max)(RobustStats::kMadToSigma * mad / 4.0, 0.5 / 1023.0);
					// For target B+ = 0.552 with neighbors I = 0.940 and B- = 0.548:
					// Flat-bottom valley requires tScore <= nextUniqueScore + margin (0.552 <= 0.548 + margin).
					// Prove naiveMargin < (0.552 - 0.548) = 0.004 -> naive classifier FAILS and drops B+ from Valley!
					const double bGap = 0.552 - 0.548;
					Assert::IsTrue(naiveMargin < bGap,
						L"Negative control: naive MAD-only margin must collapse below B+/B- jitter gap on flat-bottom I-B-B-P!");
				}

				FrameRoleDetector det(2);
				std::vector<FrameRoleDecision> decs;
				for (size_t i = 0; i < n; ++i)
				{
					const auto dec = det.PushAndClassify(MakeEv(300 + i, jitteredIbbp[i]));
					if (dec.produced)
						decs.push_back(dec);
				}

				Assert::AreEqual(n - 2, decs.size());
				// Indices 0, 3, 6, 9 are I/P peaks; indices 1,2, 4,5, 7,8, 10 are ALL B-frame valleys!
				for (size_t k = 0; k < decs.size(); ++k)
				{
					const bool expectPeak = (k % 3 == 0);
					if (expectPeak)
					{
						Assert::AreEqual(static_cast<uint8_t>(FrameRole::Peak), decs[k].record.role,
							L"I/P frame must remain Peak under tiny B-frame jitter");
						Assert::AreEqual(static_cast<uint8_t>(PeakValley::Peak), decs[k].record.peakValley);
					}
					else
					{
						Assert::AreEqual(static_cast<uint8_t>(FrameRole::NonReference), decs[k].record.role,
							L"Flat-bottom I-B-B-P B-frame must NOT spuriously flip role under tiny noise jitter");
						Assert::AreEqual(static_cast<uint8_t>(PeakValley::Valley), decs[k].record.peakValley);
					}
				}
			}

			TEST_METHOD(InvalidSourceBitsFailsClosedWithNonFiniteEvidence)
			{
				const int badBits[] = { 0, -8, 25, 100 };
				for (uint8_t lead : { static_cast<uint8_t>(2), static_cast<uint8_t>(0) })
				{
					FrameRoleDetector det(lead);
					uint64_t expectedAbstains = 0;
					for (size_t i = 0; i < sizeof(badBits) / sizeof(badBits[0]); ++i)
					{
						const auto dec = det.PushAndClassify(
							MakeEv(400 + i, 0.85, 1.0, 0.0, 0.0, false, false, badBits[i]));
						++expectedAbstains;
						Assert::AreEqual(static_cast<uint8_t>(AbstainReason::NonFiniteEvidence),
							static_cast<uint8_t>(dec.abstain),
							L"Invalid sourceBits must fail closed with AbstainReason::NonFiniteEvidence");
						Assert::AreEqual(static_cast<uint8_t>(FrameRole::Unknown), dec.record.role);
						Assert::AreEqual(expectedAbstains, det.AbstainCount(AbstainReason::NonFiniteEvidence));
						// FP3: the visible NonFiniteClosure engagement is the detector's own counter now (one per closed frame).
						Assert::AreEqual(expectedAbstains, det.Counters().nonFiniteEvidence);
					}
				}
			}

			// P3-GATES-2 2B F3: the detector's peak code is the analysis-domain code maximum 2^bits - 1 inside 1..16 and 0 (fail closed)
			// outside. PeakCodeForBits is file-local (no seam), so it is read through its one observable law: a causal (lead 0) two-frame
			// window abstains with LowRhythmContrast exactly when the score spread is below 2 * (0.5 / peakCode) = 1 / peakCode.
			// Spreads a relative 1e-7 either side of 1 / (2^bits - 1) bracket the code: a peak of 2^bits or 2^bits - 2 moves that
			// threshold by a relative >= 1 / 2^bits (>= 1.5e-5 at 16 bits) and flips one side (the arithmetic controls below).
			// 17 is F3's one behaviour change: the base accepted 17..24 (2^17 - 1 > 0); the analysis domain fails closed above 16,
			// so the 17 assertion is this test's fail-on-base.
			TEST_METHOD(PeakCodeIsTheAnalysisDomainCodeMaximumAndFailsClosedOutside)
			{
				const uint8_t lowRhythm = static_cast<uint8_t>(AbstainReason::LowRhythmContrast);
				const uint8_t nonFinite = static_cast<uint8_t>(AbstainReason::NonFiniteEvidence);
				auto secondAbstain = [](int bits, double spread) -> uint8_t
				{
					FrameRoleDetector det(0);
					const auto d0 = det.PushAndClassify(MakeEv(500, 0.5, 1.0, 0.0, 0.0, false, false, bits));
					Assert::AreEqual(static_cast<uint8_t>(AbstainReason::InsufficientWindow), static_cast<uint8_t>(d0.abstain),
						L"fixture: one frame is not a window");
					const auto d1 = det.PushAndClassify(MakeEv(501, 0.5 + spread, 1.0, 0.0, 0.0, false, false, bits));
					Assert::AreEqual(static_cast<uint64_t>(0), det.Counters().nonFiniteEvidence, L"a valid depth never fails closed");
					return static_cast<uint8_t>(d1.abstain);
				};
				const double rel = 1e-7;
				for (int bits : { 8, 10, 12, 16 })
				{
					const double peak = std::ldexp(1.0, bits) - 1.0;
					const double threshold = 1.0 / peak;
					// Arithmetic negative controls: the bracket excludes both neighbouring integer codes.
					Assert::IsTrue(threshold * (1.0 - rel) > 1.0 / (peak + 1.0), L"control: a peak of 2^bits would not abstain below");
					Assert::IsTrue(threshold * (1.0 + rel) < 1.0 / (peak - 1.0), L"control: a peak of 2^bits - 2 would abstain above");
					Assert::AreEqual(lowRhythm, secondAbstain(bits, threshold * (1.0 - rel)),
						L"spread just below 1 / (2^bits - 1): below the half-LSB floor pair -> LowRhythmContrast");
					Assert::AreNotEqual(lowRhythm, secondAbstain(bits, threshold * (1.0 + rel)),
						L"spread just above 1 / (2^bits - 1): a rhythm the depth can resolve");
				}

				// Fail closed outside 1..16 at both leads; 16 is the same-input negative control (accepted, nothing counted).
				for (uint8_t lead : { static_cast<uint8_t>(2), static_cast<uint8_t>(0) })
				{
					for (int bits : { 0, -1, 17 })
					{
						FrameRoleDetector det(lead);
						const auto dec = det.PushAndClassify(MakeEv(600, 0.85, 1.0, 0.0, 0.0, false, false, bits));
						Assert::AreEqual(nonFinite, static_cast<uint8_t>(dec.abstain),
							L"sourceBits outside the analysis domain 1..16 must fail closed with NonFiniteEvidence");
						Assert::AreEqual(static_cast<uint8_t>(FrameRole::Unknown), dec.record.role);
						Assert::AreEqual(static_cast<uint64_t>(1), det.Counters().nonFiniteEvidence);
					}
					for (int bits = 1; bits <= 16; ++bits)
					{
						FrameRoleDetector det(lead);
						const auto dec = det.PushAndClassify(MakeEv(600, 0.85, 1.0, 0.0, 0.0, false, false, bits));
						Assert::AreNotEqual(nonFinite, static_cast<uint8_t>(dec.abstain), L"control: every depth in 1..16 is accepted");
						Assert::AreEqual(static_cast<uint64_t>(0), det.Counters().nonFiniteEvidence);
					}
				}
			}

			TEST_METHOD(CausalShortQueuePublishesProvisionalVisibly)
			{
				// Causal P15c mode (lead = 0): emits immediately on each frame with causal=1 and kProvisional set!
				FrameRoleDetector det(0);

				const auto d0 = det.PushAndClassify(MakeEv(10, 0.90));
				Assert::AreEqual(static_cast<uint8_t>(AbstainReason::InsufficientWindow), static_cast<uint8_t>(d0.abstain));
				Assert::AreEqual(static_cast<uint8_t>(1), d0.record.causal);
				Assert::IsTrue((d0.record.validityBits & QualityPattern::kProvisional) != 0);

				const auto d1 = det.PushAndClassify(MakeEv(11, 0.50));
				Assert::AreEqual(static_cast<uint8_t>(AbstainReason::None), static_cast<uint8_t>(d1.abstain));
				Assert::AreEqual(static_cast<uint8_t>(0), d1.record.leadUsed);
				Assert::AreEqual(static_cast<uint8_t>(1), d1.record.causal);
				Assert::IsTrue((d1.record.validityBits & QualityPattern::kProvisional) != 0, L"P15c must set kProvisional visibly");
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::NonReference), d1.record.role);

				const auto d2 = det.PushAndClassify(MakeEv(12, 0.94));
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Peak), d2.record.role);
				Assert::IsTrue((d2.record.validityBits & QualityPattern::kProvisional) != 0);
			}

			TEST_METHOD(FlatQualityAndNonFiniteAbstainVisibly)
			{
				FrameRoleDetector det(2);
				// Perfectly constant quality across frames -> no coding rhythm -> LowRhythmContrast abstention.
				det.PushAndClassify(MakeEv(1, 0.80));
				det.PushAndClassify(MakeEv(2, 0.80));
				const auto flatDec = det.PushAndClassify(MakeEv(3, 0.80));
				Assert::AreEqual(static_cast<uint8_t>(AbstainReason::LowRhythmContrast), static_cast<uint8_t>(flatDec.abstain));
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Unknown), flatDec.record.role);
				Assert::AreEqual(static_cast<uint64_t>(1), det.AbstainCount(AbstainReason::LowRhythmContrast));

				// Non-finite score -> NonFiniteEvidence abstention + visible NonFiniteClosure stand-in token.
				const auto nanDec = det.PushAndClassify(MakeEv(4, std::numeric_limits<double>::quiet_NaN()));
				Assert::AreEqual(static_cast<uint8_t>(AbstainReason::NonFiniteEvidence), static_cast<uint8_t>(nanDec.abstain));
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Unknown), nanDec.record.role);
				// FP3: the visible NonFiniteClosure engagement is the detector's own counter now (one per closed frame).
				Assert::AreEqual(static_cast<uint64_t>(1), det.Counters().nonFiniteEvidence);
			}

			TEST_METHOD(FrameRoleNeverDuplicatesOrStrandsRecordsAcrossCausalFlushAndLeadChanges)
			{
				// Red-First Adversarial State-Machine Proof (Rule 3 & Rule 4):
				//   - Sub-case A1: ClassifyLatestCausal() followed by PushAndClassify() at lead=2 MUST NEVER emit seq=3 twice!
				//   - Sub-case A2: SetLeadFrames(0 -> 2) followed by PushAndClassify() MUST NEVER re-emit already-emitted seq=1,2!
				//   - Sub-case B:  SetLeadFrames(2 -> 0) MUST NEVER strand buffered frames (12,13) or silently evict/drop them
				//                  across sustained streaming beyond kMaxWindowFrames; exact-once delivery with DroppedRecordCount()==0!

				// ---- Sub-case A1: ClassifyLatestCausal -> PushAndClassify(4, 5) duplicate & monotonic-order bug ----
				{
					FrameRoleDetector det(2);
					std::map<uint64_t, int> emitCount;
					std::vector<uint64_t> emittedOrder;
					auto collect = [&](const FrameRoleDecision& d)
					{
						for (const auto& fl : d.flushedBeforeCut)
						{
							if (fl.produced)
							{
								++emitCount[fl.record.seq];
								emittedOrder.push_back(fl.record.seq);
							}
						}
						if (d.produced)
						{
							++emitCount[d.record.seq];
							emittedOrder.push_back(d.record.seq);
						}
					};

					// Push seq 1, 2, 3 with lead=2 -> seq 1 emitted, seq 2 & 3 buffered.
					const auto d1 = det.PushAndClassify(MakeEv(1, 0.95));
					const auto d2 = det.PushAndClassify(MakeEv(2, 0.52));
					const auto d3 = det.PushAndClassify(MakeEv(3, 0.91));
					Assert::IsFalse(d1.produced);
					Assert::IsFalse(d2.produced);
					Assert::IsTrue(d3.produced && d3.record.seq == 1);
					collect(d1);
					collect(d2);
					collect(d3);

					// Provisionally emit latest buffered frame (seq=3) causally!
					// Older un-emitted buffered frame seq=2 MUST flush into flushedBeforeCut before seq=3.
					const auto lc = det.ClassifyLatestCausal();
					Assert::IsTrue(lc.produced, L"ClassifyLatestCausal must emit seq=3 provisionally once");
					Assert::AreEqual(static_cast<uint64_t>(3), lc.record.seq);
					Assert::IsTrue((lc.record.validityBits & QualityPattern::kProvisional) != 0);
					collect(lc);

					// Continue pushing seq=4 (targets seq=2) and seq=5 (targets seq=3, ALREADY emitted!).
					const auto d4 = det.PushAndClassify(MakeEv(4, 0.50));
					const auto d5 = det.PushAndClassify(MakeEv(5, 0.93));
					collect(d4);
					collect(d5);

					// Flush trailing un-emitted frames (4, 5) at stream end.
					const auto eos = det.FlushEndOfStream();
					for (const auto& ef : eos)
						collect(ef);
					Assert::IsTrue(det.FlushEndOfStream().empty(),
						L"Repeated FlushEndOfStream must return empty");

					Assert::AreEqual(static_cast<size_t>(5), emitCount.size(),
						L"Exact-once set {1,2,3,4,5} must contain all 5 sequences");
					Assert::AreEqual(static_cast<size_t>(5), emittedOrder.size(),
						L"ClassifyLatestCausal -> PushAndClassify must emit 5 total records for {1..5}");
					for (uint64_t s = 1; s <= 5; ++s)
					{
						Assert::AreEqual(1, emitCount[s],
							L"ClassifyLatestCausal -> PushAndClassify MUST emit every seq {1..5} EXACTLY ONCE (never duplicate seq=3!)");
						Assert::AreEqual(s, emittedOrder[static_cast<size_t>(s - 1)],
							L"Opus LOW-2: ClassifyLatestCausal -> PushAndClassify MUST emit sequences in strictly monotonic order {1,2,3,4,5}");
					}
					Assert::AreEqual(static_cast<uint64_t>(0), det.DroppedRecordCount(),
						L"ClassifyLatestCausal -> PushAndClassify must have DroppedRecordCount() == 0");
				}

				// ---- Sub-case A2: SetLeadFrames(0 -> 2) duplicate bug ----
				{
					FrameRoleDetector det(0);
					std::map<uint64_t, int> emitCount;
					auto collect = [&](const FrameRoleDecision& d)
					{
						for (const auto& fl : d.flushedBeforeCut)
							if (fl.produced)
								++emitCount[fl.record.seq];
						if (d.produced)
							++emitCount[d.record.seq];
					};

					// Lead=0 emits seq=1 and seq=2 immediately.
					const auto d1 = det.PushAndClassify(MakeEv(1, 0.95));
					const auto d2 = det.PushAndClassify(MakeEv(2, 0.52));
					Assert::IsTrue(d1.produced && d1.record.seq == 1);
					Assert::IsTrue(d2.produced && d2.record.seq == 2);
					collect(d1);
					collect(d2);

					// Switch lead 0 -> 2 and push seq=3, 4 (window targetIdx lands on already-emitted seq=1, 2!).
					det.SetLeadFrames(2);
					const auto d3 = det.PushAndClassify(MakeEv(3, 0.92));
					const auto d4 = det.PushAndClassify(MakeEv(4, 0.50));
					const auto d5 = det.PushAndClassify(MakeEv(5, 0.90));
					collect(d3);
					collect(d4);
					collect(d5);

					const auto eos = det.FlushEndOfStream();
					for (const auto& ef : eos)
						collect(ef);

					Assert::AreEqual(static_cast<size_t>(5), emitCount.size(),
						L"SetLeadFrames(0->2) must deliver all 5 sequences {1..5}");
					for (uint64_t s = 1; s <= 5; ++s)
					{
						Assert::AreEqual(1, emitCount[s],
							L"SetLeadFrames(0->2) MUST NEVER re-emit already-emitted seq=1 or seq=2");
					}
					Assert::AreEqual(static_cast<uint64_t>(0), det.DroppedRecordCount(),
						L"SetLeadFrames(0->2) must have DroppedRecordCount() == 0");
				}

				// ---- Sub-case B: SetLeadFrames(2 -> 0) stranding & silent eviction bug ----
				{
					// Part B1: seq 10..15 — buffered 12,13 MUST be flushed (not stranded out-of-order!) when pushing 14,15 after SetLeadFrames(0).
					FrameRoleDetector det(2);
					std::map<uint64_t, int> emitCount;
					std::vector<uint64_t> emittedOrder;
					auto collect = [&](const FrameRoleDecision& d)
					{
						for (const auto& fl : d.flushedBeforeCut)
						{
							if (fl.produced)
							{
								++emitCount[fl.record.seq];
								emittedOrder.push_back(fl.record.seq);
							}
						}
						if (d.produced)
						{
							++emitCount[d.record.seq];
							emittedOrder.push_back(d.record.seq);
						}
					};

					// Push 10, 11, 12, 13 with lead=2 -> 10, 11 emitted; 12, 13 buffered.
					collect(det.PushAndClassify(MakeEv(10, 0.95)));
					collect(det.PushAndClassify(MakeEv(11, 0.52)));
					collect(det.PushAndClassify(MakeEv(12, 0.91)));
					collect(det.PushAndClassify(MakeEv(13, 0.50)));
					Assert::AreEqual(static_cast<size_t>(2), emittedOrder.size());
					Assert::AreEqual(static_cast<uint64_t>(10), emittedOrder[0]);
					Assert::AreEqual(static_cast<uint64_t>(11), emittedOrder[1]);

					// Drop lead 2 -> 0 and push 14, 15: buffered 12, 13 must flush cleanly before/with 14, not stay stranded!
					det.SetLeadFrames(0);
					collect(det.PushAndClassify(MakeEv(14, 0.93)));
					collect(det.PushAndClassify(MakeEv(15, 0.51)));

					// Verify 12 & 13 were already emitted in monotonic order BEFORE FlushEndOfStream (zero stranding!).
					Assert::AreEqual(1, emitCount[12],
						L"SetLeadFrames(2->0) must flush buffered seq=12 on push 14/15 rather than leaving it stranded");
					Assert::AreEqual(1, emitCount[13],
						L"SetLeadFrames(2->0) must flush buffered seq=13 on push 14/15 rather than leaving it stranded");

					const auto eos = det.FlushEndOfStream();
					for (const auto& ef : eos)
						collect(ef);

					Assert::AreEqual(static_cast<size_t>(6), emitCount.size(),
						L"SetLeadFrames(2->0) must deliver all 6 sequences {10..15}");
					Assert::AreEqual(static_cast<size_t>(6), emittedOrder.size(),
						L"Exact-once delivery must emit 6 total records for {10..15}");
					for (uint64_t s = 10; s <= 15; ++s)
					{
						Assert::AreEqual(1, emitCount[s],
							L"Every seq in {10..15} MUST be emitted EXACTLY ONCE across SetLeadFrames(2->0)");
						Assert::AreEqual(s, emittedOrder[static_cast<size_t>(s - 10)],
							L"Emitted sequence order across SetLeadFrames(2->0) must stay strictly monotonic {10..15}");
					}
					Assert::AreEqual(static_cast<uint64_t>(0), det.DroppedRecordCount(),
						L"SetLeadFrames(2->0) must record DroppedRecordCount() == 0");

					// Part B2: Sustained stream beyond kMaxWindowFrames (9) after SetLeadFrames(2 -> 0) + Negative Control!
					// Proves pre-fix stranding would literally evict & drop seq 22, 23 once > 9 frames enter window_,
					// and ignoring flushedBeforeCut (naive caller) misses the flushed pre-switch records!
					FrameRoleDetector detLong(2);
					std::map<uint64_t, int> longEmitCount;
					std::map<uint64_t, int> naiveIgnoreFlushCount;
					auto collectLong = [&](const FrameRoleDecision& d)
					{
						for (const auto& fl : d.flushedBeforeCut)
							if (fl.produced)
								++longEmitCount[fl.record.seq];
						if (d.produced)
						{
							++longEmitCount[d.record.seq];
							++naiveIgnoreFlushCount[d.record.seq];
						}
					};

					for (uint64_t s = 20; s <= 23; ++s)
						collectLong(detLong.PushAndClassify(MakeEv(s, (s % 2 == 0) ? 0.94 : 0.52)));
					detLong.SetLeadFrames(0);
					for (uint64_t s = 24; s <= 33; ++s)
						collectLong(detLong.PushAndClassify(MakeEv(s, (s % 2 == 0) ? 0.92 : 0.51)));
					const auto longEos = detLong.FlushEndOfStream();
					for (const auto& ef : longEos)
						if (ef.produced)
							++longEmitCount[ef.record.seq];

					// Mandatory same-input negative control (Rule 3): ignoring flushedBeforeCut loses pre-switch buffered 22, 23!
					Assert::AreEqual(0, naiveIgnoreFlushCount[22],
						L"Negative control: caller ignoring flushedBeforeCut across SetLeadFrames(2->0) loses seq=22");
					Assert::AreEqual(0, naiveIgnoreFlushCount[23],
						L"Negative control: caller ignoring flushedBeforeCut across SetLeadFrames(2->0) loses seq=23");

					Assert::AreEqual(static_cast<size_t>(14), longEmitCount.size(),
						L"Sustained stream beyond kMaxWindowFrames after SetLeadFrames(2->0) must deliver all 14 seqs {20..33}");
					for (uint64_t s = 20; s <= 33; ++s)
					{
						Assert::AreEqual(1, longEmitCount[s],
							L"Sustained stream after SetLeadFrames(2->0) MUST emit every seq {20..33} EXACTLY ONCE (zero eviction drops!)");
					}
					Assert::AreEqual(static_cast<uint64_t>(0), detLong.DroppedRecordCount(),
						L"Sustained stream after SetLeadFrames(2->0) MUST keep DroppedRecordCount() == 0");
				}
			}

			TEST_METHOD(OpusLow2NonFiniteAbstainFlushesOlderBufferedFramesMonotonically)
			{
				// Opus Repeat Audit LOW-2 Red-First Adversarial Test (Rules 3 & 4):
				// With lead=2, push valid seq=1,2,3 (emits 1, buffers 2 & 3), then push non-finite seq=4 (qualityScore=NaN).
				// Older un-emitted buffered frames (2, 3) MUST flush in sequence order into flushedBeforeCut BEFORE seq=4
				// is emitted as AbstainReason::NonFiniteEvidence so the overall emitted sequence is strictly {1,2,3,4}!
				FrameRoleDetector det(2);
				std::map<uint64_t, int> emitCount;
				std::map<uint64_t, int> naiveIgnoreFlushCount;
				std::vector<uint64_t> emittedOrder;
				auto collect = [&](const FrameRoleDecision& d)
				{
					for (const auto& fl : d.flushedBeforeCut)
					{
						if (fl.produced)
						{
							++emitCount[fl.record.seq];
							emittedOrder.push_back(fl.record.seq);
						}
					}
					if (d.produced)
					{
						++emitCount[d.record.seq];
						++naiveIgnoreFlushCount[d.record.seq];
						emittedOrder.push_back(d.record.seq);
					}
				};

				const auto d1 = det.PushAndClassify(MakeEv(1, 0.95));
				const auto d2 = det.PushAndClassify(MakeEv(2, 0.52));
				const auto d3 = det.PushAndClassify(MakeEv(3, 0.91));
				Assert::IsFalse(d1.produced);
				Assert::IsFalse(d2.produced);
				Assert::IsTrue(d3.produced && d3.record.seq == 1);
				collect(d1);
				collect(d2);
				collect(d3);

				// Push non-finite seq=4: MUST flush buffered seq=2,3 BEFORE emitting seq=4!
				const FrameRoleEvidence bad4 = MakeEv(4, std::numeric_limits<double>::quiet_NaN());
				const auto d4 = det.PushAndClassify(bad4);
				Assert::IsTrue(d4.produced, L"Non-finite frame seq=4 must produce an explicit abstain record");
				Assert::AreEqual(static_cast<uint64_t>(4), d4.record.seq);
				Assert::AreEqual(static_cast<int>(AbstainReason::NonFiniteEvidence), static_cast<int>(d4.abstain),
					L"Non-finite frame seq=4 must record AbstainReason::NonFiniteEvidence");
				Assert::AreEqual(static_cast<uint64_t>(1), det.Counters().nonFiniteEvidence,
					L"Non-finite frame seq=4 must be counted visibly (TD maps it onto StandInKind::NonFiniteClosure)");
				collect(d4);

				// Flush EOS (should produce zero extra records since 2 & 3 already flushed before seq=4).
				const auto eos = det.FlushEndOfStream();
				for (const auto& ef : eos)
					collect(ef);
				Assert::IsTrue(det.FlushEndOfStream().empty(),
					L"Repeated FlushEndOfStream must return empty");

				// Exact-once, zero drops, strictly monotonic order {1, 2, 3, 4}!
				Assert::AreEqual(static_cast<size_t>(4), emitCount.size(),
					L"Exact-once set must contain all 4 sequences {1,2,3,4}");
				Assert::AreEqual(static_cast<size_t>(4), emittedOrder.size(),
					L"Total emitted record count must equal 4");
				for (uint64_t s = 1; s <= 4; ++s)
				{
					Assert::AreEqual(1, emitCount[s],
						L"Every seq in {1..4} MUST be emitted EXACTLY ONCE across non-finite abstain");
					Assert::AreEqual(s, emittedOrder[static_cast<size_t>(s - 1)],
						L"Opus LOW-2: Non-finite abstain MUST emit older buffered frames (2,3) BEFORE seq=4 -> monotonic {1,2,3,4}");
				}
				Assert::AreEqual(static_cast<uint64_t>(0), det.DroppedRecordCount(),
					L"Non-finite abstain flush must have DroppedRecordCount() == 0");

				// Mandatory Same-Input Negative Control (Rule 3):
				// (a) A naive caller ignoring d4.flushedBeforeCut misses buffered seqs 2 & 3 on the exact same stream.
				Assert::AreEqual(0, naiveIgnoreFlushCount[2],
					L"Negative control: caller ignoring flushedBeforeCut on non-finite seq=4 misses buffered seq=2");
				Assert::AreEqual(0, naiveIgnoreFlushCount[3],
					L"Negative control: caller ignoring flushedBeforeCut on non-finite seq=4 misses buffered seq=3");

				// (b) On the exact same prefix {1,2,3} followed by a FINITE seq=4, normal lead=2 emits seq=2 directly
				//     with empty flushedBeforeCut (proving seq=2,3 genuinely sat buffered before seq=4 arrived).
				FrameRoleDetector detCtrl(2);
				detCtrl.PushAndClassify(MakeEv(1, 0.95));
				detCtrl.PushAndClassify(MakeEv(2, 0.52));
				detCtrl.PushAndClassify(MakeEv(3, 0.91));
				const auto d4Valid = detCtrl.PushAndClassify(MakeEv(4, 0.50));
				Assert::IsTrue(d4Valid.flushedBeforeCut.empty(),
					L"Control: finite seq=4 at lead=2 must not trigger flushedBeforeCut");
				Assert::IsTrue(d4Valid.produced && d4Valid.record.seq == 2,
					L"Control: finite seq=4 at lead=2 emits buffered seq=2 normally");
			}

			// RA1-I2: FrameRoleDetector::PushMissingEvidence(seq) defaults sourceBits to 0 (no invented 10-bit assumption),
			// closes visibly through AbstainReason::NonFiniteEvidence (Unknown, no kValidRole, nonFiniteEvidence incremented),
			// and flushes earlier pending frames cleanly in sequence order.
			BEGIN_TEST_METHOD_ATTRIBUTE(PushMissingEvidenceDefaultZeroSourceBitsClosesNonFiniteAndFlushesPending)
				TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
			END_TEST_METHOD_ATTRIBUTE()
			TEST_METHOD(PushMissingEvidenceDefaultZeroSourceBitsClosesNonFiniteAndFlushesPending)
			{
				// Feed an 8-bit prefix (zero 10-bit frames anywhere) into two identical lead-2 detectors:
				// one calls 1-arg PushMissingEvidence(4), the other calls explicit PushMissingEvidence(4, 0).
				FrameRoleDetector detDefault(2);
				FrameRoleDetector detExplicitZero(2);
				for (FrameRoleDetector* d : { &detDefault, &detExplicitZero })
				{
					Assert::IsFalse(d->PushAndClassify(MakeEv(1, 0.95, 1.0, 0.0, 0.0, false, false, 8)).produced);
					Assert::IsFalse(d->PushAndClassify(MakeEv(2, 0.52, 1.0, 0.0, 0.0, false, false, 8)).produced);
					const auto d3 = d->PushAndClassify(MakeEv(3, 0.91, 1.0, 0.0, 0.0, false, false, 8));
					Assert::IsTrue(d3.produced && d3.record.seq == 1);
				}

				const auto missDefault = detDefault.PushMissingEvidence(4);
				const auto missExplicitZero = detExplicitZero.PushMissingEvidence(4, 0);

				Assert::IsTrue(missDefault.produced, L"missing evidence emits an explicit Unknown record");
				Assert::AreEqual(static_cast<uint64_t>(4), missDefault.record.seq);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Unknown), missDefault.record.role);
				Assert::IsTrue((missDefault.record.validityBits & QualityPattern::kValidRole) == 0,
					L"missing-evidence record must not set kValidRole");
				Assert::AreEqual(static_cast<uint8_t>(AbstainReason::NonFiniteEvidence),
					static_cast<uint8_t>(missDefault.abstain));
				Assert::AreEqual(static_cast<uint64_t>(1), detDefault.Counters().nonFiniteEvidence);
				Assert::AreEqual(static_cast<uint64_t>(1), detDefault.AbstainCount(AbstainReason::NonFiniteEvidence));
				Assert::AreEqual(static_cast<uint64_t>(0), detDefault.DroppedRecordCount());

				Assert::AreEqual(static_cast<size_t>(2), missDefault.flushedBeforeCut.size(),
					L"earlier pending buffered frames 2 and 3 must flush in order");
				Assert::AreEqual(static_cast<uint64_t>(2), missDefault.flushedBeforeCut[0].record.seq);
				Assert::AreEqual(static_cast<uint64_t>(3), missDefault.flushedBeforeCut[1].record.seq);
				Assert::IsTrue(missDefault.flushedBeforeCut[0].produced && missDefault.flushedBeforeCut[1].produced);
				Assert::IsTrue((missDefault.flushedBeforeCut[0].record.validityBits & QualityPattern::kProvisional) != 0);
				Assert::IsTrue((missDefault.flushedBeforeCut[1].record.validityBits & QualityPattern::kProvisional) != 0);

				// 1-arg default matches explicit sourceBits=0 identically.
				Assert::AreEqual(missExplicitZero.record.role, missDefault.record.role);
				Assert::AreEqual(missExplicitZero.record.validityBits, missDefault.record.validityBits);
				Assert::AreEqual(static_cast<uint8_t>(missExplicitZero.abstain), static_cast<uint8_t>(missDefault.abstain));
				Assert::AreEqual(missExplicitZero.flushedBeforeCut.size(), missDefault.flushedBeforeCut.size());
				Assert::AreEqual(detExplicitZero.Counters().nonFiniteEvidence, detDefault.Counters().nonFiniteEvidence);

				// Causal (lead=0) single-arg PushMissingEvidence closes directly without 10-bit assumption.
				FrameRoleDetector detCausal(0);
				const auto missCausal = detCausal.PushMissingEvidence(10);
				Assert::IsTrue(missCausal.produced);
				Assert::AreEqual(static_cast<uint64_t>(10), missCausal.record.seq);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Unknown), missCausal.record.role);
				Assert::AreEqual(static_cast<uint8_t>(AbstainReason::NonFiniteEvidence),
					static_cast<uint8_t>(missCausal.abstain));
				Assert::AreEqual(static_cast<uint64_t>(1), detCausal.Counters().nonFiniteEvidence);

				// Negative control: same 8-bit prefix followed by valid 8-bit frame 4 emits seq=2 with zero nonFiniteEvidence.
				FrameRoleDetector detCtrl(2);
				detCtrl.PushAndClassify(MakeEv(1, 0.95, 1.0, 0.0, 0.0, false, false, 8));
				detCtrl.PushAndClassify(MakeEv(2, 0.52, 1.0, 0.0, 0.0, false, false, 8));
				detCtrl.PushAndClassify(MakeEv(3, 0.91, 1.0, 0.0, 0.0, false, false, 8));
				const auto validDec = detCtrl.PushAndClassify(MakeEv(4, 0.50, 1.0, 0.0, 0.0, false, false, 8));
				Assert::IsTrue(validDec.produced && validDec.record.seq == 2);
				Assert::IsTrue(validDec.flushedBeforeCut.empty());
				Assert::AreEqual(static_cast<uint64_t>(0), detCtrl.Counters().nonFiniteEvidence,
					L"negative control: valid 8-bit evidence does not trigger NonFiniteEvidence");
				Assert::AreEqual(static_cast<uint64_t>(0), detCtrl.AbstainCount(AbstainReason::NonFiniteEvidence));
			}

			// AUD02-G23: OnMissingUniqueFrame advances uniqueFrameIndex_ to preserve locked Mini-GOP phase
			// across a missing interior frame, whereas a hard cut on that missing frame resets the lock.
			BEGIN_TEST_METHOD_ATTRIBUTE(OnMissingUniqueFramePreservesLockedMiniGopPhaseWhileHardCutResets)
				TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
			END_TEST_METHOD_ATTRIBUTE()
			TEST_METHOD(OnMissingUniqueFramePreservesLockedMiniGopPhaseWhileHardCutResets)
			{
				ForensicPeakV2Config cfg;
				cfg.enableForensicGopPeakV2 = true;
				cfg.enableCadenceLock = true;

				auto pushLockedPrefix = [&](FrameRoleDetector& d) {
					for (uint64_t s = 10; s <= 34; ++s)
					{
						const bool isPeak = ((s - 10) % 4 == 0);
						d.PushAndClassify(MakeEv(s, isPeak ? 0.96 : 0.50, isPeak ? 0.2 : 4.0));
					}
					Assert::IsTrue(d.CadenceLock().IsLocked(), L"fixture: period-4 Mini-GOP locked by seq=34");
					Assert::AreEqual(4, d.CadenceLock().LockedPeriod(), L"fixture: LockedPeriod() == 4");
				};

				// 1. Steady shot with missing interior seq = 35: locked period-4 phase stays aligned so seq = 38 is Peak.
				FrameRoleDetector det(2, cfg);
				pushLockedPrefix(det);
				const auto miss = det.PushMissingEvidence(35, 10, false, false, false, false);
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Unknown), miss.record.role);
				Assert::IsTrue(det.CadenceLock().IsLocked(), L"steady missing frame preserves cadence lock");
				Assert::AreEqual(4, det.CadenceLock().LockedPeriod(), L"steady missing frame preserves LockedPeriod() == 4");

				std::map<uint64_t, FrameRoleDecision> postGap;
				for (uint64_t s = 36; s <= 41; ++s)
				{
					const bool isPeak = ((s - 10) % 4 == 0);
					const auto dec = det.PushAndClassify(MakeEv(s, isPeak ? 0.96 : 0.50, isPeak ? 0.2 : 4.0));
					for (const auto& fl : dec.flushedBeforeCut)
						if (fl.produced) postGap[fl.record.seq] = fl;
					if (dec.produced)
						postGap[dec.record.seq] = dec;
				}
				Assert::IsTrue(postGap.count(38) == 1, L"post-gap seq=38 was emitted");
				Assert::AreEqual(static_cast<uint8_t>(FrameRole::Peak), postGap[38].record.role,
					L"post-gap seq=38 remains FrameRole::Peak after missing seq=35");
				Assert::AreEqual(4, det.CadenceLock().LockedPeriod(), L"LockedPeriod() stays 4 post-gap");

				// 2. Negative control: hard cut on missing seq = 35 resets the cadence lock via OnHardCut().
				FrameRoleDetector detCut(2, cfg);
				pushLockedPrefix(detCut);
				const uint64_t cutsBefore = detCut.CadenceLock().CutResetCount();
				detCut.PushMissingEvidence(35, 10, true, false, false, false);
				Assert::IsTrue(detCut.CadenceLock().CutResetCount() > cutsBefore,
					L"negative control: isCut=true on missing frame calls OnHardCut()");
				Assert::IsFalse(detCut.CadenceLock().IsLocked(),
					L"negative control: hard cut on missing frame clears prior cadence lock");
			}
		};
	}
}
