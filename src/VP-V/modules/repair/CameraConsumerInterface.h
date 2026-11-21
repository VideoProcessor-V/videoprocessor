// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// CE lane A (K5-2 / K6 / K7): what the repair-side camera consumers (grain map, detail pulse, texture restore, dither vectors,
// debander) ask the camera extension for, once per source frame. Rule 21: the ONE camera product (P8 labels of the frame); a
// consumer never fits its own. Query kCameraConsumerQueryId answers an ICameraConsumerDirectory; ConsumersFor(host) is null when
// that renderer has no camera state, or when every consumer is off (camera default off: no pass, no read, today's output).
// Every miss (late, stale, no P8) gives NoRecord / NoLabels: counted per consumer and shown under the camera status, never silent.
// Camera-type-free (the consumer modules include this header, not the camera link). C++14. Render thread.

#include <libplacebo/gpu.h>

#include <cstdint>

namespace VpRepair
{
	constexpr const char* kCameraConsumerQueryId = "vpv.camera_consumers.v1";

	enum class CameraConsumerKind : uint8_t { GrainMap, DetailPulse, TextureRestore, DitherVectors, Debander, Count };

	enum class CameraConsumerOutcome : uint8_t { Off, Applied, NoRecord, NoLabels };

	// Audit S6 (no silent fallbacks): a consumer kind whose switch may be on but that has no vector site to apply the camera to
	// (never calls Prepare). Its status row must say so instead of reading as an effective 0-late consumer. Today: DetailPulse (its
	// residual stabiliser has no vector warp; recorded dependency, 102b A2 / Q-CE10). The status shows the note; null = applicable.
	inline const char* CameraConsumerNotApplicable(CameraConsumerKind k)
	{
		return k == CameraConsumerKind::DetailPulse ? "camera: not applicable (no motion step yet)" : nullptr;
	}

	struct CameraConsumerInput
	{
		pl_tex labels = nullptr;           // P8: rgba32f per block (modelX, modelY, |residual|, code), grid gridW x gridH (16 px source grid)
		int gridW = 0, gridH = 0;
		float weight = 0.0f;               // the consumer's blend weight (0 = today's value)
		int prefer = 0;                    // the policy's prefer-model-when-it-agrees flag
		float absThr = 0.0f, relThr = 0.0f;
		int picture[4] = { 0, 0, 0, 0 };   // the record's active picture in source px: left, top, right, bottom (exclusive)
	};

	class ICameraConsumer
	{
	public:
		virtual ~ICameraConsumer() {}
		// `sourceSeq` = the source frame the consumer is about to process. Off / NoRecord / NoLabels: the consumer runs its
		// uncompensated variant (visible, see the status rows).
		// `pairFrom` (audit S5): the frame the consumer's own field starts from (the dither vectors: A). When non-zero and the record's
		// pair starts elsewhere (a drop / repeat made the ahead pair differ from the live pair), the answer is NoRecord, counted:
		// the model vector must have the span of the field it replaces. 0 = no check.
		virtual CameraConsumerOutcome Prepare(CameraConsumerKind kind, uint64_t sourceSeq, CameraConsumerInput& out,
			uint64_t pairFrom = 0) = 0;
		// The consumer's pass failed after an Applied Prepare (output as without the camera): counted with the misses.
		virtual void NotePassFailed(CameraConsumerKind kind) = 0;
	};

	class ICameraConsumerDirectory
	{
	public:
		virtual ~ICameraConsumerDirectory() {}
		virtual ICameraConsumer* ConsumersFor(const void* host) = 0;
	};
}
