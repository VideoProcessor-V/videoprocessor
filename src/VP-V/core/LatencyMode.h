// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>

// Pure latency-mode vocabulary shared by AdmissionTable, VectorDemand, and VpvRendererFields
// without pulling in AdmissionTable.h -> LaneSpareWork.h -> LaneRunner.h. Pure C++14.
namespace VpSkeleton {
namespace Admission {

enum class LatencyMode : uint8_t { Standard = 0, AvrSafe, Games, Competitive };

inline const char* LatencyModeName(LatencyMode m)
{
    switch (m) {
    case LatencyMode::Standard: return "standard";
    case LatencyMode::AvrSafe: return "AVR-safe";
    case LatencyMode::Games: return "games";
    case LatencyMode::Competitive: return "competitive";
    }
    return "?";
}

}  // namespace Admission
}  // namespace VpSkeleton
