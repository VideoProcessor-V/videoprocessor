// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Out-of-line implementations for FrameRoleDetector.h (moved unchanged in behaviour from TdV2FrameRole.cpp; see the header).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/FrameRoleDetector.h>

#include <VP-V/core/Ramp.h>
#include <VP-V/core/RobustStats.h>
#include <VP-V/modules/input/source_analysis/AnalysisAxis10.h>

#include <limits>

namespace QualityPattern
{
	// C++14 out-of-line definitions for ODR-used static constexpr class members.
	constexpr int ForensicGopCadenceLock::kNumCandidatePeriods;
	constexpr int ForensicGopCadenceLock::kCandidatePeriods[ForensicGopCadenceLock::kNumCandidatePeriods];
	constexpr size_t ForensicGopCadenceLock::kMaxHistorySamples;
	constexpr double ForensicGopCadenceLock::kMinLockSeparationZ;
	constexpr size_t FrameRoleDetector::kMaxWindowFrames;
	constexpr uint8_t FrameRoleDetector::kMaxLeadFrames;

	namespace
	{
		// Maximum integer code at `bits` (1023 at 10-bit, 4095 at 12-bit); 0 for an invalid depth. The code maximum is the
		// analysis-domain owner's (2^bits - 1 for 1..16 bits, the P13 lane range); 17..24 bits now fail closed.
		double PeakCodeForBits(int bits)
		{
			if (bits <= 0 || bits > 16)
				return 0.0;
			return static_cast<double>(Vpv::AnalysisDomain::CodeMaximum(bits));
		}
	}

	double NormalizeInnovationCue(double innovationRatio, double windowMedian)
	{
		if (!std::isfinite(innovationRatio) || innovationRatio <= 0.0)
			return 0.0;
		if (std::isfinite(windowMedian) && windowMedian > kRoleNumFloor)
			return RampMath::Clamp01(0.5 + 0.5 * std::tanh((innovationRatio / windowMedian) - 1.0));
		return RampMath::Clamp01(std::tanh(innovationRatio / kBlockingRatioSigma));
	}

	void ForensicGopCadenceLock::ResetAll()
	{
		samples_.clear();
		uniqueFrameIndex_ = 0;
		lockedPeriod_ = 0;
		lockedPhase_ = -1;
		secondaryPhase_ = -1;
		lockSeparationZ_ = 0.0;
		postCutIFramePending_ = false;
		fadeSuspended_ = false;
		cutResetCount_ = 0;
		fadeSuspendCount_ = 0;
		flashSkipCount_ = 0;
		resyncResetCount_ = 0;
		pulldownRepeatSkipCount_ = 0;
	}

	void ForensicGopCadenceLock::OnHardCut()
	{
		samples_.clear();
		uniqueFrameIndex_ = 0;
		lockedPeriod_ = 0;
		lockedPhase_ = -1;
		secondaryPhase_ = -1;
		lockSeparationZ_ = 0.0;
		postCutIFramePending_ = true;
		fadeSuspended_ = false;
		++cutResetCount_;
	}

	void ForensicGopCadenceLock::OnResync()
	{
		samples_.clear();
		uniqueFrameIndex_ = 0;
		lockedPeriod_ = 0;
		lockedPhase_ = -1;
		secondaryPhase_ = -1;
		lockSeparationZ_ = 0.0;
		postCutIFramePending_ = false;
		fadeSuspended_ = false;
		++resyncResetCount_;
	}

	void ForensicGopCadenceLock::OnFade()
	{
		fadeSuspended_ = true;
		++fadeSuspendCount_;
	}

	void ForensicGopCadenceLock::OnFlash()
	{
		++uniqueFrameIndex_;
		++flashSkipCount_;
	}

	void ForensicGopCadenceLock::OnPulldownRepeat()
	{
		++pulldownRepeatSkipCount_;
	}

	void ForensicGopCadenceLock::OnMissingUniqueFrame()
	{
		++uniqueFrameIndex_;
		postCutIFramePending_ = false;
	}

	uint64_t ForensicGopCadenceLock::PushUniqueFrame(double score, int sourceBits, bool& outWasPostCutSeed, double alignedSharpness)
	{
		fadeSuspended_ = false;
		const uint64_t assignedIdx = uniqueFrameIndex_;
		++uniqueFrameIndex_;
		outWasPostCutSeed = postCutIFramePending_ && (assignedIdx == 0);
		postCutIFramePending_ = false;

		if (std::isfinite(score))
		{
			const bool hasAligned = std::isfinite(alignedSharpness) && alignedSharpness >= 0.0;
			samples_.push_back(CadenceSample{
				assignedIdx,
				RampMath::Clamp01(score),
				hasAligned ? RampMath::Clamp01(alignedSharpness) : 0.0,
				hasAligned
			});
			if (samples_.size() > kMaxHistorySamples)
				samples_.pop_front();
			RecomputeLock(sourceBits);
		}
		return assignedIdx;
	}

	bool ForensicGopCadenceLock::IsSecondaryPeakPhase(uint64_t uniqueIdx) const
	{
		if (!IsLocked() || secondaryPhase_ < 0)
			return false;
		return static_cast<int>(uniqueIdx % static_cast<uint64_t>(lockedPeriod_)) == secondaryPhase_;
	}

	bool ForensicGopCadenceLock::IsPeakPhase(uint64_t uniqueIdx) const
	{
		if (!IsLocked())
			return false;
		const int ph = static_cast<int>(uniqueIdx % static_cast<uint64_t>(lockedPeriod_));
		return ph == lockedPhase_ || (secondaryPhase_ >= 0 && ph == secondaryPhase_);
	}

	void ForensicGopCadenceLock::RecomputeLock(int /*sourceBits*/)
	{
		// H3 fix: Cadence scores are already bit-depth scale-invariant dimensionless values in [0, 1].
		// Use a bit-depth-independent unitless floor (half-LSB of a 10-bit normalized score = 1 / 2048)
		// so 10-bit and 12-bit produce identical separation z-scores and lock decisions!
		constexpr double kCadenceScoreFloor = 1.0 / 2048.0;
		const double quantFloor = kCadenceScoreFloor;

		int bestPeriod = 0;
		int bestPhase = -1;
		int bestSecondaryPhase = -1;
		double bestZ = 0.0;

		for (int pi = 0; pi < kNumCandidatePeriods; ++pi)
		{
			const int P = kCandidatePeriods[pi];
			if (samples_.size() < static_cast<size_t>(2 * P))
				continue;

			double sumPhase[16] = {};
			int cntPhase[16] = {};
			double sumAligned[16] = {};
			int cntAligned[16] = {};
			int totalAligned = 0;
			for (const auto& s : samples_)
			{
				const int ph = static_cast<int>(s.uniqueIdx % static_cast<uint64_t>(P));
				sumPhase[ph] += s.score;
				++cntPhase[ph];
				if (s.hasAligned)
				{
					sumAligned[ph] += s.alignedScore;
					++cntAligned[ph];
					++totalAligned;
				}
			}

			int populatedBins = 0;
			int peakPh = -1;
			double peakMean = -1.0;
			for (int ph = 0; ph < P; ++ph)
			{
				if (cntPhase[ph] > 0)
					++populatedBins;
				if (cntPhase[ph] >= 2)
				{
					const double m = sumPhase[ph] / static_cast<double>(cntPhase[ph]);
					if (m > peakMean)
					{
						peakMean = m;
						peakPh = ph;
					}
				}
			}
			if (peakPh < 0 || populatedBins < P - 1)
				continue;

			double otherSum = 0.0;
			int otherCnt = 0;
			double alignedOtherSum = 0.0;
			int alignedOtherCnt = 0;
			for (int ph = 0; ph < P; ++ph)
			{
				if (ph != peakPh)
				{
					otherSum += sumPhase[ph];
					otherCnt += cntPhase[ph];
					alignedOtherSum += sumAligned[ph];
					alignedOtherCnt += cntAligned[ph];
				}
			}
			if (otherCnt < 2)
				continue;
			const double otherMean = otherSum / static_cast<double>(otherCnt);
			if (peakMean <= otherMean + quantFloor)
				continue;

			// Pass 4 Fix 3 Precision Gate: When AlignedSharpness observations are present,
			// require AlignedSharpness agreement (peak phase strictly sharper than non-peak phases)
			// before locking onto (P, peakPh) so spurious motion rhythms never falsely lock!
			const bool enforceAlignedGate = (totalAligned >= 2 * P) && (cntAligned[peakPh] >= 2) && (alignedOtherCnt >= 2);
			if (enforceAlignedGate)
			{
				const double alignedPeakMean = sumAligned[peakPh] / static_cast<double>(cntAligned[peakPh]);
				const double alignedOtherMean = alignedOtherSum / static_cast<double>(alignedOtherCnt);
				if (alignedPeakMean <= alignedOtherMean + quantFloor)
					continue;
			}

			double ssPeak = 0.0;
			double ssOther = 0.0;
			for (const auto& s : samples_)
			{
				const int ph = static_cast<int>(s.uniqueIdx % static_cast<uint64_t>(P));
				if (ph == peakPh)
				{
					const double d = s.score - peakMean;
					ssPeak += d * d;
				}
				else
				{
					const double d = s.score - otherMean;
					ssOther += d * d;
				}
			}
			const double varPeak = (cntPhase[peakPh] > 1) ? (ssPeak / static_cast<double>(cntPhase[peakPh] - 1)) : 0.0;
			const double varOther = (otherCnt > 1) ? (ssOther / static_cast<double>(otherCnt - 1)) : 0.0;
			const double se = std::sqrt(varPeak / static_cast<double>(cntPhase[peakPh]) + varOther / static_cast<double>(otherCnt));
			double z = (peakMean - otherMean) / (std::max)(se, quantFloor);

			// Optional 2-tier peak support for asymmetric/nested long Mini-GOPs (P >= 6, e.g. 3+5 period-8 or 8+8 period-16):
			// detect a statistically separated secondary peak phase strictly above remaining valley phases (>= halfway
			// from valley mean to primary peak mean, so mild RefB elevation on standard P=4 pyramids is never promoted),
			// and evaluate primary separation against the true valley set (L1: prevents secondary peak from penalizing P=8).
			int secPh = -1;
			if (P >= 6 && (bestPeriod == 0 || (P % bestPeriod) != 0))
			{
				int candSec = -1;
				double candSecMean = -1.0;
				for (int ph = 0; ph < P; ++ph)
				{
					if (ph != peakPh && cntPhase[ph] >= 2)
					{
						const double m = sumPhase[ph] / static_cast<double>(cntPhase[ph]);
						if (m > candSecMean)
						{
							candSecMean = m;
							candSec = ph;
						}
					}
				}
				if (candSec >= 0)
				{
					double valSum = 0.0;
					int valCnt = 0;
					double alignedValSum = 0.0;
					int alignedValCnt = 0;
					for (int ph = 0; ph < P; ++ph)
					{
						if (ph != peakPh && ph != candSec)
						{
							valSum += sumPhase[ph];
							valCnt += cntPhase[ph];
							alignedValSum += sumAligned[ph];
							alignedValCnt += cntAligned[ph];
						}
					}
					if (valCnt >= 2)
					{
						const double valMean = valSum / static_cast<double>(valCnt);
						bool secAlignedOk = true;
						if (enforceAlignedGate && cntAligned[candSec] >= 2 && alignedValCnt >= 2)
						{
							const double aSec = sumAligned[candSec] / static_cast<double>(cntAligned[candSec]);
							const double aVal = alignedValSum / static_cast<double>(alignedValCnt);
							secAlignedOk = (aSec > aVal + quantFloor);
						}
						if (secAlignedOk && candSecMean > valMean + quantFloor &&
						    (candSecMean - valMean) >= 0.5 * (peakMean - valMean))
						{
							double ssSec = 0.0, ssVal = 0.0;
							for (const auto& s : samples_)
							{
								const int ph = static_cast<int>(s.uniqueIdx % static_cast<uint64_t>(P));
								if (ph == candSec)
								{
									const double d = s.score - candSecMean;
									ssSec += d * d;
								}
								else if (ph != peakPh)
								{
									const double d = s.score - valMean;
									ssVal += d * d;
								}
							}
							const double varSec = (cntPhase[candSec] > 1) ? (ssSec / static_cast<double>(cntPhase[candSec] - 1)) : 0.0;
							const double varVal = (valCnt > 1) ? (ssVal / static_cast<double>(valCnt - 1)) : 0.0;
							const double seSec = std::sqrt(varSec / static_cast<double>(cntPhase[candSec]) + varVal / static_cast<double>(valCnt));
							const double zSec = (candSecMean - valMean) / (std::max)(seSec, quantFloor);
							if (zSec >= kMinLockSeparationZ)
							{
								secPh = candSec;
								const double seVal = std::sqrt(varPeak / static_cast<double>(cntPhase[peakPh]) + varVal / static_cast<double>(valCnt));
								const double zVsVal = (peakMean - valMean) / (std::max)(seVal, quantFloor);
								if (zVsVal > z)
									z = zVsVal;
							}
						}
					}
				}
			}

			if (z >= kMinLockSeparationZ)
			{

				// Prefer smallest fundamental period unless a longer period beats it by > 1 sigma.
				if (bestPeriod == 0 || z > bestZ + 1.0)
				{
					bestPeriod = P;
					bestPhase = peakPh;
					bestSecondaryPhase = secPh;
					bestZ = z;
				}
			}
		}

		lockedPeriod_ = bestPeriod;
		lockedPhase_ = bestPhase;
		secondaryPhase_ = bestSecondaryPhase;
		lockSeparationZ_ = bestZ;
	}

	ForensicFrameSignals GpuForensicSummaryHook::ToSignals(const ForensicPeakV2Config& cfg, double innovationWindowMedian) const
	{
		ForensicFrameSignals sig;
		if (!valid)
			return sig;
		double scoreSum = 0.0;
		int cueCount = 0;
		if (cfg.enableSkipGrainFreeze && std::isfinite(skipGrainFreezeFrac) && skipGrainFreezeFrac >= 0.0)
		{
			sig.skipGrainFreezeFrac = RampMath::Clamp01(skipGrainFreezeFrac);
			sig.hasSkipGrainFreeze = true;
			scoreSum += 1.0 - sig.skipGrainFreezeFrac;
			++cueCount;
		}
		if (cfg.enableAcSparsity && std::isfinite(acSparsityPi0) && acSparsityPi0 >= 0.0)
		{
			sig.acSparsityPi0 = RampMath::Clamp01(acSparsityPi0);
			sig.hasAcSparsity = true;
			scoreSum += 1.0 - sig.acSparsityPi0;
			++cueCount;
		}
		if (cfg.enableInnovationBidir && std::isfinite(innovationResetRatio) && innovationResetRatio >= 0.0)
		{
			sig.innovationResetRatio = innovationResetRatio;
			sig.hasInnovation = true;
			scoreSum += NormalizeInnovationCue(innovationResetRatio, innovationWindowMedian);
			++cueCount;
		}
		if (cfg.enableInnovationBidir && std::isfinite(bidirAsymmetryRatio) && bidirAsymmetryRatio >= 0.0)
		{
			sig.bidirAsymmetryRatio = RampMath::Clamp01(bidirAsymmetryRatio);
			sig.hasBidirAsymmetry = true;
			scoreSum += sig.bidirAsymmetryRatio;
			++cueCount;
		}
		sig.activeCueCount = cueCount;
		if (cueCount > 0)
		{
			sig.compositePeakScore = RampMath::Clamp01(scoreSum / static_cast<double>(cueCount));
			sig.valid = std::isfinite(sig.compositePeakScore);
		}
		return sig;
	}

	void FrameRoleEvidence::ApplyForensicSignals(const ForensicFrameSignals& sig)
	{
		if (!sig.valid)
			return;
		forensicPeakScore = sig.compositePeakScore;
		hasForensicScore = true;
		forensicActiveCueCount = sig.activeCueCount;
		if (sig.hasInnovation && std::isfinite(sig.innovationResetRatio) && sig.innovationResetRatio >= 0.0)
			rawInnovationRatio = sig.innovationResetRatio;
	}

	void FrameRoleEvidence::ApplyGpuForensicSummary(const ForensicPeakV2Config& cfg, double innovationWindowMedian)
	{
		const ForensicFrameSignals sig = gpuForensicSummary.ToSignals(cfg, innovationWindowMedian);
		if (sig.valid)
			ApplyForensicSignals(sig);
	}

	const char* AbstainReasonToken(AbstainReason r)
	{
		switch (r)
		{
		case AbstainReason::None: return "none";
		case AbstainReason::CutReset: return "cut reset";
		case AbstainReason::FadeActive: return "fade active";
		case AbstainReason::InsufficientWindow: return "insufficient window";
		case AbstainReason::LowRhythmContrast: return "low rhythm contrast";
		case AbstainReason::NonFiniteEvidence: return "non-finite evidence";
		case AbstainReason::FlashAbstained: return "flash abstained";
		case AbstainReason::ResyncReset: return "resync reset";
		case AbstainReason::Count: break;
		}
		return "unknown";
	}

	void FrameRoleDetector::SetLeadFrames(uint8_t leadFrames, std::vector<FrameRoleDecision>* flushedOut)
	{
		leadFrames_ = leadFrames > kMaxLeadFrames ? kMaxLeadFrames : leadFrames;
		if (flushedOut != nullptr && window_.size() > static_cast<size_t>(leadFrames_))
		{
			const size_t flushEnd = window_.size() - static_cast<size_t>(leadFrames_);
			for (size_t i = 0; i < flushEnd; ++i)
			{
				if (window_[i].emitted)
					continue;
				const size_t remAhead = window_.size() - 1 - i;
				const uint8_t availLead = (remAhead < static_cast<size_t>(kMaxLeadFrames))
					? static_cast<uint8_t>(remAhead)
					: kMaxLeadFrames;
				FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
				if (fd.produced && availLead < leadFrames_)
					++counters_.leadReduced;
				if (fd.produced)
					window_[i].emitted = true;
				flushedOut->push_back(std::move(fd));
			}
		}
	}

	void FrameRoleDetector::Reset()
	{
		for (const auto& entry : window_)
		{
			if (!entry.emitted)
				++droppedCount_;
		}
		window_.clear();
		cadenceLock_.ResetAll();
		innovationHistory_.clear();
		hasEmittedSeq_ = false;
		lastEmittedSeq_ = 0;
	}

	uint64_t FrameRoleDetector::AbstainCount(AbstainReason r) const
	{
		const size_t idx = static_cast<size_t>(r);
		return idx < abstainCounts_.size() ? abstainCounts_[idx] : 0;
	}

	FrameRoleDecision FrameRoleDetector::PushAndClassify(const FrameRoleEvidence& ev)
	{
		++counters_.pushes;
		if (leadFrames_ < 2)
			++counters_.causalPushes;

		FrameRoleDecision dec;
		dec.record.unit = QualityPattern::kUnitVersion;
		dec.record.seq = ev.seq;

		// Non-finite check (Rule 4: fail closed with visible abstain counter; also check invalid sourceBits).
		// Flush all earlier un-emitted buffered frames in strictly monotonic sequence order BEFORE emitting
		// the non-finite abstain record for `ev.seq` so buffered records are never emitted out of order.
		if (!std::isfinite(ev.qualityScore) || !std::isfinite(ev.stepMean) ||
		    !std::isfinite(ev.stepP90) || !std::isfinite(ev.stepMax) ||
		    !std::isfinite(ev.exactCopyFracPrev1) || !std::isfinite(ev.exactCopyFracPrev2) ||
		    (ev.hasForensicScore && !std::isfinite(ev.forensicPeakScore)) ||
		    PeakCodeForBits(ev.sourceBits) <= 0.0)
		{
			++counters_.nonFiniteEvidence;
			std::vector<FrameRoleDecision> pendingFlushed;
			for (size_t i = 0; i < window_.size(); ++i)
			{
				if (window_[i].emitted)
					continue;
				const size_t remAhead = window_.size() - 1 - i;
				const uint8_t availLead = (remAhead < static_cast<size_t>(kMaxLeadFrames))
					? static_cast<uint8_t>(remAhead)
					: kMaxLeadFrames;
				FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
				if (fd.produced && availLead < leadFrames_)
					++counters_.leadReduced;
				window_[i].emitted = true;
				pendingFlushed.push_back(std::move(fd));
			}
			window_.clear();
			if (ev.isResyncOrDiscontinuity)
			{
				cadenceLock_.OnResync();
				innovationHistory_.clear();
			}
			else if (ev.isCut)
			{
				cadenceLock_.OnHardCut();
				innovationHistory_.clear();
			}
			else if (ev.isFade)
			{
				cadenceLock_.OnFade();
			}
			else if (ev.isFlash)
			{
				cadenceLock_.OnFlash();
			}
			else
			{
				cadenceLock_.OnMissingUniqueFrame();
			}
			Abstain(dec, AbstainReason::NonFiniteEvidence, ev.seq, leadFrames_, /*emitRecord=*/true);
			dec.flushedBeforeCut = std::move(pendingFlushed);
			return dec;
		}

		// s3.5 Resync / Discontinuity / Seek: full cold-start wipe of window & cadence lock
		// WITHOUT blindly seeding frame 0 as a confirmed I-frame! Takes precedence over isCut.
		if (ev.isResyncOrDiscontinuity)
		{
			std::vector<FrameRoleDecision> flushed;
			for (size_t i = 0; i < window_.size(); ++i)
			{
				if (window_[i].emitted)
					continue;
				const size_t remAhead = window_.size() - 1 - i;
				const uint8_t availLead = (remAhead < static_cast<size_t>(kMaxLeadFrames))
					? static_cast<uint8_t>(remAhead)
					: kMaxLeadFrames;
				FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
				if (fd.produced && availLead < leadFrames_)
					++counters_.leadReduced;
				window_[i].emitted = true;
				flushed.push_back(std::move(fd));
			}
			window_.clear();
			cadenceLock_.OnResync();
			innovationHistory_.clear();
			const bool emitNow = (leadFrames_ == 0);
			WindowEntry entry{};
			entry.ev = ev;
			entry.emitted = emitNow;
			if (forensicCfg_.enableForensicGopPeakV2 && forensicCfg_.enableCadenceLock && !ev.isFade && !ev.isFlash)
			{
				uint8_t cf = 0;
				if (ev.isPulldownRepeat || IsExactCopy(ev, cf))
				{
					cadenceLock_.OnPulldownRepeat();
				}
				else
				{
					RecordInnovationSample(ev);
					bool wasSeed = false;
					const double alignedSc = ev.hasAlignedSharpness ? ev.alignedSharpnessScore : -1.0;
					entry.uniqueIdx = cadenceLock_.PushUniqueFrame(EffectiveScore(ev), ev.sourceBits, wasSeed, alignedSc);
					entry.hasUniqueIdx = true;
					entry.isPostCutIFrameSeed = false; // NEVER seed on resync/seek
				}
			}
			window_.push_back(entry);
			if (emitNow)
			{
				hasEmittedSeq_ = true;
				lastEmittedSeq_ = ev.seq;
			}
			Abstain(dec, AbstainReason::ResyncReset, ev.seq, leadFrames_, emitNow);
			dec.flushedBeforeCut = std::move(flushed);
			return dec;
		}

		// Cut immediately flushes ALL un-emitted pre-cut frames in sequence order (with available reduced lead,
		// marked provisional) into `dec.flushedBeforeCut` BEFORE clearing the temporal window so peaks are NEVER
		// bridged across cuts and pending records are NEVER silently dropped!
		// When leadFrames_ > 0, the cut frame stays buffered as the new post-cut anchor and is NOT
		// emitted prematurely (produced = false), preventing duplicate seq emission when lead frames arrive.
		if (ev.isCut)
		{
			std::vector<FrameRoleDecision> flushed;
			for (size_t i = 0; i < window_.size(); ++i)
			{
				if (window_[i].emitted)
					continue;
				const size_t remAhead = window_.size() - 1 - i;
				const uint8_t availLead = (remAhead < static_cast<size_t>(kMaxLeadFrames))
					? static_cast<uint8_t>(remAhead)
					: kMaxLeadFrames;
				FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
				if (fd.produced && availLead < leadFrames_)
					++counters_.leadReduced;
				window_[i].emitted = true;
				flushed.push_back(std::move(fd));
			}
			window_.clear();
			cadenceLock_.OnHardCut();
			innovationHistory_.clear();

			const bool emitNow = (leadFrames_ == 0);
			WindowEntry entry{};
			entry.ev = ev;
			entry.emitted = emitNow;
			if (forensicCfg_.enableForensicGopPeakV2 && forensicCfg_.enableCadenceLock && !ev.isFade && !ev.isFlash)
			{
				uint8_t cf = 0;
				if (ev.isPulldownRepeat || IsExactCopy(ev, cf))
				{
					cadenceLock_.OnPulldownRepeat();
				}
				else
				{
					RecordInnovationSample(ev);
					bool wasSeed = false;
					const double alignedSc = ev.hasAlignedSharpness ? ev.alignedSharpnessScore : -1.0;
					entry.uniqueIdx = cadenceLock_.PushUniqueFrame(EffectiveScore(ev), ev.sourceBits, wasSeed, alignedSc);
					entry.hasUniqueIdx = true;
					entry.isPostCutIFrameSeed = wasSeed;
				}
			}
			window_.push_back(entry);

			// Pass 3B U7 post-cut I-frame seeding when causal (leadFrames_ == 0): emit frame 0 immediately as Peak!
			if (emitNow && entry.isPostCutIFrameSeed)
			{
				FrameRoleDecision seedDec = ClassifyTargetWithLead(0, window_[0].ev, 0, /*forceProvisional=*/true);
				seedDec.flushedBeforeCut = std::move(flushed);
				return seedDec;
			}

			if (emitNow)
			{
				hasEmittedSeq_ = true;
				lastEmittedSeq_ = ev.seq;
			}
			Abstain(dec, AbstainReason::CutReset, ev.seq, leadFrames_, emitNow);
			dec.flushedBeforeCut = std::move(flushed);
			return dec;
		}

		// Feed Pass 3B cadence lock & s3.5 event counters for arriving frame.
		WindowEntry newEntry{};
		newEntry.ev = ev;
		newEntry.emitted = false;
		if (ev.isFlash)
		{
			++counters_.flashAbstained;
			cadenceLock_.OnFlash();
		}
		else if (ev.isFade)
		{
			if (forensicCfg_.enableForensicGopPeakV2)
				++counters_.fadeCadenceSuspended;
			cadenceLock_.OnFade();
		}
		else
		{
			uint8_t copyFlags = 0;
			if (ev.isPulldownRepeat || IsExactCopy(ev, copyFlags))
			{
				cadenceLock_.OnPulldownRepeat();
			}
			else if (forensicCfg_.enableForensicGopPeakV2 && forensicCfg_.enableCadenceLock)
			{
				RecordInnovationSample(ev);
				bool wasSeed = false;
				const double alignedSc = ev.hasAlignedSharpness ? ev.alignedSharpnessScore : -1.0;
				newEntry.uniqueIdx = cadenceLock_.PushUniqueFrame(EffectiveScore(ev), ev.sourceBits, wasSeed, alignedSc);
				newEntry.hasUniqueIdx = true;
				newEntry.isPostCutIFrameSeed = wasSeed;
			}
		}

		window_.push_back(newEntry);
		if (window_.size() > kMaxWindowFrames)
		{
			if (!window_.front().emitted)
				++droppedCount_;
			window_.pop_front();
		}

		// Need at least leadFrames_ + 1 frames in window to emit the target frame at index (size - 1 - lead).
		// While warming up, produced = false so ev.seq is never emitted twice.
		if (window_.size() <= static_cast<size_t>(leadFrames_))
		{
			return Abstain(dec, AbstainReason::InsufficientWindow, ev.seq, leadFrames_, /*emitRecord=*/false);
		}

		const size_t targetIdx = window_.size() - 1 - static_cast<size_t>(leadFrames_);

		// Flush any stranded earlier un-emitted frames (e.g., after SetLeadFrames(higher -> lower) without flushedOut)
		// in sequence order before classifying targetIdx so pending records are never stranded or dropped on eviction.
		std::vector<FrameRoleDecision> pendingFlushed;
		for (size_t i = 0; i < targetIdx; ++i)
		{
			if (window_[i].emitted)
				continue;
			const size_t remAhead = window_.size() - 1 - i;
			// The producer engages the visible frame_pattern_lead_reduced entry from DetectorCounters::leadReduced (this stays pure).
			// VPV-FALLBACK frame_pattern_lead_reduced
			const uint8_t availLead = static_cast<uint8_t>((std::min)(static_cast<size_t>(kMaxLeadFrames), remAhead));
			FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
			if (fd.produced && availLead < leadFrames_)
				++counters_.leadReduced;
			if (fd.produced)
				window_[i].emitted = true;
			pendingFlushed.push_back(std::move(fd));
		}

		// Never duplicate an already-emitted entry (e.g., after ClassifyLatestCausal() or SetLeadFrames(0 -> 2)).
		if (window_[targetIdx].emitted)
		{
			Abstain(dec, AbstainReason::InsufficientWindow, window_[targetIdx].ev.seq, leadFrames_, /*emitRecord=*/false);
			dec.flushedBeforeCut = std::move(pendingFlushed);
			return dec;
		}

		FrameRoleDecision outDec = ClassifyTarget(targetIdx, window_[targetIdx].ev);
		if (outDec.produced)
			window_[targetIdx].emitted = true;
		outDec.flushedBeforeCut = std::move(pendingFlushed);
		return outDec;
	}

	FrameRoleDecision FrameRoleDetector::PushMissingEvidence(uint64_t seq, int sourceBits,
		bool isCut, bool isFade, bool isFlash, bool isResync)
	{
		FrameRoleEvidence ev;
		ev.seq = seq;
		ev.sourceBits = sourceBits;
		ev.isCut = isCut;
		ev.isFade = isFade;
		ev.isFlash = isFlash;
		ev.isResyncOrDiscontinuity = isResync;
		ev.qualityScore = std::numeric_limits<double>::quiet_NaN();   // the non-finite closure of PushAndClassify
		return PushAndClassify(ev);
	}

	std::vector<FrameRoleDecision> FrameRoleDetector::FlushEndOfStream()
	{
		++counters_.endOfStreamFlushes;
		std::vector<FrameRoleDecision> out;
		for (size_t i = 0; i < window_.size(); ++i)
		{
			if (window_[i].emitted)
				continue;
			const size_t remAhead = window_.size() - 1 - i;
			// The producer engages the visible frame_pattern_lead_reduced entry from DetectorCounters::leadReduced (this stays pure).
			// VPV-FALLBACK frame_pattern_lead_reduced
			const uint8_t availLead = static_cast<uint8_t>((std::min)(static_cast<size_t>(kMaxLeadFrames), remAhead));
			FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
			if (fd.produced && availLead < leadFrames_)
				++counters_.leadReduced;
			window_[i].emitted = true;
			out.push_back(std::move(fd));
		}
		return out;
	}

	FrameRoleDecision FrameRoleDetector::ClassifyLatestCausal()
	{
		++counters_.causalFlushes;
		FrameRoleDecision dec;
		dec.record.unit = QualityPattern::kUnitVersion;
		if (window_.empty())
			return Abstain(dec, AbstainReason::InsufficientWindow, 0, 0, /*emitRecord=*/false);
		const size_t idx = window_.size() - 1;
		std::vector<FrameRoleDecision> pendingFlushed;
		for (size_t i = 0; i < idx; ++i)
		{
			if (window_[i].emitted)
				continue;
			const size_t remAhead = window_.size() - 1 - i;
			// The producer engages the visible frame_pattern_lead_reduced entry from DetectorCounters::leadReduced (this stays pure).
			// VPV-FALLBACK frame_pattern_lead_reduced
			const uint8_t availLead = static_cast<uint8_t>((std::min)(static_cast<size_t>(kMaxLeadFrames), remAhead));
			FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
			if (fd.produced && availLead < leadFrames_)
				++counters_.leadReduced;
			window_[i].emitted = true;
			pendingFlushed.push_back(std::move(fd));
		}
		if (window_[idx].emitted)
		{
			Abstain(dec, AbstainReason::InsufficientWindow, window_[idx].ev.seq, 0, /*emitRecord=*/false);
			dec.flushedBeforeCut = std::move(pendingFlushed);
			return dec;
		}
		FrameRoleDecision fd = ClassifyTargetWithLead(idx, window_[idx].ev, 0, /*forceProvisional=*/true);
		if (fd.produced && 0 < leadFrames_)
			++counters_.leadReduced;
		if (fd.produced)
			window_[idx].emitted = true;
		fd.flushedBeforeCut = std::move(pendingFlushed);
		return fd;
	}

	void FrameRoleDetector::RecordInnovationSample(const FrameRoleEvidence& e)
	{
		double rawInnov = -1.0;
		if (std::isfinite(e.rawInnovationRatio) && e.rawInnovationRatio > 0.0)
			rawInnov = e.rawInnovationRatio;
		else if (e.gpuForensicSummary.valid && std::isfinite(e.gpuForensicSummary.innovationResetRatio) &&
		         e.gpuForensicSummary.innovationResetRatio > 0.0)
			rawInnov = e.gpuForensicSummary.innovationResetRatio;
		if (rawInnov > 0.0)
		{
			innovationHistory_.push_back(rawInnov);
			if (innovationHistory_.size() > ForensicGopCadenceLock::kMaxHistorySamples)
				innovationHistory_.pop_front();
		}
	}

	double FrameRoleDetector::CurrentInnovationMedian() const
	{
		if (innovationHistory_.empty())
			return 0.0;
		std::vector<double> tmp(innovationHistory_.begin(), innovationHistory_.end());
		const double med = RobustStats::Median(tmp, RobustStats::MedianRule::MeanOfMiddle);
		return (std::isfinite(med) && med > kRoleNumFloor) ? med : 0.0;
	}

	double FrameRoleDetector::EffectiveScore(const FrameRoleEvidence& e) const
	{
		if (forensicCfg_.enableForensicGopPeakV2)
		{
			const double innovMed = CurrentInnovationMedian();
			if (e.hasForensicScore && std::isfinite(e.forensicPeakScore))
			{
				double sc = RampMath::Clamp01(e.forensicPeakScore);
				// Pass 4 Fix 3: Replace saturated single-frame tanh(r/3) innovation cue with
				// sliding-window-median-normalized innovation cue whenever raw innovation & cue count were supplied.
				if (innovMed > kRoleNumFloor && std::isfinite(e.rawInnovationRatio) && e.rawInnovationRatio > 0.0 &&
				    e.forensicActiveCueCount > 0)
				{
					const double oldCue = NormalizeInnovationCue(e.rawInnovationRatio, 0.0);
					const double newCue = NormalizeInnovationCue(e.rawInnovationRatio, innovMed);
					sc = RampMath::Clamp01(sc + (newCue - oldCue) / static_cast<double>(e.forensicActiveCueCount));
				}
				return sc;
			}
			if (e.gpuForensicSummary.valid)
			{
				const ForensicFrameSignals gSig = e.gpuForensicSummary.ToSignals(forensicCfg_, innovMed);
				if (gSig.valid)
					return RampMath::Clamp01(gSig.compositePeakScore);
			}
		}
		return RampMath::Clamp01(e.qualityScore);
	}

	void FrameRoleDetector::StampCadenceTelemetry(FrameRoleDecision& dec) const
	{
		if (forensicCfg_.enableForensicGopPeakV2 && forensicCfg_.enableCadenceLock)
		{
			dec.cadenceLocked = cadenceLock_.IsLocked();
			dec.lockedGopPeriod = cadenceLock_.LockedPeriod();
			dec.lockedGopPhase = cadenceLock_.LockedPhase();
			dec.lockedSecondaryPhase = cadenceLock_.SecondaryPhase();
		}
	}

	uint16_t FrameRoleDetector::ToQ88(double v)
	{
		if (!std::isfinite(v) || v <= 0.0)
			return 0;
		const double scaled = std::round(v * kQ88Scale);
		return scaled >= 65535.0 ? 65535u : static_cast<uint16_t>(scaled);
	}

	bool FrameRoleDetector::IsExactCopy(const FrameRoleEvidence& e, uint8_t& outFlags)
	{
		outFlags = 0;
		if (e.exactCopyFracPrev1 >= kFullFrameCopyFrac)
			outFlags |= QualityPattern::kCopyOfPrev1;
		if (e.exactCopyFracPrev2 >= kFullFrameCopyFrac)
			outFlags |= QualityPattern::kCopyOfPrev2;
		return outFlags != 0;
	}

	FrameRoleDecision FrameRoleDetector::Abstain(
		FrameRoleDecision& dec,
		AbstainReason reason,
		uint64_t seq,
		uint8_t leadUsed,
		bool emitRecord,
		bool forceProvisional)
	{
		const size_t idx = static_cast<size_t>(reason);
		if (idx < abstainCounts_.size())
			++abstainCounts_[idx];
		dec.abstain = reason;
		dec.produced = emitRecord;
		dec.record.unit = QualityPattern::kUnitVersion;
		dec.record.seq = seq;
		dec.record.role = static_cast<uint8_t>(QualityPattern::FrameRole::Unknown);
		dec.record.peakValley = static_cast<uint8_t>(QualityPattern::PeakValley::None);
		dec.record.leadUsed = leadUsed;
		dec.record.causal = (leadUsed == 0) ? 1u : 0u;
		if (forceProvisional || leadUsed < kMaxLeadFrames)
			dec.record.validityBits |= QualityPattern::kProvisional;
		StampCadenceTelemetry(dec);
		if (emitRecord)
		{
			hasEmittedSeq_ = true;
			lastEmittedSeq_ = seq;
		}
		return dec;
	}

	FrameRoleDecision FrameRoleDetector::ClassifyTarget(size_t targetIdx, const FrameRoleEvidence& target)
	{
		return ClassifyTargetWithLead(targetIdx, target, leadFrames_, false);
	}

	FrameRoleDecision FrameRoleDetector::ClassifyTargetWithLead(
		size_t targetIdx,
		const FrameRoleEvidence& target,
		uint8_t leadUsed,
		bool forceProvisional)
	{
		FrameRoleDecision dec;
		QualityPattern::Record& r = dec.record;
		r.unit = QualityPattern::kUnitVersion;
		r.seq = target.seq;
		r.leadUsed = leadUsed;
		r.causal = (leadUsed == 0) ? 1u : 0u;
		const double tScore = EffectiveScore(target);
		r.score = static_cast<float>(tScore);
		r.stepMean = ToQ88(target.stepMean);
		r.stepP90 = ToQ88(target.stepP90);
		r.stepMax = ToQ88(target.stepMax);
		r.gridPeriodX = target.periodX;
		r.gridPeriodY = target.periodY;
		r.validityBits = QualityPattern::kValidScore | QualityPattern::kValidSteps | QualityPattern::kValidCopy;
		if (target.periodX > 0 || target.periodY > 0)
			r.validityBits |= QualityPattern::kValidGrid;
		if (forceProvisional || leadUsed < kMaxLeadFrames)
			r.validityBits |= QualityPattern::kProvisional;
		StampCadenceTelemetry(dec);

		// s3.5 Flash active -> abstain cleanly without contaminating cadence lock or neighbors.
		if (target.isFlash)
		{
			return Abstain(dec, AbstainReason::FlashAbstained, target.seq, leadUsed, /*emitRecord=*/true, forceProvisional);
		}

		// Fade active -> abstain visibly rather than guessing peaks during a ramp.
		if (target.isFade)
		{
			return Abstain(dec, AbstainReason::FadeActive, target.seq, leadUsed, /*emitRecord=*/true, forceProvisional);
		}

		// Cadence repeat check (3:2 pulldown): ExactCopy MUST NEVER be promoted to Peak!
		uint8_t copyFlags = 0;
		if (target.isPulldownRepeat || IsExactCopy(target, copyFlags))
		{
			if (copyFlags == 0)
				copyFlags = QualityPattern::kCopyOfPrev1;
			r.exactCopyFlags = copyFlags;
			r.role = static_cast<uint8_t>(QualityPattern::FrameRole::ExactCopy);
			r.peakValley = static_cast<uint8_t>(QualityPattern::PeakValley::None);
			r.validityBits |= QualityPattern::kValidRole;
			dec.abstain = AbstainReason::None;
			dec.produced = true;
			hasEmittedSeq_ = true;
			lastEmittedSeq_ = target.seq;
			return dec;
		}

		// Pass 3B U7 post-cut I-frame seeding: frame 0 after a confirmed U7 hard cut is a high-prior I-frame anchor!
		const WindowEntry& targetEntry = window_[targetIdx];
		if (forensicCfg_.enableForensicGopPeakV2 && forensicCfg_.enableCadenceLock && targetEntry.isPostCutIFrameSeed)
		{
			r.role = static_cast<uint8_t>(QualityPattern::FrameRole::Peak);
			r.peakValley = static_cast<uint8_t>(QualityPattern::PeakValley::Peak);
			r.validityBits |= QualityPattern::kValidRole;
			dec.abstain = AbstainReason::None;
			dec.produced = true;
			dec.postCutIFrameSeeded = true;
			hasEmittedSeq_ = true;
			lastEmittedSeq_ = target.seq;
			return dec;
		}

		// Collect unique (non-ExactCopy, non-fade, non-flash) frames in window for ranking and neighbor comparison.
		std::vector<double> uniqueScores;
		uniqueScores.reserve(window_.size());
		double prevUniqueScore = 0.0;
		bool hasPrevUnique = false;
		double nextUniqueScore = 0.0;
		bool hasNextUnique = false;

		for (size_t i = 0; i < window_.size(); ++i)
		{
			const FrameRoleEvidence& we = window_[i].ev;
			if (we.isFade || we.isFlash)
				continue;
			uint8_t cf = 0;
			if (i != targetIdx && (we.isPulldownRepeat || IsExactCopy(we, cf)))
				continue;
			const double sc = EffectiveScore(we);
			uniqueScores.push_back(sc);
			if (i < targetIdx)
			{
				prevUniqueScore = sc;
				hasPrevUnique = true;
			}
			else if (i > targetIdx && !hasNextUnique)
			{
				nextUniqueScore = sc;
				hasNextUnique = true;
			}
		}

		// Need at least 2 unique frames in window (3 for full P15 peak/valley with both sides, 2 for causal P15c).
		const size_t minUnique = (leadUsed >= kMaxLeadFrames) ? 3u : 2u;
		if (uniqueScores.size() < minUnique)
		{
			return Abstain(dec, AbstainReason::InsufficientWindow, target.seq, leadUsed, /*emitRecord=*/true, forceProvisional);
		}

		// Compute rank (0 = highest score) and robust spread via U24 RobustStats.
		uint16_t betterCount = 0;
		double minSc = uniqueScores[0], maxSc = uniqueScores[0];
		for (double s : uniqueScores)
		{
			if (s > tScore + kRoleNumFloor)
				++betterCount;
			if (s < minSc) minSc = s;
			if (s > maxSc) maxSc = s;
		}
		r.rank = betterCount;
		r.windowFrames = static_cast<uint16_t>(uniqueScores.size());
		r.validityBits |= QualityPattern::kValidRank;

		// Normalized quantization floor on dimensionless [0, 1] qualityScore:
		// exact half-LSB rounding resolution of a [0, 1] signal quantized to `sourceBits` integer codes
		// (PeakCodeForBits = 2^bits - 1; 0.5 / peakCode ~= 4.89e-4 at 10-bit). Fail closed on invalid sourceBits.
		const double peakCode = PeakCodeForBits(target.sourceBits);
		if (!(peakCode > 0.0))
		{
			return Abstain(dec, AbstainReason::NonFiniteEvidence, target.seq, leadUsed, /*emitRecord=*/true, forceProvisional);
		}
		const double quantScoreFloor = 0.5 / peakCode;
		const double spread = maxSc - minSc;
		if (spread < 2.0 * quantScoreFloor)
		{
			return Abstain(dec, AbstainReason::LowRhythmContrast, target.seq, leadUsed, /*emitRecord=*/true, forceProvisional);
		}

		// Derive robust scale immune to bimodal/flat-bottom GOPs where MAD == 0 (e.g., I-B-B-P):
		//   - madSigma   = kMadToSigma * MAD (standard Gaussian MAD scale)
		//   - iqrSigma   = (Q75 - Q25) / (2 * Phi^-1(0.75)), 2 * Phi^-1(0.75) = 1.3489795003921634
		//   - rangeSigma = spread / 4.0 (standard 4-sigma 95% normal range rule)
		// Contrast margin = half standard error of the N-frame sliding window mean (0.5 * robustSigma / sqrt(N)),
		// floored by the half-LSB normalized score quantization floor `quantScoreFloor`.
		constexpr double kNormalIqrPerSigma = 1.3489795003921634;
		const double medScore = RobustStats::Median(uniqueScores, RobustStats::MedianRule::MeanOfMiddle);
		const double mad = RobustStats::MadAbout(uniqueScores, medScore, RobustStats::MedianRule::MeanOfMiddle);
		const double madSigma = RobustStats::kMadToSigma * mad;
		const double q25 = RobustStats::Quantile(uniqueScores, 0.25, RobustStats::RankRule::Interpolated);
		const double q75 = RobustStats::Quantile(uniqueScores, 0.75, RobustStats::RankRule::Interpolated);
		const double iqrSigma = (q75 - q25) / kNormalIqrPerSigma;
		const double rangeSigma = spread / 4.0;
		const double robustSigma = (std::max)(madSigma, (std::max)(iqrSigma, rangeSigma));
		const double windowStdErr = robustSigma / std::sqrt(static_cast<double>(uniqueScores.size()));
		const double margin = (std::max)(0.5 * windowStdErr, quantScoreFloor);

		bool isPeak = false;
		bool isValley = false;
		if (hasPrevUnique && hasNextUnique)
		{
			// Two-sided P15 peak/valley test:
			// - Peak strictly exceeds both unique neighbors by margin.
			// - Valley is strictly below both neighbors OR sits on a flat-bottom valley (e.g. I-B-B-P)
			//   where it is <= both neighbors (within margin) and strictly below at least one by margin.
			if (tScore > prevUniqueScore + margin && tScore > nextUniqueScore + margin)
			{
				isPeak = true;
			}
			else if ((tScore + margin < prevUniqueScore && tScore + margin < nextUniqueScore) ||
			         (tScore <= prevUniqueScore + margin && tScore <= nextUniqueScore + margin &&
			          (tScore + margin < prevUniqueScore || tScore + margin < nextUniqueScore)))
			{
				isValley = true;
			}
		}
		else if (hasPrevUnique && !hasNextUnique)
		{
			// Causal P15c (lead == 0): provisional peak if clearly above previous & median; valley if below both.
			if (tScore > prevUniqueScore + margin && tScore >= medScore)
				isPeak = true;
			else if (tScore + margin < prevUniqueScore && tScore <= medScore)
				isValley = true;
		}
		else if (!hasPrevUnique && hasNextUnique)
		{
			// Start of GOP right after reset: provisional peak if clearly above next & median.
			if (tScore > nextUniqueScore + margin && tScore >= medScore)
				isPeak = true;
			else if (tScore + margin < nextUniqueScore && tScore <= medScore)
				isValley = true;
		}

		// Pass 3B Mini-GOP (4/8/16) cadence lock promotion: when cadence is statistically locked (>= 2 sigma)
		// and this frame lands on the locked peak phase WITHOUT contradicting the window median (not a valley),
		// recover peaks whose single-frame contrast fell slightly below the sliding-window margin.
		if (!isPeak && !isValley &&
		    forensicCfg_.enableForensicGopPeakV2 && forensicCfg_.enableCadenceLock &&
		    targetEntry.hasUniqueIdx && cadenceLock_.IsPeakPhase(targetEntry.uniqueIdx) &&
		    tScore >= medScore - quantScoreFloor)
		{
			isPeak = true;
			dec.cadencePromotedPeak = true;
		}

		// Pass 5 (Lever 4): AlignedSharpness precision gate on individual ForensicPeakV2 peak promotions.
		// When alignedSharpnessScore is available for the sliding window, block false peak promotion on
		// motion/grain-spiked valleys that are strictly blurrier than the window's aligned-sharpness median.
		if (isPeak && forensicCfg_.enableForensicGopPeakV2 &&
		    target.hasAlignedSharpness && std::isfinite(target.alignedSharpnessScore))
		{
			std::vector<double> alignedScores;
			alignedScores.reserve(window_.size());
			for (size_t i = 0; i < window_.size(); ++i)
			{
				const FrameRoleEvidence& we = window_[i].ev;
				if (we.isFade || we.isFlash)
					continue;
				uint8_t cf = 0;
				if (i != targetIdx && (we.isPulldownRepeat || IsExactCopy(we, cf)))
					continue;
				if (we.hasAlignedSharpness && std::isfinite(we.alignedSharpnessScore))
					alignedScores.push_back(RampMath::Clamp01(we.alignedSharpnessScore));
			}
			if (alignedScores.size() >= 2u)
			{
				const double alignedMed = RobustStats::Median(alignedScores, RobustStats::MedianRule::MeanOfMiddle);
				if (RampMath::Clamp01(target.alignedSharpnessScore) + quantScoreFloor < alignedMed)
				{
					isPeak = false;
					dec.cadencePromotedPeak = false;
				}
			}
		}

		if (isPeak)
		{
			r.role = static_cast<uint8_t>(QualityPattern::FrameRole::Peak);
			r.peakValley = static_cast<uint8_t>(QualityPattern::PeakValley::Peak);
		}
		else if (isValley)
		{
			r.role = static_cast<uint8_t>(QualityPattern::FrameRole::NonReference);
			r.peakValley = static_cast<uint8_t>(QualityPattern::PeakValley::Valley);
		}
		else
		{
			r.role = static_cast<uint8_t>(QualityPattern::FrameRole::Reference);
			r.peakValley = static_cast<uint8_t>(QualityPattern::PeakValley::None);
		}

		r.validityBits |= QualityPattern::kValidRole;
		dec.abstain = AbstainReason::None;
		dec.produced = true;
		hasEmittedSeq_ = true;
		lastEmittedSeq_ = target.seq;
		return dec;
	}

} // namespace QualityPattern
