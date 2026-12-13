// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// See QualityPatternProducer.h.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternProducer.h>

#include <VP-V/core/Ramp.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace QualityPattern
{
	namespace
	{
		// Records remembered by seq: the detector's whole window plus the frames it can flush at once (a cut flushes every pending frame).
		constexpr size_t kRecordsKept = FrameRoleDetector::kMaxWindowFrames + FrameRoleDetector::kMaxLeadFrames + 1u;

		// The declared input of `node` for (product, lag, lead) as the graph clamped it; -1 when the node has none.
		int InputIndex(const VpSkeleton::Node& node, VpSkeleton::ProductId product, uint8_t lag, uint8_t lead)
		{
			for (size_t k = 0; k < size_t(node.inputCount) && k < node.inputs.size(); ++k)
				if (node.inputs[k].product == product && node.inputs[k].lag == lag && node.inputs[k].lead == lead)
					return int(k);
			return -1;
		}

		// P4 record of the frame at `offset` from the job's own (-1 = lag 1, 0 = lag 0, k > 0 = lead k); false when the lane has none.
		bool P4RecordAt(const VpSkeleton::LaneJobContext& job, int offset, VpUnit::SourceStats::Record& out)
		{
			const int idx = offset < 0 ? InputIndex(*job.node, VpSkeleton::kP4SourceStats, 1, 0)
			                           : InputIndex(*job.node, VpSkeleton::kP4SourceStats, 0, uint8_t(offset));
			if (idx < 0 || size_t(idx) >= job.inputData.size() || job.inputData[size_t(idx)] == nullptr)
				return false;
			return VpUnit::SourceStats::ReadRecord(job.inputData[size_t(idx)], VpUnit::SourceStats::kRecordBytes, &out);
		}

		// A frame is late when its summary is absent and the registry's newest seq is a readback ring depth ahead of it: the readback
		// slots of that frame were reused, so it can never arrive. (The ring depth is SummaryReadback::WaitFrames == the registry capacity.)
		bool IsLate(const void* host, uint64_t seq)
		{
			uint64_t newest = 0;
			if (!VpUnit::CodingEvidence::SummaryRegistry::Instance().NewestSeq(host, &newest))
				return false;
			return newest >= seq + VpUnit::CodingEvidence::SummaryRegistry::CapacityPerHost();
		}
	}

	QualityPatternProducer::QualityPatternProducer(const void* host, VpSkeleton::ProductId product)
		: host_(host)
		, product_(product)
		, detector_(product == VpSkeleton::kQualityPattern ? FrameRoleDetector::kMaxLeadFrames : uint8_t(0))
	{
	}

	FrameRoleEvidence QualityPatternProducer::BuildEvidence(uint64_t seq, const VpUnit::CodingEvidence::GpuFrameSummary& summary, int sourceBits,
		uint32_t prev1Hash, uint32_t prev2Hash)
	{
		using VpUnit::CodingEvidence::GpuFrameSummary;
		FrameRoleEvidence ev;
		ev.seq = seq;
		ev.qualityScore = RampMath::Clamp01(1.0 / (std::max)(VpUnit::CodingEvidence::BlockinessOrNeutral(summary), 1.0));
		const double excess = (std::max)(VpUnit::CodingEvidence::BlockinessOrNeutral(summary) - 1.0, 0.0);
		ev.stepMean = excess;
		ev.stepP90 = excess;
		ev.stepMax = excess;
		const double period = std::isfinite(summary.dominantPeriod) && summary.dominantPeriod > 0.0 ? summary.dominantPeriod : 0.0;
		ev.periodX = static_cast<uint16_t>((std::min)(period, 65535.0));
		ev.periodY = ev.periodX;
		ev.exactCopyFracPrev1 = GpuFrameSummary::ExactCopyOf(summary.frameHash32, prev1Hash) ? 1.0 : 0.0;
		ev.exactCopyFracPrev2 = GpuFrameSummary::ExactCopyOf(summary.frameHash32, prev2Hash) ? 1.0 : 0.0;
		ev.sourceBits = sourceBits;
		return ev;
	}

	bool QualityPatternProducer::Begin(const VpSkeleton::LaneJobContext& job)
	{
		if (job.node == nullptr || job.node->id != product_ || job.out == nullptr || job.outBytes < sizeof(Record))
			return false;
		// A reader with no summary source cannot make evidence: refused visibly (the runner counts the failed Begin) rather than waiting forever.
		if (!VpUnit::CodingEvidence::SummaryRegistry::Instance().Active(host_))
		{
			++counters_.noSummarySource;
			return false;
		}
		return true;
	}

	void QualityPatternProducer::Remember(const FrameRoleDecision& dec)
	{
		if (!dec.produced)
			return;
		for (Record& r : records_)
			if (r.seq == dec.record.seq)
			{
				r = dec.record;
				return;
			}
		records_.push_back(dec.record);
		while (records_.size() > kRecordsKept)
			records_.pop_front();
	}

	bool QualityPatternProducer::FindRecord(uint64_t seq, Record& out) const
	{
		for (auto it = records_.rbegin(); it != records_.rend(); ++it)
			if (it->seq == seq)
			{
				out = *it;
				return true;
			}
		return false;
	}

	VpSkeleton::ChunkResult QualityPatternProducer::RunChunk(const VpSkeleton::LaneJobContext& job, uint32_t budgetUs)
	{
		using VpUnit::CodingEvidence::SummaryEntry;
		using VpUnit::CodingEvidence::SummaryRegistry;
		if (job.node == nullptr || job.out == nullptr || job.outBytes < sizeof(Record))
			return VpSkeleton::ChunkResult::Failed;
		const uint64_t seq = job.seq;
		// VPV-FALLBACK frame_pattern_lead_reduced: a graph lead above kMaxLeadFrames is clamped here; that is NOT a reduction below need (counted in
		// leadClamped only). A lead below kMaxLeadFrames is the reduction: counted in leadShort and engaged through Fallbacks().
		const uint8_t lead = product_ == VpSkeleton::kQualityPattern ? (std::min)(job.node->lead, FrameRoleDetector::kMaxLeadFrames) : uint8_t(0);

		// Where the evidence starts: the next frame after the last pushed one when the chain is continuous, else a chain start at `seq`.
		const bool continuous = havePushed_ && pushedThrough_ + 1u == seq + lead;
		const bool alreadyPushed = havePushed_ && pushedThrough_ >= seq + lead;
		const bool resyncFirst = !alreadyPushed && (job.chainReduced || !continuous);
		const uint64_t first = alreadyPushed ? seq + lead + 1u : (continuous ? seq + lead : seq);

		// Read every summary this job needs BEFORE touching the detector: a wait (More) must change nothing.
		struct Frame
		{
			uint64_t seq = 0;
			SummaryEntry entry;
			bool present = false;   // entry holds a real summary
		};
		std::vector<Frame> frames;
		for (uint64_t f = first; f <= seq + lead; ++f)
		{
			Frame fr;
			fr.seq = f;
			const bool found = SummaryRegistry::Instance().FindSeq(host_, f, &fr.entry);
			if (found && !fr.entry.missing)
				fr.present = true;
			else if (!found && !IsLate(host_, f))
			{
				// If the summary source was deactivated/cleared mid-job, close remaining frames cleanly via
				// the missing/abstain path instead of returning More and busy-spinning at 100% CPU.
				if (!SummaryRegistry::Instance().Active(host_))
				{
					++counters_.noSummarySource;
				}
				// Render-thread takeover cannot wait: summaries are published on that very thread, so an absent one is treated as late.
				else if (budgetUs != VpSkeleton::kTakeoverBudgetUs)
				{
					++counters_.waitedChunks;
					return VpSkeleton::ChunkResult::More;
				}
				else
				{
					++counters_.takeoverForcedLate;
				}
			}
			frames.push_back(fr);
		}

		if (lead != detector_.LeadFrames())
		{
			std::vector<FrameRoleDecision> flushed;
			detector_.SetLeadFrames(lead, &flushed);
			for (const FrameRoleDecision& d : flushed)
				Remember(d);
		}
		if (resyncFirst)
		{
			++counters_.chainStarts;
			h1_ = HashMemo();
			h2_ = HashMemo();
			lastKnownContainerBits_ = 0;
			bitDepthSprt_.Reset();
			forensicBySeq_.clear();
		}
		for (size_t i = 0; i < frames.size(); ++i)
		{
			const Frame& fr = frames[i];
			const int offset = int(fr.seq - seq);
			FrameRoleDecision dec;
			if (fr.present)
			{
				const uint32_t p1 = (h1_.hash != 0u && h1_.seq + 1u == fr.seq) ? h1_.hash : 0u;
				const uint32_t p2 = (h2_.hash != 0u && h2_.seq + 2u == fr.seq) ? h2_.hash : 0u;
				FrameRoleEvidence ev = BuildEvidence(fr.seq, fr.entry.summary, fr.entry.sourceBits, p1, p2);
				VpUnit::SourceStats::Record cur, prev;
				if (P4RecordAt(job, offset, cur) && P4RecordAt(job, offset - 1, prev))
				{
					const VpUnit::CutFadeJudge::EventSignals e = VpUnit::CutFadeJudge::ClassifyEvents(prev, cur, false, false);
					ev.isCut = e.cut;
					ev.isFade = e.fade;
					ev.isFlash = e.flash;
				}
				else
					++counters_.scenePairMissing;
				ev.isResyncOrDiscontinuity = resyncFirst && i == 0;
				SourceIdentity::Forensics::BitDepthSprtAccumulator::FrameUpdateInput fin;
				if (fr.entry.sourceBits >= 8 && fr.entry.sourceBits <= 12)
					lastKnownContainerBits_ = fr.entry.sourceBits;
				fin.containerBits = (fr.entry.sourceBits >= 8 && fr.entry.sourceBits <= 12) ? fr.entry.sourceBits : 10;
				fin.u7Cut = ev.isCut;
				fin.u7FadeOrFlash = ev.isFade || ev.isFlash;
				fin.fullDiscontinuity = ev.isResyncOrDiscontinuity;
				fin.dtSeconds = 1.0 / 24.0;
				fin.histL1DiffFromAnchor = ev.isCut ? 1.0 : 0.25;
				if (fr.entry.summary.hasForensics)
				{
					fin.primaryComb = SourceIdentity::Forensics::EvaluateCombBank(fr.entry.summary.hist10, 1024, 1);
					SourceIdentity::Forensics::SmoothLatticeInput lat;
					for (size_t b = 0; b < 8u; ++b)
						lat.d1Counts[b] = fr.entry.summary.smoothD1Counts[b];
					for (size_t q = 0; q < 4u; ++q)
						for (size_t r = 0; r < 4u; ++r)
							lat.msbLsbTable[q][r] = fr.entry.summary.msbLsbTable[q][r];
					fin.lattice = SourceIdentity::Forensics::EvaluateSmoothStepLattice(lat, fin.primaryComb.effectiveRungs);
				}
				const auto sv = bitDepthSprt_.Step(fin);
				forensicBySeq_.push_back(std::make_pair(fr.seq, sv));
				while (forensicBySeq_.size() > kRecordsKept)
					forensicBySeq_.pop_front();
				dec = detector_.PushAndClassify(ev);
				h2_ = h1_;
				h1_.seq = fr.seq;
				h1_.hash = fr.entry.summary.frameHash32;
			}
			else
			{
				++counters_.codingEvidenceLate;
				bool isCut = false;
				bool isFade = false;
				bool isFlash = false;
				VpUnit::SourceStats::Record cur, prev;
				if (P4RecordAt(job, offset, cur) && P4RecordAt(job, offset - 1, prev))
				{
					const VpUnit::CutFadeJudge::EventSignals e = VpUnit::CutFadeJudge::ClassifyEvents(prev, cur, false, false);
					isCut = e.cut;
					isFade = e.fade;
					isFlash = e.flash;
				}
				else
					++counters_.scenePairMissing;
				const bool isResync = resyncFirst && i == 0;
				const int entryBits = (fr.entry.sourceBits >= 8 && fr.entry.sourceBits <= 12) ? fr.entry.sourceBits : 0;
				if (entryBits >= 8)
					lastKnownContainerBits_ = entryBits;
				const int effBits = entryBits >= 8 ? entryBits : lastKnownContainerBits_;
				if (effBits >= 8)
				{
					SourceIdentity::Forensics::BitDepthSprtAccumulator::FrameUpdateInput fin;
					fin.containerBits = effBits;
					fin.u7Cut = isCut;
					fin.u7FadeOrFlash = isFade || isFlash;
					fin.fullDiscontinuity = isResync;
					fin.dtSeconds = 1.0 / 24.0;
					fin.histL1DiffFromAnchor = isCut ? 1.0 : 0.25;
					const auto sv = bitDepthSprt_.Step(fin);
					forensicBySeq_.push_back(std::make_pair(fr.seq, sv));
					while (forensicBySeq_.size() > kRecordsKept)
						forensicBySeq_.pop_front();
				}
				// RA1-I2: pass 0 (unknown bit depth) rather than an invented bit depth; PushMissingEvidence closes via the non-finite path.
				dec = detector_.PushMissingEvidence(fr.seq, fr.entry.sourceBits > 0 ? fr.entry.sourceBits : 0,
					isCut, isFade, isFlash, isResync);
				h2_ = h1_;
				h1_.seq = fr.seq;
				h1_.hash = 0u;
			}
			++counters_.evidencePushed;
			for (const FrameRoleDecision& d : dec.flushedBeforeCut)
				Remember(d);
			Remember(dec);
		}
		if (!frames.empty())
		{
			havePushed_ = true;
			pushedThrough_ = seq + lead;
		}

		Record rec;
		if (!FindRecord(seq, rec))
		{
			++counters_.recordAbsent;
			std::memset(&rec, 0, sizeof(rec));
			rec.unit = kUnitVersion;
			rec.seq = seq;
			rec.role = static_cast<uint8_t>(FrameRole::Unknown);
			rec.leadUsed = lead;
			rec.causal = lead == 0 ? 1u : 0u;
			rec.validityBits = kProvisional;
		}
		for (auto it = forensicBySeq_.rbegin(); it != forensicBySeq_.rend(); ++it)
		{
			if (it->first == seq)
			{
				if (it->second.origin != SourceIdentity::Forensics::BitDepthOrigin::Unknown)
					rec.SetBitDepthForensics(static_cast<float>(it->second.quantStepCodes), static_cast<uint8_t>(it->second.origin));
				break;
			}
		}
		std::memcpy(job.out, &rec, sizeof(rec));
		const uint64_t jobsNow = counters_.jobs.fetch_add(1, std::memory_order_acq_rel) + 1u;
		if (product_ == VpSkeleton::kQualityPattern)
		{
			if (job.node->lead > FrameRoleDetector::kMaxLeadFrames)
				++counters_.leadClamped;
			if (lead < FrameRoleDetector::kMaxLeadFrames)
				++counters_.leadShort;
			counters_.lastLeadUsed.store(lead, std::memory_order_relaxed);
			counters_.windowJobs.store(job.node->history, std::memory_order_release);
			counters_.detectorLeadReduced.store(detector_.Counters().leadReduced, std::memory_order_relaxed);
			const uint64_t total = counters_.leadShort.load() + detector_.Counters().leadReduced;
			if (total > reductionSeen_)
			{
				reductionSeen_ = total;
				counters_.lastReductionJob.store(jobsNow, std::memory_order_release);
			}
		}
		return VpSkeleton::ChunkResult::Done;
	}

	std::string QualityPatternProducer::StatusLine() const
	{
		std::string s;
		if (counters_.codingEvidenceLate > 0)
			s += "frame pattern: coding evidence late " + std::to_string(counters_.codingEvidenceLate);
		if (counters_.scenePairMissing > 0)
		{
			if (!s.empty())
				s += "; ";
			s += "frame pattern: scene facts missing " + std::to_string(counters_.scenePairMissing);
		}
		if (counters_.noSummarySource > 0)
		{
			if (!s.empty())
				s += "; ";
			s += "frame pattern: no coding evidence source " + std::to_string(counters_.noSummarySource);
		}
		return s;
	}

	std::vector<FallbackCatalog::Decision> QualityPatternProducer::Fallbacks() const
	{
		std::vector<FallbackCatalog::Decision> out;
		if (product_ != VpSkeleton::kQualityPattern)
			return out;
		const uint64_t reduced = counters_.detectorLeadReduced.load(std::memory_order_relaxed) + counters_.leadShort.load(std::memory_order_relaxed);
		const uint64_t lastReduction = counters_.lastReductionJob.load(std::memory_order_acquire);
		const uint64_t jobs = counters_.jobs.load(std::memory_order_acquire);
		const uint64_t window = counters_.windowJobs.load(std::memory_order_acquire);
		const uint64_t sinceReduction = jobs >= lastReduction ? (jobs - lastReduction) : 0u;
		const bool recent = reduced > 0 && sinceReduction < window;
		const int wanted = static_cast<int>(FrameRoleDetector::kMaxLeadFrames);
		const int used = static_cast<int>(counters_.lastLeadUsed.load(std::memory_order_relaxed));
		out.push_back(FallbackCatalog::FramePatternLeadReduced(recent ? reduced : 0u, used, wanted));
		return out;
	}

	ProducerFactory DefaultProducerFactory()
	{
		return [](const void* host, VpSkeleton::ProductId product) -> std::unique_ptr<VpSkeleton::ILaneProducer> {
			if (product != VpSkeleton::kQualityPattern && product != VpSkeleton::kQualityPatternCausal)
				return nullptr;
			return std::unique_ptr<VpSkeleton::ILaneProducer>(new QualityPatternProducer(host, product));
		};
	}
}
