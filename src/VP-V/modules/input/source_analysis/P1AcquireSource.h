// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// L-B4 step (a): the motion producer's P1 reader over the skeleton's Acquire (refs/129 L-B4, refs/126 s5 B4).
// IP1Source (core/LaneInterfaces.h) is the producer's one P1 seam. This implementation gets frame `seq`'s P1 through
// Acquire(kP1HalfLuma, seq, Cpu) - the lane slot, the memo, else the owner fill (the lane's own CPU law) - and
// turns the published half plane into the engine's 8-bit view (VpLaneProducts::Engine8Half: top byte of the P1 half sample,
// exact for a 10-bit tap view). It NEVER recomputes P1 (no shared-decode fallback: that is P1Reader's live fill, a second
// computation); a miss reads false, and the producer keeps its own decode and shows it.
//
// MAP-RGB-LUMA-PROXY (OD 11-15 11:11 (3)): every format is served. The former named exception (RGB structure luma, raw
// full-range 4:2:x words, VpFrameAnalysis::P1EngineViewDiffersFromProducer) is retired: the producer no longer has a private
// luma law, so its codes are the shared decoder's codes, the same ones P1 is built from.
//
// Any thread. The Acquire function is injected (the memo for the frame, from L-CORE's MemoFor); the result's pin keeps the
// bytes alive for the copy. One reader serves every producer thread (no scratch state).
#pragma once

#include <VP-V/core/LaneInterfaces.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>

#include <atomic>
#include <cstring>
#include <functional>
#include <vector>

namespace VpFrameAnalysis
{
	class P1AcquireSource : public VpSkeleton::IP1Source
	{
	public:
		// Acquire(kP1HalfLuma, seq, Cpu) on the frame's memo; an empty result (status Unavailable) when there is none.
		using AcquireFn = std::function<VpSkeleton::AcquireResult(uint64_t seq)>;
		// Optional source offer hook invoked right before Acquire(seq) so the no-lane P1 CPU owner fill can compute
		// from the producer's frame without waiting on the render thread (default empty: backwards-compatible).
		using OfferFn = std::function<void(uint64_t seq, const VpvAnalysisLumaSource&)>;

		// A13: exact P1 tap shifts for the 8-bit engine view:
		//   - shift 6 (10-bit taps, codes << 6): P1 = (a+b+c+d) << 4, top byte = (a+b+c+d) >> 4 = FinishEngine8(sum)
		//   - shift 4 (12-bit DV tunnel taps, codes << 4): P1 = (a+b+c+d) << 2, top byte = (a+b+c+d) >> 6 (mean 12-bit code / 16)
		//   - kStreamExactTapMsbShift (0xFF): derive each frame's exact expected shift from source.format rather than
		//     hardcoding 6 for a mixed/unknown stream or silently allowlisting {4, 6} across mismatched callers.
		static constexpr uint8_t kExactP1TapMsbShift = 6;
		static constexpr uint8_t kExactP1Dv12TapMsbShift = 4;
		static constexpr uint8_t kStreamExactTapMsbShift = 0xFF;
		static constexpr bool IsExactP1TapMsbShiftFor(uint8_t shift, bool dv12Tunnel)
		{
			return shift == (dv12Tunnel ? kExactP1Dv12TapMsbShift : kExactP1TapMsbShift);
		}
		static inline uint8_t ExpectedTapMsbShiftFor(const VpvAnalysisLumaSource& source)
		{
			return source.format == Vpv::AnalysisLuma::kPackedDolbyVision422
				? kExactP1Dv12TapMsbShift
				: kExactP1TapMsbShift;
		}

		// `p1TapMsbShift`: the exact msbShift of the tap view the P1 behind `acquire` is built from (6 for non-DV 10-bit
		// taps, 4 for packed DV 12-bit tunnel taps, or kStreamExactTapMsbShift to validate each frame against its true
		// stream format law). Any mismatch or unsupported shift refuses the read before Acquire (counted OwnDecode).
		explicit P1AcquireSource(AcquireFn acquire = AcquireFn(), uint8_t p1TapMsbShift = kStreamExactTapMsbShift,
			OfferFn offer = OfferFn())
			: m_acquire(std::move(acquire)), m_p1TapMsbShift(p1TapMsbShift), m_offer(std::move(offer)) {}
		P1AcquireSource(const P1AcquireSource&) = delete;
		P1AcquireSource& operator=(const P1AcquireSource&) = delete;

		// PRECISION-OK 119#5: the motion engine's design 8-bit input view (IP1Source::ReadEngine8, prebuilt inside P1 by HalfLuma.h; P1 itself stays 16-bit)
		bool ReadEngine8(uint64_t seq, const VpvAnalysisLumaSource& source, std::vector<uint8_t>& out, int& hw, int& hh,
			VpSkeleton::P1ReadKind& how) override
		{
			return ReadEngine8Internal(seq, source, 0, 0, out, hw, hh, how);
		}

		bool ReadEngine8AtTarget(uint64_t seq, const VpvAnalysisLumaSource& source, int targetW, int targetH,
			std::vector<uint8_t>& out, int& outW, int& outH, VpSkeleton::P1ReadKind& how) override
		{
			return ReadEngine8Internal(seq, source, targetW, targetH, out, outW, outH, how);
		}

	private:
		bool ReadEngine8Internal(uint64_t seq, const VpvAnalysisLumaSource& source, int targetW, int targetH,
			std::vector<uint8_t>& out, int& outW, int& outH, VpSkeleton::P1ReadKind& how)
		{
			how = VpSkeleton::P1ReadKind::None;
			if (!m_acquire || source.width <= 0 || source.height <= 0)
				return false;
			const bool isDv12 = (source.format == Vpv::AnalysisLuma::kPackedDolbyVision422);
			const uint8_t expectedShift = ExpectedTapMsbShiftFor(source);
			const uint8_t declaredShift = (m_p1TapMsbShift == kStreamExactTapMsbShift) ? expectedShift : m_p1TapMsbShift;
			if (!IsExactP1TapMsbShiftFor(declaredShift, isDv12))
			{
				m_ownDecode.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			const VpSkeleton::Dims dims{ static_cast<uint32_t>(source.width), static_cast<uint32_t>(source.height) };
			const uint32_t hw = VpLaneProducts::HalfDim(dims.width), hh = VpLaneProducts::HalfDim(dims.height);
			const uint32_t qw = VpLaneProducts::QuarterDim(dims.width), qh = VpLaneProducts::QuarterDim(dims.height);
			if (m_offer)
				m_offer(seq, source);
			const VpSkeleton::AcquireResult r = m_acquire(seq);
			if (!r.Ok() && (r.cause == VpSkeleton::AcquireCause::FrameReleased
				|| r.cause == VpSkeleton::AcquireCause::WrongThread))
			{
				how = VpSkeleton::P1ReadKind::Released;
				m_released.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			// Exact size: the P1 product of THIS source's dims is half + quarter + engine8Half + engine8Quarter (HalfLumaBytes).
			if (!r.Ok())
			{
				if (r.cause != VpSkeleton::AcquireCause::None
					&& r.cause != VpSkeleton::AcquireCause::NoOwnerFill
					&& r.cause != VpSkeleton::AcquireCause::OwnerDeclined)
				{
					how = VpSkeleton::P1ReadKind::Unread;
				}
				m_unread.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			if (r.cpu == nullptr || r.cpuBytes != VpLaneProducts::HalfLumaBytes(dims))
			{
				m_unread.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			// A5: copy the prebuilt 8-bit engine view (quarter when target matches 1/4-res, else half) directly out of P1
			// with zero 16-bit temporary allocation and zero per-frame 16->8 conversion on the producer thread.
			const bool wantQuarter = targetW > 0 && targetH > 0
				&& static_cast<uint32_t>(targetW) == qw && static_cast<uint32_t>(targetH) == qh;
			const size_t offset = wantQuarter
				? VpLaneProducts::HalfLumaEngine8QuarterOffset(dims)
				: VpLaneProducts::HalfLumaEngine8HalfOffset(dims);
			const size_t copyBytes = wantQuarter
				? VpLaneProducts::HalfLumaEngine8QuarterBytes(dims)
				: VpLaneProducts::HalfLumaEngine8HalfBytes(dims);
			out.resize(copyBytes);
			std::memcpy(out.data(), r.cpu + offset, copyBytes);
			outW = static_cast<int>(wantQuarter ? qw : hw);
			outH = static_cast<int>(wantQuarter ? qh : hh);
			how = r.source == VpSkeleton::AcquireSource::LaneSlot ? VpSkeleton::P1ReadKind::LanePublished
				: VpSkeleton::P1ReadKind::LiveFill;
			if (r.source == VpSkeleton::AcquireSource::Memo)
				(r.status == VpSkeleton::AcquireStatus::FilledAtRead ? m_filledAtRead : m_memoReused)
					.fetch_add(1, std::memory_order_relaxed);
			m_acquired.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

	public:

		// Threading + lifetime: ReadEngine8 runs on the producer thread; the AcquireFn the owner supplies (VectorEngine) captures
		// only the renderer host key (host_), which outlives the producer (VectorEngine owns it and stops the producer first).
		// The counters' consumer: VectorEngine::ProducerStatusSegment (Config status / Ctrl+Alt+D) and a DiagnosticHistory
		// decision record when a count changes (L-B4-P1-COUNTERS-NO-CONSUMER).
		uint64_t Acquired() const { return m_acquired.load(std::memory_order_relaxed); }
		uint64_t Unread() const { return m_unread.load(std::memory_order_relaxed); }
		uint64_t OwnDecode() const { return m_ownDecode.load(std::memory_order_relaxed); }   // refused: producer keeps its own codes
		uint64_t FilledAtRead() const { return m_filledAtRead.load(std::memory_order_relaxed); }   // memo: this read ran the fill
		uint64_t MemoReused() const { return m_memoReused.load(std::memory_order_relaxed); }       // memo: reused an earlier fill
		uint64_t Released() const { return m_released.load(std::memory_order_relaxed); }           // R22: frame invalidated / flushed mid-fill or retired

	private:
		AcquireFn m_acquire;
		uint8_t m_p1TapMsbShift = kStreamExactTapMsbShift;
		OfferFn m_offer;
		std::atomic<uint64_t> m_acquired{ 0 }, m_unread{ 0 }, m_ownDecode{ 0 }, m_filledAtRead{ 0 }, m_memoReused{ 0 }, m_released{ 0 };
	};
}
