// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// repair.grain_split GrainGuardGlsl: the GLSL form of the shared grain guard unit (GrainGuard.h, kUnitVersion 2).
//
// Defines() emits the unit's constants (the GrainGuard.h values, one formatting: VpvGpu::Define); Functions() is the
// law as GLSL, written against those defines:
//
//     float gs_guard_violation(float o[7])          GrainSplit::Guard::Violation (pooled sums s[0..6])
//     float gs_guard_addback(float o0, float o2)    GrainSplit::Guard::AddBack (only s[0] and s[2] are read)
//     bool  gs_guard_step(float v, float fall, float rise, inout float on, inout float weight)
//                                                   GrainSplit::Guard::Step (on is 0 / 1; returns true on a trip)
//
// A reader prepends Defines() + Functions() to the passes that judge the guard. temporal_detail is the first reader
// (15b A4, coreplan-C10-15b-PC-grain.md). Header-only, C++14, no Windows headers.
#pragma once

#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/GrainGuard.h>

#include <string>

namespace GrainSplit
{
	namespace Guard
	{
		inline std::string Defines()
		{
			return VpvGpu::Define("GS_GUARD_MAX_SHARE", kMaxShare) + VpvGpu::Define("GS_GUARD_ADDBACK_MIN", kAddBackMin) +
				VpvGpu::Define("GS_GUARD_DROP_TRIP", kDropTrip) + VpvGpu::Define("GS_GUARD_RISE_TRIP", kRiseTrip) +
				VpvGpu::Define("GS_GUARD_FREEZE_TRIP", kFreezeTrip) + VpvGpu::Define("GS_GUARD_RELEASE", kRelease) +
				VpvGpu::Define("GS_GUARD_NONFINITE_V", kNonFiniteViolation);
		}

		inline const char* Functions()
		{
			return R"GLSL(
bool gs_guard_nonfinite(float x)
{
    return (floatBitsToUint(x) & 0x7fffffffu) >= 0x7f800000u;
}
float gs_guard_violation(float o[7])
{
    for (int i = 0; i < 7; i++) {
        if (gs_guard_nonfinite(o[i])) return GS_GUARD_NONFINITE_V;
    }
    if (o[0] < 0.0 || o[1] < 0.0 || o[5] < 0.0 || o[6] < 0.0) return GS_GUARD_NONFINITE_V;
    float v = 0.0;
    if (o[0] > 1e-9) {
        float L = sqrt(o[1] / o[0]);
        float drop = max(1.0 - L, -o[2] / o[0]);
        v = max(drop / GS_GUARD_DROP_TRIP, (L - 1.0) / GS_GUARD_RISE_TRIP);
        if (o[5] > 1e-9 && o[6] > 1e-9 && o[1] > 1e-9) {
            float freeze = o[4] / sqrt(o[1] * o[6]) - o[3] / sqrt(o[0] * o[5]);
            v = max(v, freeze / GS_GUARD_FREEZE_TRIP);
        }
    }
    return gs_guard_nonfinite(v) ? GS_GUARD_NONFINITE_V : v;
}
float gs_guard_addback(float o0, float o2)
{
    if (gs_guard_nonfinite(o0) || gs_guard_nonfinite(o2) || !(o0 > 1e-9)) return 0.0;
    float kk = -o2 / o0;
    if (gs_guard_nonfinite(kk)) return 0.0;
    return kk > GS_GUARD_ADDBACK_MIN ? min(1.0, kk) : 0.0;
}
bool gs_guard_step(float v, float fall, float rise, inout float on, inout float weight)
{
    float f = (!gs_guard_nonfinite(fall) && fall > 0.0) ? fall : 0.0;
    float r = (!gs_guard_nonfinite(rise) && rise > 0.0) ? rise : 0.0;
    if (gs_guard_nonfinite(weight)) weight = 0.0;
    bool trip = false;
    float target = 1.0;
    if (gs_guard_nonfinite(v) || gs_guard_nonfinite(on)) {
        if (!(on > 0.5)) { on = 1.0; trip = true; }
        target = 0.0;
    } else {
        if (!(on > 0.5) && v > 1.0) { on = 1.0; trip = true; }
        else if (on > 0.5 && v < GS_GUARD_RELEASE) on = 0.0;
        target = on > 0.5 ? (v > 1.0 ? weight / v : weight) : 1.0;
    }
    weight += clamp(target - weight, -f, r);
    weight = gs_guard_nonfinite(weight) ? 0.0 : clamp(weight, 0.0, 1.0);
    return trip;
}
)GLSL";
		}
	}
}
