// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Scene camera (CAMERA-BUILD-SPEC-2, Step 2): input contract for feeding the scene camera
// strictly from the matcher's own shared hinted NVIDIA optical-flow pair (no second NVOF
// request, no Flow::camera).
//
// Units (Spec Section 3):
//   - NVIDIA vectors: 240 x 135 cells, S10.5 half-size px -> 1080p px via (raw / 32.0f) * 2.0f,
//     packed as float4(fwd.x, fwd.y, bwd.x, bwd.y).
//   - Half pictures: 960 x 540, 8-bit luma (Flow::lumaFrom / Flow::lumaTo), uploaded once per
//     new picture (both frames uploaded after a clear/reset).
//   - Matcher field: 120 x 68 blocks; scene camera operates on rows 0..66 (67 rows) and leaves
//     row 68 (index 67) untouched.
#pragma once

#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/scene_camera/CardCameraRunner.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace VpSceneCamera
{
	// Exact S10.5 half-resolution flow value to 1080p reference pixels (Spec Section 3: raw / 32 * 2 = px).
	static constexpr float kNvofS105ToRefPx = 2.0f / 32.0f;
	static constexpr int kMatcherFieldCols = 120;
	static constexpr int kMatcherFieldRows = 68;
	static constexpr int kMatcherUntouchedRow = 67;   // 0-based index of row 68 (120 x 68 grid; 67 active rows)

	// Returns true when a shared MotionAhead::Flow carries all inputs needed by the scene camera
	// (240 x 135 forward & backward vectors + 960 x 540 8-bit lumaFrom & lumaTo).
	inline bool FlowHasSceneCameraInputs(const MotionAhead::Flow* flow) noexcept
	{
		if (flow == nullptr)
			return false;
		if (flow->halfW != kHalfWidth || flow->halfH != kHalfHeight)
			return false;
		if (flow->gridW != kNvofCols || flow->gridH != kNvofRows)
			return false;
		const size_t expectedVecInts = static_cast<size_t>(kNvofCellCount) * 2u;
		if (flow->forward.size() < expectedVecInts || flow->backward.size() < expectedVecInts)
			return false;
		const size_t expectedLumaBytes = static_cast<size_t>(kHalfWidth) * static_cast<size_t>(kHalfHeight);
		if (!flow->lumaFrom || !flow->lumaTo)
			return false;
		if (flow->lumaFrom->size() != expectedLumaBytes || flow->lumaTo->size() != expectedLumaBytes)
			return false;
		return true;
	}

	// Converts raw S10.5 forward and backward NVOF fields (gridW x gridH, interleaved x, y)
	// into float4(fwd.x, fwd.y, bwd.x, bwd.y) in 1080p reference pixels (Spec Section 3).
	inline bool ConvertNvofS105PairToRefPx(
		const int16_t* fwd,
		const int16_t* bwd,
		int cellCount,
		float* outVec4) noexcept
	{
		if (!fwd || !bwd || !outVec4 || cellCount <= 0)
			return false;
		for (int i = 0; i < cellCount; ++i)
		{
			const size_t src = static_cast<size_t>(i) * 2u;
			const size_t dst = static_cast<size_t>(i) * 4u;
			outVec4[dst + 0u] = static_cast<float>(fwd[src + 0u]) * kNvofS105ToRefPx;
			outVec4[dst + 1u] = static_cast<float>(fwd[src + 1u]) * kNvofS105ToRefPx;
			outVec4[dst + 2u] = static_cast<float>(bwd[src + 0u]) * kNvofS105ToRefPx;
			outVec4[dst + 3u] = static_cast<float>(bwd[src + 1u]) * kNvofS105ToRefPx;
		}
		return true;
	}

	// Tracks which 960 x 540 8-bit luma plane currently occupies each of the 5 ring slots so each
	// new picture is uploaded and preprocessed (BlurX, BlurY, Slope) at most once. After Reset()
	// (cut / gap / seek / size / picture-area change), both from and to are marked needing upload.
	class HalfLumaUploadTracker
	{
	public:
		struct SlotKey
		{
			bool occupied = false;
			uint64_t sequence = 0;
			const uint8_t* dataPtr = nullptr; // PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 half-picture pointer identity
		};

		void Reset() noexcept
		{
			for (size_t i = 0; i < slots_.size(); ++i)
				slots_[i] = SlotKey{};
		}

		bool NeedsUpload(int slot, uint64_t sequence, const uint8_t* dataPtr) const noexcept // PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 upload deduplication
		{
			if (slot < 0 || slot >= kRingSlots || dataPtr == nullptr)
				return true;
			const SlotKey& cur = slots_[static_cast<size_t>(slot)];
			if (!cur.occupied)
				return true;
			if (sequence != 0 && cur.sequence != 0)
				return cur.sequence != sequence;
			return cur.dataPtr != dataPtr;
		}

		void MarkUploaded(int slot, uint64_t sequence, const uint8_t* dataPtr) noexcept // PRECISION-OK NVOF-8BIT: CAMERA-BUILD-SPEC-2 s3 upload deduplication
		{
			if (slot < 0 || slot >= kRingSlots)
				return;
			SlotKey& dst = slots_[static_cast<size_t>(slot)];
			dst.occupied = (dataPtr != nullptr);
			dst.sequence = sequence;
			dst.dataPtr = dataPtr;
		}

	private:
		std::array<SlotKey, kRingSlots> slots_{};
	};
}
