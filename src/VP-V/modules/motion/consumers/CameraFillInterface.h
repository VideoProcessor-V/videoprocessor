// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// K8-2 (C4): what the de-judder host asks the camera extension for, once per estimated source pair, to fill the matcher's untrusted
// blocks from the camera model (rule 21: the ONE camera product, P8 labels of the pair; the filler never fits its own). Query
// kCameraFillQueryId answers an ICameraFillDirectory; FillFor(host) is null when that renderer has no camera state. Render thread.
// Off (camera_use_filler off, the default) and every miss give Off / NoRecord / NoLabels: the host runs no pass and the matcher's
// field is exactly today's. C++14, no camera types.

#include <libplacebo/gpu.h>

#include <cstdint>

namespace VpMotion
{
	constexpr const char* kCameraFillQueryId = "vpv.camera_fill.v1";

	// Why a pair was or was not filled from the camera. NoRecord / NoLabels are the visible fallback (late, stale, not the camera's
	// pair after a gap / resync, no P8): counted and shown under the camera status, never silent.
	enum class CameraFillOutcome : uint8_t { Off, Applied, NoRecord, NoLabels };

	struct CameraFillInput
	{
		pl_tex labels = nullptr;        // P8: rgba32f per block (modelX, modelY, |residual|, code), grid gridW x gridH (the 16 px source grid)
		int gridW = 0, gridH = 0;
		float weight = 0.0f;            // the consumer's blend weight (0 = today's value)
		int prefer = 0;                 // the policy's prefer-model-when-it-agrees flag (a fill pass only takes untrusted blocks)
		float absThr = 0.0f, relThr = 0.0f;
		int picture[4] = { 0, 0, 0, 0 };   // the record's active picture in source px: left, top, right, bottom (exclusive)
	};

	class ICameraFill
	{
	public:
		virtual ~ICameraFill() {}
		// `pairSeq` = the source frame A of the pair just estimated.
		virtual CameraFillOutcome Prepare(uint64_t pairSeq, CameraFillInput& out) = 0;
		// The host's fill pass failed after an Applied Prepare (the field is as measured): counted with the misses, never silent.
		virtual void NotePassFailed() = 0;
	};

	class ICameraFillDirectory
	{
	public:
		virtual ~ICameraFillDirectory() {}
		virtual ICameraFill* FillFor(const void* host) = 0;
	};
}
