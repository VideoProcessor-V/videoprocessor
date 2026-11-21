// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// CE lane A (K7-2): the sigma-delta (dither vectors) camera ask, as one free function the renderer-side .inl calls, so the logic is
// reachable without a renderer. PrepareDitherCamera asks the directory's consumer for P8 of B (the field's end frame) with the
// pair-start check A (audit S5); NoteRun then counts a pass that was given labels but did not apply them (never silent).
// Camera-type-free. C++14. Render thread.

#include <VP-V/modules/repair/CameraConsumerInterface.h>

#include <cstdint>

namespace VpRepair
{
	struct DitherCameraAsk
	{
		ICameraConsumer* consumer = nullptr;
		const CameraConsumerInput* input = nullptr;   // non-null only when Prepare answered Applied (then points at `out`)

		// After the pass ran: `cameraApplied` is whether the pass really used the labels. Labels given but not applied = failed pass.
		void NoteRun(bool cameraApplied) const
		{
			if (consumer && input && !cameraApplied)
				consumer->NotePassFailed(CameraConsumerKind::DitherVectors);
		}
	};

	// directory null (no camera state) or no consumer for this host or any non-Applied outcome: input stays null (today's call).
	inline DitherCameraAsk PrepareDitherCamera(ICameraConsumerDirectory* directory, const void* host, uint64_t pairA, uint64_t sourceB,
		CameraConsumerInput& out)
	{
		DitherCameraAsk ask;
		if (directory)
			ask.consumer = directory->ConsumersFor(host);
		if (ask.consumer &&
			ask.consumer->Prepare(CameraConsumerKind::DitherVectors, sourceB, out, pairA) == CameraConsumerOutcome::Applied)
			ask.input = &out;
		return ask;
	}
}
