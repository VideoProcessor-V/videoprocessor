// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>

namespace VpV::DejudderBaseGpu {

enum class MotionSourceKind : uint32_t {
    Raw = 0,
    Repaired = 1,
};

// Exact 1:1 switch parity with dj-base/settings.json (Stations 1..7).
// Governance invariants:
//   - opt6_v5c_check_a is state='out' (ZERO active code; attempting to enable returns error).
//   - fallback is state='planned' (defaults false; hard-blocked from BEST and rule comparisons;
//     attempting to enable returns error).
//   - part_pixel_luma is an explicit GPU fetcher toggle: false ONLY for Step 1 L12 whole-px
//     parity proof; true for all clips and later judging (MUST-KEEP #13).
struct DjBaseSwitches {
    // Station 1 — Time
    float time_tolerance_ms = 4.0f;

    // Station 2 — Motion in
    MotionSourceKind motion_source = MotionSourceKind::Raw;
    bool opt4_unsure_no_vote = false;
    float opt4_scale = 1.0f;
    bool opt4_hold = false;

    // Station 3 — Things and order (executed in Step 1 Python; read via .djpack/.djpair)
    bool opt6_v5c_check_a = false; // state='out' — MUST stay false
    bool opt6b_piece_checks = false;
    float opt6b_scale = 1.0f;
    bool opt6f_fold_rule = false;
    float opt6f_scale = 1.0f;
    bool opt6n_borrow = false;
    float opt6n_thr = 0.5f;
    bool opt3_water_alone = false;
    float opt3_scale = 1.0f;
    bool opt3_hold = false;

    // Station 4 — Motion of a thing (executed in Step 1 Python; read via .djpack)
    bool thing_outlier_rule = true;
    bool bg_no_vote_in_thing = true;
    bool thing_stiff_referee = true;
    bool bend_smooth = false;
    float bend_smooth_scale = 1.0f;

    // Station 5 — Background
    bool bg_frame_agreement = true;
    bool bg_covered_stays_bg = true;

    // Station 6 — Drawing
    bool soft_share = true;
    bool opt5_rim_limits = false;
    float opt5_scale = 1.0f;
    bool outline_pull = true;
    bool outline_smoothing = true;

    // Station 7 — Picture limits and checks
    bool opt2_black_bar = false;
    float opt2_scale = 1.0f;
    bool opt1_check_marks = false;
    float opt1_scale = 1.0f;
    bool fallback = false; // state='planned' — MUST stay false

    // Future Station 2..4 extension switches hashed into switch_hash_s1_s4 when non-empty
    // (e.g. "rounds", "front_fixed", "see_through").
    std::unordered_map<std::string, std::string> future_s1_s4_switches;

    // GPU-side fetcher toggle:
    //   false = whole-pixel luma fetch (Step 1 L12 bit-near parity proof ONLY)
    //   true  = 2-copy B-spline prefiltered part-pixel fetch (default for all clips & judging)
    bool part_pixel_luma = true;
};

struct DjBaseConfigResult {
    bool ok = false;
    std::string error;
    DjBaseSwitches switches{};
    std::string engine = "dj_base";
};

// Factory presets matching dj-base/settings.json.
DjBaseSwitches MakeL12Switches(bool part_pixel_luma = false);
DjBaseSwitches MakeBestSwitches(bool part_pixel_luma = true);
DjBaseSwitches MakeAllOffSwitches(bool part_pixel_luma = false);

// Strict governance validation (rejects opt6_v5c_check_a=true, fallback=true, NaN scales,
// or unknown settings when loading from JSON).
bool ValidateSwitches(
    const DjBaseSwitches& sw,
    bool rule_comparison,
    const std::string& target_preset,
    std::string* out_error);

// Parse a dj-base/settings.json file and resolve a named preset ("L12", "BEST", "F")
// with optional key=value overrides.
DjBaseConfigResult LoadPresetFromSettingsJson(
    const std::string& settings_json_path,
    const std::string& preset_name,
    const std::unordered_map<std::string, std::string>& overrides,
    bool rule_comparison = false,
    bool part_pixel_luma = true);

// Apply key=value overrides directly onto an existing switch struct and validate.
bool ApplySwitchOverrides(
    DjBaseSwitches* sw,
    const std::unordered_map<std::string, std::string>& overrides,
    bool rule_comparison,
    const std::string& target_preset,
    std::string* out_error);

// Canonical 64-bit FNV-1a hash over Station 1..4 switches matching tools/export_djpack.py.
// GPU .djpack loader fails closed on any hash mismatch.
uint64_t ComputeSwitchHashS1ToS4(const DjBaseSwitches& sw);

// Return the exact canonical JSON string hashed by ComputeSwitchHashS1ToS4 (for diagnostics).
std::string CanonicalSwitchJsonS1ToS4(const DjBaseSwitches& sw);

} // namespace VpV::DejudderBaseGpu
