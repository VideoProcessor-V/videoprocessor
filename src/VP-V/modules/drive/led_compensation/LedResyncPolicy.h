// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/Indicator.h>

#include <cstdint>

// Dynamic Drive reader policy for resync_event = on (Q0-A). The renderer's LED call site reaches it
// through LedDrive::DynamicDriveFrame::OnResync, so this is the one copy of the policy. FULL has
// priority: it restarts the module through LedDriveModule::OnSourceRestart (read, not changed): the
// look-ahead starts over, the GAIN IS HELD at its last value until the new source's first
// measurement, CNTR goes to its safe baseline at once and the CNTR assist's ceiling, bias, hold and
// cut recovery are dropped, so the old source's CNTR is never held above the new source's need.
// Compensate only (OnSourceRestart returns early otherwise). Without FULL, TIMING restarts only the
// frame-period smoothing (ResetPeriodSmoothing). MINOR (continuity) is Hold: nothing is done.
//
// A template over the module type so the header needs no LedDriveModule include.
namespace VpResync {

enum class ResyncAction { None, Restart, PeriodReset };

// What was applied. sourceRateHz 0 = unknown.
template <class LedModule>
inline ResyncAction ApplyToLed(LedModule& led, VpIndicator::CounterMask changed, uint64_t seq, double sourceRateHz)
{
    if ((changed & VpIndicator::Bit(VpIndicator::kFull)) != 0)
    {
        led.OnSourceRestart(seq, sourceRateHz);
        return ResyncAction::Restart;
    }
    if ((changed & VpIndicator::Bit(VpIndicator::kTiming)) != 0)
    {
        led.ResetPeriodSmoothing(sourceRateHz);
        return ResyncAction::PeriodReset;
    }
    return ResyncAction::None;
}

} // namespace VpResync
