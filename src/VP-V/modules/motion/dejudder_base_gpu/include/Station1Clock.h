// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <string>

namespace VpV::DejudderBaseGpu {

// Clean boundary contract from Station 1 to Stations 2..7 ("one module, two uses"):
// Stations 2..7 receive ONLY the effective moment and stencil availability — NEVER
// source/display rates, cadence, clock state, or caller reason (de-judder vs interpolator).
struct StationMoment {
    double s_eff = 0.0;                 // in [0.0, 0.5] after closest-frame mirroring
    bool mirrored = false;              // true when closest frame was B (slot_A holds pair_k + 1)
    bool passthrough = false;           // true when closest source frame (slot_A) passes untouched
    uint32_t avail_mask = 0u;           // bit0=A, bit1=B, bit2=K, bit3=N
    int32_t active_frame_count = 0;     // 2, 3, or 4
};

// Station 1 — Time output matching dj-base/contracts.py:TimeOutput.
struct Station1TimeDecision {
    int32_t pair_k = 0;
    double s_requested = 0.0;
    double s_eff = 0.0;                 // in [0.0, 0.5] after closest-frame mirroring
    bool mirrored = false;              // true when s_requested > 0.5
    int32_t base_frame_idx = 0;         // closest source frame (pair_k or pair_k + 1)
    bool passthrough = false;           // true when source frame passes untouched bit-for-bit
    bool abstained = false;             // true when source & display rates are within 0.25% (module abstains)
    int32_t passthrough_frame_idx = -1; // valid when passthrough == true (always == base_frame_idx)
    std::string clock_state = "direct"; // "direct" | "locked" | "drifting" | "no rhythm" | "unlocked" | "abstained"
    double tolerance_ms = 4.0;
    double source_hz = 0.0;

    // Effective stencil availability bitmask (bit0=A(k), bit1=B(k+1), bit2=K(k-1), bit3=N(k+2))
    // and mapped physical source frame indices for graceful 4 -> 3 -> 2 step-down without waiting.
    uint32_t avail_mask = 0u;
    int32_t phys_frame_indices[4] = { -1, -1, -1, -1 };
    int32_t active_frame_count = 0;

    StationMoment ToStationMoment() const {
        StationMoment m{};
        m.s_eff = s_eff;
        m.mirrored = mirrored;
        m.passthrough = passthrough;
        m.avail_mask = avail_mask;
        m.active_frame_count = active_frame_count;
        return m;
    }
};

// Exact port of dj-base/stations/station1_time.py:Clock.
// Absolute rhythm clock for ANY measured (source_hz, display_hz) pair — zero hardcoded
// cadence/rhythm tables, never chains errors from frame to frame.
class Station1Clock {
public:
    Station1Clock(
        double source_hz,
        double display_hz,
        double quick = 0.01,
        double px = 0.5,
        int32_t most = 12,
        double near = 2.5e-3,
        double tolerance_ms = 4.0);

    void Reset();

    struct TickResult {
        int32_t film_frame_k = 0;
        double shift_s = 0.0;
        std::string state;
    };

    TickResult Show(int64_t refresh_n, double offset_sec = 0.0, double motion_px = 0.0);

    bool HasGrid() const { return has_grid_; }
    bool IsAbstained() const { return abstained_; }
    int32_t GridNum() const { return grid_num_; }
    int32_t GridDen() const { return grid_den_; }
    int32_t VetoedCount() const { return vetoed_; }
    double SourceHz() const { return film_hz_; }
    double FilmHz() const { return film_hz_; }
    double DisplayHz() const { return display_hz_; }

private:
    double film_hz_ = 0.0;
    double display_hz_ = 0.0;
    double quick_ = 0.01;
    double px_ = 0.5;
    double ideal_ = 0.0;
    bool abstained_ = false;
    bool has_grid_ = false;
    int32_t grid_num_ = 0;
    int32_t grid_den_ = 1;
    double tolerance_ms_ = 4.0;
    bool has_pos_ = false;
    double pos_ = 0.0;
    int64_t last_n_ = 0;
    std::string state_ = "no rhythm";
    int32_t vetoed_ = 0;
};

// Effective snap tolerance in source frames (Added 11:10 — replaces Added 10:55):
//   - Rhythm LOCKED on its grid (locked_on_grid && grid_num > 0):
//       min(tolerance_ms * film_hz / 1000, 0.25 / grid_num)
//   - Rhythm DRIFTING, unlocked, or none (when display_hz > 0):
//       min(tolerance_ms * film_hz / 1000, 0.02 * (film_hz / display_hz))
//   - Otherwise (missing display_hz and not locked on grid): returns 0.0 (fails closed;
//     never silently falls back to legacy uncapped tolerance_ms pulling).
double EffectiveClockToleranceFrames(
    double tolerance_ms,
    double film_hz,
    int32_t grid_num = 0,
    double display_hz = 0.0,
    bool locked_on_grid = true);

// Station 1 resolver matching dj-base/stations/station1_time.py:run_station1_time.
// Single decision point: when clock_state != "direct", Station1Clock::Show already
// decided snapping and ResolveStation1Time will NOT snap a second time (only exact
// s <= 1e-7 / s >= 1 - 1e-7 pass through).
// Supports clean 4 -> 3 -> 2 frame step-down when k+2 (or k-1) is unavailable in the queue:
//   queue_ahead_frames >= 2 (step == 1) -> uses up to 4 frames {k-1, k, k+1, k+2}
//   queue_ahead_frames == 1 (step == 2) -> steps down cleanly to 3 frames {k-1, k, k+1} (no k+2 wait)
//   queue_ahead_frames == 0 / cut (step == 3) -> steps down cleanly to 2 frames {k, k+1}
Station1TimeDecision ResolveStation1Time(
    int32_t source_lo,
    int32_t source_hi,
    int32_t pair_k,
    double s_requested,
    double time_tolerance_ms,
    double film_hz,
    int32_t step = 1,
    const std::string& clock_state = "direct",
    int32_t grid_num = 0,
    double display_hz = 0.0);

} // namespace VpV::DejudderBaseGpu
