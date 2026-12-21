// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// GPU-stage motion-sample handle wrapper (render-thread non-owning pl_tex handles).
// Pure-CPU files must include MotionSampleMeta.h instead.

#include <VP-V/modules/motion/estimation/MotionSampleMeta.h>
#include <libplacebo/gpu.h>

namespace VpMotion
{
	struct MotionSampleGpu
	{
		MotionSampleMeta meta;
		pl_tex fwd = nullptr;
		pl_tex bwd = nullptr;
		pl_tex trust = nullptr;
	};
}
