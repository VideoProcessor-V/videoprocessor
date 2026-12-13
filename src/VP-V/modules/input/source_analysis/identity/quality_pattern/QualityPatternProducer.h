// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// The lane CPU producer of the frame-role product: ILaneProducer for P15 (kQualityPattern, lead 2) and P15c (kQualityPatternCausal,
// lead 0). ONE instance per product per lane bundle (the bundle owns it); each owns one QualityPattern::FrameRoleDetector, the ONE copy
// of the detector (FrameRoleDetector.h). Picture-only: the evidence is the shared P16 per-frame summary and P4's cut / fade verdict.
//
// EVIDENCE of frame f (no private pixel measure, no private cut test):
//   - P16: CodingEvidence::SummaryRegistry entry of f (ReduceGpuBlocks of the fused P16 grids, read back by the render thread).
//       qualityScore      = clamp01(1 / max(blockiness, 1)): 1 = no coding grid stands out. FrameRoleEvidence::FromCodingGrid took its score
//                           from the mean step (1 / (1 + step / DepthScale)); the frame summary carries the dimensionless contrast the same
//                           steps produce (blockiness = (edge + floor) / (inner + floor)), so its excess over 1 plays the step's role.
//       stepMean/P90/Max = blockiness - 1 (>= 0), all three equal: the frame summary has no per-block distribution, so p90 and max repeat
//                           the mean (documented, not a measured spread).
//       periodX/periodY   = dominantPeriod (the coding grid's period in pixels, 0 = none), both axes the same: the summary has one period.
//       exactCopyFracPrev1/2 = 1.0 when frameHash32 equals that of frame N-1 / N-2 (GpuFrameSummary::ExactCopyOf), else 0.0: the hash is a
//                           whole-frame test, so the cell fractions are 1.0 or 0.0, against kFullFrameCopyFrac in the detector.
//       sourceBits        = the summary's.
//   - P4: cut / fade / flash of frame f from the two P4 records (f - 1, f) through the shared U7 judge (CutFadeJudge::ClassifyEvents),
//         the records the lane pinned as declared inputs (lag 0 / 1, lead 1 / 2). No pair = no flags, counted (scenePairMissing).
//
// P15 at lead L: the job of frame `seq` pushes the evidence of seq + L (the newest lead) and the detector emits frame `seq`; at a chain
// start (job.chainReduced, no predecessor pushed, a gap) the first evidence carries the resync flag (detector OnResync, a cold start)
// and frames seq .. seq + L are primed. Every record the detector emits (also the ones flushed before a cut) is remembered by seq, so
// the job of frame `seq` always finds its own. Deterministic: the detector is only touched in the one RunChunk call that completes the
// job; waiting for a summary (More) changes nothing, so the finished result never depends on how the work was chunked.
//
// Late evidence is VISIBLE: a summary the readback marked missing, or that is absent while the registry's newest seq is a ring depth
// ahead (SummaryRegistry::CapacityPerHost, the readback's own depth), becomes an Unknown record without kValidRole (the detector's
// non-finite closure, FrameRoleDetector::PushMissingEvidence) and is counted: "frame pattern: coding evidence late N".
// C++14, no GPU or Windows headers.

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/LaneInterfaces.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/FrameRoleDetector.h>
#include <VP-V/modules/input/source_analysis/identity/shared/BitDepthForensics.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace QualityPattern
{
	// Atomic: the lane thread counts, the status reader (any thread, SkeletonModule::QualityPatternStatusOf) reads.
	struct ProducerCounters
	{
		std::atomic<uint64_t> jobs{ 0 };                  // jobs completed (records written)
		std::atomic<uint64_t> chainStarts{ 0 };           // jobs that started a chain (chainReduced, first job, gap): the detector got a resync
		std::atomic<uint64_t> evidencePushed{ 0 };        // frames whose evidence was pushed to the detector
		std::atomic<uint64_t> codingEvidenceLate{ 0 };    // frames whose summary was missing or late: pushed as missing, shown "coding evidence late"
		std::atomic<uint64_t> noSummarySource{ 0 };       // Begin refused: no P16 summary readback is running for the host (shown)
		std::atomic<uint64_t> scenePairMissing{ 0 };      // frames whose P4 pair was not available (cut / fade unknown, taken as none)
		std::atomic<uint64_t> recordAbsent{ 0 };          // the detector had no record for the job's own frame: an Unknown record was written
		std::atomic<uint64_t> waitedChunks{ 0 };          // RunChunk calls that waited for a summary (More)
		// P15 jobs whose graph lead was above FrameRoleDetector::kMaxLeadFrames (clamped; informational, not a reduction below need)
		std::atomic<uint64_t> leadClamped{ 0 };
		std::atomic<uint64_t> leadShort{ 0 };             // P15 jobs run with a lead below kMaxLeadFrames (short queue): roles are provisional
		std::atomic<uint64_t> detectorLeadReduced{ 0 };   // the detector's DetectorCounters::leadReduced, mirrored for the status reader
		std::atomic<uint32_t> lastLeadUsed{ 0 };          // the lead of the newest P15 job (the lead the records were made with)
		std::atomic<uint32_t> windowJobs{ 0 };            // the P15 node's history frames (Node::history) at the newest job: the report window
		std::atomic<uint64_t> lastReductionJob{ 0 };      // value of `jobs` when any of the three above last grew
		std::atomic<uint64_t> takeoverForcedLate{ 0 };    // absent summaries treated as late because the render thread took the job over (diagnosis)
	};

	class QualityPatternProducer : public VpSkeleton::ILaneProducer
	{
	public:
		// `host` = the renderer key the readback publishes under; `product` = kQualityPattern (lead = the node's effective lead, up to 2)
		// or kQualityPatternCausal (lead 0).
		QualityPatternProducer(const void* host, VpSkeleton::ProductId product);

		VpSkeleton::ProductId Product() const override { return product_; }
		bool Begin(const VpSkeleton::LaneJobContext& job) override;
		VpSkeleton::ChunkResult RunChunk(const VpSkeleton::LaneJobContext& job, uint32_t budgetUs) override;

		const ProducerCounters& Counters() const { return counters_; }
		const FrameRoleDetector& Detector() const { return detector_; }
		// The visible status text: "" when nothing is degraded, else the lines "frame pattern: coding evidence late N" and the others.
		std::string StatusLine() const;
		// FP3-FBCOV: the visible lead reduction (never log-only): Engaged "frame_pattern_lead_reduced" while a reduction below need happened
		// within the last `windowJobs` jobs (detector leadReduced or a short-lead job), Released otherwise. A graph lead above the detector
		// maximum (leadClamped) is counted but is not a reduction below need. The window is the P15 node's own history depth in frames
		// (Node::history = QualityPatternHistoryFrames: kQualityPatternHistorySeconds at the measured source rate), as the last job saw it.
		std::vector<FallbackCatalog::Decision> Fallbacks() const;

		// The evidence of one frame from its P16 summary (pure; the test seam of the reduction documented above).
		// `prev1Hash` / `prev2Hash` = frameHash32 of frame N-1 / N-2 (0 = not known).
		static FrameRoleEvidence BuildEvidence(uint64_t seq, const VpUnit::CodingEvidence::GpuFrameSummary& summary, int sourceBits,
			uint32_t prev1Hash, uint32_t prev2Hash);

	private:
		struct HashMemo
		{
			uint64_t seq = 0;
			uint32_t hash = 0;   // 0 = unknown
		};

		void Remember(const FrameRoleDecision& dec);
		bool FindRecord(uint64_t seq, Record& out) const;

		const void* host_ = nullptr;
		VpSkeleton::ProductId product_ = VpSkeleton::kNoProduct;
		FrameRoleDetector detector_;
		bool havePushed_ = false;
		uint64_t pushedThrough_ = 0;
		HashMemo h1_, h2_;                  // frameHash32 of the last two pushed frames (h1_ = the newest)
		std::deque<Record> records_;        // bounded by kRecordsKept, ascending emission order
		ProducerCounters counters_;
		uint64_t reductionSeen_ = 0;        // lane thread: sum of the reduction counters (detector + short lead) at the last job
		int lastKnownContainerBits_ = 0;
		SourceIdentity::Forensics::BitDepthSprtAccumulator bitDepthSprt_;
		std::deque<std::pair<uint64_t, SourceIdentity::Forensics::BitDepthSprtAccumulator::StateView>> forensicBySeq_;
	};

	// Builds the producer of `product` for the lane bundle of `host`; nullptr for any product that is not P15 / P15c.
	using ProducerFactory = std::function<std::unique_ptr<VpSkeleton::ILaneProducer>(const void* host, VpSkeleton::ProductId product)>;
	ProducerFactory DefaultProducerFactory();
}
