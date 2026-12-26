// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// output.dither / dither need map, shader side. Header-only GLSL strings; no libplacebo or Windows headers here.
//
// 1. BlockPassHeaderGlsl() + BlockPassBodyGlsl(): the BLOCK PASS (a libplacebo custom compute shader, 16x16 groups, one
//    thread per region block), the arithmetic order of DitherNeed::TargetBlock<float> and MapT<float>::Update.
//    Descriptors: dn_gs            sampled rgba32f, grid size: the grain split's block texture (GrainSplit::Gpu::Frame::blocks:
//                                  the block grain level N in .x, e3 in .y); nearest, clamp
//                 re_s0 .. re_s4   sampled rgba32f, grid size: the region precursors (RegionEvidence stats pass products)
//                 re_aux           sampled rgba32f, grid size: the region aux texel
//                 light_level_lut  sampled rgba32f, 1024 x 1: LightLevel::PackTexels   (V in .z)
//                 light_level_out  sampled rgba32f, 1024 x 1: LightLevel::PackOutputTexels (Sout in .y)
//                 dn_prev          sampled rgba32f, grid size: the previous state (e in .x)
//                 dn_state         storage rgba32f, grid size, write-only: the new state (e in .x, other channels 0)
//    Uniforms:    ivec2 re_grid, int re_block, vec4 re_d0, re_d1, re_d2   (RegionEvidence::Uniforms(DeriveParams), as the
//                                  region accessor needs them)
//                 vec4 dn_p0 = (aBase, aNeed, aMax, deadband), vec2 dn_p1 = (visLo, visHi)
//                 float dn_qout (DitherNeed::QOut(colorBits)), float dn_alpha (DitherNeed::AlphaFor(dt, tau))
//                 int dn_reset (1 = no valid state, discontinuity, grid / LUT / colour depth / aBase change: e = target;
//                 decided by the CPU class), int dn_off (1 = write zero: missing input or not needed).
//    The block texel layout is the product itself: e in .x. The previous state is a second texture of the same size
//    (ping-pong); the host swaps them after each pass.
//
// 2. ExtraAccessorGlsl(): `float dn_extra(vec2 posOut)`, the per-pixel bilinear sample of the state over the block centres,
//    the arithmetic order of DitherNeed::SampleExtra. THE SAME TEXT is in `shaders/Temporal sigma-delta.glsl` (the
//    quantiser pass); a CPU test asserts that file contains this text, and the WARP test runs this text. It reads the
//    sampler VPDN (state, e in .x) and the floats dn_scale_x, dn_scale_y, dn_off_x, dn_off_y, dn_block (the shader's PARAMs;
//    a test supplies float uniforms of the same names).
#pragma once

#include <VP-V/modules/input/source_analysis/light_level/LightLevelGlsl.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidenceGlsl.h>

#include <string>

namespace DitherNeed
{
	// Header of the block pass: the region accessor, the light-level fetches, the clamped smoothstep of the law.
	inline std::string BlockPassHeaderGlsl()
	{
		return std::string(RegionEvidence::RegionEvidenceGlsl()) + LightLevel::LightLevelGlsl() + LightLevel::LightLevelOutGlsl() + R"GLSL(
bool dn_finite(float x)
{
    return (floatBitsToUint(x) & 0x7f800000u) != 0x7f800000u;
}

float dn_smoothstep(float e0, float e1, float x)
{
    if (!(e1 > e0))
        return x >= e0 ? 1.0 : 0.0;
    float t = (x - e0) / (e1 - e0);
    t = t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t);
    return t * t * (3.0 - 2.0 * t);
}

#if defined(DN_HAS_MOTION) || defined(DN_HAS_HOMOGRAPHY)
float dn_bilerp_prev(vec2 pb, ivec2 src_blk)
{
    float fx0 = floor(pb.x);
    float fy0 = floor(pb.y);
    float fx = pb.x - fx0;
    float fy = pb.y - fy0;
    int x0 = int(fx0);
    int y0 = int(fy0);
    int i0 = min(max(x0, 0), re_grid.x - 1);
    int i1 = min(max(x0 + 1, 0), re_grid.x - 1);
    int j0 = min(max(y0, 0), re_grid.y - 1);
    int j1 = min(max(y0 + 1, 0), re_grid.y - 1);
    float fallback = texelFetch(dn_prev, src_blk, 0).x;
    ivec2 t00 = ivec2(i0, j0);
    ivec2 t10 = ivec2(i1, j0);
    ivec2 t01 = ivec2(i0, j1);
    ivec2 t11 = ivec2(i1, j1);
    float a = ((region_evidence(t00).flags & 1) != 0) ? texelFetch(dn_prev, t00, 0).x : fallback;
    float b = ((region_evidence(t10).flags & 1) != 0) ? texelFetch(dn_prev, t10, 0).x : fallback;
    float c = ((region_evidence(t01).flags & 1) != 0) ? texelFetch(dn_prev, t01, 0).x : fallback;
    float d = ((region_evidence(t11).flags & 1) != 0) ? texelFetch(dn_prev, t11, 0).x : fallback;
    float top = a + (b - a) * fx;
    float bot = c + (d - c) * fx;
    return top + (bot - top) * fy;
}
#endif
)GLSL";
	}

	inline const char* BlockPassBodyGlsl()
	{
		return R"GLSL(
ivec2 blk = ivec2(gl_GlobalInvocationID.xy);
if (blk.x < re_grid.x && blk.y < re_grid.y) {
    float e = 0.0;
    if (dn_off == 0) {
        ivec2 gblk = (dn_gs_block > re_block)
            ? min((blk * re_block) / dn_gs_block, textureSize(dn_gs, 0) - ivec2(1))
            : blk;
        float N = texelFetch(dn_gs, gblk, 0).x;
        RegionSample rs = region_evidence(blk);
        float mean_y = rs.brightness;
        float V = light_level_lut_fetch(mean_y).z;
        float sout = light_level_out_fetch(mean_y).y;
        bool in_picture = (rs.flags & 1) != 0;
        bool overlay = (rs.flags & 2) != 0;
        float tgt = 0.0;
        if (dn_finite(N) && dn_finite(V) && dn_finite(sout) && dn_finite(rs.banding) &&
            dn_finite(dn_qout) && dn_qout > 0.0) {
            float a_s = sout < 0.0 ? -sout : sout;
            float sigma_out = sqrt(N > 0.0 ? N : 0.0) * a_s / dn_qout;
            float a_base = dn_p0.x;
            float hi = max(dn_p0.z, a_base);
            float a_target = min(max(dn_p0.y - sigma_out, a_base), hi);
            float g_vis = 0.0;
            if (a_s > 1e-6)
                g_vis = dn_smoothstep(dn_p1.x, dn_p1.y, V * dn_qout / a_s);
            float g = (in_picture && !overlay) ? rs.banding * g_vis : 0.0;
            tgt = g * (a_target - a_base);
            if (!dn_finite(tgt)) tgt = 0.0;
        }
        float prev = texelFetch(dn_prev, blk, 0).x;
        bool border_reveal = false;
#if defined(DN_HAS_MOTION) || defined(DN_HAS_HOMOGRAPHY)
        // W4-6.5 (T2#2): P3/P7 motion advection of temporal one-pole state dn_prev.
        if (dn_reset == 0) {
            vec2 cp = (vec2(blk) + vec2(0.5)) * float(re_block);
            vec2 prev_px = cp;
            bool have_prev = false;
#ifdef DN_HAS_MOTION
            {
                ivec2 msz = textureSize(dn_motion, 0);
                ivec2 mblk = clamp(ivec2(floor(cp / dn_field_pitch)), ivec2(0), msz - ivec2(1));
                vec4 mf = texelFetch(dn_motion, mblk, 0);
                if (dn_finite(mf.z) && mf.z > 0.5) {
                    vec2 dv = mf.xy * dn_motion_scale;
                    vec2 cand_px = cp - dv;
                    if (dn_finite(dv.x) && dn_finite(dv.y) && dn_finite(cand_px.x) && dn_finite(cand_px.y)) {
                        prev_px = cand_px;
                        have_prev = true;
                    }
                }
            }
#endif
#ifdef DN_HAS_HOMOGRAPHY
            if (!have_prev) {
                // dn_h0..dn_h2 hold H^{-1} (cur -> prev in frame pixels); sample prev_px = H^{-1}(cp) directly.
                float hx = dn_h0.x * cp.x + dn_h0.y * cp.y + dn_h0.z;
                float hy = dn_h1.x * cp.x + dn_h1.y * cp.y + dn_h1.z;
                float hw = dn_h2.x * cp.x + dn_h2.y * cp.y + dn_h2.z;
                if (dn_finite(hw) && hw > 1e-6) {
                    vec2 cand_px = vec2(hx / hw, hy / hw);
                    if (dn_finite(cand_px.x) && dn_finite(cand_px.y)) {
                        prev_px = cand_px;
                        have_prev = true;
                    } else {
                        border_reveal = true;
                    }
                } else {
                    border_reveal = true;
                }
            }
#endif
            if (have_prev) {
                vec2 prev_blk = prev_px / float(re_block) - vec2(0.5);
                if (prev_blk.x >= -0.5 && prev_blk.x <= float(re_grid.x) - 0.5 &&
                    prev_blk.y >= -0.5 && prev_blk.y <= float(re_grid.y) - 0.5) {
                    ivec2 src_blk = clamp(ivec2(floor(prev_blk + vec2(0.5))), ivec2(0), re_grid - ivec2(1));
                    if ((region_evidence(src_blk).flags & 1) != 0)
                        prev = dn_bilerp_prev(prev_blk, src_blk);
                    else
                        border_reveal = true;
                } else {
                    border_reveal = true;
                }
            }
        }
#endif
        if (!dn_finite(prev)) border_reveal = true;
        if (dn_reset != 0 || border_reveal) {
            e = tgt;
        } else {
            float diff = tgt - prev;
            e = prev;
            if (abs(diff) > dn_p0.w)
                e = prev + dn_alpha * diff;
        }
    }
    imageStore(dn_state, blk, vec4(e, 0.0, 0.0, 0.0));
}
)GLSL";
	}

	// The text of dn_extra (no leading newline; identical to the function in Temporal sigma-delta.glsl, 4-space indents).
	inline const char* ExtraAccessorGlsl()
	{
		return R"GLSL(float dn_extra(vec2 posOut)
{
    ivec2 sz = textureSize(VPDN, 0);
    if (sz.x <= 0 || sz.y <= 0 || !(dn_block > 0.0) ||
        (floatBitsToUint(dn_block) & 0x7f800000u) == 0x7f800000u)
        return 0.0;
    float sx = (posOut.x + 0.5) * dn_scale_x + dn_off_x;
    float sy = (posOut.y + 0.5) * dn_scale_y + dn_off_y;
    float u = sx / dn_block - 0.5;
    float v = sy / dn_block - 0.5;
    if ((floatBitsToUint(u) & 0x7f800000u) == 0x7f800000u ||
        (floatBitsToUint(v) & 0x7f800000u) == 0x7f800000u)
        return 0.0;
    float cu = clamp(u, -1.0, float(sz.x)), cv = clamp(v, -1.0, float(sz.y));
    float fx0 = floor(cu), fy0 = floor(cv);
    float fx = (u >= -1.0 && u <= float(sz.x)) ? (u - fx0) : 0.0;
    float fy = (v >= -1.0 && v <= float(sz.y)) ? (v - fy0) : 0.0;
    int x0 = int(fx0), y0 = int(fy0);
    int i0 = min(max(x0, 0), sz.x - 1), i1 = min(max(x0 + 1, 0), sz.x - 1);
    int j0 = min(max(y0, 0), sz.y - 1), j1 = min(max(y0 + 1, 0), sz.y - 1);
    float a = texelFetch(VPDN, ivec2(i0, j0), 0).x, b = texelFetch(VPDN, ivec2(i1, j0), 0).x;
    float c = texelFetch(VPDN, ivec2(i0, j1), 0).x, d = texelFetch(VPDN, ivec2(i1, j1), 0).x;
    a = (floatBitsToUint(a) & 0x7f800000u) != 0x7f800000u ? a : 0.0;
    b = (floatBitsToUint(b) & 0x7f800000u) != 0x7f800000u ? b : 0.0;
    c = (floatBitsToUint(c) & 0x7f800000u) != 0x7f800000u ? c : 0.0;
    d = (floatBitsToUint(d) & 0x7f800000u) != 0x7f800000u ? d : 0.0;
    float top = a + (b - a) * fx, bot = c + (d - c) * fx;
    float res = top + (bot - top) * fy;
    return (floatBitsToUint(res) & 0x7f800000u) != 0x7f800000u ? res : 0.0;
}
)GLSL";
	}
}
