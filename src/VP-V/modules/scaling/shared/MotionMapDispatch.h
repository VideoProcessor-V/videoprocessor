// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// scaling.shared internal dispatch seam for the shared motion-adapted factor map shader
// (MOTION_BODY in AdaptiveDownscale.cpp). Shared by AdaptiveDownscale (end placement) and
// Route4k (pre-render 4K placement) without adding any header lines to Bill-included TUs.
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

namespace AdaptiveDownscale
{
	struct MotionMapPass
	{
		pl_tex field = nullptr;
		pl_tex frameTrust = nullptr;
		pl_tex state = nullptr;
		pl_tex mapIn = nullptr;
		pl_tex mapOut = nullptr;
		pl_tex refined = nullptr;
		pl_tex focusTex = nullptr;   // Wave-2 P17 kFocusMap 2-channel (defocus, confidence) folded into MOTION_BODY
		float minTrustedShare = 0.25f;
		bool first = false;
		float cropH = 0.0f;
		float frameSeconds = 1.0f / 24.0f;   // GENERAL-REF: default frame period when caller omits measured cadence
		float speedLo = 0.1f;
		float speedHi = 0.4f;
		float motionFloor = 0.0f;
		float smoothMs = 250.0f;
		float fieldBlockPx = 16.0f;
		float fieldVecScale = 1.0f;
		float refinedBlockPx = 8.0f;
		pl_rect2df sourceCrop{};
		pl_rect2df prevSourceCrop{};
	};

	bool DispatchMotionMap(pl_dispatch dispatch, const MotionMapPass& pass);
}
