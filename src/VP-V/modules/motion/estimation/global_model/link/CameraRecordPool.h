// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Camera link (K1-3): the record pool parallel to P7's SlotSet, and the POD codec for the P7 slot bytes.
// The slot holds the CameraRecordPod: a fixed part (declared 1 KB: kRecordPodMaxBytes; CRD4 is 620 B, CRD3 611 B, CRD2 603 B, CRD1 366 B) and,
// from CRD4, a BLOCK SECTION (the fit's per-block arrays + its objects) sized by the declared P7 rule (core/Products.h: one 20 B cell per
// kCameraRecordBlockShift block). Consumers (P8, the guide) read the record from the slot alone. The pool kept here is the P7 OWNER's
// private store (its seal observer, the smoother, the link core's own marks), indexed by seq mod ring like the SlotSet. The producer
// writes an entry only while it holds the claim for that seq. Pure, C++14, deterministic (DecodeRecordPod defined in CameraLinkCore.cpp).
#pragma once

#include "FieldCopy.h"

#include <VP-V/core/Products.h>

#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace CameraLink
{
	constexpr size_t kRecordPodMaxBytes = 1024;          // the declared P7 FIXED size (core/Products.h p7.size.fixedBytes); the block section adds its own rule
	constexpr uint32_t kRecordPodMagicV1 = 0x43524431u;  // "CRD1" (legacy v1 payload; still decoded cleanly)
	constexpr uint32_t kRecordPodMagicV2 = 0x43524432u;
	// "CRD2" (GEM-137: carries verdict/layer flags, finalRefineCells, dyn/water/static/two-layer signals; still decoded)
	constexpr uint32_t kRecordPodMagicV3 = 0x43524433u;  // "CRD3" (CRD2 + the block grid gridW, gridH; still decoded, blocks stay null)
	// "CRD4" (P-CAMERA-ACQUIRE: CRD3 + the on-time block + the block section, so P8 and the guide read the P7 slot alone)
	constexpr uint32_t kRecordPodMagic = 0x43524434u;

	// CRD4 on-time block: onTimeFlags bits (CameraMotion::onTimeFlags).
	constexpr uint8_t kOnTimeFlagOnTime = 1u;       // published into the on-time target (its Indicator judges the stamp), else the lag bridge
	constexpr uint8_t kOnTimeFlagOriginAhead = 2u;  // the fit's field came from the ahead pair (an on-time record is never a seed / live one)

	// CRD4 block section. A header (always written; gridW = gridH = 0 and mask 0 = the record carries no blocks), then the arrays whose
	// bit is set in arrayMask, in bit order (LSB first), each gridW * gridH entries, then the record's objects.
	constexpr uint8_t kBlockArrayLabel = 1u << 0, kBlockArrayResX = 1u << 1, kBlockArrayResY = 1u << 2, kBlockArrayModelX = 1u << 3,
		kBlockArrayModelY = 1u << 4, kBlockArrayObjectId = 1u << 5, kBlockArrayTinyMover = 1u << 6, kBlockArrayExcluded = 1u << 7;
	constexpr uint8_t kBlockArrayAll = 0xFFu;
	constexpr size_t kBlockArrayBytes[8] = { 1, 4, 4, 4, 4, 1, 1, 1 };   // per cell, in bit order
	constexpr size_t kRecordPodFixedBytes = 620;         // the CRD4 bytes before the block section: CRD3's 611 + onTimeFlags (1) + p2Epoch (8)
	constexpr size_t kBlockSectionHeaderBytes = 25;      // gridW, gridH (2 x 4), blockSize (8), absThresholdPx, relThreshold (2 x 4), arrayMask (1)
	constexpr size_t kObjectPodBytes = 94;               // id (1), type (1), h[9] (72), blocks (4), cx, cy (16)

	// Bytes per grid cell of the arrays in `mask`.
	constexpr size_t BlockCellBytes(uint8_t mask)
	{
		return ((mask & kBlockArrayLabel) ? kBlockArrayBytes[0] : 0) + ((mask & kBlockArrayResX) ? kBlockArrayBytes[1] : 0) +
			((mask & kBlockArrayResY) ? kBlockArrayBytes[2] : 0) + ((mask & kBlockArrayModelX) ? kBlockArrayBytes[3] : 0) +
			((mask & kBlockArrayModelY) ? kBlockArrayBytes[4] : 0) + ((mask & kBlockArrayObjectId) ? kBlockArrayBytes[5] : 0) +
			((mask & kBlockArrayTinyMover) ? kBlockArrayBytes[6] : 0) + ((mask & kBlockArrayExcluded) ? kBlockArrayBytes[7] : 0);
	}
	// The exact CRD4 size of a record with a gridW x gridH block grid carrying the arrays in `mask`, and `objects` objects.
	// Negative / zero grids count as no cells. The encoder refuses a buffer shorter than this (never a truncated record).
	inline size_t RecordPodBytesFor(int gridW, int gridH, uint8_t arrayMask, size_t objects)
	{
		const size_t cells = (gridW > 0 && gridH > 0) ? static_cast<size_t>(gridW) * static_cast<size_t>(gridH) : 0;
		return kRecordPodFixedBytes + kBlockSectionHeaderBytes + cells * BlockCellBytes(arrayMask) + objects * kObjectPodBytes;
	}
	// The P7 declaration (core/Products.h) sizes the block section with ONE term of kP7BlockBytesPerCell bytes per 2^kCameraRecordBlockShift
	// px block; keep both honest: the cell cost is the sum of all eight arrays, and the shift is the camera fit's 16-px source block grid
	// (FieldCopy::kSourceBlockPx; every stored record is on it: AheadFlow.h RegridToConsumerGrid, the seed's 16-px grid).
	static_assert(BlockCellBytes(kBlockArrayAll) == VpSkeleton::kP7BlockBytesPerCell, "P7 block bytes per cell: Products.h and the CRD4 arrays must agree");
	static_assert((1 << VpSkeleton::kCameraRecordBlockShift) == int(FieldCopy::kSourceBlockPx), "P7 block shift: Products.h and the fit's block size must agree");

	// FNV-1a 64 over `n` bytes (the identity hash of an encoded record: P7RecordId).
	inline uint64_t Fnv1a64(const uint8_t* p, size_t n)
	{
		uint64_t h = 1469598103934665603ull;
		for (size_t i = 0; i < n; ++i)
		{
			h ^= p[i];
			h *= 1099511628211ull;
		}
		return h;
	}

	namespace detail
	{
		struct Writer
		{
			uint8_t* p; size_t cap; size_t n = 0; bool ok = true;
			Writer(uint8_t* b, size_t c) : p(b), cap(c) {}
			template <class T> void Put(const T& v)
			{
				if (n + sizeof(T) > cap) {
					ok = false;
					return;
				}
				std::memcpy(p + n, &v, sizeof(T));
				n += sizeof(T);
			}
			void Raw(const void* src, size_t bytes)
			{
				if (n + bytes > cap) {
					ok = false;
					return;
				}
				if (bytes)
					std::memcpy(p + n, src, bytes);
				n += bytes;
			}
		};
		struct Reader
		{
			const uint8_t* p; size_t cap; size_t n = 0; bool ok = true;
			Reader(const uint8_t* b, size_t c) : p(b), cap(c) {}
			template <class T> T Get()
			{
				T v{};
				if (n + sizeof(T) > cap) {
					ok = false;
					return v;
				}
				std::memcpy(&v, p + n, sizeof(T));
				n += sizeof(T);
				return v;
			}
			size_t Left() const { return n <= cap ? cap - n : 0; }
			void Raw(void* dst, size_t bytes)
			{
				if (n + bytes > cap) {
					ok = false;
					return;
				}
				if (bytes)
					std::memcpy(dst, p + n, bytes);
				n += bytes;
			}
		};
		inline void PutFadeFields(Writer& w, const CameraModel::CameraMotion& m) {
			w.Put(m.fadeGain);
			w.Put(m.fadeOffset);
		}
		inline void GetFadeFields(Reader& r, CameraModel::CameraMotion& x) {
			x.fadeGain = r.Get<double>();
			x.fadeOffset = r.Get<double>();
		}
	}

	// The block arrays of `m.blocks` the CRD4 section carries: bit i set = array i has at least gridW * gridH entries. 0 when the record has no
	// blocks. (A labelsOnGpu record has only `excluded`.)
	inline uint8_t BlockArrayMaskOf(const CameraModel::CameraMotion& m)
	{
		const CameraModel::BlockData* b = m.blocks.get();
		if (!b || b->gridW <= 0 || b->gridH <= 0)
			return 0;
		const size_t n = static_cast<size_t>(b->gridW) * static_cast<size_t>(b->gridH);
		return uint8_t((b->label.size() >= n ? kBlockArrayLabel : 0) | (b->resX.size() >= n ? kBlockArrayResX : 0) |
			(b->resY.size() >= n ? kBlockArrayResY : 0) | (b->modelX.size() >= n ? kBlockArrayModelX : 0) |
			(b->modelY.size() >= n ? kBlockArrayModelY : 0) | (b->objectId.size() >= n ? kBlockArrayObjectId : 0) |
			(b->tinyMover.size() >= n ? kBlockArrayTinyMover : 0) | (b->excluded.size() >= n ? kBlockArrayExcluded : 0));
	}
	// The exact bytes EncodeRecordPod needs for `m` (a record without blocks needs the fixed part and the empty section header).
	inline size_t RecordPodBytesOf(const CameraModel::CameraMotion& m)
	{
		const CameraModel::BlockData* b = m.blocks.get();
		return RecordPodBytesFor(b ? b->gridW : 0, b ? b->gridH : 0, BlockArrayMaskOf(m), m.objects.size());
	}

	// Encodes the record as CRD4: v1 prefix at identical byte offsets + v2 tail + the block grid (CRD3) + the on-time block (onTimeFlags,
	// p2Epoch: the P7 owner sets them on the record it encodes) + the block section (the per-block arrays present and the objects).
	// Returns the byte count; 0 when the buffer is null, or shorter than RecordPodBytesOf(m) (the buffer is then left UNTOUCHED: a record
	// is never truncated). The caller counts and shows that refusal.
	inline size_t EncodeRecordPod(const CameraModel::CameraMotion& m, uint8_t* out, size_t cap)
	{
		if (!out || cap == 0 || cap < RecordPodBytesOf(m))
			return 0;
		detail::Writer w(out, cap);
		w.Put(kRecordPodMagic);
		w.Put(m.seq);
		w.Put(m.pairFrom);
		w.Put(m.pairTo);
		w.Put(m.pairSeconds);
		w.Put(m.resyncGeneration);
		w.Put(m.rebaseGeneration);
		w.Put(uint8_t(m.valid));
		w.Put(uint8_t(m.params.type));
		w.Put(uint8_t(m.reason));
		w.Put(uint8_t(m.seededFromNext | (m.bridged << 1) | (m.inFade << 2) | (m.smoothed << 3) | (m.labelsOnGpu << 4)));
		for (int i = 0; i < 9; ++i) w.Put(m.params.h[i]);
		w.Put(uint8_t(m.smoothedParams.type));
		for (int i = 0; i < 9; ++i) w.Put(m.smoothedParams.h[i]);
		w.Put(m.rates.logScale);
		w.Put(m.rates.angle);
		w.Put(m.rates.tx);
		w.Put(m.rates.ty);
		w.Put(m.confidence);
		const CameraModel::Signals& s = m.signals;
		w.Put(s.inlierShare);
		w.Put(s.precision);
		w.Put(s.coverage);
		w.Put(s.temporal);
		w.Put(s.conditioning);
		w.Put(s.engineAgreement);
		w.Put(s.inverse);
		w.Put(s.ambiguity);
		w.Put(s.logit);
		w.Put(uint8_t(s.haveBackward | (s.haveEngine << 1)));
		w.Put(m.fadeGain);
		w.Put(m.fadeOffset);
		w.Put(m.samples);
		w.Put(m.hypotheses);
		w.Put(m.costMicros);
		w.Put(int32_t(m.picture.left));
		w.Put(int32_t(m.picture.top));
		w.Put(int32_t(m.picture.right));
		w.Put(int32_t(m.picture.bottom));
		w.Put(uint32_t(m.objects.size()));
		// CRD2 tail (GEM-137): verdict/layer flags, full-resolution refine count, dynamic-texture / water / static / two-layer signals and object layer.
		w.Put(m.verdictFlags);
		w.Put(m.layerFlags);
		w.Put(m.finalRefineCells);
		w.Put(s.dynShare);
		w.Put(s.dynTemporal);
		w.Put(s.dynSpatial);
		w.Put(s.dynField);
		w.Put(s.waterExcludedShare);
		w.Put(s.staticRing);
		w.Put(s.staticFit);
		w.Put(s.border);
		w.Put(s.continuity);
		w.Put(m.layerRisk);
		w.Put(uint8_t(m.haveObjectLayer ? 1 : 0));
		w.Put(m.objectLayer.id);
		w.Put(uint8_t(m.objectLayer.type));
		for (int i = 0; i < 9; ++i) w.Put(m.objectLayer.h[i]);
		w.Put(m.objectLayer.blocks);
		w.Put(m.objectLayer.cx);
		w.Put(m.objectLayer.cy);
		// CE-WATER / C4 diagnostics tail + fit absThresholdPx (appended to CRD2; total 603 B <= 1024 B).
		w.Put(s.dynCurvature);
		w.Put(s.dynRhoTemp);
		w.Put(s.rawShare);
		w.Put(s.shearEnergy);
		w.Put(s.dipoleTB);
		w.Put(s.dipoleLR);
		const double absThrPx = (m.blocks && m.blocks->absThresholdPx > 0.0f)
			? static_cast<double>(m.blocks->absThresholdPx) : m.absThresholdPx;
		w.Put(absThrPx);
		// CRD3 tail: the grid of `blocks` (0 x 0 when the record carries none), read by P8 (CameraLabelFill::LabelsFor) from the slot.
		w.Put(int32_t(m.blocks ? m.blocks->gridW : 0));
		w.Put(int32_t(m.blocks ? m.blocks->gridH : 0));
		// CRD4 on-time block.
		w.Put(m.onTimeFlags);
		w.Put(m.p2Epoch);
		// CRD4 block section: header, the arrays present (bit order), the objects (their count is the CRD1 prefix's objects.size()).
		const CameraModel::BlockData* b = m.blocks.get();
		const uint8_t mask = BlockArrayMaskOf(m);
		const bool haveGrid = b && b->gridW > 0 && b->gridH > 0;
		const size_t cells = haveGrid ? static_cast<size_t>(b->gridW) * static_cast<size_t>(b->gridH) : 0;
		w.Put(int32_t(haveGrid ? b->gridW : 0));
		w.Put(int32_t(haveGrid ? b->gridH : 0));
		w.Put(double(haveGrid ? b->blockSize : 0.0));
		w.Put(float(haveGrid ? b->absThresholdPx : 0.0f));
		w.Put(float(haveGrid ? b->relThreshold : 0.0f));
		w.Put(mask);
		if (haveGrid)
		{
			if (mask & kBlockArrayLabel) w.Raw(b->label.data(), cells);
			if (mask & kBlockArrayResX) w.Raw(b->resX.data(), cells * sizeof(float));
			if (mask & kBlockArrayResY) w.Raw(b->resY.data(), cells * sizeof(float));
			if (mask & kBlockArrayModelX) w.Raw(b->modelX.data(), cells * sizeof(float));
			if (mask & kBlockArrayModelY) w.Raw(b->modelY.data(), cells * sizeof(float));
			if (mask & kBlockArrayObjectId) w.Raw(b->objectId.data(), cells);
			if (mask & kBlockArrayTinyMover) w.Raw(b->tinyMover.data(), cells);
			if (mask & kBlockArrayExcluded) w.Raw(b->excluded.data(), cells);
		}
		for (const CameraModel::ObjectModel& o : m.objects)
		{
			w.Put(o.id);
			w.Put(uint8_t(o.type));
			for (int i = 0; i < 9; ++i) w.Put(o.h[i]);
			w.Put(o.blocks);
			w.Put(o.cx);
			w.Put(o.cy);
		}
		assert(!w.ok || w.n == RecordPodBytesOf(m));
		return w.ok ? w.n : 0;
	}

	// The last enumerators of the two enums the slot stores as bytes (CameraMotion.h): a stored byte above them is not a
	// value of the enum. Keep these in step when an enumerator is appended.
	constexpr uint8_t kRecordPodLastModelType = uint8_t(CameraModel::ModelType::Homography);
	constexpr uint8_t kRecordPodLastReason = uint8_t(CameraModel::Reason::Disabled);

	// Decodes CRD4, CRD3, CRD2 or legacy CRD1 into `m`. CRD4 also rebuilds `blocks` (a shared_ptr<const BlockData> with the arrays the section
	// carries; null when it carries none or `withBlocks` is false), the objects, onTimeFlags and p2Epoch. A record older than CRD4 decodes with
	// `blocks` == nullptr and onTimeFlags 0 (consumers fail closed and count the miss); CRD1 leaves the v2 fields, CRD1/CRD2 leave blockGridW/H,
	// at CameraMotion defaults. `withBlocks` = false skips the block arrays' allocation (the callers that read the scalars only: the smoother, the
	// dejudder / pan readers). `usedBytes` (optional) receives the number of bytes of the encoded record (the identity-hash length).
	// False on a null/short buffer, bad magic, a ModelType / Reason byte outside its enum, or a block section that is inconsistent or larger
	// than the buffer (the target is then untouched).
	bool DecodeRecordPod(const uint8_t* in, size_t bytes, CameraModel::CameraMotion& m, bool withBlocks = true, size_t* usedBytes = nullptr);

	// What the pool keeps of the field a record was fitted from: its PROVENANCE only (origin and the P2 epoch the staleness checks read).
	// The field's content is NOT kept here: it lives in the declared product p7f_camera_fit_field (CameraFitFieldPod.h).
	struct FieldProvenance
	{
		bool have = false;
		FieldOrigin origin = FieldOrigin::Synthetic;
		bool haveP2 = false;
		uint64_t p2Epoch = 0;
	};
	inline FieldProvenance ProvenanceOf(const FieldCopy* f)
	{
		FieldProvenance p;
		if (f)
		{
			p.have = true;
			p.origin = f->origin;
			p.haveP2 = f->haveP2;
			p.p2Epoch = f->p2Epoch;
		}
		return p;
	}

	// One pool entry: the record (with its BlockData) and the provenance of the field it was fitted from.
	struct PoolEntry
	{
		uint64_t seq = ~uint64_t(0);
		std::shared_ptr<const CameraModel::CameraMotion> record;
		FieldProvenance field;
		bool committed = false;   // set only AFTER the slot publish succeeded: a late / unpublished record is never served
		// AHEAD FIT: the Indicator stamp honoured at the publish (read after the pins, AheadLane provenance). The consumers re-check it
		// against the frame's current stamp (CameraLinkCore::SealedRecord): a resync after the publish rejects the record there too.
		bool haveHonoured = false;
		VpIndicator::Stamp honoured;
		bool onTime = false;      // published into the on-time target (its Indicator judges the stamp), else the lag bridge
	};

	class CameraRecordPool
	{
	public:
		explicit CameraRecordPool(size_t ring) : m_entries(ring == 0 ? 1 : ring) {}

		size_t Ring() const { return m_entries.size(); }

		// Producer (holding the claim for `seq`). Replaces the previous tenant of the slot.
		void Put(uint64_t seq, std::shared_ptr<const CameraModel::CameraMotion> record, const FieldProvenance& field,
			const VpIndicator::Stamp* honoured = nullptr, bool onTime = false)
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			PoolEntry& e = m_entries[seq % m_entries.size()];
			e.seq = seq;
			e.record = std::move(record);
			e.field = field;
			e.committed = false;
			e.haveHonoured = honoured != nullptr;
			e.honoured = honoured ? *honoured : VpIndicator::Stamp();
			e.onTime = onTime;
		}

		// Producer: the slot publish succeeded -> readers may now see the entry.
		void Commit(uint64_t seq)
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			PoolEntry& e = m_entries[seq % m_entries.size()];
			if (e.seq == seq)
				e.committed = true;
		}

		// Reader. False when the slot holds another frame (or nothing).
		// includeUncommitted: also reads a Published-but-not-yet-Committed slot (a worker between Publish and Commit). It is for callers
		// whose precondition is that the frame is already Published/Sealed (the seal observer, FitEntryOf); the default stays committed-only.
		bool Get(uint64_t seq, PoolEntry& out, bool includeUncommitted = false) const
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			const PoolEntry& e = m_entries[seq % m_entries.size()];
			if (e.seq != seq || !e.record || (!e.committed && !includeUncommitted))
				return false;
			out = e;
			return true;
		}

		// Producer: drop the entry of `seq` (its publish was late: the record must never be served).
		void Erase(uint64_t seq)
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			PoolEntry& e = m_entries[seq % m_entries.size()];
			if (e.seq == seq)
				e = PoolEntry();
		}

		void Clear()
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			for (PoolEntry& e : m_entries)
				e = PoolEntry();
		}

	private:
		mutable std::mutex m_mutex;
		std::vector<PoolEntry> m_entries;
	};
}
