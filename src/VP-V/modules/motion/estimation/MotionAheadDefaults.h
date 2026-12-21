// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Pure-CPU default constants shared by MotionAhead.h and VpvRendererFields.h
// without pulling in GeneralRateLog.h / DebugLog.h / Windows.h. Pure C++14.
namespace MotionAhead
{
	constexpr int kMaxDepth = 4;
	constexpr int kDefaultDepth = 4;
	constexpr int kMaxGeneralDepth = 16;
}
