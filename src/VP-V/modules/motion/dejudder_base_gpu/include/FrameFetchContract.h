// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>

namespace VpV::DejudderBaseGpu {

// Added 11:40 + Entry #26 — Shared single-frame borrowing contract (interface only).
//
// Designed as ONE self-contained unit shared by Station 5 (Background), Temporal Detail
// borrowing at the front (picture_set = Source), and De-Judder / Frame Interpolator at
// the end (picture_set = Finished, with output-to-source coordinate scale):
//   - Inputs:  any target film frame number `frame_idx` (not restricted to the 4
//              de-judder slots), `place` (picture-grid full-res pixel coordinate),
//              `thing_id` (0 = background/scene, >0 = foreground/thing), `moment`
//              (effective shift), `picture_set` (Source vs Finished), and `scale`
//              (output-to-source coordinate scale > 0.0f; 1.0f = native source grid).
//   - Outputs: continuous sub-pixel `position` (in picture-grid coordinates), `picture`
//              (part-pixel capable Y + UV routed strictly through Access.hlsli), 4-state
//              `visibility` (Visible / Hidden / Outside / Unknown), scalar `trust` in
//              [0, 1], and echoed `picture_set`.
//   - Explicitly OUTSIDE this contract: multi-frame agreement voting and choosing
//     which single frame wins.
//   - Zero extra frames, zero extra memory, 0.0 ULP change to Station 5 pictures.

enum class FrameFetchVisibility : uint32_t {
    Visible = 0u,  // Mapped inside frame bounds and unobstructed for the requested thing.
    Hidden  = 1u,  // Mapped inside frame bounds, occluded by another layer/thing.
    Outside = 2u,  // Mapped outside frame bounds or requested frame_idx unavailable.
    Unknown = 3u,  // Mapped inside frame bounds on a thing, but per-thing ID/validity is unconfirmed.
};

enum class FrameFetchPictureSet : uint32_t {
    Source   = 0u, // Original source picture ring (TD at front)
    Finished = 1u, // Finished PRE_OUTPUT picture ring (De-Judder / Interpolator at end)
};

static constexpr uint32_t kFrameFetchThingBackground = 0u;

struct FrameFetchRequest {
    int32_t frame_idx = 0;         // Target film frame number (any integer frame number).
    int32_t anchor_frame_idx = 0;  // Base pair anchor frame k for motion reference.
    float place_x4 = 0.0f;         // Target picture-grid full-res pixel X coordinate at `moment`.
    float place_y4 = 0.0f;         // Target picture-grid full-res pixel Y coordinate at `moment`.
    uint32_t thing_id = kFrameFetchThingBackground; // 0 = background, >0 = thing.
    float moment = 0.0f;           // Effective time shift relative to anchor pair [k, k+1].
    bool part_pixel = true;        // true = 2-copy B-spline part-pixel fetch; false = whole-px/cubic.
    FrameFetchPictureSet picture_set = FrameFetchPictureSet::Source;
    float scale = 1.0f;            // Output-to-source coordinate scale > 0.0f (1.0f = native source grid).
};

struct FrameFetchResult {
    float pos_x4 = 0.0f;           // Continuous picture-grid full-res X position in `frame_idx`.
    float pos_y4 = 0.0f;           // Continuous picture-grid full-res Y position in `frame_idx`.
    float luma_unorm = 0.0f;       // Sampled luma Y in [0, 1] UNORM (MSB-aligned 10-bit code).
    float chroma_u_unorm = 0.0f;   // Sampled chroma U in [0, 1] UNORM.
    float chroma_v_unorm = 0.0f;   // Sampled chroma V in [0, 1] UNORM.
    FrameFetchVisibility visibility = FrameFetchVisibility::Outside;
    float trust = 0.0f;            // Certainty in [0.0, 1.0]: 0.0 hidden/outside/unknown, 0.5 uncertain, 1.0 clean.
    FrameFetchPictureSet picture_set = FrameFetchPictureSet::Source;
};

// Maps an arbitrary requested frame number onto the current 4-slot Station 5 active window
// {k -> 0, k+1 -> 1, k-1 -> 2, k+2 -> 3}, or returns -1 when `frame_idx` lies outside it.
inline constexpr int32_t FrameFetchActiveWindowSlot(int32_t frame_idx, int32_t anchor_frame_idx) {
    const int32_t delta = frame_idx - anchor_frame_idx;
    if (delta == 0)  return 0;
    if (delta == 1)  return 1;
    if (delta == -1) return 2;
    if (delta == 2)  return 3;
    return -1;
}

} // namespace VpV::DejudderBaseGpu
