// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "../include/Station1Clock.h"

#include <algorithm>
#include <cmath>

namespace VpV::DejudderBaseGpu {

Station1Clock::Station1Clock(
    double film_hz,
    double display_hz,
    double quick,
    double px,
    int32_t most,
    double near,
    double tolerance_ms)
    : film_hz_(film_hz)
    , display_hz_(display_hz)
    , quick_(quick)
    , px_(px)
    , tolerance_ms_(tolerance_ms) {
    if (film_hz_ > 0.0 && display_hz_ > 0.0) {
        ideal_ = film_hz_ / display_hz_;
        const double r = 1.0 / ideal_;
        for (int32_t q = 1; q <= most; ++q) {
            const int32_t num = static_cast<int32_t>(std::llround(r * static_cast<double>(q)));
            if (num > 0) {
                const double ratio_err = std::fabs((static_cast<double>(num) / static_cast<double>(q)) / r - 1.0);
                if (ratio_err < near) {
                    has_grid_ = true;
                    grid_num_ = num;
                    grid_den_ = q;
                    break;
                }
            }
        }
    }
    state_ = has_grid_ ? "locked" : "no rhythm";
}

void Station1Clock::Reset() {
    has_pos_ = false;
    pos_ = 0.0;
    last_n_ = 0;
    vetoed_ = 0;
    state_ = has_grid_ ? "locked" : "no rhythm";
}

double EffectiveClockToleranceFrames(double tolerance_ms, double film_hz, int32_t grid_num) {
    if (tolerance_ms <= 0.0 || film_hz <= 0.0) {
        return 0.0;
    }
    const double tol_frames = (tolerance_ms / 1000.0) * film_hz;
    if (grid_num > 0) {
        const double quarter_step = 0.25 / static_cast<double>(grid_num);
        return std::min(tol_frames, quarter_step);
    }
    return tol_frames;
}

Station1Clock::TickResult Station1Clock::Show(int64_t refresh_n, double offset_sec, double motion_px) {
    const double true_pos = static_cast<double>(refresh_n) * ideal_ + offset_sec * film_hz_;
    double p = true_pos;
    const int32_t active_grid_num = (has_grid_ && tolerance_ms_ > 0.0) ? grid_num_ : 0;

    if (!has_grid_ || tolerance_ms_ <= 0.0) {
        p = true_pos;
        state_ = has_grid_ ? "unlocked" : "no rhythm";
    } else {
        const double h = 1.0 / static_cast<double>(grid_num_);
        const double line = std::round(true_pos / h);
        double target = line * h;
        const double tol_frames = EffectiveClockToleranceFrames(tolerance_ms_, film_hz_, grid_num_);
        if (std::fabs(true_pos - target) > std::max(tol_frames, 0.5 * h + 1e-12)) {
            target = true_pos;
        }
        if (!has_pos_ || refresh_n <= last_n_) {
            p = target;
            state_ = "locked";
        } else {
            const double a = pos_ + static_cast<double>(refresh_n - last_n_) * ideal_;
            const double soft = quick_ * ideal_;
            const double hard = px_ / std::max(motion_px, 1e-9);
            const double lim = std::min(soft, hard);
            const double d = target - a;
            if (std::fabs(d) <= lim) {
                p = target;
                state_ = "locked";
            } else {
                p = a + std::copysign(lim, d);
                state_ = "drifting";
                if (hard < soft) {
                    ++vetoed_;
                }
            }
        }
    }

    has_pos_ = true;
    pos_ = p;
    last_n_ = refresh_n;

    const int32_t k = static_cast<int32_t>(std::floor(p + 1e-9));
    const double s = p - static_cast<double>(k);

    // Never snap during "drifting": doing so would bypass the pixel-motion veto (px / motion_px).
    if (state_ != "drifting" && tolerance_ms_ > 0.0 && film_hz_ > 0.0) {
        const double tol_frames = EffectiveClockToleranceFrames(tolerance_ms_, film_hz_, active_grid_num);
        if (s <= tol_frames) {
            return { k, 0.0, state_ };
        }
        if ((1.0 - s) <= tol_frames) {
            return { k + 1, 0.0, state_ };
        }
    }
    return { k, (s < 1e-7 ? 0.0 : s), state_ };
}

Station1TimeDecision ResolveStation1Time(
    int32_t source_lo,
    int32_t source_hi,
    int32_t pair_k,
    double s_requested,
    double time_tolerance_ms,
    double film_hz,
    int32_t step,
    const std::string& clock_state,
    int32_t grid_num) {
    Station1TimeDecision out{};
    out.pair_k = pair_k;
    out.s_requested = s_requested;
    out.tolerance_ms = std::max(0.0, time_tolerance_ms);
    out.source_hz = film_hz;
    out.clock_state = clock_state;

    // Single decision point: when clock_state != "direct", Station1Clock::Show already
    // applied the locked-rhythm tolerance; never snap a second time here.
    if (s_requested <= 1e-7) {
        out.passthrough = true;
        out.passthrough_frame_idx = pair_k;
    } else if (s_requested >= 1.0 - 1e-7) {
        out.passthrough = true;
        out.passthrough_frame_idx = pair_k + 1;
    } else if (clock_state == "direct" && out.tolerance_ms > 0.0 && film_hz > 0.0) {
        const double tol_frac = EffectiveClockToleranceFrames(out.tolerance_ms, film_hz, grid_num);
        if (s_requested <= tol_frac) {
            out.passthrough = true;
            out.passthrough_frame_idx = pair_k;
        } else if ((1.0 - s_requested) <= tol_frac) {
            out.passthrough = true;
            out.passthrough_frame_idx = pair_k + 1;
        }
    }

    out.mirrored = (s_requested > 0.5);
    out.s_eff = out.mirrored ? (1.0 - s_requested) : s_requested;
    out.base_frame_idx = out.mirrored ? (pair_k + 1) : pair_k;

    // Clean 4 -> 3 -> 2 step-down matching frozen_L12 steps.py:View & MirroredSource:
    //   step == 1 -> [source_lo .. min(source_hi, pair_k + 2)]  (up to 4 frames)
    //   step == 2 -> [source_lo .. min(source_hi, pair_k + 1)]  (3 frames, no wait for k+2)
    //   step >= 3 -> [pair_k    .. min(source_hi, pair_k + 1)]  (2 frames, immediate draw)
    const int32_t v_lo = (step < 3) ? source_lo : pair_k;
    const int32_t v_hi = std::min(source_hi, (step == 1) ? (pair_k + 2) : (pair_k + 1));

    const int32_t eff_lo = out.mirrored ? (2 * pair_k + 1 - v_hi) : v_lo;
    const int32_t eff_hi = out.mirrored ? (2 * pair_k + 1 - v_lo) : v_hi;

    // Candidate order matches Station 5 priority: slot0 = A(k), slot1 = B(k+1), slot2 = K(k-1), slot3 = N(k+2).
    const int32_t eff_cand[4] = { pair_k, pair_k + 1, pair_k - 1, pair_k + 2 };
    out.avail_mask = 0u;
    out.active_frame_count = 0;
    for (int c = 0; c < 4; ++c) {
        const int32_t e = eff_cand[c];
        if (e >= eff_lo && e <= eff_hi) {
            const int32_t phys = out.mirrored ? (2 * pair_k + 1 - e) : e;
            if (phys >= source_lo && phys <= source_hi) {
                out.avail_mask |= (1u << static_cast<uint32_t>(c));
                out.phys_frame_indices[c] = phys;
                ++out.active_frame_count;
            }
        }
    }
    return out;
}

} // namespace VpV::DejudderBaseGpu
