// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FP3 T2 (fp3-spec.md scope 3): QualityPattern::QualityPatternProducer, the lane CPU job of P15 (lead 2) and P15c (lead 0) over the shared
// P16 per-frame summary (CodingEvidence::SummaryRegistry) and the shared U7 judge over the declared P4 pair. Driven here exactly as the
// lane drives it (Begin + RunChunk on a LaneJobContext whose node carries the declared P4 inputs).
//
// RED on 6bd6f7e0e: no producer exists (P15 is "reserved (lane CPU job)") - compile-excluded in the red phase. Fixtures are synthetic and
// derived, never pasted: a 1-peak-in-N saw-tooth of P16 blockiness (peak 1.0 = no grid stands out, others 2.0), each frame a distinct
// hash; the P4 records are computed with the real SourceStats law from synthetic half planes and the test first ASSERTS what the shared
// U7 judge says of them (a cut or nothing), so the producer is checked against the judge, not against a guess. Every method has a
// negative control.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/Ramp.h>
#include <VP-V/core/RingContract.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternProducer.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace QualityPatternProducerNs
	{
		using QualityPattern::FrameRole;
		using QualityPattern::QualityPatternProducer;
		using QualityPattern::Record;
		using VpUnit::CodingEvidence::SummaryEntry;
		using VpUnit::CodingEvidence::SummaryRegistry;

		constexpr uint32_t kHalfW = 64, kHalfH = 64;

		// A P4 buffer computed with the real SourceStats law from a half plane: `bright` = the 20000..40000 picture of the U7 event test,
		// else the 5000..7000 one (LaneProductsTests EventClassification: a histogram jump between them is a cut).
		std::vector<uint8_t> P4Of(bool bright)
		{
			std::vector<uint16_t> half(size_t(kHalfW) * kHalfH);
			uint32_t x = 11u;
			for (size_t i = 0; i < half.size(); ++i)
			{
				x = x * 1664525u + 1013904223u;
				half[i] = bright ? uint16_t(20000u + (x >> 8) % 20000u) : uint16_t(5000u + (x >> 8) % 2000u);
			}
			std::vector<uint8_t> buf(VpUnit::SourceStats::kRecordBytes, 0);
			Assert::IsTrue(VpUnit::SourceStats::ComputeRecord(half.data(), kHalfW, kHalfH, buf.data(), buf.size()), L"fixture: P4 record");
			return buf;
		}

		VpUnit::SourceStats::Record RecordOf(const std::vector<uint8_t>& buf)
		{
			VpUnit::SourceStats::Record r;
			Assert::IsTrue(VpUnit::SourceStats::ReadRecord(buf.data(), buf.size(), &r));
			return r;
		}

		// Distinct non-zero frame hash per seq (an exact copy only where a test makes one).
		uint32_t HashOf(uint64_t seq) { return uint32_t(seq * 2654435761u) | 1u; }

		// The job rig: one producer, its node (the catalog's P4 pair as declared by FP3), the host's summaries and P4 buffers.
		struct Rig
		{
			const void* host;
			VpSkeleton::Node node;
			QualityPatternProducer producer;
			std::map<uint64_t, std::vector<uint8_t>> p4;

			Rig(const void* h, VpSkeleton::ProductId id)
				: host(h), producer(h, id)
			{
				SummaryRegistry::Instance().ClearHost(host);
				SummaryRegistry::Instance().SetActive(host, true);
				node.id = id;
				node.lead = id == VpSkeleton::kQualityPattern ? 2u : 0u;
				node.orderedChain = true;
				auto add = [this](uint8_t lag, uint8_t lead) {
					VpSkeleton::InputRef in;
					in.product = VpSkeleton::kP4SourceStats;
					in.lag = lag;
					in.lead = lead;
					node.inputs[node.inputCount++] = in;
				};
				add(1, 0);
				add(0, 0);
				if (id == VpSkeleton::kQualityPattern)
				{
					add(0, 1);
					add(0, 2);
				}
			}
			~Rig() { SummaryRegistry::Instance().ClearHost(host); }

			void Publish(uint64_t seq, double blockiness, uint32_t hash)
			{
				SummaryEntry e;
				e.seq = seq;
				e.epoch = 0;
				e.summary.blockiness = blockiness;
				e.summary.blockiness8 = blockiness;
				e.summary.dominantPeriod = 8.0;
				e.summary.frameHash32 = hash;
				e.sourceBits = 10;
				SummaryRegistry::Instance().Publish(host, e);
			}

			// One saw-tooth frame: 1 peak in `period` frames, phase 0 at `origin`.
			void PublishSaw(uint64_t seq, uint64_t origin, uint64_t period)
			{
				Publish(seq, (seq - origin) % period == 0 ? 1.0 : 2.0, HashOf(seq));
			}

			const uint8_t* P4At(uint64_t seq) const
			{
				const auto it = p4.find(seq);
				return it == p4.end() ? nullptr : it->second.data();
			}

			// One lane job of frame `seq`: Begin, then ONE RunChunk. The record is copied out only when the job is Done.
			VpSkeleton::ChunkResult Run(uint64_t seq, bool chainReduced, Record& out)
			{
				std::vector<uint8_t> buf(sizeof(Record), 0xCD);
				VpSkeleton::LaneJobContext job;
				job.node = &node;
				job.seq = seq;
				job.out = buf.data();
				job.outBytes = buf.size();
				job.chainReduced = chainReduced;
				// Positional like the node: lag 1 = seq - 1, lag 0 = seq, lead k = seq + k.
				job.inputData[0] = seq > 0 ? P4At(seq - 1) : nullptr;
				job.inputData[1] = P4At(seq);
				if (node.inputCount > 2)
				{
					job.inputData[2] = P4At(seq + 1);
					job.inputData[3] = P4At(seq + 2);
				}
				Assert::IsTrue(producer.Begin(job), L"Begin");
				const VpSkeleton::ChunkResult r = producer.RunChunk(job, 1000u);
				if (r == VpSkeleton::ChunkResult::Done)
					std::memcpy(&out, buf.data(), sizeof(Record));
				return r;
			}

			// Steady scene P4 for frames [from, to].
			void SceneP4(uint64_t from, uint64_t to, bool bright)
			{
				const std::vector<uint8_t> b = P4Of(bright);
				for (uint64_t s = from; s <= to; ++s)
					p4[s] = b;
			}
		};

		bool HasRole(const Record& r) { return (r.validityBits & QualityPattern::kValidRole) != 0; }

		// Runs P15 jobs first..first+jobs-1 over a saw-tooth of `period`, all evidence present; returns the records by seq.
		std::map<uint64_t, Record> RunSaw(Rig& rig, uint64_t first, size_t jobs, uint64_t period)
		{
			const uint64_t lead = rig.node.lead;
			for (uint64_t s = first; s < first + lead; ++s)
				rig.PublishSaw(s, first, period);
			rig.SceneP4(first - 1, first + jobs + lead, true);
			std::map<uint64_t, Record> out;
			for (uint64_t s = first; s < first + jobs; ++s)
			{
				rig.PublishSaw(s + lead, first, period);
				Record r;
				Assert::IsTrue(rig.Run(s, s == first, r) == VpSkeleton::ChunkResult::Done, L"all evidence present: one chunk");
				Assert::AreEqual(s, r.seq, L"the job writes its own frame's record");
				out[s] = r;
			}
			return out;
		}
	}

	using namespace QualityPatternProducerNs;

	TEST_CLASS(QualityPatternProducerTests)
	{
	public:
		TEST_METHOD(FixturesAreWhatTheSharedU7JudgeSays)
		{
			const VpUnit::SourceStats::Record a = RecordOf(P4Of(true)), n = RecordOf(P4Of(false));
			const VpUnit::CutFadeJudge::EventSignals same = VpUnit::CutFadeJudge::ClassifyEvents(a, a, false, false);
			Assert::IsTrue(!same.cut && !same.fade && !same.flash, L"a steady scene: nothing");
			const VpUnit::CutFadeJudge::EventSignals jump = VpUnit::CutFadeJudge::ClassifyEvents(a, n, false, false);
			Assert::IsTrue(jump.cut && !jump.fade && !jump.flash, L"the histogram jump: a cut");
			const VpUnit::CutFadeJudge::EventSignals after = VpUnit::CutFadeJudge::ClassifyEvents(n, n, false, false);
			Assert::IsTrue(!after.cut && !after.fade && !after.flash, L"the new scene: nothing");
		}

		// The evidence reduction documented in QualityPatternProducer.h, checked on its seam.
		TEST_METHOD(EvidenceFromTheSummaryFollowsTheDocumentedReduction)
		{
			VpUnit::CodingEvidence::GpuFrameSummary s;
			s.blockiness = 2.0;
			s.dominantPeriod = 8.0;
			s.frameHash32 = 0x1234u;
			const QualityPattern::FrameRoleEvidence e = QualityPatternProducer::BuildEvidence(7, s, 10, 0x1234u, 0x9999u);
			Assert::AreEqual(uint64_t(7), e.seq);
			Assert::AreEqual(0.5, e.qualityScore, 1e-12, L"1 / blockiness");
			Assert::AreEqual(1.0, e.stepMean, 1e-12, L"blockiness - 1");
			Assert::AreEqual(uint16_t(8), e.periodX);
			Assert::AreEqual(uint16_t(8), e.periodY);
			Assert::AreEqual(1.0, e.exactCopyFracPrev1, L"same hash as N-1: a whole-frame copy");
			Assert::AreEqual(0.0, e.exactCopyFracPrev2);
			// Negative controls: no grid (blockiness 1) is the clean score with no step; an unknown hash (0) is never a copy.
			s.blockiness = 1.0;
			s.frameHash32 = 0u;
			const QualityPattern::FrameRoleEvidence c = QualityPatternProducer::BuildEvidence(8, s, 10, 0u, 0u);
			Assert::AreEqual(1.0, c.qualityScore);
			Assert::AreEqual(0.0, c.stepMean);
			Assert::AreEqual(0.0, c.exactCopyFracPrev1);
		}

		// P3-GATES-2 2B F4: the neutral-blockiness read moves to its owner (regions/CodingEvidence.h). A finite blockiness is returned
		// as is; a non-finite one is the neutral 1.0 (no grid stands out). RED on c14b2de2b: BlockinessOrNeutral does not exist yet
		// (compile failure is the expected fail-on-base).
		TEST_METHOD(BlockinessOrNeutralIsFiniteValueOrOne)
		{
			using VpUnit::CodingEvidence::BlockinessOrNeutral;
			VpUnit::CodingEvidence::GpuFrameSummary s;
			for (double x : { 0.0, 0.5, 1.0, 3.7, -2.0, 1e300 })
			{
				s.blockiness = x;
				Assert::AreEqual(x, BlockinessOrNeutral(s), L"a finite blockiness is returned unchanged");
			}
			for (double x : { std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
				-std::numeric_limits<double>::infinity() })
			{
				s.blockiness = x;
				Assert::AreEqual(1.0, BlockinessOrNeutral(s), L"a non-finite blockiness is the neutral 1.0");
			}
			// The read is of `blockiness` only: the per-period fields never leak into it.
			s.blockiness = 2.0;
			s.blockiness8 = std::numeric_limits<double>::quiet_NaN();
			s.blockiness16 = 9.0;
			Assert::AreEqual(2.0, BlockinessOrNeutral(s));
		}

		// P3-GATES-2 2B F4: the fold is bit-identical. Expected values are derived from the documented reduction with the neutral read
		// written out here (b = 1 when non-finite): qualityScore = Clamp01(1 / max(b, 1)), stepMean = stepP90 = stepMax = max(b - 1, 0).
		// Can fail if the fold changes either formula, drops the neutral read at one of the two uses, or renames the input.
		TEST_METHOD(BuildEvidenceQualityAndStepUnchangedThroughTheNeutralRead)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = std::numeric_limits<double>::infinity();
			for (double x : { nan, 0.5, 1.0, 3.7, inf })
			{
				VpUnit::CodingEvidence::GpuFrameSummary s;
				s.blockiness = x;
				s.dominantPeriod = 8.0;
				const double b = std::isfinite(x) ? x : 1.0;
				const double expectedQuality = RampMath::Clamp01(1.0 / (std::max)(b, 1.0));
				const double expectedStep = (std::max)(b - 1.0, 0.0);
				const QualityPattern::FrameRoleEvidence e = QualityPatternProducer::BuildEvidence(11, s, 10, 0u, 0u);
				Assert::IsTrue(std::isfinite(e.qualityScore) && std::isfinite(e.stepMean), L"never a non-finite score or step");
				Assert::IsTrue(expectedQuality == e.qualityScore, L"qualityScore bit-identical to 1 / max(b, 1)");
				Assert::IsTrue(expectedStep == e.stepMean, L"stepMean bit-identical to max(b - 1, 0)");
				Assert::IsTrue(expectedStep == e.stepP90 && expectedStep == e.stepMax, L"stepP90 / stepMax are the same excess");
				// The owner's read gives the same numbers when spelled through it.
				const double owned = VpUnit::CodingEvidence::BlockinessOrNeutral(s);
				Assert::IsTrue(RampMath::Clamp01(1.0 / (std::max)(owned, 1.0)) == e.qualityScore);
				Assert::IsTrue((std::max)(owned - 1.0, 0.0) == e.stepMean);
			}
			// Spot value (independent of the formula above): 3.7 is a score of 1 / 3.7 with an excess of 2.7.
			VpUnit::CodingEvidence::GpuFrameSummary s;
			s.blockiness = 3.7;
			const QualityPattern::FrameRoleEvidence e = QualityPatternProducer::BuildEvidence(12, s, 10, 0u, 0u);
			Assert::AreEqual(1.0 / 3.7, e.qualityScore, 1e-15);
			Assert::AreEqual(2.7, e.stepMean, 1e-15);
			// Negative control: without the neutral read a NaN would reach the score ((std::max)(NaN, 1) keeps the NaN first argument).
			Assert::IsTrue(std::isnan(1.0 / (std::max)(nan, 1.0)), L"control: the raw NaN would poison qualityScore");
		}

		// P15 at lead 2 marks exactly the peaks of a 1-in-N saw-tooth for N in {3, 4, 8} (8 fills the detector's 9-frame window with
		// one peak per window). Non-peaks carry a role but are never Peak. Records are lead 2, P15 (not causal), not provisional.
		TEST_METHOD(P15MarksTheSawToothPeaksAtLeadTwo)
		{
			for (uint64_t period : { 3u, 4u, 8u })
			{
				static const int hostTag = 0;
				Rig rig(&hostTag, VpSkeleton::kQualityPattern);
				const uint64_t first = 10;
				const size_t jobs = size_t(3 * period + 1);
				const std::map<uint64_t, Record> recs = RunSaw(rig, first, jobs, period);
				size_t peaks = 0;
				for (const auto& kv : recs)
				{
					const Record& r = kv.second;
					Assert::AreEqual(QualityPattern::kUnitVersion, r.unit);
					Assert::AreEqual(uint8_t(2), r.leadUsed);
					Assert::AreEqual(uint8_t(0), r.causal);
					Assert::IsTrue((r.validityBits & QualityPattern::kProvisional) == 0, L"a full lead-2 record");
					Assert::IsTrue(HasRole(r));
					const bool isPeakPhase = (kv.first - first) % period == 0;
					Assert::AreEqual(isPeakPhase, r.role == uint8_t(FrameRole::Peak), (L"peak exactly on the peaks, N = " + std::to_wstring(period)).c_str());
					peaks += isPeakPhase ? 1u : 0u;
				}
				Assert::AreEqual(size_t(4), peaks, L"3 N + 1 jobs hold 4 peaks");
				Assert::AreEqual(uint64_t(jobs), rig.producer.Counters().jobs.load());
				Assert::AreEqual(uint64_t(1), rig.producer.Counters().chainStarts.load());
				Assert::AreEqual(uint64_t(0), rig.producer.Counters().codingEvidenceLate.load());
				Assert::AreEqual(uint64_t(0), rig.producer.Counters().scenePairMissing.load(), L"the P4 pair was there for every frame");
				Assert::AreEqual(std::string(), rig.producer.StatusLine(), L"nothing degraded: no status line");
			}
		}

		// Negative control of the saw-tooth: a flat rhythm (every frame the same blockiness) has no peak; the detector abstains visibly.
		TEST_METHOD(AFlatRhythmAbstainsWithLowRhythmContrast)
		{
			static const int hostTag = 0;
			Rig rig(&hostTag, VpSkeleton::kQualityPattern);
			const std::map<uint64_t, Record> recs = RunSaw(rig, 10, 8, 1);   // period 1: every frame a "peak" = every frame the same
			for (const auto& kv : recs)
			{
				Assert::IsTrue(kv.second.role != uint8_t(FrameRole::Peak));
				Assert::IsFalse(HasRole(kv.second), L"an abstain record carries no role");
			}
			// Each of the 8 jobs classifies its own frame (the chain start's frame at the third push): 8 low-contrast abstains.
			Assert::AreEqual(uint64_t(8), rig.producer.Detector().AbstainCount(QualityPattern::AbstainReason::LowRhythmContrast),
				L"every classified frame of the flat run abstains");
		}

		// P15c (lead 0): causal, provisional records; a peak is marked once the window has seen a full period, never off phase.
		TEST_METHOD(P15cIsCausalProvisionalAndMarksPeaksOnPhase)
		{
			static const int hostTag = 0;
			Rig rig(&hostTag, VpSkeleton::kQualityPatternCausal);
			const uint64_t first = 10, period = 4;
			const std::map<uint64_t, Record> recs = RunSaw(rig, first, size_t(3 * period + 1), period);
			size_t peaks = 0;
			for (const auto& kv : recs)
			{
				const Record& r = kv.second;
				Assert::AreEqual(uint8_t(0), r.leadUsed);
				Assert::AreEqual(uint8_t(1), r.causal);
				Assert::IsTrue((r.validityBits & QualityPattern::kProvisional) != 0, L"the causal form is provisional");
				const bool isPeakPhase = (kv.first - first) % period == 0;
				if (!isPeakPhase)
					Assert::IsTrue(r.role != uint8_t(FrameRole::Peak), L"never a peak off phase");
				else if (kv.first >= first + period)
				{
					Assert::AreEqual(uint8_t(FrameRole::Peak), r.role, L"a peak after the first full period");
					++peaks;
				}
			}
			Assert::AreEqual(size_t(3), peaks);
			// The chain start frame is the resync's visible abstain (no role from one frame).
			Assert::IsFalse(HasRole(recs.at(first)));
			Assert::AreEqual(uint64_t(1), rig.producer.Detector().AbstainCount(QualityPattern::AbstainReason::ResyncReset));
		}

		// A frame whose P16 hash equals frame N-1's is an ExactCopy record (kCopyOfPrev1); the next unique frame is not.
		TEST_METHOD(AnExactCopyHashIsAnExactCopyRecord)
		{
			static const int hostTag = 0;
			Rig rig(&hostTag, VpSkeleton::kQualityPattern);
			const uint64_t first = 10, period = 4, copy = 15;
			auto publishFrame = [&](uint64_t s) {
				if (s == copy)
					rig.Publish(copy, 2.0, HashOf(copy - 1));   // frame 15 repeats frame 14 (3:2 style repeat)
				else
					rig.PublishSaw(s, first, period);
			};
			publishFrame(first);
			publishFrame(first + 1);
			rig.SceneP4(first - 1, first + 12, true);
			std::map<uint64_t, Record> recs;
			for (uint64_t s = first; s < first + 10; ++s)
			{
				publishFrame(s + 2);
				Assert::IsTrue(rig.Run(s, s == first, recs[s]) == VpSkeleton::ChunkResult::Done);
			}
			Assert::AreEqual(uint8_t(FrameRole::ExactCopy), recs[copy].role);
			Assert::IsTrue((recs[copy].exactCopyFlags & QualityPattern::kCopyOfPrev1) != 0);
			// Negative controls: the frame it copies and the next unique frame are not copies.
			Assert::IsTrue(recs[copy - 1].role != uint8_t(FrameRole::ExactCopy));
			Assert::IsTrue(recs[copy + 1].role != uint8_t(FrameRole::ExactCopy) && recs[copy + 1].exactCopyFlags == 0);
		}

		// A cut judged by the shared U7 judge on the declared P4 pair resets the detector window (CutReset) and the frames before it are
		// flushed provisional (no peak is bridged across the cut). Negative control: the same frames without the cut.
		TEST_METHOD(ACutFromTheU7JudgeResetsTheWindow)
		{
			const uint64_t first = 10, period = 4, cut = 17;
			std::map<uint64_t, Record> withCut, without;
			for (int pass = 0; pass < 2; ++pass)
			{
				static const int hostTag = 0;
				Rig rig(&hostTag, VpSkeleton::kQualityPattern);
				rig.PublishSaw(first, first, period);
				rig.PublishSaw(first + 1, first, period);
				rig.SceneP4(first - 1, first + 14, true);
				if (pass == 0)
					rig.SceneP4(cut, first + 14, false);   // the scene changes at frame 17
				std::map<uint64_t, Record>& recs = pass == 0 ? withCut : without;
				for (uint64_t s = first; s < first + 12; ++s)
				{
					rig.PublishSaw(s + 2, first, period);
					Assert::IsTrue(rig.Run(s, s == first, recs[s]) == VpSkeleton::ChunkResult::Done);
				}
				Assert::AreEqual(uint64_t(pass == 0 ? 1u : 0u), rig.producer.Detector().AbstainCount(QualityPattern::AbstainReason::CutReset));
				Assert::AreEqual(uint64_t(0), rig.producer.Counters().scenePairMissing.load());
			}
			for (uint64_t s : { cut - 2, cut - 1 })
			{
				Assert::IsTrue((withCut[s].validityBits & QualityPattern::kProvisional) != 0, L"flushed before the cut: provisional");
				Assert::IsTrue(withCut[s].leadUsed < 2u, L"with the lead it really had");
				Assert::IsTrue((without[s].validityBits & QualityPattern::kProvisional) == 0, L"negative control: no cut, a full record");
			}
		}

		// A chain start (chainReduced) or a gap in the job seqs is a resync: the detector cold-starts (ResyncReset), counted.
		TEST_METHOD(ChainStartsAndGapsAreDetectorResyncs)
		{
			static const int hostTag = 0;
			Rig rig(&hostTag, VpSkeleton::kQualityPattern);
			const uint64_t first = 10;
			uint64_t nextPub = first;
			auto publishThrough = [&](uint64_t upto) {
				for (; nextPub <= upto; ++nextPub)
					rig.PublishSaw(nextPub, first, 4);
			};
			rig.SceneP4(first - 1, first + 40, true);
			Record r;
			for (uint64_t s = first; s < first + 6; ++s)
			{
				publishThrough(s + 2);
				Assert::IsTrue(rig.Run(s, s == first, r) == VpSkeleton::ChunkResult::Done);
			}
			// Negative control: a continuous run is one chain start.
			Assert::AreEqual(uint64_t(1), rig.producer.Counters().chainStarts.load());
			Assert::AreEqual(uint64_t(1), rig.producer.Detector().AbstainCount(QualityPattern::AbstainReason::ResyncReset));
			// The lane says the predecessor is missing (chainReduced) at frame 16.
			publishThrough(first + 6 + 2);
			Assert::IsTrue(rig.Run(first + 6, true, r) == VpSkeleton::ChunkResult::Done);
			Assert::AreEqual(uint64_t(2), rig.producer.Counters().chainStarts.load());
			Assert::AreEqual(uint64_t(2), rig.producer.Detector().AbstainCount(QualityPattern::AbstainReason::ResyncReset));
			for (uint64_t s = first + 7; s < first + 10; ++s)
			{
				publishThrough(s + 2);
				Assert::IsTrue(rig.Run(s, false, r) == VpSkeleton::ChunkResult::Done);
			}
			Assert::AreEqual(uint64_t(2), rig.producer.Counters().chainStarts.load(), L"continuous again");
			// A gap (frames 20 .. 24 never ran) without the flag is a resync too.
			publishThrough(first + 15 + 2);
			Assert::IsTrue(rig.Run(first + 15, false, r) == VpSkeleton::ChunkResult::Done);
			Assert::AreEqual(uint64_t(3), rig.producer.Counters().chainStarts.load());
			Assert::AreEqual(uint64_t(3), rig.producer.Detector().AbstainCount(QualityPattern::AbstainReason::ResyncReset));
		}

		// A summary that has not arrived: the job waits (More, nothing touched) until the registry is a readback ring depth past the frame
		// (derived bound: SummaryRegistry::CapacityPerHost() = RingWindowFrames(2, kAheadCeiling), the readback's slots); then the frame is
		// LATE: an Unknown record without kValidRole, counted and shown "frame pattern: coding evidence late 1". One frame short of the
		// bound it still waits (the edge of the bound is the negative control).
		TEST_METHOD(ALateSummaryWaitsToTheDerivedBoundThenWritesUnknownVisibly)
		{
			static const int hostTag = 0;
			Rig rig(&hostTag, VpSkeleton::kQualityPattern);
			const uint64_t first = 10, late = 16;
			const uint64_t cap = SummaryRegistry::CapacityPerHost();
			Assert::AreEqual(uint64_t(VpSkeleton::RingWindowFrames(2u, VpSkeleton::kAheadCeiling)), cap);
			for (uint64_t s = first; s <= first + 4; ++s)
				rig.PublishSaw(s, first, 4);   // 10 .. 14 present; 15 and 16 not yet
			rig.Publish(15, 2.0, HashOf(15));
			rig.SceneP4(first - 1, late + cap + 4, true);
			Record r;
			for (uint64_t s = first; s < late - 2; ++s)
				Assert::IsTrue(rig.Run(s, s == first, r) == VpSkeleton::ChunkResult::Done);
			// Job 14 needs frame 16 (lead 2): absent, newest 15 < 16 + cap: wait.
			const uint64_t jobsBefore = rig.producer.Counters().jobs.load();
			Assert::IsTrue(rig.Run(late - 2, false, r) == VpSkeleton::ChunkResult::More);
			// Frames arrive up to one short of the bound: still waiting.
			for (uint64_t s = late + 1; s < late + cap; ++s)
				rig.PublishSaw(s, first, 4);
			Assert::IsTrue(rig.Run(late - 2, false, r) == VpSkeleton::ChunkResult::More, L"newest = 16 + cap - 1: not late yet");
			Assert::AreEqual(jobsBefore, rig.producer.Counters().jobs.load(), L"a wait completes nothing");
			Assert::AreEqual(uint64_t(0), rig.producer.Counters().codingEvidenceLate.load());
			// The frame at the bound arrives: 16 is late.
			rig.PublishSaw(late + cap, first, 4);
			Assert::IsTrue(rig.Run(late - 2, false, r) == VpSkeleton::ChunkResult::Done);
			Assert::AreEqual(uint64_t(1), rig.producer.Counters().codingEvidenceLate.load());
			Assert::IsTrue(rig.producer.StatusLine().find("frame pattern: coding evidence late 1") != std::string::npos);
			Record r15, r16;
			Assert::IsTrue(rig.Run(late - 1, false, r15) == VpSkeleton::ChunkResult::Done);
			Assert::IsTrue(rig.Run(late, false, r16) == VpSkeleton::ChunkResult::Done);
			Assert::AreEqual(late, r16.seq);
			Assert::AreEqual(uint8_t(FrameRole::Unknown), r16.role);
			Assert::IsFalse(HasRole(r16), L"no kValidRole: the late frame has no inferred role");
		}

		// The readback's visible missing mark is late at once (no wait).
		TEST_METHOD(AMissingMarkIsLateAtOnce)
		{
			static const int hostTag = 0;
			Rig rig(&hostTag, VpSkeleton::kQualityPattern);
			const uint64_t first = 10;
			for (uint64_t s = first; s <= first + 3; ++s)
				rig.PublishSaw(s, first, 4);
			SummaryRegistry::Instance().MarkMissing(&hostTag, first + 4, 0, 10);
			rig.SceneP4(first - 1, first + 6, true);
			Record r;
			Assert::IsTrue(rig.Run(first, true, r) == VpSkeleton::ChunkResult::Done);
			Assert::IsTrue(rig.Run(first + 1, false, r) == VpSkeleton::ChunkResult::Done);
			Assert::AreEqual(uint64_t(0), rig.producer.Counters().codingEvidenceLate.load(), L"negative control: all present so far");
			Assert::IsTrue(rig.Run(first + 2, false, r) == VpSkeleton::ChunkResult::Done, L"frame 14 is marked missing: no wait");
			Assert::AreEqual(uint64_t(1), rig.producer.Counters().codingEvidenceLate.load());
		}

		// Deterministic regardless of chunking: the same frames give byte-identical records whether every job found its evidence at once
		// or waited (More) for its newest summary first. Negative control: only the waiting run counted waits.
		TEST_METHOD(ChunkedAndSingleChunkRecordsAreByteIdentical)
		{
			static const int hostA = 0, hostB = 0;
			const uint64_t first = 10, period = 4;
			const size_t jobs = 14;
			Rig a(&hostA, VpSkeleton::kQualityPattern);
			const std::map<uint64_t, Record> single = RunSaw(a, first, jobs, period);
			Rig b(&hostB, VpSkeleton::kQualityPattern);
			b.SceneP4(first - 1, first + jobs + 2, true);
			b.PublishSaw(first, first, period);
			b.PublishSaw(first + 1, first, period);
			for (uint64_t s = first; s < first + jobs; ++s)
			{
				Record r;
				Assert::IsTrue(b.Run(s, s == first, r) == VpSkeleton::ChunkResult::More, L"the newest summary (N + 2) is not there yet");
				b.PublishSaw(s + 2, first, period);
				Assert::IsTrue(b.Run(s, s == first, r) == VpSkeleton::ChunkResult::Done);
				Assert::AreEqual(0, std::memcmp(&single.at(s), &r, sizeof(Record)), L"the same 64 bytes whatever the chunking");
			}
			Assert::AreEqual(uint64_t(0), a.producer.Counters().waitedChunks.load());
			Assert::AreEqual(uint64_t(jobs), b.producer.Counters().waitedChunks.load());
		}

		// Without a running P16 summary source the job is refused visibly (never waits forever).
		TEST_METHOD(BeginIsRefusedVisiblyWithoutASummarySource)
		{
			static const int hostTag = 0;
			Rig rig(&hostTag, VpSkeleton::kQualityPattern);
			std::vector<uint8_t> buf(sizeof(Record), 0);
			VpSkeleton::LaneJobContext job;
			job.node = &rig.node;
			job.seq = 10;
			job.out = buf.data();
			job.outBytes = buf.size();
			// Negative control first: the rig's host is active.
			Assert::IsTrue(rig.producer.Begin(job));
			SummaryRegistry::Instance().SetActive(&hostTag, false);
			Assert::IsFalse(rig.producer.Begin(job));
			Assert::AreEqual(uint64_t(1), rig.producer.Counters().noSummarySource.load());
			Assert::IsTrue(rig.producer.StatusLine().find("frame pattern: no coding evidence source 1") != std::string::npos);
			// A node of another product is refused too.
			VpSkeleton::Node other = rig.node;
			other.id = VpSkeleton::kQualityPatternCausal;
			job.node = &other;
			SummaryRegistry::Instance().SetActive(&hostTag, true);
			Assert::IsFalse(rig.producer.Begin(job));
		}

		// RA1-I2: RunChunk with a missing summary carrying unknown bit depth (sourceBits == 0) over an 8-bit stream
		// passes 0 (no 10-bit invention), emits an Unknown record (AbstainReason::NonFiniteEvidence, nonFiniteEvidence
		// incremented), and flushes earlier pending frames cleanly without drops.
		BEGIN_TEST_METHOD_ATTRIBUTE(MissingSummaryWithUnknownBitDepthProducesUnknownAndFlushesEarlierFrames)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MissingSummaryWithUnknownBitDepthProducesUnknownAndFlushesEarlierFrames)
		{
			auto publishEightBit = [](Rig& rig, uint64_t seq, uint64_t origin, uint64_t period) {
				SummaryEntry e;
				e.seq = seq;
				e.epoch = 0;
				e.summary.blockiness = (seq - origin) % period == 0 ? 1.0 : 2.0;
				e.summary.blockiness8 = e.summary.blockiness;
				e.summary.dominantPeriod = 8.0;
				e.summary.frameHash32 = HashOf(seq);
				e.sourceBits = 8;
				SummaryRegistry::Instance().Publish(rig.host, e);
			};

			static const int hostMissing = 0;
			const uint64_t first = 10;
			const uint64_t missingSeq = 14;
			Rig rig(&hostMissing, VpSkeleton::kQualityPattern);
			for (uint64_t s = first; s < missingSeq; ++s)
				publishEightBit(rig, s, first, 4);
			// Mark frame 14 missing with sourceBits == 0 (unknown bit depth: exercises RA1-I2 zero-fallback branch).
			SummaryRegistry::Instance().MarkMissing(&hostMissing, missingSeq, 0, 0);
			publishEightBit(rig, missingSeq + 1, first, 4);
			publishEightBit(rig, missingSeq + 2, first, 4);
			rig.SceneP4(first - 1, missingSeq + 2, true);

			Record r10, r11, r12, r13, r14;
			Assert::IsTrue(rig.Run(10, true, r10) == VpSkeleton::ChunkResult::Done);
			Assert::IsTrue(rig.Run(11, false, r11) == VpSkeleton::ChunkResult::Done);
			Assert::AreEqual(uint64_t(0), rig.producer.Counters().codingEvidenceLate.load());
			Assert::AreEqual(uint64_t(0), rig.producer.Detector().Counters().nonFiniteEvidence);

			// Job 12 pulls lead-2 frame 14 (missing, sourceBits=0): flushes pending 12 and 13 cleanly and abstains 14.
			Assert::IsTrue(rig.Run(12, false, r12) == VpSkeleton::ChunkResult::Done);
			Assert::AreEqual(uint64_t(12), r12.seq);
			Assert::AreEqual(uint64_t(1), rig.producer.Counters().codingEvidenceLate.load());
			Assert::AreEqual(uint64_t(1), rig.producer.Detector().Counters().nonFiniteEvidence,
				L"RA1-I2: missing summary increments nonFiniteEvidence");
			Assert::AreEqual(uint64_t(1),
				rig.producer.Detector().AbstainCount(QualityPattern::AbstainReason::NonFiniteEvidence),
				L"RA1-I2: missing summary abstains with NonFiniteEvidence");
			Assert::AreEqual(uint64_t(0), rig.producer.Detector().DroppedRecordCount(),
				L"earlier pending frames flushed cleanly with zero drops");

			Assert::IsTrue(rig.Run(13, false, r13) == VpSkeleton::ChunkResult::Done);
			Assert::AreEqual(uint64_t(13), r13.seq);
			Assert::IsTrue((r13.validityBits & QualityPattern::kProvisional) != 0,
				L"pending frame 13 before missing frame 14 was flushed provisionally");

			Assert::IsTrue(rig.Run(14, false, r14) == VpSkeleton::ChunkResult::Done);
			Assert::AreEqual(missingSeq, r14.seq);
			Assert::AreEqual(uint8_t(FrameRole::Unknown), r14.role, L"missing summary produces Unknown role");
			Assert::IsFalse(HasRole(r14), L"missing summary leaves kValidRole clear");

			// Negative control: identical 8-bit sawtooth where frame 14 is present produces a valid Peak with 0 late / nonFinite.
			static const int hostCtrl = 0;
			Rig ctrl(&hostCtrl, VpSkeleton::kQualityPattern);
			for (uint64_t s = first; s <= missingSeq + 2; ++s)
				publishEightBit(ctrl, s, first, 4);
			ctrl.SceneP4(first - 1, missingSeq + 2, true);
			Record ctrlRec;
			for (uint64_t s = first; s <= missingSeq; ++s)
				Assert::IsTrue(ctrl.Run(s, s == first, ctrlRec) == VpSkeleton::ChunkResult::Done);
			Assert::AreEqual(missingSeq, ctrlRec.seq);
			Assert::IsTrue(HasRole(ctrlRec), L"negative control: present 8-bit frame 14 has kValidRole");
			Assert::AreEqual(uint8_t(FrameRole::Peak), ctrlRec.role, L"negative control: frame 14 is a sawtooth Peak");
			Assert::AreEqual(uint64_t(0), ctrl.producer.Counters().codingEvidenceLate.load());
			Assert::AreEqual(uint64_t(0), ctrl.producer.Detector().Counters().nonFiniteEvidence);
			Assert::AreEqual(uint64_t(0),
				ctrl.producer.Detector().AbstainCount(QualityPattern::AbstainReason::NonFiniteEvidence));
		}

		// CF-1132 #5/#11: Deactivating SummaryRegistry mid-job causes RunChunk to finish immediately
		// (ChunkResult::Done, never spinning More), increment noSummarySource, and emit an Unknown
		// record. Negative control: while active with a missing lead summary, RunChunk returns More.
		BEGIN_TEST_METHOD_ATTRIBUTE(MidJobSummaryDeactivationFinishesImmediatelyWithoutSpinning)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MidJobSummaryDeactivationFinishesImmediatelyWithoutSpinning)
		{
			static const int hostTag = 0;
			Rig rig(&hostTag, VpSkeleton::kQualityPattern);
			const uint64_t seq = 20u;
			rig.SceneP4(seq - 1u, seq + 2u, true);
			rig.Publish(seq, 1.5, HashOf(seq));
			// Lead frames seq+1 and seq+2 are intentionally unpublished (and not late).

			std::vector<uint8_t> outBuf(sizeof(Record), 0xCD);
			VpSkeleton::LaneJobContext job;
			job.node = &rig.node;
			job.seq = seq;
			job.out = outBuf.data();
			job.outBytes = outBuf.size();
			job.chainReduced = true;
			job.inputData[0] = rig.P4At(seq - 1u);
			job.inputData[1] = rig.P4At(seq);
			job.inputData[2] = rig.P4At(seq + 1u);
			job.inputData[3] = rig.P4At(seq + 2u);

			Assert::IsTrue(rig.producer.Begin(job), L"Begin succeeds while summary source is active");

			// Negative control: while summary source stays active with missing lead summary, RunChunk waits.
			const VpSkeleton::ChunkResult whileActive = rig.producer.RunChunk(job, 1000u);
			Assert::IsTrue(whileActive == VpSkeleton::ChunkResult::More,
				L"negative control: active summary source with missing lead summary returns More");
			Assert::AreEqual(uint64_t(1), rig.producer.Counters().waitedChunks.load(),
				L"negative control: waitedChunks incremented while active");
			Assert::AreEqual(uint64_t(0), rig.producer.Counters().noSummarySource.load(),
				L"negative control: noSummarySource is 0 while active");

			// Deactivate the summary source mid-job: RunChunk must finish immediately (Done) without spinning.
			SummaryRegistry::Instance().SetActive(&hostTag, false);
			const VpSkeleton::ChunkResult afterDeactivate = rig.producer.RunChunk(job, 1000u);
			Assert::IsTrue(afterDeactivate == VpSkeleton::ChunkResult::Done,
				L"CF-1132 #5: deactivated summary source mid-job must return Done immediately");
			Assert::IsTrue(rig.producer.Counters().noSummarySource.load() >= 1u,
				L"CF-1132 #5: mid-job deactivation must increment noSummarySource");
			Assert::AreEqual(uint64_t(1), rig.producer.Counters().waitedChunks.load(),
				L"CF-1132 #5: waitedChunks must not keep spinning after deactivation");

			Record rec;
			std::memcpy(&rec, outBuf.data(), sizeof(rec));
			Assert::AreEqual(seq, rec.seq, L"emitted record carries the job sequence");
			Assert::AreEqual(uint8_t(FrameRole::Unknown), rec.role,
				L"CF-1132 #5: mid-job deactivation emits Unknown role");
			Assert::IsFalse(HasRole(rec), L"CF-1132 #5: missing/deactivated record leaves kValidRole clear");

			// CF-1132 #11: Fallbacks() snapshot after completion stays well-formed (no underflow).
			const std::vector<FallbackCatalog::Decision> fb = rig.producer.Fallbacks();
			Assert::AreEqual(size_t(1), fb.size(), L"P15 Fallbacks() emits the lead-reduced row");
		}

		// AUD02-G23: Missing P16 summary preserves locked period-4 phase on steady P4, resets on paired P4 hard cut
		// to re-lock post-cut peaks (39, 43), and increments scenePairMissing when the P4 pair is absent.
		BEGIN_TEST_METHOD_ATTRIBUTE(MissingP16SummaryPreservesPhaseOnSteadyP4ResetsOnCutAndCountsMissingPair)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MissingP16SummaryPreservesPhaseOnSteadyP4ResetsOnCutAndCountsMissingPair)
		{
			auto publishMissing = [](const void* host, uint64_t seq) {
				SummaryEntry e;
				e.seq = seq;
				e.epoch = 0;
				e.missing = true;
				e.sourceBits = 10;
				SummaryRegistry::Instance().Publish(host, e);
			};

			// 1. Steady P4 across missing seq = 35: seq = 38 remains Peak and CadenceLock advances via OnMissingUniqueFrame() without OnHardCut().
			{
				const int hostSteady = 0;
				Rig rig(&hostSteady, VpSkeleton::kQualityPattern);
				rig.SceneP4(9, 44, true);
				auto publishSteady = [&](uint64_t seq) {
					if (seq == 35)
						publishMissing(&hostSteady, 35);
					else
						rig.PublishSaw(seq, 10, 4);
				};
				// Stream into SummaryRegistry (bounded by CapacityPerHost) as the producer advances with lead = 2.
				uint64_t publishedThrough = 9;
				std::map<uint64_t, Record> recs;
				for (uint64_t s = 10; s <= 41; ++s)
				{
					while (publishedThrough < s + 2)
						publishSteady(++publishedThrough);
					Record r;
					Assert::IsTrue(rig.Run(s, s == 10, r) == VpSkeleton::ChunkResult::Done);
					recs[s] = r;
				}
				Assert::AreEqual(uint64_t(1), rig.producer.Counters().codingEvidenceLate.load(),
					L"only seq=35 is missing once streamed within SummaryRegistry::CapacityPerHost()");
				Assert::AreEqual(uint64_t(0), rig.producer.Counters().scenePairMissing.load(),
					L"steady P4 pair present at missing seq=35");
				Assert::AreEqual(uint8_t(FrameRole::Unknown), recs[35].role);
				Assert::AreEqual(uint8_t(FrameRole::Peak), recs[38].role,
					L"steady P4 across missing seq=35 preserves post-gap Peak at seq=38");
				Assert::AreEqual(uint64_t(0), rig.producer.Detector().CadenceLock().CutResetCount(),
					L"steady P4 across missing seq=35 does not trigger OnHardCut()");
				Assert::AreEqual(uint64_t(1), rig.producer.Detector().CadenceLock().UniqueFrameIndex(),
					L"steady P4 across missing seq=35 advances cadence unique index via OnMissingUniqueFrame()");
			}

			// 2. Paired P4 hard cut across 34 -> 35 while seq = 35 P16 is missing: OnHardCut resets phase to post-cut peaks 39, 43.
			{
				const int hostCut = 0;
				Rig rig(&hostCut, VpSkeleton::kQualityPattern);
				rig.SceneP4(9, 34, true);
				rig.SceneP4(35, 48, false);
				auto publishCut = [&](uint64_t seq) {
					if (seq == 35)
						publishMissing(&hostCut, 35);
					else if (seq < 35)
						rig.PublishSaw(seq, 10, 4);
					else
						rig.PublishSaw(seq, 35, 4);
				};
				uint64_t publishedThrough = 9;
				std::map<uint64_t, Record> recs;
				for (uint64_t s = 10; s <= 45; ++s)
				{
					while (publishedThrough < s + 2)
						publishCut(++publishedThrough);
					Record r;
					Assert::IsTrue(rig.Run(s, s == 10, r) == VpSkeleton::ChunkResult::Done);
					recs[s] = r;
				}
				Assert::AreEqual(uint64_t(1), rig.producer.Counters().codingEvidenceLate.load(),
					L"only seq=35 is missing in cut scenario");
				Assert::IsTrue(rig.producer.Detector().CadenceLock().CutResetCount() >= 1u,
					L"paired P4 hard cut during missing seq=35 triggers OnHardCut()");
				Assert::AreEqual(uint8_t(FrameRole::Unknown), recs[35].role);
				Assert::AreEqual(uint8_t(FrameRole::Peak), recs[39].role, L"post-cut phase peak at seq=39");
				Assert::AreEqual(uint8_t(FrameRole::Peak), recs[43].role, L"post-cut phase peak at seq=43");
			}

			// 3. Missing P4 pair during missing seq = 35 increments scenePairMissing.
			{
				const int hostNoP4 = 0;
				Rig rig(&hostNoP4, VpSkeleton::kQualityPattern);
				rig.SceneP4(9, 40, true);
				rig.p4.erase(35);
				auto publishNoP4 = [&](uint64_t seq) {
					if (seq == 35)
						publishMissing(&hostNoP4, 35);
					else
						rig.PublishSaw(seq, 10, 4);
				};
				uint64_t publishedThrough = 9;
				for (uint64_t s = 10; s <= 36; ++s)
				{
					while (publishedThrough < s + 2)
						publishNoP4(++publishedThrough);
					Record r;
					Assert::IsTrue(rig.Run(s, s == 10, r) == VpSkeleton::ChunkResult::Done);
				}
				Assert::AreEqual(uint64_t(2), rig.producer.Counters().scenePairMissing.load(),
					L"absent P4 at seq=35 causes both pairs (34,35) and (35,36) to increment scenePairMissing");
			}
		}
	};
}
