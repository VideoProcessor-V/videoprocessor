// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Shared libplacebo compute helpers promoted to core/VpvGpuPassPl.h; this header retains the
// allow-listed Ensure texture-recreation helper for grain_split / repair / scaling callers.
#pragma once

#include <VP-V/core/VpvGpuPassPl.h>

namespace VpvGpu
{
	inline bool Ensure(pl_gpu gpu, pl_tex& tex, int w, int h, pl_fmt fmt, bool blitSrc = false)
	{
		const pl_tex_params tp = MakeStorablePlaneParams(w, h, fmt, false, blitSrc);
		return fmt && pl_tex_recreate(gpu, &tex, &tp);
	}
}
