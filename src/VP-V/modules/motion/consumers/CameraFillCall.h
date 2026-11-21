// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// K8-2 (C4): the de-judder host's one call after a pair's field is ready (estimated now, or consumed from the ahead estimate): ask the
// camera extension (Query vpv.camera_fill.v1) for the pair's camera product and, when it is there, let the matcher fill its untrusted
// blocks from it. Camera off (the default) = FillFor is null: no read, no pass, the field is exactly today's. A camera that is late,
// stale, not this pair's (a gap / resync) or without labels, or a failed pass, leaves the field as measured and is counted in the
// camera status (CameraFillSource: ConsumerFact::late). Render thread. C++14.

#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/motion/consumers/CameraFillInterface.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>

#include <cstdint>

namespace VpMotion
{
	inline CameraFillOutcome ApplyCameraFill(const void* host, Dejudder::MotionWarp& warp, uint64_t pairSeq)
	{
		ICameraFillDirectory* directory = static_cast<ICameraFillDirectory*>(Vpv::Hub::ExtensionHub::Instance().Query(kCameraFillQueryId));
		ICameraFill* fill = directory ? directory->FillFor(host) : nullptr;
		if (!fill)
			return CameraFillOutcome::Off;
		CameraFillInput in;
		const CameraFillOutcome outcome = fill->Prepare(pairSeq, in);
		if (outcome != CameraFillOutcome::Applied)
			return outcome;
		Dejudder::CameraFill cf;
		cf.labels = in.labels;
		cf.gridW = in.gridW;
		cf.gridH = in.gridH;
		cf.weight = in.weight;
		cf.prefer = in.prefer;
		cf.absThr = in.absThr;
		cf.relThr = in.relThr;
		for (int i = 0; i < 4; ++i)
			cf.picture[i] = in.picture[i];
		if (!warp.FillFromCamera(cf))
		{
			fill->NotePassFailed();
			return CameraFillOutcome::NoRecord;
		}
		return CameraFillOutcome::Applied;
	}
}
