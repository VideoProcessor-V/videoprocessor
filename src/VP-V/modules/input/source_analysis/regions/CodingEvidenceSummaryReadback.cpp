// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// See CodingEvidenceSummaryReadback.h.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/input/source_analysis/regions/CodingEvidenceSummaryReadback.h>

#include <algorithm>
#include <cstring>

namespace VpUnit
{
namespace CodingEvidence
{
	SummaryReadback::SummaryReadback() = default;

	SummaryReadback::~SummaryReadback()
	{
		// The rings point at the devices: they go first. The devices free their staging in their own destructors.
		blockRing_.reset();
		periodRing_.reset();
		forensicRing_.reset();
	}

	bool SummaryReadback::Prepare(pl_gpu gpu, int gridW, int gridH)
	{
		if (!gpu || gridW <= 0 || gridH <= 0)
			return false;
		if (Active() && gpu_ == gpu && gridW_ == gridW && gridH_ == gridH)
			return true;
		blockRing_.reset();
		periodRing_.reset();
		forensicRing_.reset();
		blockDev_.reset();
		periodDev_.reset();
		forensicDev_.reset();
		pending_.clear();
		gpu_ = nullptr;
		const int slots = static_cast<int>(Slots());
		blockDev_.reset(new LedDrive::NativeCopyReadbackDevice());
		periodDev_.reset(new LedDrive::NativeCopyReadbackDevice());
		forensicDev_.reset(new LedDrive::NativeCopyReadbackDevice());
		const bool ok = blockDev_->Create(nullptr, gpu, slots, gridW, gridH, LedDrive::CopyFormat::Rgba32F,
				[this](VpSkeleton::ProductId, uint64_t) { return currentBlock_; })
			&& periodDev_->Create(nullptr, gpu, slots, gridW, gridH, LedDrive::CopyFormat::Rgba32F,
				[this](VpSkeleton::ProductId, uint64_t) { return currentPeriod_; })
			&& forensicDev_->Create(nullptr, gpu, slots, kForensicTexWidth, 1, LedDrive::CopyFormat::Rgba32F,
				[this](VpSkeleton::ProductId, uint64_t) { return currentForensic_; });
		if (!ok)
		{
			blockDev_.reset();
			periodDev_.reset();
			forensicDev_.reset();
			return false;
		}
		blockRing_.reset(new VpLaneProducts::ReadbackRing(blockDev_.get(), static_cast<uint8_t>(slots)));
		periodRing_.reset(new VpLaneProducts::ReadbackRing(periodDev_.get(), static_cast<uint8_t>(slots)));
		forensicRing_.reset(new VpLaneProducts::ReadbackRing(forensicDev_.get(), static_cast<uint8_t>(slots)));
		gpu_ = gpu;
		gridW_ = gridW;
		gridH_ = gridH;
		return true;
	}

	uint64_t SummaryReadback::AllocatedBytes() const
	{
		return (blockDev_ ? blockDev_->AllocatedBytes() : 0u)
			+ (periodDev_ ? periodDev_->AllocatedBytes() : 0u)
			+ (forensicDev_ ? forensicDev_->AllocatedBytes() : 0u);
	}

	void SummaryReadback::MarkMissingSeq(const void* host, uint64_t seq, uint64_t epoch, int sourceBits)
	{
		SummaryRegistry::Instance().MarkMissing(host, seq, epoch, sourceBits);
	}

	void SummaryReadback::MarkMissing(const void* host, const Pending& p)
	{
		// A host cleared since the Submit drops its frames instead (the new era must not see a mark of the old one).
		if (SummaryRegistry::Instance().Generation(host) != p.generation)
		{
			++counters_.droppedCleared;
			return;
		}
		MarkMissingSeq(host, p.meta.seq, p.meta.epoch, p.meta.sourceBits);
	}

	void SummaryReadback::SyncGeneration(const void* host)
	{
		const uint64_t gen = SummaryRegistry::Instance().Generation(host);
		if (haveGeneration_ && gen == generation_)
			return;
		if (haveGeneration_)
		{
			counters_.droppedCleared += pending_.size();
			pending_.clear();
			if (blockRing_)
				blockRing_->Reset();
			if (periodRing_)
				periodRing_->Reset();
			if (forensicRing_)
				forensicRing_->Reset();
			anySubmitted_ = false;
			newestSubmitted_ = 0;
			haveEpoch_ = false;
			lastEpoch_ = 0;
		}
		generation_ = gen;
		haveGeneration_ = true;
	}

	void SummaryReadback::Submit(const void* host, const GpuBlockOutput& out)
	{
		if (host == nullptr || !Active())
			return;
		SyncGeneration(host);
		SummaryRegistry::Instance().SetActive(host, true);
		if (out.blockTex == nullptr || out.periodTex == nullptr)
			return;
		if (haveEpoch_ && out.epoch != lastEpoch_)
		{
			counters_.droppedCleared += pending_.size();
			pending_.clear();
			blockRing_->Reset();
			periodRing_->Reset();
			if (forensicRing_)
				forensicRing_->Reset();
			anySubmitted_ = false;
			newestSubmitted_ = 0;
		}
		lastEpoch_ = out.epoch;
		haveEpoch_ = true;
		if (blockRing_->HasPending(out.seq, out.epoch) || periodRing_->HasPending(out.seq, out.epoch)
			|| (forensicRing_ && forensicRing_->HasPending(out.seq, out.epoch)))
			return;   // the same frame published twice: its copy is already on the way
		newestSubmitted_ = (anySubmitted_ && newestSubmitted_ > out.seq) ? newestSubmitted_ : out.seq;
		anySubmitted_ = true;
		const bool withForensic = (out.forensicTex != nullptr && forensicRing_ != nullptr && forensicDev_ != nullptr && forensicDev_->Active());
		Pending p;
		p.meta = out;
		p.meta.blockTex = nullptr;
		p.meta.periodTex = nullptr;
		p.meta.forensicTex = nullptr;
		p.meta.keepAlive.reset();
		p.generation = SummaryRegistry::Instance().Generation(host);
		p.expectForensic = withForensic;
		p.haveForensic = !withForensic;
		if (static_cast<int>(out.gridW) != gridW_ || static_cast<int>(out.gridH) != gridH_)
		{
			++counters_.missingInvalid;
			MarkMissing(host, p);
			return;
		}
		currentBlock_ = static_cast<pl_tex>(out.blockTex);
		currentPeriod_ = static_cast<pl_tex>(out.periodTex);
		currentForensic_ = withForensic ? static_cast<pl_tex>(out.forensicTex) : nullptr;
		const bool okBlock = blockRing_->Submit(VpSkeleton::kCodingEvidence, out.seq, out.epoch);
		const bool okPeriod = okBlock && periodRing_->Submit(VpSkeleton::kCodingEvidence, out.seq, out.epoch);
		const bool okForensic = !withForensic || (okPeriod && forensicRing_->Submit(VpSkeleton::kCodingEvidence, out.seq, out.epoch));
		currentBlock_ = nullptr;
		currentPeriod_ = nullptr;
		currentForensic_ = nullptr;
		if (!okBlock || !okPeriod || !okForensic)
		{
			if (okBlock)
				blockRing_->CancelPending(out.seq, out.epoch);
			if (okPeriod)
				periodRing_->CancelPending(out.seq, out.epoch);
			++counters_.missingNoStaging;
			MarkMissing(host, p);
			return;
		}
		++counters_.submitted;
		pending_.push_back(std::move(p));
	}

	void SummaryReadback::Finish(const void* host, Pending& p)
	{
		GpuFrameSummary s = ReduceGpuBlocks(p.block.data(), p.period.data(), static_cast<int>(p.meta.gridW),
			static_cast<int>(p.meta.gridH), static_cast<int>(p.meta.width), static_cast<int>(p.meta.height), p.meta.blockSize,
			p.meta.rectLeft, p.meta.rectTop, p.meta.rectRight, p.meta.rectBottom, p.meta.sourceBits);
		if (p.expectForensic && p.forensic.size() >= kForensicTotalWords)
		{
			const uint64_t maxPixels = static_cast<uint64_t>(p.meta.width) * static_cast<uint64_t>(p.meta.height);
			UnpackGpuForensics(p.forensic.data(), p.forensic.size(), maxPixels, s);
		}
		if (s.frameHash32 == 0u)
		{
			++counters_.missingInvalid;
			MarkMissing(host, p);
			return;
		}
		SummaryEntry e;
		e.seq = p.meta.seq;
		e.epoch = p.meta.epoch;
		e.summary = s;
		e.sourceBits = p.meta.sourceBits;
		if (SummaryRegistry::Instance().PublishIfCurrent(host, p.generation, e))
			++counters_.published;
		else
			++counters_.droppedCleared;
	}

	void SummaryReadback::Poll(const void* host)
	{
		if (host == nullptr || !Active())
			return;
		SyncGeneration(host);
		blockRing_->Poll();
		periodRing_->Poll();
		if (forensicRing_)
			forensicRing_->Poll();
		const size_t keep = Slots();
		for (size_t i = 0; i < pending_.size();)
		{
			Pending& p = pending_[i];
			const uint64_t seq = p.meta.seq;
			const uint64_t ep = p.meta.epoch;
			const bool forensicFailed = p.expectForensic && forensicRing_ && forensicRing_->WasFailed(seq, ep);
			if (blockRing_->WasFailed(seq, ep) || periodRing_->WasFailed(seq, ep) || forensicFailed)
			{
				blockRing_->ConsumeFailed(seq, ep);
				periodRing_->ConsumeFailed(seq, ep);
				if (forensicRing_)
					forensicRing_->ConsumeFailed(seq, ep);
				blockRing_->CancelPending(seq, ep);
				periodRing_->CancelPending(seq, ep);
				if (forensicRing_)
					forensicRing_->CancelPending(seq, ep);
				++counters_.missingFailed;
				MarkMissing(host, p);
				pending_.erase(pending_.begin() + static_cast<std::ptrdiff_t>(i));
				continue;
			}
			const size_t floats = static_cast<size_t>(gridW_) * static_cast<size_t>(gridH_) * 4u;
			if (!p.haveBlock && blockRing_->HasReady(seq, ep))
				p.haveBlock = blockRing_->Take(seq, [&p, floats](const void* data, size_t bytes) {
					if (bytes >= floats * sizeof(float))
					{
						p.block.assign(static_cast<const float*>(data), static_cast<const float*>(data) + floats);
					}
				}, keep, ep) && p.block.size() == floats;
			if (!p.havePeriod && periodRing_->HasReady(seq, ep))
				p.havePeriod = periodRing_->Take(seq, [&p, floats](const void* data, size_t bytes) {
					if (bytes >= floats * sizeof(float))
					{
						p.period.assign(static_cast<const float*>(data), static_cast<const float*>(data) + floats);
					}
				}, keep, ep) && p.period.size() == floats;
			if (!p.haveForensic && p.expectForensic && forensicRing_ && forensicRing_->HasReady(seq, ep))
				p.haveForensic = forensicRing_->Take(seq, [&p](const void* data, size_t bytes) {
					if (bytes >= kForensicTotalWords * sizeof(float))
					{
						p.forensic.assign(static_cast<const float*>(data), static_cast<const float*>(data) + kForensicTotalWords);
					}
				}, keep, ep) && p.forensic.size() == kForensicTotalWords;
			if (p.haveBlock && p.havePeriod && p.haveForensic)
			{
				Finish(host, p);
				pending_.erase(pending_.begin() + static_cast<std::ptrdiff_t>(i));
				continue;
			}
			++i;
		}
		// A frame more than the ring depth behind the newest submission will not come: mark it missing (visible) and free its slots.
		if (anySubmitted_ && newestSubmitted_ >= keep)
		{
			const uint64_t oldestKept = newestSubmitted_ - keep + 1u;
			for (size_t i = 0; i < pending_.size();)
			{
				if (pending_[i].meta.seq < oldestKept)
				{
					++counters_.missingLate;
					MarkMissing(host, pending_[i]);
					pending_.erase(pending_.begin() + static_cast<std::ptrdiff_t>(i));
				}
				else
					++i;
			}
			blockRing_->EvictReadyOlderThan(oldestKept, haveEpoch_ ? lastEpoch_ : 0u);
			periodRing_->EvictReadyOlderThan(oldestKept, haveEpoch_ ? lastEpoch_ : 0u);
			if (forensicRing_)
				forensicRing_->EvictReadyOlderThan(oldestKept, haveEpoch_ ? lastEpoch_ : 0u);
		}
	}

	void SummaryReadback::Release(const void* host)
	{
		blockRing_.reset();
		periodRing_.reset();
		forensicRing_.reset();
		if (blockDev_)
			blockDev_->Release();
		if (periodDev_)
			periodDev_->Release();
		if (forensicDev_)
			forensicDev_->Release();
		blockDev_.reset();
		periodDev_.reset();
		forensicDev_.reset();
		pending_.clear();
		gpu_ = nullptr;
		gridW_ = gridH_ = 0;
		if (host != nullptr)
			SummaryRegistry::Instance().SetActive(host, false);
	}

	void SummaryReadback::Abandon()
	{
		blockRing_.reset();
		periodRing_.reset();
		forensicRing_.reset();
		if (blockDev_)
			blockDev_->AbandonDevice();
		if (periodDev_)
			periodDev_->AbandonDevice();
		if (forensicDev_)
			forensicDev_->AbandonDevice();
		blockDev_.reset();
		periodDev_.reset();
		forensicDev_.reset();
		pending_.clear();
		gpu_ = nullptr;
		gridW_ = gridH_ = 0;
	}
}
}
