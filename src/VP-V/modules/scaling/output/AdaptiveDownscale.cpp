// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/core/GpuAttribution.h>
#include <VP-V/core/lib/GeneralRateLog.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/filters.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/sampling.h>

#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/OnePole.h>
#include <VP-V/core/Ramp.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/VariantKey.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/regions/EdgeMapFill.h>
#include <VP-V/modules/scaling/output/MeasureEdgeMap.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>
#include <VP-V/modules/motion/consumers/OcclusionMaskHook.h>
#include <VP-V/modules/scaling/shared/HybridBlend.h>
#include <VP-V/modules/scaling/shared/MotionMapDispatch.h>
#include <VP-V/modules/scaling/shared/ScalerPass.h>
#include <VP-V/modules/scaling/output/HybridScalerTestArm.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>

#include <algorithm>
#include <vector>
#include <cmath>
#include <cstdio>

namespace AdaptiveDownscale
{
	namespace
	{
		// Edges from the edge map (CB slice 18 S3: P1 kEdgeMap, stage variant; G9: both upscale and downscale read
		// kP10gGrainLevel directly in BLEND_BODY, so no private Laplacian reduction pass runs).
		const char* const MEASURE_EDGE_ONLY_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
if (q.x < int(region.x) && q.y < int(region.y)) {
    ivec2 p = ivec2(origin) + q;
    ivec2 lim = textureSize(em, 0) - ivec2(1);
    float grad = 0.25 * texelFetch(em, clamp(p, ivec2(0), lim), 0).x;
    imageStore(edge_out, q, vec4(hb_edge_ramp(grad, edge_lo, edge_hi)));
}
)GLSL";

		// G9: cut-flag state update for both upscale and downscale (UpdateMap / UpdateMotionMap / STABILISE read
		// state.a > 1.5 for confirmed cuts; state.r holds grain_floor).
		const char* const CUT_STATE_BODY = R"GLSL(
if (gl_LocalInvocationIndex == 0u && advance > 0.5) {
    imageStore(state_io, ivec2(0), vec4(grain_floor, 0.0, 0.0, cut_in > 0.5 ? 2.0 : 1.0));
}
)GLSL";

		// 8b: a luma doubler's output (exactly 2x the source crop) back to the
		// source resolution in the picture's own light domain. The mean is the shared
		// unit U3 (VpUnit::HalfLuma::GlslRgbaAt, lane/shared/HalfLuma.h; moved unchanged:
		// the same taps, clamp, order and scale as the former private loop).
		const char* const HALVE_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y)
    imageStore(dst, q, vpu_half_luma_rgba_at(src, ivec2(origin), q));
)GLSL";

		// Non-finite by the IEEE bit pattern (exponent all ones), not isnan / isinf, which a non-strict compile may fold.
		// Shared by the grain-map shader (MAP_BODY), the motion-map shader (MotionHeader), and BLEND_BODY; separate passes.
		const char* const NONFINITE_GLSL =
			"bool ad_nonfinite(float x) { return (floatBitsToUint(x) & 0x7fffffffu) >= 0x7f800000u; }\n";

		// 8-3: the per-block map, once per source frame. Each block of A takes
		// the ramp of its temporal error (shadow-weighted like the scalar) and
		// smooths it with the value the previous map held where this content
		// was (the block centre minus its vector); untrusted blocks keep their
		// value and are marked untrusted; a cut (the scalar's, or too few
		// trusted blocks) starts over.
		const char* const MAP_BODY = R"GLSL(
ivec2 b = ivec2(gl_GlobalInvocationID.xy);
ivec2 blocks = imageSize(map_out);
if (b.x < blocks.x && b.y < blocks.y) {
    vec4 f = texelFetch(field, b, 0);
    vec4 ge = texelFetch(grain_error, b, 0);
    bool frame_ok = texelFetch(frame_trust, ivec2(0), 0).r >= min_trusted_share;
    bool reset = texelFetch(state, ivec2(0), 0).a > 1.5 || first_map > 0.5;
    bool trusted = frame_ok && f.z > 0.5;
    float bpx = max(field_block_px, 1.0);
    vec2 c = (vec2(b) + vec2(0.5)) * bpx;
    vec2 pc = trusted ? c - f.xy * field_vec_scale : c;
    ivec2 raw_pb = ivec2(floor(pc / bpx));
    bool was_outside_prev = any(lessThan(raw_pb, prev_crop_blk_lo)) || any(greaterThan(raw_pb, prev_crop_blk_hi));
    ivec2 pb = clamp(raw_pb, prev_crop_blk_lo, prev_crop_blk_hi);
    vec4 prev = texelFetch(map_in, pb, 0);
    float wgt = max(mix(1.0, 2.0 * (1.0 - clamp(ge.g / 255.0, 0.0, 1.0)), shadow_bias), 0.0);
    float energy = ge.r * temporal_to_spatial * wgt;
    float grain_t = (grain_hi > grain_lo) ? smoothstep(grain_lo, grain_hi, energy) : (energy < grain_lo ? 0.0 : 1.0);
    float target = mix(grain_floor, 1.0, 1.0 - grain_t);
    vec4 o;
    if (!trusted) {
        bool self_outside_prev = any(lessThan(b, prev_crop_blk_lo)) || any(greaterThan(b, prev_crop_blk_hi));
        float prev_self = texelFetch(map_in, b, 0).r;
        o = vec4((reset || self_outside_prev || !(prev_self >= 0.0) || ad_nonfinite(prev_self)) ? 1.0 : prev_self, 0.0, 0.0, 1.0);
    } else if (reset || was_outside_prev || !(prev.g >= 0.5) || !(prev.r >= 0.0) || ad_nonfinite(prev.r))
        o = vec4(target, 1.0, 0.0, 1.0);
    else
        o = vec4(mix(prev.r, target, smooth_alpha), 1.0, 0.0, 1.0);
    imageStore(map_out, b, o);
}
)GLSL";

		// Motion-adapted blend: fail-safe unit clamp, smoothstep, and neighbor shear helpers matching
		// CPU MotionSanitizeUnit / MotionSmoothstep / MotionShearSpeed (AdaptiveDownscale.h).
		const char* const MOTION_HEADER_BODY = R"GLSL(
float ad_unit_safe(float x)
{
    return ad_nonfinite(x) ? 0.0 : clamp(x, 0.0, 1.0);
}
float ad_smoothstep_safe(float lo, float hi, float x)
{
    if (ad_nonfinite(x) || ad_nonfinite(lo) || ad_nonfinite(hi))
        return 1.0;
    if (!(hi > lo))
        return x < lo ? 0.0 : 1.0;
    float span = hi - lo;
    if (ad_nonfinite(span) || !(span > 0.0))
        return x < lo ? 0.0 : 1.0;
    float ratio = (x - lo) / span;
    if (ad_nonfinite(ratio))
        return x < lo ? 0.0 : 1.0;
    float t = clamp(ratio, 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
// Wave-2 zero-extra-tap 2nd-order affine-invariant discontinuity:
// For any affine camera velocity field v(x) = v_0 + J*x (rigid pan, radial zoom, camera roll/rotation),
// v(b - e) + v(b + e) - 2*v(b) == 0 identically (0.0 false zoom/roll shear), while recovering 1:1 step jumps!
float ad_axis_disc2(vec4 fa, vec4 fb, vec2 fxy, bool f_xy_ok)
{
    if (!f_xy_ok || ad_nonfinite(fa.z) || ad_nonfinite(fb.z) ||
        ad_nonfinite(fa.x) || ad_nonfinite(fa.y) || ad_nonfinite(fb.x) || ad_nonfinite(fb.y))
        return 0.0;
    float w = min(clamp(fa.z, 0.0, 1.0), clamp(fb.z, 0.0, 1.0));
    if (!(w > 0.0))
        return 0.0;
    float dv = length(fa.xy + fb.xy - 2.0 * fxy);
    return ad_nonfinite(dv) ? 0.0 : w * dv;
}
)GLSL";

		const std::string& MotionHeader()
		{
			static const std::string header = std::string(NONFINITE_GLSL) + HybridBlend::EdgeRampGlsl() +
				HybridBlend::PhysicsMotionAndGatesGlsl() + MOTION_HEADER_BODY;
			return header;
		}

		// Motion-adapted blend (owner 2026-10-31; upgraded with continuous confidence, 4-neighbor
		// motion-boundary shear + Option 4B rigid-pan protection, bilinear temporal advection, and
		// asymmetric fast-attack / smooth-release one-pole). CPU mirrors: MotionTarget /
		// MotionShearSpeed / MotionAdvectBilinear / MotionAttackReleaseAlphas / MotionStepAsymmetric.
		const char* const MOTION_BODY = R"GLSL(
ivec2 b = ivec2(gl_GlobalInvocationID.xy);
ivec2 blocks = imageSize(map_out);
if (b.x < blocks.x && b.y < blocks.y) {
    ivec2 lim = blocks - ivec2(1);
    vec4 f = texelFetch(field, b, 0);
    float trust_val = texelFetch(frame_trust, ivec2(0), 0).r;
    bool frame_ok = !ad_nonfinite(trust_val) && !ad_nonfinite(min_trusted_share) && trust_val >= min_trusted_share;
    bool f_xy_ok = !ad_nonfinite(f.x) && !ad_nonfinite(f.y);
    float conf = (frame_ok && f_xy_ok) ? ad_unit_safe(f.z) : 0.0;
#ifdef AD_REFINED
    {
        ivec2 rsz = textureSize(refined, 0);
        float fpx = max(field_block_px, 1.0), rpx = max(refined_block_px, 1.0);
        ivec2 r0 = clamp(ivec2(floor(vec2(b) * fpx / rpx)), ivec2(0), rsz - ivec2(1));
        ivec2 r1 = clamp(ivec2(floor((vec2(b + ivec2(1)) * fpx - vec2(1e-3)) / rpx)), r0, min(r0 + ivec2(3), rsz - ivec2(1)));
        float rc = 1.0;
        for (int ry = r0.y; ry <= r1.y; ry++)
            for (int rx = r0.x; rx <= r1.x; rx++)
                rc = min(rc, ad_unit_safe(texelFetch(refined, ivec2(rx, ry), 0).z / 255.0));
        conf *= rc;
    }
#endif
    float fl = ad_unit_safe(motion_floor);
    // 4-neighbor cardinal motion-boundary shear weighted by each neighbor's continuous confidence.
    // W23-NEON-M3: clamp neighbor & temporal advection taps inside active crop blocks [crop_blk_lo, crop_blk_hi]
    // so static letterbox/pillarbox bars never cause false shear during rigid pans.
    vec4 fn0 = texelFetch(field, clamp(b + ivec2(-1, 0), crop_blk_lo, crop_blk_hi), 0);
    vec4 fn1 = texelFetch(field, clamp(b + ivec2( 1, 0), crop_blk_lo, crop_blk_hi), 0);
    vec4 fn2 = texelFetch(field, clamp(b + ivec2( 0,-1), crop_blk_lo, crop_blk_hi), 0);
    vec4 fn3 = texelFetch(field, clamp(b + ivec2( 0, 1), crop_blk_lo, crop_blk_hi), 0);
    float max_dv = max(ad_axis_disc2(fn0, fn1, f.xy, f_xy_ok), ad_axis_disc2(fn2, fn3, f.xy, f_xy_ok));
    float denom = max(crop_h, 1e-3) * max(frame_seconds, 1e-6);
    float vscale = (!ad_nonfinite(field_vec_scale) && field_vec_scale > 0.0) ? field_vec_scale : 1.0;
    vec2 fxy = (f_xy_ok && !ad_nonfinite(f.x * vscale) && !ad_nonfinite(f.y * vscale)) ? (f.xy * vscale) : vec2(0.0);
    float speed = f_xy_ok ? length(fxy) / denom : 0.0;
    float shear_speed = (max_dv * vscale) / denom;
    // Option 4B + 2nd-order affine-invariant shear: zoom/roll have shear_speed == 0.0; true occlusion edges drop cleanly.
    float ramp_shear = ad_smoothstep_safe(speed_lo, speed_hi, shear_speed);
    float ramp_pan = ad_smoothstep_safe(2.0 * speed_hi, 4.0 * speed_hi, speed);
    float ramp = max(ramp_shear, ramp_pan);
    float target = fl + (1.0 - fl) * conf * (1.0 - ramp);
#ifdef AD_FOCUS_TEX
    {
        ivec2 fcsz = textureSize(focus_tex, 0);
        if (fcsz.x > 0 && fcsz.y > 0) {
            ivec2 fc = clamp(ivec2(floor((vec2(b) + vec2(0.5)) * vec2(fcsz) / vec2(max(blocks, ivec2(1))))), ivec2(0), fcsz - ivec2(1));
            vec2 fd = texelFetch(focus_tex, fc, 0).rg;
            target *= hb_optical_defocus_gate(fd.x, fd.y);
        }
    }
#endif
    float bpx = max(field_block_px, 1.0);
    vec2 c = (vec2(b) + vec2(0.5)) * bpx;
    vec2 pc = (conf > 0.0 && f_xy_ok) ? c - fxy : c;
    if (ad_nonfinite(pc.x) || ad_nonfinite(pc.y))
        pc = c;
    // Bilinear temporal advection across block centres in map_in (clamped within previous frame's active crop blocks).
    ivec2 raw_pb = ivec2(floor(pc / bpx));
    bool was_outside_prev = any(lessThan(raw_pb, prev_crop_blk_lo)) || any(greaterThan(raw_pb, prev_crop_blk_hi));
    vec2 ppos = clamp(pc / bpx - vec2(0.5), vec2(prev_crop_blk_lo), vec2(prev_crop_blk_hi));
    ivec2 p0 = ivec2(floor(ppos));
    ivec2 p1 = min(p0 + ivec2(1), prev_crop_blk_hi);
    vec2 pt = ppos - vec2(p0);
    vec4 prev00 = texelFetch(map_in, p0, 0);
    vec4 prev10 = texelFetch(map_in, ivec2(p1.x, p0.y), 0);
    vec4 prev01 = texelFetch(map_in, ivec2(p0.x, p1.y), 0);
    vec4 prev11 = texelFetch(map_in, p1, 0);
    float m00 = ad_nonfinite(prev00.r) ? target : clamp(prev00.r, 0.0, 1.0);
    float m10 = ad_nonfinite(prev10.r) ? target : clamp(prev10.r, 0.0, 1.0);
    float m01 = ad_nonfinite(prev01.r) ? target : clamp(prev01.r, 0.0, 1.0);
    float m11 = ad_nonfinite(prev11.r) ? target : clamp(prev11.r, 0.0, 1.0);
    float prev = mix(mix(m00, m10, pt.x), mix(m01, m11, pt.x), pt.y);
    bool reset = first_map > 0.5 || texelFetch(state, ivec2(0), 0).a > 1.5 || was_outside_prev;
    float alpha = ad_unit_safe(target < prev ? smooth_alpha_attack : smooth_alpha_release);
    float o = reset ? target : mix(prev, target, alpha);
    o = ad_nonfinite(o) ? fl : clamp(o, 0.0, 1.0);
    vec2 v_cur = (conf > 0.0 && f_xy_ok) ? fxy : vec2(0.0);
    vec2 v00 = (ad_nonfinite(prev00.b) || ad_nonfinite(prev00.a)) ? v_cur : prev00.ba;
    vec2 v10 = (ad_nonfinite(prev10.b) || ad_nonfinite(prev10.a)) ? v_cur : prev10.ba;
    vec2 v01 = (ad_nonfinite(prev01.b) || ad_nonfinite(prev01.a)) ? v_cur : prev01.ba;
    vec2 v11 = (ad_nonfinite(prev11.b) || ad_nonfinite(prev11.a)) ? v_cur : prev11.ba;
    vec2 v_prev = mix(mix(v00, v10, pt.x), mix(v01, v11, pt.x), pt.y);
    vec2 v_out = reset ? v_cur : mix(v_prev, v_cur, alpha);
    if (ad_nonfinite(v_out.x) || ad_nonfinite(v_out.y))
        v_out = vec2(0.0);
    imageStore(map_out, b, vec4(o, conf, v_out.x, v_out.y));
}
)GLSL";

		// The blend. With the map (AD_USE_MAP), the grain term at the source
		// position the output pixel shows: bilinear between the four nearest
		// block centres, an untrusted block contributing the scalar.
		const char* const BLEND_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    vec4 fa = texelFetch(faithful, q, 0);
    vec4 ss = texelFetch(hooked, q, 0);
#ifdef AD_FAITHFUL_PLAIN
    // GEM-077: one-axis upscale without residual hold uses only faithful luma + hooked chroma (w = 0, ga = 0).
    const vec3 ku = AD_KW;
    vec4 o = ss;
    o.rgb = ss.rgb + vec3(dot(fa.rgb, ku) - dot(ss.rgb, ku));
#ifdef AD_SUPERRES_ALPHA
    o.a = 0.0;
#endif
    imageStore(dst, q, o);
#else
    vec2 s = src_origin + (vec2(q) + vec2(0.5)) * src_per_dst;
#ifndef AD_FAITHFUL_ONLY
    float e = texture(edge, (s - edge_origin) / vec2(textureSize(edge, 0))).r;
#endif
    // G9: kP10gGrainLevel bilinear sampling hoisted above AD_UPSCALE so both upscale and downscale evaluate grain
    // directly from the shared grain-level product (falling back to grain_floor when absent, non-finite, or linear/HDR).
#ifdef AD_GRAIN_PUBLISHED
    float g;
    {
        vec2 gu = (s - src_origin) / max(src_size, vec2(1e-6));
#ifdef AD_HAS_NLS
        if (grain_nls_active > 0.5)
            gu = clamp(vec2(nls_coordinate(gu.x, nls_scale.x, nls_protect.x),
                            nls_coordinate(gu.y, nls_scale.y, nls_protect.y)), vec2(0.0), vec2(1.0));
#endif
        float gslope = hb_grain_slope(dot(fa.rgb, AD_KW));
        float gscale = grain_level_scale * gslope;
        vec2 gsp = grain_crop.xy + gu * grain_crop.zw;
        ivec2 lsize = textureSize(grain_level, 0);
#ifndef AD_GRAIN_ORG
#define AD_GRAIN_ORG vec2(0.0)
#endif
        float gblk = max(grain_block_px, 1.0);
        ivec2 l_lo = clamp(ivec2(floor((grain_crop.xy - AD_GRAIN_ORG) / gblk + vec2(1e-6))), ivec2(0), lsize - ivec2(1));
        ivec2 l_hi = clamp(ivec2(ceil((grain_crop.xy + grain_crop.zw - AD_GRAIN_ORG) / gblk - vec2(1e-6))) - ivec2(1), l_lo, lsize - ivec2(1));
        vec2 lpos = clamp((gsp - AD_GRAIN_ORG) / gblk - vec2(0.5), vec2(l_lo), vec2(l_hi));
        ivec2 l0 = clamp(ivec2(floor(lpos)), l_lo, l_hi);
        vec2 lt = clamp(lpos - vec2(l0), vec2(0.0), vec2(1.0));
        // Separable bilinear interpolation (a + t * (b - a)): exact when all four neighbours agree
        // (e.g. clean gtarget == 1.0 -> exact 1.0f, avoiding 4-product sum drift to 0.99999988f).
        float g00, g10, g01, g11;
        {
            float nb00 = texelFetch(grain_level, clamp(l0 + ivec2(0, 0), l_lo, l_hi), 0).x;
            float nb10 = texelFetch(grain_level, clamp(l0 + ivec2(1, 0), l_lo, l_hi), 0).x;
            float nb01 = texelFetch(grain_level, clamp(l0 + ivec2(0, 1), l_lo, l_hi), 0).x;
            float nb11 = texelFetch(grain_level, clamp(l0 + ivec2(1, 1), l_lo, l_hi), 0).x;
            g00 = hb_grain_block(nb00, grain_lo, grain_hi, grain_floor, gscale);
            g10 = hb_grain_block(nb10, grain_lo, grain_hi, grain_floor, gscale);
            g01 = hb_grain_block(nb01, grain_lo, grain_hi, grain_floor, gscale);
            g11 = hb_grain_block(nb11, grain_lo, grain_hi, grain_floor, gscale);
        }
        float gx0 = g00 + lt.x * (g10 - g00);
        float gx1 = g01 + lt.x * (g11 - g01);
        g = gx0 + lt.y * (gx1 - gx0);
    }
#else
    float g = grain_floor;
#endif
#ifdef AD_USE_MAP
    {
        vec2 u = (s - src_origin) / max(src_size, vec2(1e-6));   // 0..1 over the source crop
#ifdef AD_HAS_NLS
        if (nls_active > 0.5)
            u = clamp(vec2(nls_coordinate(u.x, nls_scale.x, nls_protect.x),
                           nls_coordinate(u.y, nls_scale.y, nls_protect.y)), vec2(0.0), vec2(1.0));
#endif
        vec2 sp = crop.xy + u * crop.zw;          // source pixels of the whole frame
        ivec2 msize = textureSize(grain_map, 0);
        float mblk = max(map_block_px, 1.0);
        ivec2 g_lo = clamp(ivec2(floor(crop.xy / mblk + vec2(1e-6))), ivec2(0), msize - ivec2(1));
        ivec2 g_hi = clamp(ivec2(ceil((crop.xy + crop.zw) / mblk - vec2(1e-6))) - ivec2(1), g_lo, msize - ivec2(1));
        vec2 gpos = clamp(sp / mblk - vec2(0.5), vec2(g_lo), vec2(g_hi));
        ivec2 g0 = clamp(ivec2(floor(gpos)), g_lo, g_hi);
        vec2 t = clamp(gpos - vec2(g0), vec2(0.0), vec2(1.0));
        float acc = 0.0;
        for (int y = 0; y <= 1; y++)
            for (int x = 0; x <= 1; x++) {
                vec4 m = texelFetch(grain_map, clamp(g0 + ivec2(x, y), g_lo, g_hi), 0);
                float wt = (x == 1 ? t.x : 1.0 - t.x) * (y == 1 ? t.y : 1.0 - t.y);
                acc += wt * (m.g > 0.5 ? m.r : g);
            }
        g = acc;
    }
#endif
    float rs_motion_trust = 1.0;
#ifdef AD_MOTION
    // Motion-adapted blend: the factor at this output pixel's source position, bilinear
    // between block centres (no hard block edges), scaled by continuum motion_strength.
    float mf = 1.0;
    {
        vec2 mu = (s - src_origin) / max(mw_src_size, vec2(1e-6));
#ifdef AD_HAS_NLS
        if (mw_nls_active > 0.5)
            mu = clamp(vec2(nls_coordinate(mu.x, nls_scale.x, nls_protect.x),
                            nls_coordinate(mu.y, nls_scale.y, nls_protect.y)), vec2(0.0), vec2(1.0));
#endif
        vec2 msp = mw_crop.xy + mu * mw_crop.zw;
        ivec2 mwsz = textureSize(motion_map, 0);
        float mwblk = max(mw_block_px, 1.0);
        ivec2 m_lo = clamp(ivec2(floor(mw_crop.xy / mwblk + vec2(1e-6))), ivec2(0), mwsz - ivec2(1));
        ivec2 m_hi = clamp(ivec2(ceil((mw_crop.xy + mw_crop.zw) / mwblk - vec2(1e-6))) - ivec2(1), m_lo, mwsz - ivec2(1));
        vec2 mpos = clamp(msp / mwblk - vec2(0.5), vec2(m_lo), vec2(m_hi));
        ivec2 m0 = clamp(ivec2(floor(mpos)), m_lo, m_hi);
        vec2 mt = clamp(mpos - vec2(m0), vec2(0.0), vec2(1.0));
        float macc = 0.0;
        float mtrust = 0.0;
        vec2 mv = vec2(0.0);
        for (int y = 0; y <= 1; y++)
            for (int x = 0; x <= 1; x++) {
                vec4 mm = texelFetch(motion_map, clamp(m0 + ivec2(x, y), m_lo, m_hi), 0);
                float mwt = (x == 1 ? mt.x : 1.0 - mt.x) * (y == 1 ? mt.y : 1.0 - mt.y);
                macc += mwt * (ad_nonfinite(mm.r) ? 0.0 : clamp(mm.r, 0.0, 1.0));
                mtrust += mwt * (ad_nonfinite(mm.g) ? 0.0 : clamp(mm.g, 0.0, 1.0));
                vec2 mxy = (ad_nonfinite(mm.b) || ad_nonfinite(mm.a)) ? vec2(0.0) : mm.ba;
                mv += mwt * mxy;
            }
        float menv = clamp(macc, 0.0, 1.0);
#ifdef AD_PHYSICS_PHASE
        {
            const vec3 kg = AD_KW;
            float yL = dot(texelFetch(faithful, clamp(q + ivec2(-1, 0), ivec2(0), size - ivec2(1)), 0).rgb, kg);
            float yR = dot(texelFetch(faithful, clamp(q + ivec2( 1, 0), ivec2(0), size - ivec2(1)), 0).rgb, kg);
            float yU = dot(texelFetch(faithful, clamp(q + ivec2( 0,-1), ivec2(0), size - ivec2(1)), 0).rgb, kg);
            float yD = dot(texelFetch(faithful, clamp(q + ivec2( 0, 1), ivec2(0), size - ivec2(1)), 0).rgb, kg);
#ifdef AD_PHYSICS_LINEAR
            yL = rs_code(yL);
            yR = rs_code(yR);
            yU = rs_code(yU);
            yD = rs_code(yD);
#endif
            vec2 grad = vec2((yR - yL) / max(2.0 * src_per_dst.x, 1e-3), (yD - yU) / max(2.0 * src_per_dst.y, 1e-3));
            vec2 mv_base = mv * (mw_src_size / max(mw_crop.zw, vec2(1e-6)));
            float veff = hb_normal_projected_velocity(mv_base, grad, mw_sigma_grad);
            float ps = hb_phase_shimmer_survival(veff) * hb_shutter_mtf_envelope(veff, mw_shutter_duty, mw_crit_freq);
            float fl_m = clamp(mw_floor_raw, 0.0, 1.0);
            menv = clamp(fl_m + (menv - fl_m) * ps, 0.0, 1.0);
        }
#endif
        mf = 1.0 - motion_strength * (1.0 - menv);
        rs_motion_trust = clamp(mtrust, 0.0, 1.0);
    }
#endif
#ifdef AD_UPSCALE
    // CF-2 B1 (refs/123 N1.2, HybridBlend.h): the sharp branch (POST_KERNEL) is the base (its chroma stays), luma
    // pulled toward the alias-safe branch by 1 - w; eg = 1 - (1 - e)(1 - g), w = clamp(w_base * eg, 0, 1) * motion.
#ifdef AD_FAITHFUL_ONLY
    // 8b one-axis: faithful branch only, and no SuperRes correction (edge and motion are skipped).
    float w = 0.0;
    float ga = 0.0;
#else
    float mt = 1.0;
#ifdef AD_MOTION
    mt = mf;
#endif
#ifdef AD_MOTION_FLOOR
    mt = motion_floor;   // no / invalid vectors: the alias-safe lean (N1.4)
#endif
    float w = hb_weight(w_base, e, g, mt);
    float ga = g * clamp(mt, 0.0, 1.0);   // the strength handed to SSimSuperRes
#endif
    const vec3 ku = AD_KW;
    vec4 o = ss;
    o.rgb = ss.rgb + vec3((1.0 - w) * (dot(fa.rgb, ku) - dot(ss.rgb, ku)));
#ifdef AD_SUPERRES_ALPHA
    o.a = ga;   // for SSimSuperRes's final pass (vp_grain_strength), which writes 1
#endif
    STABILISE_AND_STORE
#else
    float w = clamp(w_base * (1.0 - e) * g, 0.0, 1.0);
#ifdef AD_MOTION
    w *= mf;
#endif
    vec4 o;
    if (chroma_ssim > 0.5) {
        o = mix(fa, ss, w);
    } else {
        const vec3 k = AD_KW;
        o.rgb = fa.rgb + vec3(w * (dot(ss.rgb, k) - dot(fa.rgb, k)));
        o.a = fa.a;   // passed through (Stage 10b does not use alpha)
    }
    STABILISE_AND_STORE
#endif
#endif
}
)GLSL";

		// Stage 12 §2c / S8-1: the luma residual (this output minus the faithful
		// branch) held along the trusted motion - the previous frame's residual
		// where this content was (source pixels of the field, mapped into the
		// hooked picture and the output) - a one-pole; the faithful part is
		// untouched; untrusted blocks, a failed frame trust, a confirmed scene
		// cut (state.a: 1 = steady, 2 = cut) or no previous residual: this
		// frame's own.
		const char* const STABILISE_DEFINE = R"GLSL(
#define STABILISE_AND_STORE { \
    const vec3 kr = AD_KW; \
    float r = dot(o.rgb, kr) - dot(fa.rgb, kr); \
    if (ad_nonfinite(r)) r = 0.0; \
    r = clamp(r, -65504.0, 65504.0); \
    float rs = r; \
    vec2 sps = rs_crop.xy + (s - src_origin) / max(src_size, vec2(1e-6)) * rs_crop.zw; \
    ivec2 fsz = textureSize(rs_field, 0); \
    vec4 f = texelFetch(rs_field, clamp(ivec2(floor(sps / max(rs_block_px, 1.0))), ivec2(0), fsz - ivec2(1)), 0); \
    float trust_val = texelFetch(rs_trust, ivec2(0), 0).r; \
    bool frame_ok = !ad_nonfinite(trust_val) && trust_val >= rs_min_share; \
    bool vec_ok = !ad_nonfinite(f.x) && !ad_nonfinite(f.y) && !ad_nonfinite(f.z) && f.z > 0.5; \
    float st_a = texelFetch(state, ivec2(0), 0).a; \
    if (rs_prev_valid > 0.5 && frame_ok && vec_ok && !ad_nonfinite(st_a) && st_a < 1.5) { \
        vec2 sprev = s - (f.xy * rs_vec_scale) * src_size / max(rs_crop.zw, vec2(1e-6)); \
        vec2 qprev = (sprev - src_origin) / src_per_dst; \
        float rp = texture(rs_prev, qprev / vec2(size)).r; \
        if (ad_nonfinite(rp)) rp = r; \
        rp = clamp(rp, -65504.0, 65504.0); \
        rs = mix(rp, r, rs_alpha); \
        if (ad_nonfinite(rs)) rs = r; \
        rs = clamp(rs, -65504.0, 65504.0); \
    } \
    o.rgb += vec3(rs - r); \
    imageStore(rs_out, q, vec4(rs, 0.0, 0.0, 1.0)); \
    imageStore(dst, q, o); \
}
)GLSL";
		// residual_stabilise_grain_guard (owner 2026-10-17, grain audit: the one-pole kept
		// only 0.83-0.90x of the grain): the hold limited to the coding-artefact band.
		//   - the previous residual by texel (nearest), not bilinear (which averages
		//     the grain of four pixels);
		//   - blocks the grain term marks as grain (g, the map's or the frame's scalar,
		//     from 1 = clean down to grain_floor = grain) pass this frame's residual
		//     through: rs = mix(held, r, smoothstep(0.25, 0.75, (1 - g) / (1 - floor)));
		//   - the held change |rs - r| at most the expected coding-noise RMS (rs_noise,
		//     from the bitrate-quality reading; 0 = no reading: no clamp), converted to
		//     linear light when the hooked picture is linear.
		// Post-merge audit 2026-10-17 (general, not fixed): that conversion is the slope of
		// the source's own transfer (the hook's orig_color, as pl_shader_linearize decodes
		// it: power / BT.1886 a (c + b)^g, PQ, HLG with its OOTF on luma) at the pixel's
		// code, not an assumed 2.2. GuardTransfer() sets rs_trc / rs_a / rs_b / rs_g.
		const char* const RS_CODE_GLSL = R"GLSL(
float rs_code(float y)
{
    y = max(y, 0.0);
    if (rs_trc < 0.5) {
        float b = y / max(rs_a, 1e-6);
        return max((b > 0.0 ? pow(b, 1.0 / max(rs_g, 1e-6)) : 0.0) - rs_b, 0.0);
    }
    if (rs_trc < 1.5) {
        float pq_y = y * (203.0 / 10000.0);
        float v = pq_y > 0.0 ? pow(pq_y, 0.1593017578125) : 0.0;
        float pq_r = (0.8359375 + 18.8515625 * v) / (1.0 + 18.6875 * v);
        return pq_r > 0.0 ? pow(pq_r, 78.84375) : 0.0;
    }
    float hlg_b = y / max(rs_a, 1e-6);
    float v = (hlg_b > 0.0 ? pow(hlg_b, 1.0 / max(rs_g, 1e-6)) : 0.0) * 12.0;
    float x = v <= 1.0 ? 0.5 * sqrt(v) : 0.17883277 * log(max(v - 0.28466892, 1e-6)) + 0.55991073;
    return (x - rs_b) / max(1.0 - rs_b, 1e-6);
}
)GLSL";
		const char* const STABILISE_GUARD_DEFINE = R"GLSL(
float rs_lin(float c)
{
    c = max(c, 0.0);
    if (rs_trc < 0.5) {
        float cb = c + rs_b;
        return rs_a * (cb > 0.0 ? pow(cb, rs_g) : 0.0);
    }
    if (rs_trc < 1.5) {
        float e = c > 0.0 ? pow(c, 1.0 / 78.84375) : 0.0;
        // Numerical singularity guard: for valid PQ c in [0, 1], 18.8515625 - 18.6875 * e >= 21/128 = 0.1640625 >> 1e-6;
        // clamping at 1e-6 prevents 0/0 or negative-base pow NaN on WTW/overshoot PQ codes c > 1.0.
        float n = max(e - 0.8359375, 0.0) / max(18.8515625 - 18.6875 * e, 1e-6);
        return (n > 0.0 ? pow(n, 1.0 / 0.1593017578125) : 0.0) * (10000.0 / 203.0);
    }
    float x = (1.0 - rs_b) * c + rs_b;
    float s = (x <= 0.5 ? 4.0 * x * x : exp((x - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
    return rs_a * (s > 0.0 ? pow(s, rs_g) : 0.0);
}
float rs_slope(float y)
{
    float c = max(rs_code(y), 1e-3);
    float lo = max(c - 1e-3, 0.0), hi = c + 1e-3;
    return (rs_lin(hi) - rs_lin(lo)) / (hi - lo);
}
// T2#1 (W4-6.4): B1 shear, continuous confidence, and optional P8 object-boundary gating for STABILISE_GUARD.
float rs_neighbor_dv(vec4 fn, vec2 fxy, bool f_xy_ok, float vscale)
{
    if (!f_xy_ok || ad_nonfinite(fn.z) || ad_nonfinite(fn.x) || ad_nonfinite(fn.y))
        return 0.0;
    float nc = clamp(fn.z, 0.0, 1.0);
    if (!(nc > 0.0))
        return 0.0;
    float dv = length((fn.xy - fxy) * vscale);
    return ad_nonfinite(dv) ? 0.0 : nc * dv;
}
float rs_p8_boundary(ivec2 blk, ivec2 fsz)
{
#ifdef AD_RS_P8
    ivec2 p8sz = textureSize(rs_p8, 0);
    if (p8sz.x <= 0 || p8sz.y <= 0)
        return 0.0;
    ivec2 p8lim = p8sz - ivec2(1);
    ivec2 p8lo = clamp(ivec2(floor((vec2(rs_blk_lo) + vec2(0.5)) * vec2(p8sz) / vec2(max(fsz, ivec2(1))))), ivec2(0), p8lim);
    ivec2 p8hi = clamp(ivec2(floor((vec2(rs_blk_hi) + vec2(0.5)) * vec2(p8sz) / vec2(max(fsz, ivec2(1))))), p8lo, p8lim);
    ivec2 p8b = clamp(ivec2(floor((vec2(blk) + vec2(0.5)) * vec2(p8sz) / vec2(max(fsz, ivec2(1))))), p8lo, p8hi);
    int lc = int(floor(texelFetch(rs_p8, p8b, 0).AD_RS_P8_CH + 0.5)) & 3;
    int l0 = int(floor(texelFetch(rs_p8, clamp(p8b + ivec2(-1, 0), p8lo, p8hi), 0).AD_RS_P8_CH + 0.5)) & 3;
    int l1 = int(floor(texelFetch(rs_p8, clamp(p8b + ivec2( 1, 0), p8lo, p8hi), 0).AD_RS_P8_CH + 0.5)) & 3;
    int l2 = int(floor(texelFetch(rs_p8, clamp(p8b + ivec2( 0,-1), p8lo, p8hi), 0).AD_RS_P8_CH + 0.5)) & 3;
    int l3 = int(floor(texelFetch(rs_p8, clamp(p8b + ivec2( 0, 1), p8lo, p8hi), 0).AD_RS_P8_CH + 0.5)) & 3;
    return (lc != l0 || lc != l1 || lc != l2 || lc != l3) ? 1.0 : 0.0;
#else
    return 0.0;
#endif
}
#define STABILISE_AND_STORE { \
    const vec3 kr = AD_KW; \
    float r = dot(o.rgb, kr) - dot(fa.rgb, kr); \
    if (ad_nonfinite(r)) r = 0.0; \
    r = clamp(r, -65504.0, 65504.0); \
    float rs = r; \
    vec2 sps = rs_crop.xy + (s - src_origin) / max(src_size, vec2(1e-6)) * rs_crop.zw; \
    ivec2 fsz = textureSize(rs_field, 0); \
    ivec2 blk = clamp(ivec2(floor(sps / max(rs_block_px, 1.0))), ivec2(0), fsz - ivec2(1)); \
    vec4 f = texelFetch(rs_field, blk, 0); \
    float trust_val = texelFetch(rs_trust, ivec2(0), 0).r; \
    bool frame_ok = !ad_nonfinite(trust_val) && trust_val >= rs_min_share; \
    bool f_xy_ok = !ad_nonfinite(f.x) && !ad_nonfinite(f.y); \
    float conf = (frame_ok && f_xy_ok && !ad_nonfinite(f.z)) ? min(clamp(f.z, 0.0, 1.0), rs_motion_trust) : 0.0; \
    float vscale = (!ad_nonfinite(rs_vec_scale) && rs_vec_scale > 0.0) ? rs_vec_scale : 1.0; \
    vec4 fn0 = texelFetch(rs_field, clamp(blk + ivec2(-1, 0), rs_blk_lo, rs_blk_hi), 0); \
    vec4 fn1 = texelFetch(rs_field, clamp(blk + ivec2( 1, 0), rs_blk_lo, rs_blk_hi), 0); \
    vec4 fn2 = texelFetch(rs_field, clamp(blk + ivec2( 0,-1), rs_blk_lo, rs_blk_hi), 0); \
    vec4 fn3 = texelFetch(rs_field, clamp(blk + ivec2( 0, 1), rs_blk_lo, rs_blk_hi), 0); \
    float shear = 0.0; \
    shear = max(shear, rs_neighbor_dv(fn0, f.xy, f_xy_ok, vscale)); \
    shear = max(shear, rs_neighbor_dv(fn1, f.xy, f_xy_ok, vscale)); \
    shear = max(shear, rs_neighbor_dv(fn2, f.xy, f_xy_ok, vscale)); \
    shear = max(shear, rs_neighbor_dv(fn3, f.xy, f_xy_ok, vscale)); \
    float boundary_flag = rs_p8_boundary(blk, fsz); \
    float hold_gate = smoothstep(0.25, 0.75, conf) * (1.0 - smoothstep(0.5, 2.0, shear)) * (1.0 - boundary_flag); \
    float st_a = texelFetch(state, ivec2(0), 0).a; \
    if (rs_prev_valid > 0.5 && frame_ok && hold_gate > 0.0 && !ad_nonfinite(st_a) && st_a < 1.5) { \
        vec2 sprev = s - (f.xy * vscale) * src_size / max(rs_crop.zw, vec2(1e-6)); \
        vec2 qprev = (sprev - src_origin) / src_per_dst; \
        ivec2 psz = textureSize(rs_prev, 0); \
        float rp_near = texelFetch(rs_prev, clamp(ivec2(floor(qprev)), ivec2(0), psz - ivec2(1)), 0).r; \
        float rp_lin = texture(rs_prev, clamp(qprev, vec2(0.5), max(vec2(psz) - vec2(0.5), vec2(0.5))) / vec2(max(psz, ivec2(1)))).r; \
        float grainy = (AD_RS_HAS_GRAIN != 0) ? clamp((1.0 - g) / max(1.0 - rs_grain_floor, 1e-3), 0.0, 1.0) : 0.0; \
        float rp = mix(rp_lin, rp_near, smoothstep(0.05, 0.35, grainy)); \
        if (ad_nonfinite(rp)) rp = r; \
        rp = clamp(rp, -65504.0, 65504.0); \
        float rs_held = mix(rp, r, rs_alpha); \
        rs_held = mix(rs_held, r, smoothstep(0.25, 0.75, grainy)); \
        if (rs_noise > 0.0) { \
            float lim = rs_noise; \
            if (rs_linear > 0.5) { \
                float yl = max(dot(fa.rgb, kr), 0.0); \
                lim *= rs_slope(yl); \
            } \
            rs_held = r + clamp(rs_held - r, -lim, lim); \
        } \
        rs = mix(r, rs_held, hold_gate); \
        if (ad_nonfinite(rs)) rs = r; \
        rs = clamp(rs, -65504.0, 65504.0); \
    } \
    o.rgb += vec3(rs - r); \
    imageStore(rs_out, q, vec4(rs, 0.0, 0.0, 1.0)); \
    imageStore(dst, q, o); \
}
)GLSL";
		const char* const PLAIN_DEFINE = "#define STABILISE_AND_STORE imageStore(dst, q, o);\n";

		// -------------------------------------------------------------------------
		// Test-build-only hybrid scaler arms (Claude Order B, Entry #43).
		// Active ONLY when AdaptiveDownscale::Module::SetTestArmForTestBuild != Off.
		// -------------------------------------------------------------------------
		const char* const TA_SPLIT_FIXED_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(lin_out);
if (q.x < sz.x && q.y < sz.y) {
    ivec2 lim = textureSize(src, 0) - ivec2(1);
    vec3 v = texelFetch(src, clamp(u_origin + q, ivec2(0), lim), 0).rgb;
    v.r = ad_nonfinite(v.r) ? 0.0 : v.r;
    v.g = ad_nonfinite(v.g) ? 0.0 : v.g;
    v.b = ad_nonfinite(v.b) ? 0.0 : v.b;
    vec3 c_lin;
    vec3 x_carry;
    if (u_flags.x != 0) {
        vec3 y_norm = u_flags.y != 0 ? (v * u_pq_scale) : v;
        c_lin = clamp(y_norm, vec3(0.0), vec3(1.0));
        x_carry = y_norm - c_lin;
    } else {
        vec3 c_rgb = clamp(v, vec3(0.0), vec3(1.0));
        x_carry = v - c_rgb;
        c_lin = hs_lin_rgb(c_rgb, u_flags.y);
    }
    float p_luma = dot(c_lin, AD_KW);
    float c_luma = hs_enc_val(p_luma, u_flags.y);
    imageStore(lin_out, q, vec4(c_lin, p_luma));
    imageStore(code_out, q, vec4(c_luma, 0.0, 0.0, 1.0));
    imageStore(carry_out, q, vec4(x_carry, dot(x_carry, AD_KW)));
}
)GLSL";

		const char* const TA_SPLIT_ENLARGE_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(code_out);
if (q.x < sz.x && q.y < sz.y) {
    ivec2 lim = textureSize(src, 0) - ivec2(1);
    vec3 v = texelFetch(src, clamp(u_origin + q, ivec2(0), lim), 0).rgb;
    v.r = ad_nonfinite(v.r) ? 0.0 : v.r;
    v.g = ad_nonfinite(v.g) ? 0.0 : v.g;
    v.b = ad_nonfinite(v.b) ? 0.0 : v.b;
    vec3 y_norm = u_flags.y != 0 ? (v * u_pq_scale) : v;
    vec3 c_lin = clamp(y_norm, vec3(0.0), vec3(1.0));
    vec3 x_carry = y_norm - c_lin;
    vec3 c_code = hs_enc_rgb(c_lin, u_flags.y);
    float c_luma = hs_enc_val(dot(c_lin, AD_KW), u_flags.y);
    imageStore(code_out, q, vec4(c_code, c_luma));
    imageStore(carry_out, q, vec4(x_carry, dot(x_carry, AD_KW)));
}
)GLSL";

		const char* const TA_ORTHO_1D_BODY = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(dst);
if (p.x < sz.x && p.y < sz.y) {
    int along_x = u_cfg0.x;
    int kind = u_cfg0.y;
    int taps = u_cfg0.z;
    int axis_lo = u_bounds.x;
    int axis_hi = u_bounds.y;
    int other_coord = clamp(u_bounds.z + (along_x != 0 ? p.y : p.x), u_bounds.z, u_bounds.w);
    int out_coord = along_x != 0 ? p.x : p.y;
    float a0 = u_geom.x;
    float scale = u_geom.y;
    float b_scale = u_geom.z;
    float radius = u_geom.w;
    vec4 acc = vec4(0.0);
    float wsum = 0.0;
    if (kind == 3) {
        float a = a0 + float(out_coord) * scale;
        float b_end = a + scale;
        int k0 = int(floor(a));
        int k1 = int(floor(b_end));
        for (int t = 0; t < 64; ++t) {
            int k = k0 + t;
            if (k > k1)
                break;
            float ov = max(0.0, min(float(k + 1), b_end) - max(float(k), a));
            if (ov > 0.0) {
                int kc = clamp(k, axis_lo, axis_hi);
                ivec2 sp = along_x != 0 ? ivec2(kc, other_coord) : ivec2(other_coord, kc);
                acc += ov * texelFetch(src, sp, 0);
                wsum += ov;
            }
        }
        if (abs(wsum) > 1e-12)
            acc /= wsum;
    } else {
        float c = a0 + (float(out_coord) + 0.5) * scale - 0.5;
        int i0 = int(floor(c)) - (taps / 2) + 1;
        for (int t = 0; t < 64; ++t) {
            if (t >= taps)
                break;
            int k = i0 + t;
            float w = hs_weight(kind, radius, u_filt.x, u_filt.y, (float(k) - c) / b_scale);
            int kc = clamp(k, axis_lo, axis_hi);
            ivec2 sp = along_x != 0 ? ivec2(kc, other_coord) : ivec2(other_coord, kc);
            acc += w * texelFetch(src, sp, 0);
            wsum += w;
        }
        if (abs(wsum) > 1e-12)
            acc /= wsum;
        float ar = u_filt.z;
        if (ar > 0.0) {
            int k0 = clamp(int(floor(c)), axis_lo, axis_hi);
            int k1 = clamp(int(floor(c)) + 1, axis_lo, axis_hi);
            ivec2 sp0 = along_x != 0 ? ivec2(k0, other_coord) : ivec2(other_coord, k0);
            ivec2 sp1 = along_x != 0 ? ivec2(k1, other_coord) : ivec2(other_coord, k1);
            vec4 vp = texelFetch(src, sp0, 0);
            vec4 vq = texelFetch(src, sp1, 0);
            vec4 lo = min(vp, vq);
            vec4 hi = max(vp, vq);
            acc = acc + ar * (clamp(acc, lo, hi) - acc);
        }
    }
    acc.r = ad_nonfinite(acc.r) ? 0.0 : acc.r;
    acc.g = ad_nonfinite(acc.g) ? 0.0 : acc.g;
    acc.b = ad_nonfinite(acc.b) ? 0.0 : acc.b;
    acc.a = ad_nonfinite(acc.a) ? 0.0 : acc.a;
    imageStore(dst, p, acc);
}
)GLSL";

		const char* const TA_RANGE_1D_BODY = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(dst);
if (p.x < sz.x && p.y < sz.y) {
    int along_x = u_cfg.x;
    int first_pass = u_cfg.y;
    int axis_lo = u_bounds.x;
    int axis_hi = u_bounds.y;
    int other_coord = clamp(u_bounds.z + (along_x != 0 ? p.y : p.x), u_bounds.z, u_bounds.w);
    int out_coord = along_x != 0 ? p.x : p.y;
    float c = u_geom.x + (float(out_coord) + 0.5) * u_geom.y - 0.5;
    float r = u_geom.z;
    int i0 = int(ceil(c - r + 1e-6));
    int i1 = int(floor(c + r - 1e-6));
    if (i1 < i0) {
        int mid = int(floor(c + 0.5));
        i0 = mid;
        i1 = mid;
    }
    float lo = 1e30;
    float hi = -1e30;
    for (int t = 0; t < 64; ++t) {
        int k = i0 + t;
        if (k > i1)
            break;
        int kc = clamp(k, axis_lo, axis_hi);
        ivec2 sp = along_x != 0 ? ivec2(kc, other_coord) : ivec2(other_coord, kc);
        vec4 sv = texelFetch(src, sp, 0);
        if (first_pass != 0) {
            float v = ad_nonfinite(sv.a) ? 0.0 : sv.a;
            lo = min(lo, v);
            hi = max(hi, v);
        } else {
            float vl = ad_nonfinite(sv.r) ? 0.0 : sv.r;
            float vh = ad_nonfinite(sv.g) ? 0.0 : sv.g;
            lo = min(lo, vl);
            hi = max(hi, vh);
        }
    }
    if (!(lo <= hi)) {
        lo = 0.0;
        hi = 0.0;
    }
    imageStore(dst, p, vec4(lo, hi, 0.0, 1.0));
}
)GLSL";

		const char* const TA_FIXED_PREGB_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(pre_gb_out);
if (q.x < size.x && q.y < size.y) {
    vec4 fl = texelFetch(fixed_lin, q, 0);
    vec4 fc = texelFetch(fixed_code, q, 0);
    vec2 rng_lh = texelFetch(fixed_range, q, 0).rg;
    vec4 ss = texelFetch(hooked, q, 0);
    vec2 s = src_origin + (vec2(q) + vec2(0.5)) * src_per_dst;
    float e = texture(edge, (s - edge_origin) / vec2(textureSize(edge, 0))).r;
#ifdef AD_GRAIN_PUBLISHED
    float g;
    {
        vec2 gu = (s - src_origin) / max(src_size, vec2(1e-6));
#ifdef AD_HAS_NLS
        if (grain_nls_active > 0.5)
            gu = clamp(vec2(nls_coordinate(gu.x, nls_scale.x, nls_protect.x),
                            nls_coordinate(gu.y, nls_scale.y, nls_protect.y)), vec2(0.0), vec2(1.0));
#endif
        float y_slope = (is_linear != 0)
            ? (is_hdr_pq != 0 ? (fl.a / max(pq_scale, 1e-6)) : fl.a)
            : hs_enc_val(fl.a, is_hdr_pq);
        float gslope = hb_grain_slope(y_slope);
        float gscale = grain_level_scale * gslope;
        vec2 gsp = grain_crop.xy + gu * grain_crop.zw;
        ivec2 lsize = textureSize(grain_level, 0);
#ifndef AD_GRAIN_ORG
#define AD_GRAIN_ORG vec2(0.0)
#endif
        float gblk = max(grain_block_px, 1.0);
        ivec2 l_lo = clamp(ivec2(floor((grain_crop.xy - AD_GRAIN_ORG) / gblk + vec2(1e-6))), ivec2(0), lsize - ivec2(1));
        ivec2 l_hi = clamp(ivec2(ceil((grain_crop.xy + grain_crop.zw - AD_GRAIN_ORG) / gblk - vec2(1e-6))) - ivec2(1), l_lo, lsize - ivec2(1));
        vec2 lpos = clamp((gsp - AD_GRAIN_ORG) / gblk - vec2(0.5), vec2(l_lo), vec2(l_hi));
        ivec2 l0 = clamp(ivec2(floor(lpos)), l_lo, l_hi);
        vec2 lt = clamp(lpos - vec2(l0), vec2(0.0), vec2(1.0));
        float g00 = hb_grain_block(texelFetch(grain_level, clamp(l0 + ivec2(0, 0), l_lo, l_hi), 0).x, grain_lo, grain_hi, grain_floor, gscale);
        float g10 = hb_grain_block(texelFetch(grain_level, clamp(l0 + ivec2(1, 0), l_lo, l_hi), 0).x, grain_lo, grain_hi, grain_floor, gscale);
        float g01 = hb_grain_block(texelFetch(grain_level, clamp(l0 + ivec2(0, 1), l_lo, l_hi), 0).x, grain_lo, grain_hi, grain_floor, gscale);
        float g11 = hb_grain_block(texelFetch(grain_level, clamp(l0 + ivec2(1, 1), l_lo, l_hi), 0).x, grain_lo, grain_hi, grain_floor, gscale);
        float gx0 = g00 + lt.x * (g10 - g00);
        float gx1 = g01 + lt.x * (g11 - g01);
        g = gx0 + lt.y * (gx1 - gx0);
    }
#else
    float g = grain_floor;
#endif
#ifdef AD_USE_MAP
    {
        vec2 u = (s - src_origin) / max(src_size, vec2(1e-6));
#ifdef AD_HAS_NLS
        if (nls_active > 0.5)
            u = clamp(vec2(nls_coordinate(u.x, nls_scale.x, nls_protect.x),
                           nls_coordinate(u.y, nls_scale.y, nls_protect.y)), vec2(0.0), vec2(1.0));
#endif
        vec2 sp = crop.xy + u * crop.zw;
        ivec2 msize = textureSize(grain_map, 0);
        float mblk = max(map_block_px, 1.0);
        ivec2 g_lo = clamp(ivec2(floor(crop.xy / mblk + vec2(1e-6))), ivec2(0), msize - ivec2(1));
        ivec2 g_hi = clamp(ivec2(ceil((crop.xy + crop.zw) / mblk - vec2(1e-6))) - ivec2(1), g_lo, msize - ivec2(1));
        vec2 gpos = clamp(sp / mblk - vec2(0.5), vec2(g_lo), vec2(g_hi));
        ivec2 g0 = clamp(ivec2(floor(gpos)), g_lo, g_hi);
        vec2 mt = clamp(gpos - vec2(g0), vec2(0.0), vec2(1.0));
        float acc = 0.0;
        for (int yy = 0; yy <= 1; ++yy)
            for (int xx = 0; xx <= 1; ++xx) {
                vec4 mm = texelFetch(grain_map, clamp(g0 + ivec2(xx, yy), g_lo, g_hi), 0);
                float mw = (xx == 1 ? mt.x : 1.0 - mt.x) * (yy == 1 ? mt.y : 1.0 - mt.y);
                acc += mw * (mm.g > 0.5 ? mm.r : g);
            }
        g = acc;
    }
#endif
    float t = clamp((1.0 - e) * g, 0.0, 1.0);
    float wt = 0.2 * t;
    float L_lin = ad_nonfinite(fl.a) ? 0.0 : fl.a;
    float G_code = ad_nonfinite(fc.r) ? 0.0 : fc.r;
    float G_lin = hs_lin_val(G_code, is_hdr_pq);
    float ss_lin;
    if (is_linear != 0) {
        vec3 ssn = is_hdr_pq != 0 ? (ss.rgb * pq_scale) : ss.rgb;
        ss_lin = dot(ssn, AD_KW);
    } else {
        ss_lin = dot(hs_lin_rgb(max(ss.rgb, vec3(0.0)), is_hdr_pq), AD_KW);
    }
    if (ad_nonfinite(ss_lin)) ss_lin = L_lin;
    float b_unclipped = L_lin + wt * (ss_lin - L_lin);
    float G_blend = G_lin + wt * (ss_lin - G_lin);
    float G_clip = clamp(G_blend, rng_lh.x, rng_lh.y);
    float H = max(G_clip - rng_lh.x, 0.0);
    imageStore(pre_gb_out, q, vec4(G_clip, b_unclipped - G_clip, H, L_lin));
}
)GLSL";

		const char* const TA_FIXED_GIVEBACK_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    float k[3] = float[3](0.25, 0.5, 0.25);
    float e_blur = 0.0;
    float s_blur = 0.0;
    for (int dy = -1; dy <= 1; ++dy) {
        int yy = clamp(q.y + dy, 0, size.y - 1);
        float wy = k[dy + 1];
        for (int dx = -1; dx <= 1; ++dx) {
            int xx = clamp(q.x + dx, 0, size.x - 1);
            float wxy = wy * k[dx + 1];
            vec4 pg = texelFetch(pre_gb, ivec2(xx, yy), 0);
            e_blur += wxy * pg.g;
            s_blur += wxy * pg.b;
        }
    }
    vec4 pg0 = texelFetch(pre_gb, q, 0);
    vec2 rng_lh = texelFetch(fixed_range, q, 0).rg;
    float ratio = clamp(e_blur / max(s_blur, 1e-5), -0.5, 3.0);
    float out_lin = clamp(pg0.r + pg0.b * ratio, rng_lh.x, rng_lh.y);
    float L_lin = pg0.a;
    vec3 fa_rgb = texelFetch(fixed_lin, q, 0).rgb;
    vec3 x_down = texelFetch(carry_out, q, 0).rgb;
    vec3 out_rgb;
    if (u_flags.x != 0) {
        vec3 out_norm = fa_rgb + vec3(out_lin - L_lin) + x_down;
        out_rgb = u_flags.y != 0 ? (out_norm * u_inv_pq_scale) : out_norm;
    } else {
        out_rgb = hs_enc_rgb(fa_rgb, u_flags.y) + vec3(hs_enc_val(out_lin, u_flags.y) - hs_enc_val(L_lin, u_flags.y)) + x_down;
    }
    out_rgb.r = ad_nonfinite(out_rgb.r) ? 0.0 : out_rgb.r;
    out_rgb.g = ad_nonfinite(out_rgb.g) ? 0.0 : out_rgb.g;
    out_rgb.b = ad_nonfinite(out_rgb.b) ? 0.0 : out_rgb.b;
    imageStore(dst, q, vec4(out_rgb, texelFetch(hooked, q, 0).a));
}
)GLSL";

		const char* const TA_ENLARGE_BLEND_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    vec4 ss = texelFetch(hooked, q, 0);
    vec4 sh = texelFetch(enlarge_sharp, q, 0);
#ifdef TA_ENLARGE_PURE
    float w = 1.0;
#else
    vec4 sf = texelFetch(enlarge_safe, q, 0);
    vec2 s = src_origin + (vec2(q) + vec2(0.5)) * src_per_dst;
    float e = texture(edge, (s - edge_origin) / vec2(textureSize(edge, 0))).r;
#ifdef AD_GRAIN_PUBLISHED
    float g;
    {
        vec2 gu = (s - src_origin) / max(src_size, vec2(1e-6));
#ifdef AD_HAS_NLS
        if (grain_nls_active > 0.5)
            gu = clamp(vec2(nls_coordinate(gu.x, nls_scale.x, nls_protect.x),
                            nls_coordinate(gu.y, nls_scale.y, nls_protect.y)), vec2(0.0), vec2(1.0));
#endif
        float y_slope = dot(sf.rgb, AD_KW);
#ifdef TA_IS_LINEAR
        y_slope = hs_lin_val(sf.a, is_hdr_pq);
        if (is_hdr_pq != 0)
            y_slope *= inv_pq_scale;
#endif
        float gslope = hb_grain_slope(y_slope);
        float gscale = grain_level_scale * gslope;
        vec2 gsp = grain_crop.xy + gu * grain_crop.zw;
        ivec2 lsize = textureSize(grain_level, 0);
#ifndef AD_GRAIN_ORG
#define AD_GRAIN_ORG vec2(0.0)
#endif
        float gblk = max(grain_block_px, 1.0);
        ivec2 l_lo = clamp(ivec2(floor((grain_crop.xy - AD_GRAIN_ORG) / gblk + vec2(1e-6))), ivec2(0), lsize - ivec2(1));
        ivec2 l_hi = clamp(ivec2(ceil((grain_crop.xy + grain_crop.zw - AD_GRAIN_ORG) / gblk - vec2(1e-6))) - ivec2(1), l_lo, lsize - ivec2(1));
        vec2 lpos = clamp((gsp - AD_GRAIN_ORG) / gblk - vec2(0.5), vec2(l_lo), vec2(l_hi));
        ivec2 l0 = clamp(ivec2(floor(lpos)), l_lo, l_hi);
        vec2 lt = clamp(lpos - vec2(l0), vec2(0.0), vec2(1.0));
        float g00 = hb_grain_block(texelFetch(grain_level, clamp(l0 + ivec2(0, 0), l_lo, l_hi), 0).x, grain_lo, grain_hi, grain_floor, gscale);
        float g10 = hb_grain_block(texelFetch(grain_level, clamp(l0 + ivec2(1, 0), l_lo, l_hi), 0).x, grain_lo, grain_hi, grain_floor, gscale);
        float g01 = hb_grain_block(texelFetch(grain_level, clamp(l0 + ivec2(0, 1), l_lo, l_hi), 0).x, grain_lo, grain_hi, grain_floor, gscale);
        float g11 = hb_grain_block(texelFetch(grain_level, clamp(l0 + ivec2(1, 1), l_lo, l_hi), 0).x, grain_lo, grain_hi, grain_floor, gscale);
        float gx0 = g00 + lt.x * (g10 - g00);
        float gx1 = g01 + lt.x * (g11 - g01);
        g = gx0 + lt.y * (gx1 - gx0);
    }
#else
    float g = grain_floor;
#endif
    float w = clamp(1.0 - (1.0 - e) * (1.0 - g), 0.0, 1.0);
#endif
    float y_target;
#ifdef TA_IS_LINEAR
    vec3 carry = texelFetch(enlarge_carry, q, 0).rgb;
#ifdef TA_ENLARGE_PURE
    float y_code = sh.a;
#else
    float y_code = sf.a + w * (sh.a - sf.a);
#endif
    float y_norm = hs_lin_val(y_code, is_hdr_pq) + dot(carry, AD_KW);
    y_target = is_hdr_pq != 0 ? (y_norm * inv_pq_scale) : y_norm;
#else
#ifdef TA_ENLARGE_PURE
    y_target = dot(sh.rgb, AD_KW);
#else
    float y_safe = dot(sf.rgb, AD_KW);
    float y_sharp = dot(sh.rgb, AD_KW);
    y_target = y_safe + w * (y_sharp - y_safe);
#endif
#endif
    float y_hook = dot(ss.rgb, AD_KW);
    vec4 o = ss;
    o.rgb = ss.rgb + vec3(y_target - y_hook);
    o.r = ad_nonfinite(o.r) ? 0.0 : o.r;
    o.g = ad_nonfinite(o.g) ? 0.0 : o.g;
    o.b = ad_nonfinite(o.b) ? 0.0 : o.b;
    imageStore(dst, q, o);
}
)GLSL";

		using VpvGpu::Sampled;
		using VpvGpu::Storage;

		bool Ensure(pl_gpu gpu, pl_tex& tex, int w, int h, int components, int depth, bool renderable,
			bool linear, bool hostReadable = false)
		{
			// Audit 2026-10-16: at least the depth asked for (float32Picture can raise it). Never
			// "equal": a GPU format deeper than asked would recreate - and wipe - the texture
			// every frame (the per-frame state, the residual hold).
			if (tex && tex->params.w == w && tex->params.h == h && tex->params.format &&
				tex->params.format->component_depth[0] >= depth &&
				(!hostReadable || tex->params.host_readable))
				return true;
			enum pl_fmt_caps caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE);
			if (renderable) caps = static_cast<enum pl_fmt_caps>(caps | PL_FMT_CAP_RENDERABLE);
			if (linear) caps = static_cast<enum pl_fmt_caps>(caps | PL_FMT_CAP_LINEAR);
			if (hostReadable) caps = static_cast<enum pl_fmt_caps>(caps | PL_FMT_CAP_HOST_READABLE);
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, components, depth, depth, caps);
			if (!fmt)
				return false;
			pl_tex_params params{};
			params.w = w;
			params.h = h;
			params.format = fmt;
			params.sampleable = true;
			params.storable = true;
			params.renderable = renderable;
			params.host_readable = hostReadable;
			return pl_tex_recreate(gpu, &tex, &params);
		}

		// Audit 2026-10-16: a picture texture (the faithful branch) in 32-bit
		// float when wanted, else (or without a suitable rgba32f) 16-bit float.
		bool EnsurePicture(pl_gpu gpu, pl_tex& tex, int w, int h, bool float32, bool* halfFallback = nullptr)
		{
			if (float32 && Ensure(gpu, tex, w, h, 4, 32, true, true))
				return true;
			if (float32 && halfFallback)
				*halfFallback = true;   // GEM-W1B V3 MUST-6: 32-bit asked, 16-bit used: reported by the stage
			return Ensure(gpu, tex, w, h, 4, 16, true, true);
		}

		bool Compute(pl_dispatch dispatch, const char* description, const char* header, const char* body,
			const pl_shader_desc* descriptors, int numDescriptors, const pl_shader_var* variables,
			int numVariables, int groupsX, int groupsY, size_t computeShmem = 0)
		{
			return VpvGpu::Pass(dispatch, description, header, body, descriptors, numDescriptors,
				variables, numVariables, groupsX, groupsY, computeShmem);
		}

		// No change: SIG_NONE. Handing libplacebo's own texture back counts as
		// a resize when it is a larger pooled texture (POST/PRE_KERNEL may not
		// be resized).
		pl_hook_res Unchanged(const pl_hook_params*)
		{
			pl_hook_res res{};
			res.output = PL_HOOK_SIG_NONE;
			return res;
		}
	}

	Module::Module()
	{
		measure.stages = PL_HOOK_PRE_KERNEL;
		measure.input = PL_HOOK_SIG_TEX;
		measure.priv = this;
		measure.hook = &Module::RunMeasure;
		measure.signature = 0x5650414453444D45ull;   // "VPADSDME"
		blend.stages = PL_HOOK_POST_KERNEL;
		blend.input = PL_HOOK_SIG_TEX;
		blend.priv = this;
		blend.hook = &Module::RunBlend;
		blend.signature = 0x565041445344424Cull;     // "VPADSDBL"
	}

	Module::~Module()
	{
		// SCO-S-4: the pl_gpu may already be destroyed, so nothing is released or dereferenced here (Route4k does the same);
		// the host calls Release() while the device lives (CaptureHost.h).
		faithful = lowres = edge = state = map[0] = map[1] = motionMap[0] = motionMap[1] = nullptr;
		residual[0] = residual[1] = nullptr;
		edgeLocal = focusLocal = nullptr;
		taTmp = taSrcLin = taSrcNorm = taSrcCarry = taCarryOut = nullptr;
		taFixedLin = taFixedCode = taFixedRange = taFixedPreGb = nullptr;
		taEnlargeSafe = taEnlargeSharp = nullptr;
		paramSsboPool.Forget();
		gpu = nullptr;
	}

	void Module::ForgetMap()
	{
		mapReady = false;
		mapSequence = 0;
		mapSourceCrop = pl_rect2df{};
		mapNls = NlsMaskMapping::Mapping{};
		mapState = MapState::NoField;
		residualSequence = 0;
		residualPrevValid = false;
		residualCropValid = false;
		lastResidualCrop = pl_rect2df{};
		motionReady = false;
		motionSequence = 0;
		motionSourceCrop = pl_rect2df{};
		motionNls = NlsMaskMapping::Mapping{};
		cutContinuous = false;
		cutResolved = false;   // gate B-S2: the next frame asks the cut again
	}

	void Module::ForgetGpuHandles(bool keepFreshExternal)
	{
		// SCO-S-3: handles belong to another pl_gpu that may already be destroyed; forget without dereferencing it.
		faithfulScaler.Release(nullptr);
		faithful = lowres = edge = state = map[0] = map[1] = motionMap[0] = motionMap[1] = nullptr;
		residual[0] = residual[1] = nullptr;
		edgeLocal = focusLocal = nullptr;
		taTmp = taSrcLin = taSrcNorm = taSrcCarry = taCarryOut = nullptr;
		taFixedLin = taFixedCode = taFixedRange = taFixedPreGb = nullptr;
		taEnlargeSafe = taEnlargeSharp = nullptr;
		taActive = taFixedMode = taLinearHook = taHdrPq = taEnlargePure = taEnlargeHasCarry = false;
		paramSsboPool.Forget();
		motionPhysicsPhase = false;
		edgeOrdinal.Reset();
		residualIndex = 0;
		residualPrevValid = false;
		residualCropValid = false;
		residualSequence = 0;
		residualW = residualH = 0;
		lastResidualCrop = pl_rect2df{};
		motionIndex = 0;
		motionReady = false;
		motionSequence = 0;
		motionSourceCrop = pl_rect2df{};
		motionNls = NlsMaskMapping::Mapping{};
		motionState = MotionState::Off;
		upscaleRatio = 0;
		mapIndex = 0;
		mapReady = false;
		mapSequence = 0;
		mapSourceCrop = pl_rect2df{};
		mapNls = NlsMaskMapping::Mapping{};
		mapState = MapState::Off;
		if (!keepFreshExternal || !grainFieldFreshForFrame)
		{
			grainField = GrainField();
			grainFieldFreshForFrame = false;
		}
		if (!keepFreshExternal || !grainLevelFreshForFrame)
		{
			grainLevel = GrainLevelSource();
			grainLevelFreshForFrame = false;
		}
		publishedGrainUsed = false;
		publishedGrainDomainRefused = false;
		if (!keepFreshExternal || !motionFreshForFrame)
		{
			motion = Motion();
			motionFreshForFrame = false;
		}
		if (!keepFreshExternal) framePendingMeasure = false;
		gpu = nullptr;
		active = false;
		blendHalfFloatPicture = false;
		advancedSequence = 0;
		hasAdvanced = false;
		cutContinuous = false;
		cutResolved = false;
		stats = Stats();
	}

	void Module::Release()
	{
		if (gpu)
		{
			// The residual pair too (found 2026-10-31: it outlived Release and a new GPU recreated
			// it through the old one's texture).
			for (pl_tex* tex : { &lowres, &edge, &state, &map[0], &map[1], &motionMap[0], &motionMap[1],
				&residual[0], &residual[1], &edgeLocal, &focusLocal,
				&taTmp, &taSrcLin, &taSrcNorm, &taSrcCarry, &taCarryOut,
				&taFixedLin, &taFixedCode, &taFixedRange, &taFixedPreGb,
				&taEnlargeSafe, &taEnlargeSharp })
				if (*tex)
					pl_tex_destroy(gpu, tex);
			paramSsboPool.Destroy(gpu);
		}
		faithfulScaler.Release(gpu);
		ForgetGpuHandles();
	}

	// The cut event of the source frame about to advance: the shared one, the delivered cut of the skeleton's scene product (C5,
	// AdaptiveDownscaleCut.h; never a fade). Unavailable (no scene group for this frame): no cut verdict this frame, the cause is kept
	// and counted for the stage's status line and fallback entry.
	bool Module::ResolveCut()
	{
		// After a discontinuity (ForgetMap) only this frame's own group is read (previous = sequence - 1: no scan of skipped frames);
		// after a Release advancedSequence is 0 (the first frame).
		const uint64_t previous = cutContinuous || !hasAdvanced ? advancedSequence : (sequence > 0 ? sequence - 1 : 0);
		// Audit x5dup S3: the same (frame, previous) pair already asked (the frame did not advance after it): the same verdict, not
		// asked or counted again (the visible state from that ask stands).
		if (cutResolved && cutResolvedSequence == sequence && cutResolvedPrevious == previous)
			return cutResolvedValue;
		CutVerdict verdict;
		if (cutSource)
			verdict = cutSource(previous, sequence);
		else
			verdict.cause = "no cut source set";
		cutResolved = true;
		cutResolvedSequence = sequence;
		cutResolvedPrevious = previous;
		cutResolvedValue = false;
		lastApl = verdict.apl;
		aplCause = verdict.aplCause;
		stats.meanLuma = lastApl > 0.0f ? lastApl : 0.0f;
		if (verdict.state == CutVerdict::State::Known)
		{
			cutAvailable = true;
			cutCause.clear();
			if (verdict.fade && !verdict.cut)
				++cutFadeFrames;   // no snap on a fade (owner 09:20: partial reset, never a restart)
			if (verdict.cut && verdict.cutLate)
				++cutLateSnaps;
			cutResolvedValue = verdict.cut;
			return verdict.cut;
		}
		cutAvailable = false;
		cutCause = verdict.cause;
		++cutUnavailableFrames;
		return false;
	}

	void Module::SetFrame(const Settings& value, uint64_t sourceSequence, float seconds)
	{
		if (framePendingMeasure) { grainField = {}; grainLevel = {}; motion = {}; ClearFreshExternal(); }
		framePendingMeasure = true;
		active = false;
		settings = value;
		sequence = sourceSequence;
		static GeneralRate::FallbackNotice fallback;   // fixed-constant batch B7 2026-10-18: logged
		frameSeconds = GeneralRate::NoteFallback(fallback, std::isfinite(seconds) && seconds > 0.0f, "adaptive downscale frame time", 24.0) ? // GENERAL-REF: measured-rate fallback reported via GeneralRate::NoteFallback
			seconds : 1.0f / 24.0f;
	}

	pl_hook_res Module::RunMeasure(void* priv, const pl_hook_params* params)
	{
		const GpuAttribution::OwnerScope ownerScope("adaptive_scaling");
		return static_cast<Module*>(priv)->Measuring(params);
	}

	pl_hook_res Module::RunBlend(void* priv, const pl_hook_params* params)
	{
		const GpuAttribution::OwnerScope ownerScope("adaptive_scaling");
		return static_cast<Module*>(priv)->Blending(params);
	}

	bool Module::NativeStatsReadback() const
	{
		return false;
	}

	pl_hook_res Module::Measuring(const pl_hook_params* p)
	{
		const pl_hook_res unchanged = Unchanged(p);
		framePendingMeasure = false;
		if (p && p->gpu && gpu && gpu != p->gpu) ForgetGpuHandles(true);
		if (p && p->gpu) gpu = p->gpu;
		active = false;
		taActive = false;
		upscaleRatio = 0;
		motionState = MotionState::Off;   // set again by UpdateMotionMap when the measure runs
		motionFloorUsed = false;           // FIX1: set again by the blend (a frame it skips leaves no stale floor)
		motionFloorCause.clear();
		edgeMapStatus.clear();            // set again when the measure reads its edge map (CB-18 S3)
		struct FG { Module& m; ~FG() { if (!m.active) m.ClearFreshExternal(); } } fg{ *this };
		if (!p || !p->tex)
			return unchanged;
		float sx0 = std::fmin(p->src_rect.x0, p->src_rect.x1), sx1 = std::fmax(p->src_rect.x0, p->src_rect.x1);
		float sy0 = std::fmin(p->src_rect.y0, p->src_rect.y1), sy1 = std::fmax(p->src_rect.y0, p->src_rect.y1);
		const int dw = std::abs(p->dst_rect.x1 - p->dst_rect.x0), dh = std::abs(p->dst_rect.y1 - p->dst_rect.y0);
		if (dw <= 0 || dh <= 0 || !(sx1 - sx0 > 1e-4f) || !(sy1 - sy0 > 1e-4f))
			return unchanged;
		int ratio = 1;
		if (upscale.on)
		{
			// 8b: the source crop is shorter than the destination (the renderer's
			// gate); the base is PRE_KERNEL or a doubler's exact 2x.
			// One-axis (N9-P12): with the width given, either axis upscaled opens the gate and
			// the prescale ratio must hold on both axes.
			// CF-2 B1: the same test as a pure function (UpscaleBaseRatioOf, tests); any output ratio.
			ratio = UpscaleBaseRatioOf(upscale.nativeWidth, upscale.nativeHeight, sx1 - sx0, sy1 - sy0, dw, dh);
			if (ratio == 0)
				return unchanged;
		}
		// The SSIM shader's own condition: the source is made shorter (the
		// renderer's NATIVE_CROPPED.h > POSTKERNEL.h); and this picture too.
		else if (!sourceDownscales || !(sy1 - sy0 > static_cast<float>(dh) + 0.5f || sx1 - sx0 > static_cast<float>(dw) + 0.5f))   // either axis (audit 2026-10-16)
			return unchanged;
		pl_tex base = p->tex;
		if (ratio == 2)
		{
			const int hx0 = static_cast<int>(std::floor(sx0)), hy0 = static_cast<int>(std::floor(sy0));
			const int lw = (std::max)(1, (static_cast<int>(std::ceil(sx1)) - hx0 + 1) / 2);
			const int lh = (std::max)(1, (static_cast<int>(std::ceil(sy1)) - hy0 + 1) / 2);
			if (!Ensure(gpu, lowres, lw, lh, 4, 32, false, true))
			{
				++failures;
				return unchanged;
			}
			const float halveOrigin[2] = { static_cast<float>(hx0), static_cast<float>(hy0) };
			const pl_shader_desc d[2] = { Sampled("src", p->tex, false), Storage("dst", lowres) };
			const pl_shader_var v[1] = { { pl_var_vec2("origin"), halveOrigin, true } };
			static const std::string halveHeader = VpUnit::HalfLuma::GlslRgbaAt();
			if (!Compute(p->dispatch, "VideoProcessor adaptive upscale: doubler to source resolution", halveHeader.c_str(),
				HALVE_BODY, d, 2, v, 1, (lw + 15) / 16, (lh + 15) / 16))
			{
				++failures;
				return unchanged;
			}
			base = lowres;
			sx0 = (sx0 - hx0) * 0.5f;
			sx1 = (sx1 - hx0) * 0.5f;
			sy0 = (sy0 - hy0) * 0.5f;
			sy1 = (sy1 - hy0) * 0.5f;
		}
		const int ox = static_cast<int>(std::floor(sx0)), oy = static_cast<int>(std::floor(sy0));
		const int w = (std::max)(1, static_cast<int>(std::ceil(sx1)) - ox);
		const int h = (std::max)(1, static_cast<int>(std::ceil(sy1)) - oy);
		const int gx = (w + 15) / 16, gy = (h + 15) / 16;
		// GEM-077: one-axis upscale is faithful-only (w = 0, ga = 0 in BLEND_BODY), so it never reads edge, partial, or
		// motion_map; without residual hold it does not read state either, and with residual hold it only needs state.a (cut flag).
		const bool oneAxisUpscale = upscale.on && upscale.oneAxis;
		const bool oneAxisStabilise = oneAxisUpscale && settings.cnnResidualStabilise &&
			motion.field && motion.frameTrust && !motion.nls.valid &&
			motion.sourceCrop.x1 > motion.sourceCrop.x0 && motion.sourceCrop.y1 > motion.sourceCrop.y0;
		halfFloatPicture = false;
		const bool taFixedArm = (testArm == AdaptiveDownscale::TestArm::FixedShrink) && !upscale.on;
		const bool taEnlargeArm = (testArm == AdaptiveDownscale::TestArm::Kaiser8EnlargeHybrid ||
			testArm == AdaptiveDownscale::TestArm::Kaiser8EnlargePure) && upscale.on;
		const bool taEnlargePureMode = (testArm == AdaptiveDownscale::TestArm::Kaiser8EnlargePure) && upscale.on;
		const bool useTestArm = taFixedArm || taEnlargeArm;
		const bool skipEdgeAlloc = oneAxisUpscale || taEnlargePureMode;
		const bool skipStateAlloc = (oneAxisUpscale && !oneAxisStabilise) || taEnlargePureMode;
		const bool hadValidState = (state != nullptr && state->params.w == 1 && state->params.h == 1 &&
			state->params.storable && state->params.sampleable &&
			state->params.format != nullptr && state->params.format->num_components == 4 &&
			state->params.format->component_depth[0] >= 32);
		if ((!skipEdgeAlloc && !Ensure(gpu, edge, w, h, 1, 16, false, true)) ||
			(!skipStateAlloc && !Ensure(gpu, state, 1, 1, 4, 32, false, false)))
		{
			++failures;
			return unchanged;
		}

		// 1. The faithful branch (or test-build-only hybrid scaler arm when opted in via SetTestArmForTestBuild).
		const pl_color_system lumaSystem = p->orig_repr ? p->orig_repr->sys : p->repr.sys;
		const pl_color_primaries lumaPrimaries = p->orig_color ? p->orig_color->primaries : p->color.primaries;
		domain = MeasureDomainFor(p->color, lumaSystem, lumaPrimaries);
		const double ratioX = (sx1 - sx0) / (std::max)(1, dw), ratioY = (sy1 - sy0) / (std::max)(1, dh);
		const bool unequal = (std::max)(ratioX, ratioY) > 1.1 * (std::max)(1e-6, (std::min)(ratioX, ratioY));
		if (useTestArm)
		{
			if (!MeasureTestArm(p, base, ox, oy, w, h, sx0, sy0, sx1, sy1, dw, dh))
			{
				++failures;
				return unchanged;
			}
		}
		else
		{
			// ScalerPass (refs/123 N1): ortho = Lanczos r3 down-first (vertical over whole source columns, then across),
			// polar = ewa_lanczossharp; the call sequence is the one this branch always made. 32-bit float unless
			// float32Picture is off (an explicit setting, announced by the unit's Note).
			ScalerPass::Settings fs;
			fs.axis = ScalerPass::Axis::Both;
			fs.order = ScalerPass::Order::DownFirst;
			fs.antiring = settings.antiring;
			// F-23: disable scalar gamma quantStep on linear-light PRE_KERNEL hooks (linear HDR spans [0, 49.26]).
			fs.quantStep = (p->color.transfer == PL_COLOR_TRC_LINEAR) ? 0.0f : motion.quantStepNorm;
			fs.precision = settings.float32Picture ? ScalerPass::Precision::F32 : ScalerPass::Precision::F16;
			if (upscale.on && upscale.hasSafeFilter)
			{
				fs.filter = upscale.safeFilter;
			}
			else if (settings.faithfulOrtho || (settings.faithfulAuto && unequal))
			{
				fs.filter.kind = ScalerKernels::Kind::Lanczos;
				fs.filter.radius = 3;
			}
			else
			{
				fs.filter.kind = ScalerKernels::Kind::EwaLanczosSharp;
			}
			ScalerPass::Source fsrc;
			fsrc.tex = base;
			fsrc.x0 = sx0;
			fsrc.y0 = sy0;
			fsrc.x1 = sx1;
			fsrc.y1 = sy1;
			pl_tex out = nullptr;
			if (!faithfulScaler.Apply(gpu, p->dispatch, fsrc, dw, dh, fs, out, 0))
			{
				// Visible, not silent: the frame is passed through unchanged and counted.
				++failures;
				return unchanged;
			}
			faithful = out;
			// GEM-W1B V3 MUST-6: report visibly when 32-bit float was asked for and ScalerPass fell back to 16-bit float.
			halfFloatPicture = settings.float32Picture && faithful && faithful->params.format &&
				faithful->params.format->component_depth[0] < 32;
		}

		// 2. Edges and the per-workgroup grain sums (bug hunt 33 F3 / F4: the source's luma
		// weights; HDR decoded to relative linear, then the 2.2 reference as a linear picture).
		// The domain stays here: the blend's weights use it, and it is the domain the edge map is made in (the same colour
		// facts are offered with the stage picture below).
		const float origin[2] = { static_cast<float>(ox), static_cast<float>(oy) };
		const float region[2] = { static_cast<float>(w), static_cast<float>(h) };
		if (useTestArm && taEnlargePure)
		{
			// Kaiser8EnlargePure ("k4ar"): w = 1 unconditionally, no edge/grain/motion needed.
			motionState = MotionState::Off;
		}
		else if (oneAxisUpscale)
		{
			// GEM-077: skip AcquireMeasureEdgeMap, MEASURE_EDGE_ONLY_BODY, and UpdateMotionMap on one-axis upscale
			// (AD_FAITHFUL_ONLY: w = 0, ga = 0). When residual hold is active, keep only the 1-thread cut-flag state update.
			if (oneAxisStabilise)
			{
				const bool doAdvance = !hasAdvanced || sequence != advancedSequence;
				const float writeState = (doAdvance || !hadValidState) ? 1.0f : 0.0f;
				float cutIn = 0.0f;
				if (doAdvance)
					cutIn = ResolveCut() ? 1.0f : 0.0f;
				const pl_shader_desc d[1] = { Storage("state_io", state, PL_DESC_ACCESS_READWRITE) };
				const pl_shader_var v[3] = {
					{ pl_var_float("advance"), &writeState, true },
					{ pl_var_float("cut_in"), &cutIn, true },
					{ pl_var_float("grain_floor"), &settings.grainFloor, true } };
				if (!Compute(p->dispatch, "VideoProcessor adaptive upscale: cut state", nullptr, CUT_STATE_BODY,
					d, 1, v, 3, 1, 1))
				{
					++failures;
					return unchanged;
				}
				if (doAdvance)
				{
					advancedSequence = sequence;
					hasAdvanced = true;
					cutContinuous = true;
					stats.valid = true;
					stats.meanLuma = lastApl > 0.0f ? lastApl : 0.0f;
				}
			}
		}
		else
		{
			// CB slice 18 S3: the edge map of the WHOLE base picture is P1's kEdgeMap stage variant (design-EDGEMAP-DOMAIN-AXIS
			// rev 2): this picture is offered to P13 as the stage after scaling.geometry and its edge map asked for under
			// (seq, stage, size, ordinal); EdgeMapStageOrdinal keeps two pictures of one seq (the de-judder extras, a repeat)
			// apart. The crop is applied where the map is read (MEASURE_EDGE_ONLY_BODY), so no crop axis is needed in the key.
			// The memo path, its visible Unavailable and the no-memo dispatch live in MeasureEdgeMap.h (CPU-tested seam,
			// tests/MeasureEdgeMapTests.cpp); the no-memo branch dispatches THE shared fill into the module's own texture.
			const pl_tex em = AcquireMeasureEdgeMap(Vpv::Skeleton::CurrentFrameMemo(), edgeOrdinal, base, p->color, lumaSystem,
				lumaPrimaries,
				[&](std::string& why) -> pl_tex {
					if (!Ensure(gpu, edgeLocal, base->params.w, base->params.h, 2, 32, false, false) ||
						!Vpv::Regions::DispatchEdgeMapStage(p->dispatch, base, p->color, lumaSystem, lumaPrimaries, edgeLocal, why))
						return nullptr;
					return edgeLocal;
				},
				edgeMapStatus);
			if (em == nullptr)
			{
				++failures;
				return unchanged;
			}
			// G9: both upscale and downscale read kP10gGrainLevel directly in BLEND_BODY (zero private Laplacian pass),
			// so run MEASURE_EDGE_ONLY_BODY + CUT_STATE_BODY for both forms.
			{
				const pl_shader_desc d[2] = { Sampled("em", em, false), Storage("edge_out", edge) };
				const pl_shader_var v[4] = {
					{ pl_var_vec2("origin"), origin, true },
					{ pl_var_vec2("region"), region, true },
					{ pl_var_float("edge_lo"), &settings.edgeLo, true },
					{ pl_var_float("edge_hi"), &settings.edgeHi, true } };
				if (!Compute(p->dispatch, upscale.on ? "VideoProcessor adaptive upscale: edge" : "VideoProcessor adaptive downscale: edge",
					HybridBlend::EdgeRampGlsl(), MEASURE_EDGE_ONLY_BODY, d, 2, v, 4, gx, gy))
				{
					++failures;
					return unchanged;
				}
			}

			// 3. Cut-flag state update (once per source frame; ResolveCut populates P4 APL in lastApl / stats.meanLuma).
			{
				const bool doAdvance = !hasAdvanced || sequence != advancedSequence;
				const float writeState = (doAdvance || !hadValidState) ? 1.0f : 0.0f;
				float cutIn = 0.0f;
				if (doAdvance)
					cutIn = ResolveCut() ? 1.0f : 0.0f;
				const pl_shader_desc d[1] = { Storage("state_io", state, PL_DESC_ACCESS_READWRITE) };
				const pl_shader_var v[3] = {
					{ pl_var_float("advance"), &writeState, true },
					{ pl_var_float("cut_in"), &cutIn, true },
					{ pl_var_float("grain_floor"), &settings.grainFloor, true } };
				if (!Compute(p->dispatch, upscale.on ? "VideoProcessor adaptive upscale: cut state" : "VideoProcessor adaptive downscale: cut state",
					nullptr, CUT_STATE_BODY, d, 1, v, 3, 1, 1))
				{
					++failures;
					return unchanged;
				}
				if (doAdvance)
				{
					advancedSequence = sequence;
					hasAdvanced = true;
					cutContinuous = true;
					stats.valid = true;
					stats.meanLuma = lastApl > 0.0f ? lastApl : 0.0f;
				}
				// 4. 8-3: the temporal grain map (downscale only; reads state.a > 1.5 cut flag).
				// Test-build-only hybrid scaler arms strictly forbid motion vectors (UpdateMap advects along grainField.field).
				if (!upscale.on && !useTestArm && !UpdateMap(p->dispatch, doAdvance))
					++failures;
				// The motion-adapted factor map (reads state.a > 1.5 cut flag).
				// Test-build-only hybrid scaler arms strictly force motion strength to 0 (no vectors).
				if (!useTestArm && !UpdateMotionMap(p->dispatch, doAdvance))
					++failures;
				if (useTestArm)
				{
					mapState = MapState::Off;
					motionState = MotionState::Off;
				}
			}
		}

		srcRect = { sx0, sy0, sx1, sy1 };
		dstRect = p->dst_rect;
		edgeOrigin[0] = origin[0];
		edgeOrigin[1] = origin[1];
		upscaleRatio = upscale.on ? ratio : 0;
		active = true;
		return unchanged;
	}

	bool Module::UpdateMap(pl_dispatch dispatch, bool advance)
	{
		const GrainField& gf = grainField;
		const bool fieldPresent = settings.grainMap && gf.error && gf.field && gf.frameTrust &&
			gf.error->params.w == gf.field->params.w && gf.error->params.h == gf.field->params.h;
		if (!settings.grainMap)
		{
			mapReady = false;
			mapSourceCrop = pl_rect2df{};
			mapNls = NlsMaskMapping::Mapping{};
			mapState = MapState::Off;
			return true;
		}
		if (!fieldPresent)
		{
			// Frames without a field use the scalar; the map starts over when
			// the field comes back (it no longer follows the content).
			if (advance)
			{
				mapReady = false;
				mapSequence = 0;
				mapSourceCrop = pl_rect2df{};
				mapNls = NlsMaskMapping::Mapping{};
			}
			mapState = mapReady && mapSequence == sequence ? MapState::Used : MapState::NoField;
			return true;
		}
		if (!advance)
		{
			// A repeat or an extra of the same source frame: the map stands.
			mapState = mapReady && mapSequence == sequence ? MapState::Used : MapState::NoField;
			return true;
		}
		const int bw = gf.field->params.w, bh = gf.field->params.h;
		const bool resized = !map[0] || map[0]->params.w != bw || map[0]->params.h != bh;
		if (!Ensure(gpu, map[0], bw, bh, 4, 32, false, false, hostReadableMap) ||
			!Ensure(gpu, map[1], bw, bh, 4, 32, false, false, hostReadableMap))
		{
			mapReady = false;
			mapSourceCrop = pl_rect2df{};
			mapNls = NlsMaskMapping::Mapping{};
			mapState = MapState::NoField;
			return false;
		}
		// A gap in the source sequence (the measure paused, a drop) starts over: the old map no
		// longer follows the content (GEM-071).
		const bool first = resized || !mapReady || sequence != mapSequence + 1;
		const int next = 1 - mapIndex;
		const float firstF = first ? 1.0f : 0.0f;
		const float alpha = OnePole::AlphaForMs(frameSeconds * 1000.0f, settings.grainMapSmoothMs, OnePole::DtRule::AsGiven);
		const pl_shader_desc d[6] = { Sampled("field", gf.field, false), Sampled("grain_error", gf.error, false),
			Sampled("frame_trust", gf.frameTrust, false), Sampled("state", state, false),
			Sampled("map_in", map[mapIndex], false), Storage("map_out", map[next]) };
		const float fieldBlockPx = static_cast<float>(gf.fieldBlockPx > 0 ? gf.fieldBlockPx : 16);
		const float fieldVecScale = (gf.scaleToSourcePx > 0.0f && std::isfinite(gf.scaleToSourcePx)) ? gf.scaleToSourcePx : 1.0f;
		int cropBlkLo[2] = { 0, 0 };
		int cropBlkHi[2] = { (std::max)(0, bw - 1), (std::max)(0, bh - 1) };
		if (gf.sourceCrop.x1 > gf.sourceCrop.x0 && gf.sourceCrop.y1 > gf.sourceCrop.y0)
		{
			const int lx = (std::max)(0, (std::min)(bw - 1, static_cast<int>(std::floor(gf.sourceCrop.x0 / fieldBlockPx))));
			const int ly = (std::max)(0, (std::min)(bh - 1, static_cast<int>(std::floor(gf.sourceCrop.y0 / fieldBlockPx))));
			const int hx = (std::max)(lx, (std::min)(bw - 1, static_cast<int>(std::ceil(gf.sourceCrop.x1 / fieldBlockPx)) - 1));
			const int hy = (std::max)(ly, (std::min)(bh - 1, static_cast<int>(std::ceil(gf.sourceCrop.y1 / fieldBlockPx)) - 1));
			cropBlkLo[0] = lx; cropBlkLo[1] = ly;
			cropBlkHi[0] = hx; cropBlkHi[1] = hy;
		}
		int prevCropBlkLo[2] = { cropBlkLo[0], cropBlkLo[1] };
		int prevCropBlkHi[2] = { cropBlkHi[0], cropBlkHi[1] };
		if (!first && std::isfinite(mapSourceCrop.x0) && std::isfinite(mapSourceCrop.y0) &&
		    std::isfinite(mapSourceCrop.x1) && std::isfinite(mapSourceCrop.y1) &&
		    mapSourceCrop.x1 > mapSourceCrop.x0 && mapSourceCrop.y1 > mapSourceCrop.y0)
		{
			const float prevBpx = mapBlockPx > 0.0f ? mapBlockPx : fieldBlockPx;
			const int lx = (std::max)(0, (std::min)(bw - 1, static_cast<int>(std::floor(mapSourceCrop.x0 / prevBpx))));
			const int ly = (std::max)(0, (std::min)(bh - 1, static_cast<int>(std::floor(mapSourceCrop.y0 / prevBpx))));
			const int hx = (std::max)(lx, (std::min)(bw - 1, static_cast<int>(std::ceil(mapSourceCrop.x1 / prevBpx)) - 1));
			const int hy = (std::max)(ly, (std::min)(bh - 1, static_cast<int>(std::ceil(mapSourceCrop.y1 / prevBpx)) - 1));
			prevCropBlkLo[0] = lx; prevCropBlkLo[1] = ly;
			prevCropBlkHi[0] = hx; prevCropBlkHi[1] = hy;
		}
		const pl_shader_var v[14] = {
			{ pl_var_float("min_trusted_share"), &gf.minTrustedShare, true },
			{ pl_var_float("first_map"), &firstF, true },
			{ pl_var_float("shadow_bias"), &settings.shadowBias, true },
			{ pl_var_float("temporal_to_spatial"), &kTemporalToSpatial, true },
			{ pl_var_float("grain_lo"), &settings.grainLo, true },
			{ pl_var_float("grain_hi"), &settings.grainHi, true },
			{ pl_var_float("grain_floor"), &settings.grainFloor, true },
			{ pl_var_float("smooth_alpha"), &alpha, true },
			{ pl_var_float("field_block_px"), &fieldBlockPx, true },
			{ pl_var_float("field_vec_scale"), &fieldVecScale, true },
			{ pl_var_ivec2("crop_blk_lo"), cropBlkLo, true },
			{ pl_var_ivec2("crop_blk_hi"), cropBlkHi, true },
			{ pl_var_ivec2("prev_crop_blk_lo"), prevCropBlkLo, true },
			{ pl_var_ivec2("prev_crop_blk_hi"), prevCropBlkHi, true } };
		if (!Compute(dispatch, "VideoProcessor adaptive downscale: grain map", NONFINITE_GLSL, MAP_BODY, d, 6, v, 14,
			(bw + 15) / 16, (bh + 15) / 16))
		{
			mapReady = false;
			mapSourceCrop = pl_rect2df{};
			mapNls = NlsMaskMapping::Mapping{};
			mapState = MapState::NoField;
			return false;
		}
		mapIndex = next;
		mapReady = true;
		mapSequence = sequence;
		mapSourceCrop = gf.sourceCrop;
		mapBlockPx = fieldBlockPx;
		mapNls = gf.nls;
		mapState = MapState::Used;
		return true;
	}

	bool DispatchMotionMap(pl_dispatch dispatch, const MotionMapPass& pass)
	{
		if (!dispatch || !pass.field || !pass.frameTrust || !pass.state || !pass.mapIn || !pass.mapOut)
			return false;
		const int bw = pass.field->params.w, bh = pass.field->params.h;
		if (bw <= 0 || bh <= 0)
			return false;
		const float firstF = pass.first ? 1.0f : 0.0f;
		float alphaAttack = 1.0f, alphaRelease = 1.0f;
		MotionAttackReleaseAlphas(pass.frameSeconds, pass.smoothMs, alphaAttack, alphaRelease);
		const float fieldBlockPx = pass.fieldBlockPx > 0.0f ? pass.fieldBlockPx : 16.0f;
		const float fieldVecScale = (pass.fieldVecScale > 0.0f && std::isfinite(pass.fieldVecScale)) ? pass.fieldVecScale : 1.0f;
		const float refinedBlockPx = pass.refinedBlockPx > 0.0f ? pass.refinedBlockPx : 8.0f;
		int cropBlkLo[2] = { 0, 0 };
		int cropBlkHi[2] = { (std::max)(0, bw - 1), (std::max)(0, bh - 1) };
		if (pass.sourceCrop.x1 > pass.sourceCrop.x0 && pass.sourceCrop.y1 > pass.sourceCrop.y0)
		{
			const int lx = (std::max)(0, (std::min)(bw - 1, static_cast<int>(std::floor(pass.sourceCrop.x0 / fieldBlockPx))));
			const int ly = (std::max)(0, (std::min)(bh - 1, static_cast<int>(std::floor(pass.sourceCrop.y0 / fieldBlockPx))));
			const int hx = (std::max)(lx, (std::min)(bw - 1, static_cast<int>(std::ceil(pass.sourceCrop.x1 / fieldBlockPx)) - 1));
			const int hy = (std::max)(ly, (std::min)(bh - 1, static_cast<int>(std::ceil(pass.sourceCrop.y1 / fieldBlockPx)) - 1));
			cropBlkLo[0] = lx; cropBlkLo[1] = ly;
			cropBlkHi[0] = hx; cropBlkHi[1] = hy;
		}
		int prevCropBlkLo[2] = { cropBlkLo[0], cropBlkLo[1] };
		int prevCropBlkHi[2] = { cropBlkHi[0], cropBlkHi[1] };
		if (!pass.first && std::isfinite(pass.prevSourceCrop.x0) && std::isfinite(pass.prevSourceCrop.y0) &&
		    std::isfinite(pass.prevSourceCrop.x1) && std::isfinite(pass.prevSourceCrop.y1) &&
		    pass.prevSourceCrop.x1 > pass.prevSourceCrop.x0 && pass.prevSourceCrop.y1 > pass.prevSourceCrop.y0)
		{
			const int lx = (std::max)(0, (std::min)(bw - 1, static_cast<int>(std::floor(pass.prevSourceCrop.x0 / fieldBlockPx))));
			const int ly = (std::max)(0, (std::min)(bh - 1, static_cast<int>(std::floor(pass.prevSourceCrop.y0 / fieldBlockPx))));
			const int hx = (std::max)(lx, (std::min)(bw - 1, static_cast<int>(std::ceil(pass.prevSourceCrop.x1 / fieldBlockPx)) - 1));
			const int hy = (std::max)(ly, (std::min)(bh - 1, static_cast<int>(std::ceil(pass.prevSourceCrop.y1 / fieldBlockPx)) - 1));
			prevCropBlkLo[0] = lx; prevCropBlkLo[1] = ly;
			prevCropBlkHi[0] = hx; prevCropBlkHi[1] = hy;
		}
		std::vector<pl_shader_desc> d = {
			Sampled("field", pass.field, false),
			Sampled("frame_trust", pass.frameTrust, false),
			Sampled("state", pass.state, false),
			Sampled("map_in", pass.mapIn, false),
			Storage("map_out", pass.mapOut)
		};
		std::vector<pl_shader_var> v = {
			{ pl_var_float("min_trusted_share"), &pass.minTrustedShare, true },
			{ pl_var_float("first_map"), &firstF, true },
			{ pl_var_float("crop_h"), &pass.cropH, true },
			{ pl_var_float("frame_seconds"), &pass.frameSeconds, true },
			{ pl_var_float("speed_lo"), &pass.speedLo, true },
			{ pl_var_float("speed_hi"), &pass.speedHi, true },
			{ pl_var_float("motion_floor"), &pass.motionFloor, true },
			{ pl_var_float("smooth_alpha_attack"), &alphaAttack, true },
			{ pl_var_float("smooth_alpha_release"), &alphaRelease, true },
			{ pl_var_float("field_block_px"), &fieldBlockPx, true },
			{ pl_var_float("field_vec_scale"), &fieldVecScale, true },
			{ pl_var_ivec2("crop_blk_lo"), cropBlkLo, true },
			{ pl_var_ivec2("crop_blk_hi"), cropBlkHi, true },
			{ pl_var_ivec2("prev_crop_blk_lo"), prevCropBlkLo, true },
			{ pl_var_ivec2("prev_crop_blk_hi"), prevCropBlkHi, true }
		};
		std::string hdr = MotionHeader();
		if (pass.refined != nullptr)
		{
			d.push_back(Sampled("refined", pass.refined, false));
			v.push_back({ pl_var_float("refined_block_px"), &refinedBlockPx, true });
			hdr = std::string("#define AD_REFINED 1\n") + hdr;
		}
		if (pass.focusTex != nullptr)
		{
			d.push_back(Sampled("focus_tex", pass.focusTex, false));
			hdr = std::string("#define AD_FOCUS_TEX 1\n") + hdr;
		}
		return Compute(dispatch, "VideoProcessor adaptive scaling: motion-adapted weights", hdr.c_str(), MOTION_BODY,
			d.data(), static_cast<int>(d.size()), v.data(), static_cast<int>(v.size()), (bw + 15) / 16, (bh + 15) / 16);
	}

	bool Module::UpdateMotionMap(pl_dispatch dispatch, bool advance)
	{
		const float strength = MotionSanitizeUnit(settings.motionStrength);
		if (!(strength > 0.0f))
		{
			motionReady = false;
			motionSequence = 0;
			motionSourceCrop = pl_rect2df{};
			motionNls = NlsMaskMapping::Mapping{};
			motionState = MotionState::Off;
			return true;
		}
		const bool fieldPresent = motion.field && motion.frameTrust &&
			std::isfinite(motion.sourceCrop.x0) && std::isfinite(motion.sourceCrop.x1) &&
			std::isfinite(motion.sourceCrop.y0) && std::isfinite(motion.sourceCrop.y1) &&
			motion.sourceCrop.y1 > motion.sourceCrop.y0 && motion.sourceCrop.x1 > motion.sourceCrop.x0;
		if (!fieldPresent)
		{
			// No vectors for this frame (none running, unknown NLS, a discontinuity): factor 1 (today's
			// blend), visible as "no vectors"; the map starts over when they come back.
			if (advance)
			{
				motionReady = false;
				motionSequence = 0;
				motionSourceCrop = pl_rect2df{};
				motionNls = NlsMaskMapping::Mapping{};
			}
			motionState = motionReady && motionSequence == sequence ? MotionState::Used : MotionState::NoVectors;
			return true;
		}
		if (!advance)
		{
			motionState = motionReady && motionSequence == sequence ? MotionState::Used : MotionState::NoVectors;
			return true;
		}
		const int bw = motion.field->params.w, bh = motion.field->params.h;
		const int mapDepth = hostReadableMap ? 32 : 16;
		const bool resized = !motionMap[0] || motionMap[0]->params.w != bw || motionMap[0]->params.h != bh;
		if (!Ensure(gpu, motionMap[0], bw, bh, 4, mapDepth, false, false, hostReadableMap) ||
			!Ensure(gpu, motionMap[1], bw, bh, 4, mapDepth, false, false, hostReadableMap))
		{
			motionReady = false;
			motionSourceCrop = pl_rect2df{};
			motionNls = NlsMaskMapping::Mapping{};
			motionState = MotionState::NoVectors;
			return false;
		}
		pl_tex activeFocusTex = motion.focusTex;
		if (!activeFocusTex && motion.focusW > 0 && motion.focusH > 0 &&
			motion.focusRG16.size() == static_cast<size_t>(motion.focusW) * static_cast<size_t>(motion.focusH) * 2u)
		{
			const pl_fmt fFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			if (fFmt)
			{
				pl_tex_params fp{};
				fp.w = motion.focusW;
				fp.h = motion.focusH;
				fp.format = fFmt;
				fp.sampleable = true;
				fp.host_writable = true;
				if (pl_tex_recreate(gpu, &focusLocal, &fp))
				{
					pl_tex_transfer_params xfer{};
					xfer.tex = focusLocal;
					xfer.ptr = const_cast<uint16_t*>(motion.focusRG16.data());
					if (pl_tex_upload(gpu, &xfer))
						activeFocusTex = focusLocal;
				}
			}
		}
		// A gap in the source sequence (the measure paused, a drop) starts over: the old map no
		// longer follows the content.
		const int next = 1 - motionIndex;
		MotionMapPass pass;
		pass.field = motion.field;
		pass.frameTrust = motion.frameTrust;
		pass.state = state;
		pass.mapIn = motionMap[motionIndex];
		pass.mapOut = motionMap[next];
		pass.focusTex = activeFocusTex;
		pass.minTrustedShare = motion.minTrustedShare;
		pass.first = resized || !motionReady || sequence != motionSequence + 1;
		pass.cropH = motion.sourceCrop.y1 - motion.sourceCrop.y0;
		pass.frameSeconds = frameSeconds;
		pass.speedLo = settings.motionSpeedLo;
		pass.speedHi = settings.motionSpeedHi;
		pass.motionFloor = settings.motionFloor;
		pass.smoothMs = settings.motionSmoothMs;
		pass.fieldBlockPx = static_cast<float>(motion.fieldBlockPx > 0 ? motion.fieldBlockPx : 16);
		pass.fieldVecScale = (motion.scaleToSourcePx > 0.0f && std::isfinite(motion.scaleToSourcePx)) ? motion.scaleToSourcePx : 1.0f;
		pass.sourceCrop = motion.sourceCrop;
		pass.prevSourceCrop = pass.first ? motion.sourceCrop : motionSourceCrop;
		if (!DispatchMotionMap(dispatch, pass))
		{
			motionReady = false;
			motionSourceCrop = pl_rect2df{};
			motionNls = NlsMaskMapping::Mapping{};
			motionState = MotionState::NoVectors;
			return false;
		}
		motionIndex = next;
		motionReady = true;
		motionSequence = sequence;
		motionSourceCrop = motion.sourceCrop;
		motionBlockPx = pass.fieldBlockPx;
		motionNls = motion.nls;
		motionPhysicsPhase = motion.physicsPhase;
		motionShutterDuty = motion.shutterDuty;
		motionSigmaGradFloor = motion.sigmaGradFloor;
		motionState = MotionState::Used;
		return true;
	}

	pl_hook_res Module::Blending(const pl_hook_params* p)
	{
		const pl_hook_res unchanged = Unchanged(p);
		struct FG { Module& m; ~FG() { m.ClearFreshExternal(); } } fg{ *this };
		if (!p) return unchanged;
		if (p->gpu && gpu && gpu != p->gpu) { ForgetGpuHandles(true); gpu = p->gpu; return unchanged; }
		// The image is the destination rectangle's size; libplacebo may hand a
		// larger pooled texture, and POST_KERNEL may not be resized.
		const int w = std::abs(p->dst_rect.x1 - p->dst_rect.x0), h = std::abs(p->dst_rect.y1 - p->dst_rect.y0);
		if (!active || !p->tex || !faithful || w != faithful->params.w || h != faithful->params.h ||
			p->tex->params.w < w || p->tex->params.h < h)
			return unchanged;
		pl_tex out = p->get_tex(p->priv, w, h);
		if (!out || !out->params.storable)
		{
			++failures;
			return unchanged;
		}
		blendHalfFloatPicture = (out->params.format && out->params.format->component_depth[0] < 32) ||
			(p->tex->params.format && p->tex->params.format->component_depth[0] < 32);
		if (taActive)
			return BlendTestArm(p, out, w, h);
		const float dw = static_cast<float>(std::abs(dstRect.x1 - dstRect.x0));
		const float dh = static_cast<float>(std::abs(dstRect.y1 - dstRect.y0));
		const float srcOrigin[2] = { srcRect.x0, srcRect.y0 };
		const float srcPerDst[2] = { dw > 0.0f ? (srcRect.x1 - srcRect.x0) / dw : 1.0f,
			dh > 0.0f ? (srcRect.y1 - srcRect.y0) / dh : 1.0f };
		const float chroma = settings.chromaSsim ? 1.0f : 0.0f;
		// 8-3: the map for this source frame (else the scalar; the binding
		// then repeats the state texture, never read).
		// The upscale form's grain term is kP10gGrainLevel only (below): the private map is the downscale form's.
		const bool useMap = !upscale.on && mapState == MapState::Used && mapReady && mapSequence == sequence;
		const float srcSize[2] = { srcRect.x1 - srcRect.x0, srcRect.y1 - srcRect.y0 };
		const pl_rect2df& sc = mapSourceCrop;
		const float crop[4] = { sc.x0, sc.y0, sc.x1 - sc.x0, sc.y1 - sc.y0 };
		// Stage 12 §2c / S8-1: the residual held along the vectors when they
		// exist for this frame. A source frame presented again is recomputed
		// against the same previous residual (never advancing). Kept off under NLS
		// because rs_prev lives in post-NLS output space.
		// F121: caller supplies allowResidualStore (default true; false on Path::Extra)
		// so non-main passes never advance residualSequence or overwrite rs_prev.
		const bool stabiliseWanted = allowResidualStore &&
			(upscale.on ? settings.cnnResidualStabilise : settings.ssimResidualStabilise) &&
			motion.field && motion.frameTrust && !motion.nls.valid &&
			motion.sourceCrop.x1 > motion.sourceCrop.x0 && motion.sourceCrop.y1 > motion.sourceCrop.y0;
		const bool repeat = residualSequence != 0 && sequence == residualSequence;
		const bool consecutive = residualSequence != 0 && sequence == residualSequence + 1;
		int readIndex = -1, writeIndex = 1 - residualIndex;
		if (repeat) { writeIndex = residualIndex; readIndex = residualPrevValid ? 1 - residualIndex : -1; }
		else if (consecutive) readIndex = residualIndex;
		// Both residual textures exist while stabilising: the one not written is
		// bound as rs_prev even when it is not read (a texture may be bound only
		// once per pass - binding another in its place broke the write).
		const bool oneAxisUpscale = upscale.on && upscale.oneAxis;
		// W23-NX-S5-L5: one-axis upscale uses faithful-only output (r = 0); skip residual stabilisation and clear
		// previous residual state so a 2-axis -> 1-axis transition never leaks 2/3 of the prior frame's residual.
		bool stabilise = !oneAxisUpscale && stabiliseWanted && state != nullptr && Ensure(gpu, residual[writeIndex], w, h, 1, 16, false, true) &&
			Ensure(gpu, residual[1 - writeIndex], w, h, 1, 16, false, true);
		if (oneAxisUpscale)
		{
			readIndex = -1;
			if (allowResidualStore) residualPrevValid = false;
		}
		if (readIndex >= 0 && readIndex != 1 - writeIndex)
			readIndex = -1;   // (never: the previous residual is always the other texture)
		// A new size recreated the textures, or the source crop shifted (GEM-070: rs_prev lives in the previous
		// crop's output coordinates, so sampling it across a crop shift mixes misaligned pixels): nothing previous to read.
		const bool residualCropChanged = stabilise && residualCropValid &&
			!(motion.sourceCrop.x0 == lastResidualCrop.x0 && motion.sourceCrop.y0 == lastResidualCrop.y0 &&
			  motion.sourceCrop.x1 == lastResidualCrop.x1 && motion.sourceCrop.y1 == lastResidualCrop.y1);
		if (w != residualW || h != residualH || residualCropChanged)
		{
			readIndex = -1;
			if (allowResidualStore) residualPrevValid = false;   // GEM-W1B V3 MUST-2: no valid previous residual for this size/crop (repeats included)
		}
		if (allowResidualStore)
		{
			residualW = w;
			residualH = h;
		}
		const float prevValid = stabilise && readIndex >= 0 ? 1.0f : 0.0f;
		const float rsCrop[4] = { motion.sourceCrop.x0, motion.sourceCrop.y0,
			motion.sourceCrop.x1 - motion.sourceCrop.x0, motion.sourceCrop.y1 - motion.sourceCrop.y0 };
		// Wave-2 B-05: cadence-invariant 50 ms flicker-fusion residual hold time constant when physicsPhase is active.
		const float rsAlpha = motion.physicsPhase
			? OnePole::AlphaForMs(frameSeconds * 1000.0f, 50.0f, OnePole::DtRule::AsGiven) // GENERAL-REF: Porter-Duff 10 Hz flicker-fusion half-period (1 / 20 Hz = 50 ms)
			: (1.0f / 3.0f);
		const float rsMinShare = motion.minTrustedShare;
		const bool faithfulPlain = oneAxisUpscale && !stabilise;
		if (faithfulPlain)
		{
			// GEM-077: one-axis upscale without residual hold binds only hooked, faithful, and dst (zero unused descriptors/uniforms).
			motionFloorUsed = false;
			motionFloorCause.clear();
			publishedGrainUsed = false;
			publishedGrainDomainRefused = false;
			const pl_shader_desc d[3] = { Sampled("hooked", p->tex, false), Sampled("faithful", faithful, false),
				Storage("dst", out) };
			const std::string header = "#define AD_KW " + LumaWeightsGlsl(domain) + "\n#define AD_FAITHFUL_PLAIN 1\n" +
				(upscale.superresAlpha ? std::string("#define AD_SUPERRES_ALPHA 1\n") : std::string());
			if (!Compute(p->dispatch, "VideoProcessor adaptive upscale: blend",
				header.c_str(), BLEND_BODY, d, 3, nullptr, 0, (w + 15) / 16, (h + 15) / 16))
			{
				++failures;
				return unchanged;
			}
		}
		else
		{
			// Without the map the pass has no `grain_map` binding and no map code
			// (a texture may be bound only once per pass).
			std::vector<pl_shader_desc> d = { Sampled("hooked", p->tex, false), Sampled("faithful", faithful, false) };
			if (!oneAxisUpscale)
				d.push_back(Sampled("edge", edge, true));
			d.push_back(Sampled("state", state, false));
			d.push_back(Storage("dst", out));
			if (useMap) d.push_back(Sampled("grain_map", map[mapIndex], false));
			// Motion-adapted blend: continuum motionStrength (0 = standard unadapted blend).
			// CF-2 B1 (N1.4): the stage's discontinuity verdict (resync, a drop, no live estimate) also takes the map out.
			const float motionStrength = MotionSanitizeUnit(settings.motionStrength);
			const bool motionOn = motionStrength > 0.0f;
			const bool vectorsInvalid = upscale.on && upscale.vectorsInvalid;
			const bool useMotion = motionOn && !vectorsInvalid && motionState == MotionState::Used && motionReady &&
				motionSequence == sequence && motionMap[motionIndex];
			if (useMotion) d.push_back(Sampled("motion_map", motionMap[motionIndex], false));
			// The upscale form with adaptive_motion > 0 and no usable map: the motion floor (the alias-safe lean), visibly
			// (MotionFloorUsed; the stage's status line). One-axis is faithful only already. The downscale form is unchanged.
			const bool motionFloor = upscale.on && motionOn && !useMotion && !upscale.oneAxis;
			motionFloorUsed = motionFloor;
			// CF-2 FIX1 (gate M1): the floor's cause, for the stage's catalog entry (Stage::Fallback) and status line.
			const char* floorCause = motionFloor ? MotionFloorCause(vectorsInvalid, motionState, motionReady,
				motionSequence == sequence, motionMap[motionIndex] != nullptr) : nullptr;
			motionFloorCause = motionFloor ? std::string(floorCause ? floorCause : "no motion map") : std::string();
			// C2 H-1 (HybridBlend::GrainDomainGlsl): both upscale and downscale read kP10gGrainLevel and convert
			// source-code variance into the active blend domain via hb_grain_slope (gamma, linear, PQ, HLG).
			const bool grainLevelSupplied = grainLevel.level != nullptr;
			const bool grainPublished = grainLevelSupplied;
			const bool grainHasOrigin = grainPublished && (grainLevel.originPx[0] != 0 || grainLevel.originPx[1] != 0);
			publishedGrainUsed = grainPublished;
			publishedGrainDomainRefused = false;
			stats.valid = true;
			stats.grainBound = grainLevelSupplied;
			stats.grainFromShared = grainPublished;
			stats.grainScale = grainPublished ? 1.0f : settings.grainFloor;
			stats.meanW = (upscale.on ? upscale.wBase : settings.wBase) * stats.grainScale;
			stats.meanLuma = lastApl > 0.0f ? lastApl : 0.0f;
			if (grainPublished) d.push_back(Sampled("grain_level", grainLevel.level, false));   // RGBA32F: texelFetch only
			const bool guard = stabilise && settings.residualGrainGuard;
			const bool useRsP8 = guard && motion.cameraLabels != nullptr;
			if (stabilise)
			{
				d.push_back(Sampled("rs_field", motion.field, false));
				d.push_back(Sampled("rs_trust", motion.frameTrust, false));
				// With no previous residual (rs_prev_valid 0) it is bound but not read.
				d.push_back(Sampled("rs_prev", residual[1 - writeIndex], true));
				d.push_back(Storage("rs_out", residual[writeIndex]));
				if (useRsP8)
					d.push_back(Sampled("rs_p8", motion.cameraLabels, false));
			}
			// Full NLS coordinate mapping across grain map, motion map, and published grain level (emitted once).
			const bool useMapNls = useMap && mapNls.valid;
			const bool useMotionNls = useMotion && motionNls.valid;
			const bool useGrainLevelNls = grainPublished && grainLevel.nls.valid;
			const bool anyNlsHelper = useMapNls || useMotionNls || useGrainLevelNls;
			const NlsMaskMapping::Mapping& activeNls = useMapNls ? mapNls :
				(useMotionNls ? motionNls : grainLevel.nls);
			const float nlsActive = useMapNls ? 1.0f : 0.0f;
			const float mwNlsActive = useMotionNls ? 1.0f : 0.0f;
			const float grainNlsActive = useGrainLevelNls ? 1.0f : 0.0f;
			const float nlsCurve = static_cast<float>(activeNls.curve);
			const float nlsGeometry = static_cast<float>(activeNls.geometry);
			const float nlsScale[2] = { static_cast<float>(activeNls.xScale), static_cast<float>(activeNls.yScale) };
			const float nlsProtect[2] = { static_cast<float>(activeNls.xProtect), static_cast<float>(activeNls.yProtect) };
			static const std::string nlsHeader = std::string("#define AD_HAS_NLS 1\n") + OcclusionMask::NlsMapGlsl();
			// 8b: the upscale form (and alpha for SSimSuperRes) as defines.
			const std::string upHeader = upscale.on ? std::string("#define AD_UPSCALE 1\n") +
				(upscale.oneAxis ? std::string() : HybridBlend::WeightGlsl()) +
				(upscale.superresAlpha ? "#define AD_SUPERRES_ALPHA 1\n" : "") +
				(upscale.oneAxis ? "#define AD_FAITHFUL_ONLY 1\n" : "") +
				(motionFloor ? "#define AD_MOTION_FLOOR 1\n" : "") : std::string();
			const bool p8UsesAlpha = useRsP8 && motion.cameraLabels->params.format &&
				motion.cameraLabels->params.format->num_components >= 4;
			const std::string p8Header = useRsP8
				? (std::string("#define AD_RS_P8 1\n#define AD_RS_P8_CH ") + (p8UsesAlpha ? "a\n" : "r\n"))
				: std::string();
			const bool usePhysicsPhase = useMotion && motionPhysicsPhase;
			const bool usePhysicsLinear = usePhysicsPhase && (p->color.transfer == PL_COLOR_TRC_LINEAR);
			const bool needRsCode = guard || usePhysicsLinear;
			const bool needEdgeRampGlsl = grainPublished || usePhysicsPhase;
			const std::string header = "#define AD_KW " + LumaWeightsGlsl(domain) + "\n" +
				std::string(NONFINITE_GLSL) + upHeader + p8Header +
				(needEdgeRampGlsl ? std::string(HybridBlend::EdgeRampGlsl()) : std::string()) +
				(grainPublished ? (std::string("#define AD_GRAIN_PUBLISHED 1\n") + (grainHasOrigin ? "#define AD_GRAIN_ORG grain_origin\n" : "") +
					HybridBlend::GrainDomainGlsl() + HybridBlend::GrainBlockGlsl()) : std::string()) +
				(needRsCode ? std::string(RS_CODE_GLSL) : std::string()) +
				(usePhysicsPhase ? (std::string("#define AD_PHYSICS_PHASE 1\n") +
					(usePhysicsLinear ? "#define AD_PHYSICS_LINEAR 1\n" : "") +
					HybridBlend::PhysicsMotionAndGatesGlsl()) : std::string()) +
				(useMotion ? std::string("#define AD_MOTION 1\n") : std::string()) +
				(useMap ? std::string("#define AD_USE_MAP 1\n") : std::string()) +
				(anyNlsHelper ? nlsHeader : std::string()) +
				(guard ? std::string((grainPublished || useMap) ? "#define AD_RS_HAS_GRAIN 1\n" : "#define AD_RS_HAS_GRAIN 0\n") : std::string()) +
				(stabilise ? (guard ? STABILISE_GUARD_DEFINE : STABILISE_DEFINE) : PLAIN_DEFINE);
			const float nyquistGate = (upscale.on && std::isfinite(motion.sourceNyquistGate))
				? RampMath::Clamp01(motion.sourceNyquistGate) : 1.0f;
			const float wBase = (upscale.on ? upscale.wBase : settings.wBase) * nyquistGate;
			const float mapBlockPxVal = mapBlockPx > 0.0f ? mapBlockPx : 16.0f;
			const float mwBlockPxVal = motionBlockPx > 0.0f ? motionBlockPx : 16.0f;
			const float rsBlockPxVal = static_cast<float>(motion.fieldBlockPx > 0 ? motion.fieldBlockPx : 16);
			const float rsVecScaleVal = (motion.scaleToSourcePx > 0.0f && std::isfinite(motion.scaleToSourcePx)) ? motion.scaleToSourcePx : 1.0f;
			std::vector<pl_shader_var> v = {
				{ pl_var_vec2("src_origin"), srcOrigin, true },
				{ pl_var_vec2("src_per_dst"), srcPerDst, true } };
			if (!oneAxisUpscale)
			{
				v.push_back({ pl_var_vec2("edge_origin"), edgeOrigin, true });
				v.push_back({ pl_var_float("w_base"), &wBase, true });
				v.push_back({ pl_var_float("chroma_ssim"), &chroma, true });
			}
			if (useMap || stabilise || grainPublished)
				v.push_back({ pl_var_vec2("src_size"), srcSize, true });
			if (useMap)
			{
				v.push_back({ pl_var_vec4("crop"), crop, true });
				v.push_back({ pl_var_float("map_block_px"), &mapBlockPxVal, true });
				v.push_back({ pl_var_float("nls_active"), &nlsActive, true });
			}
			if (useMap || anyNlsHelper)
			{
				v.push_back({ pl_var_float("nls_curve"), &nlsCurve, true });
				v.push_back({ pl_var_float("nls_geometry"), &nlsGeometry, true });
				v.push_back({ pl_var_vec2("nls_scale"), nlsScale, true });
				v.push_back({ pl_var_vec2("nls_protect"), nlsProtect, true });
			}
			if (stabilise)
			{
				v.push_back({ pl_var_vec4("rs_crop"), rsCrop, true });
				v.push_back({ pl_var_float("rs_block_px"), &rsBlockPxVal, true });
				v.push_back({ pl_var_float("rs_vec_scale"), &rsVecScaleVal, true });
				v.push_back({ pl_var_float("rs_prev_valid"), &prevValid, true });
				v.push_back({ pl_var_float("rs_alpha"), &rsAlpha, true });
				v.push_back({ pl_var_float("rs_min_share"), &rsMinShare, true });
			}
			// The guard's coding-noise limit: 8-bit codes of the encoded picture -> normalised.
			const float rsNoise = settings.residualCodingNoiseCodes > 0.0f ? settings.residualCodingNoiseCodes / 255.0f : 0.0f;
			const float rsLinear = p->color.transfer == PL_COLOR_TRC_LINEAR ? 1.0f : 0.0f;
			const float rsGrainFloor = settings.grainFloor;
			const GuardTransferParams rsTransfer = GuardTransfer(p->orig_color ? *p->orig_color : p->color);
			int rsBlkLo[2] = { 0, 0 };
			int rsBlkHi[2] = { 0, 0 };
			if (guard && motion.field)
			{
				const int fbw = motion.field->params.w, fbh = motion.field->params.h;
				rsBlkHi[0] = (std::max)(0, fbw - 1);
				rsBlkHi[1] = (std::max)(0, fbh - 1);
				if (motion.sourceCrop.x1 > motion.sourceCrop.x0 && motion.sourceCrop.y1 > motion.sourceCrop.y0)
				{
					const int lx = (std::max)(0, (std::min)(fbw - 1, static_cast<int>(std::floor(motion.sourceCrop.x0 / rsBlockPxVal))));
					const int ly = (std::max)(0, (std::min)(fbh - 1, static_cast<int>(std::floor(motion.sourceCrop.y0 / rsBlockPxVal))));
					const int hx = (std::max)(lx, (std::min)(fbw - 1, static_cast<int>(std::ceil(motion.sourceCrop.x1 / rsBlockPxVal)) - 1));
					const int hy = (std::max)(ly, (std::min)(fbh - 1, static_cast<int>(std::ceil(motion.sourceCrop.y1 / rsBlockPxVal)) - 1));
					rsBlkLo[0] = lx; rsBlkLo[1] = ly;
					rsBlkHi[0] = hx; rsBlkHi[1] = hy;
				}
			}
			if (needRsCode)
			{
				v.push_back({ pl_var_float("rs_trc"), &rsTransfer.mode, true });
				v.push_back({ pl_var_float("rs_a"), &rsTransfer.a, true });
				v.push_back({ pl_var_float("rs_b"), &rsTransfer.b, true });
				v.push_back({ pl_var_float("rs_g"), &rsTransfer.g, true });
			}
			if (guard)
			{
				v.push_back({ pl_var_float("rs_noise"), &rsNoise, true });
				v.push_back({ pl_var_float("rs_linear"), &rsLinear, true });
				v.push_back({ pl_var_float("rs_grain_floor"), &rsGrainFloor, true });
				v.push_back({ pl_var_ivec2("rs_blk_lo"), rsBlkLo, true });
				v.push_back({ pl_var_ivec2("rs_blk_hi"), rsBlkHi, true });
			}
			const float mwCrop[4] = { motionSourceCrop.x0, motionSourceCrop.y0,
				motionSourceCrop.x1 - motionSourceCrop.x0, motionSourceCrop.y1 - motionSourceCrop.y0 };
			const float mwCritFreq = 0.5f * (std::min)(1.0f,
				(std::min)(srcPerDst[0] > 1e-4f ? 1.0f / srcPerDst[0] : 1.0f,
				           srcPerDst[1] > 1e-4f ? 1.0f / srcPerDst[1] : 1.0f));
			const float mwFloorRaw = MotionSanitizeUnit(settings.motionFloor);
			if (useMotion)
			{
				v.push_back({ pl_var_vec2("mw_src_size"), srcSize, true });
				v.push_back({ pl_var_vec4("mw_crop"), mwCrop, true });
				v.push_back({ pl_var_float("mw_block_px"), &mwBlockPxVal, true });
				v.push_back({ pl_var_float("motion_strength"), &motionStrength, true });
				v.push_back({ pl_var_float("mw_nls_active"), &mwNlsActive, true });
				if (usePhysicsPhase)
				{
					v.push_back({ pl_var_float("mw_shutter_duty"), &motionShutterDuty, true });
					v.push_back({ pl_var_float("mw_crit_freq"), &mwCritFreq, true });
					v.push_back({ pl_var_float("mw_sigma_grad"), &motionSigmaGradFloor, true });
					v.push_back({ pl_var_float("mw_floor_raw"), &mwFloorRaw, true });
				}
			}
			const float motionFloorValue = HybridBlend::MotionTerm(false, 1.0f, settings.motionFloor, motionStrength);
			if (motionFloor)
				v.push_back({ pl_var_float("motion_floor"), &motionFloorValue, true });
			const pl_rect2df& gc = grainLevel.sourceCrop;
			const float grainCrop[4] = { gc.x0, gc.y0, gc.x1 - gc.x0, gc.y1 - gc.y0 };
			const float grainLevelScale = GrainLevelEnergyScale(grainLevel.codeToEightBit);
			const float grainBlockPx = static_cast<float>(grainLevel.blockPx > 0 ? grainLevel.blockPx : 16);
			const float grainOrigin[2] = { static_cast<float>(grainLevel.originPx[0]), static_cast<float>(grainLevel.originPx[1]) };
			const float gdMode = (p->color.transfer == PL_COLOR_TRC_LINEAR) ? 1.0f : (domain.mode >= 0.5f ? 2.0f : 0.0f);
			v.push_back({ pl_var_float("grain_floor"), &settings.grainFloor, true });   // G9: both upscale & downscale read grain_floor
			if (grainPublished)
			{
				v.push_back({ pl_var_vec4("grain_crop"), grainCrop, true });
				v.push_back({ pl_var_float("grain_lo"), &settings.grainLo, true });
				v.push_back({ pl_var_float("grain_hi"), &settings.grainHi, true });
				v.push_back({ pl_var_float("grain_level_scale"), &grainLevelScale, true });
				v.push_back({ pl_var_float("grain_block_px"), &grainBlockPx, true });
				if (grainHasOrigin)
					v.push_back({ pl_var_vec2("grain_origin"), grainOrigin, true });
				v.push_back({ pl_var_float("grain_nls_active"), &grainNlsActive, true });
				v.push_back({ pl_var_float("gd_mode"), &gdMode, true });
				v.push_back({ pl_var_float("gd_trc"), &rsTransfer.mode, true });
				v.push_back({ pl_var_float("gd_a"), &rsTransfer.a, true });
				v.push_back({ pl_var_float("gd_b"), &rsTransfer.b, true });
				v.push_back({ pl_var_float("gd_g"), &rsTransfer.g, true });
			}
			{
				const Vpv::Hub::CurrentFrame cf = Vpv::Hub::ThisThreadFrame();
				if (cf.Valid() && cf.serial != 0u)
					paramSsboPool.BeginRenderFrame(cf.serial);
				else
					paramSsboPool.BeginFrame();
			}
			if (!VpvGpu::PassWithParamSsboOverflow(gpu, p->dispatch, paramSsboPool,
				upscale.on ? "VideoProcessor adaptive upscale: blend" : "VideoProcessor adaptive downscale: blend",
				header, BLEND_BODY, d.data(), static_cast<int>(d.size()), v.data(), static_cast<int>(v.size()),
				(w + 15) / 16, (h + 15) / 16))
			{
				++failures;
				return unchanged;
			}
		}
		if (stabilise)
		{
			if (!repeat)
			{
				residualPrevValid = consecutive && readIndex >= 0;   // GEM-W1B V3 MUST-2: a resize/crop-shift frame wrote no previous
				residualIndex = writeIndex;
				residualSequence = sequence;
			}
			lastResidualCrop = motion.sourceCrop;
			residualCropValid = true;
			if (prevValid > 0.5f) ++stabilised;
		}
		else if (!repeat && allowResidualStore)
		{
			residualSequence = 0;
			residualPrevValid = false;
			residualCropValid = false;
			lastResidualCrop = pl_rect2df{};
		}
		grainFieldFreshForFrame = false;
		grainLevelFreshForFrame = false;
		motionFreshForFrame = false;
		pl_hook_res res{};
		res.output = PL_HOOK_SIG_TEX;
		res.tex = out;
		res.repr = p->repr;
		res.color = p->color;
		res.components = p->components;
		res.rect = p->rect;
		return res;
	}

	// Fail-safe unit-range clamp for motion-adapted parameters and confidence: non-finite values (NaN, +/-Inf)
	// map to 0 (untrusted / floor / off), never propagating NaN or clamping +Inf to 1.
	float MotionSanitizeUnit(float x)
	{
		return std::isfinite(x) ? RampMath::Clamp01(x) : 0.0f;
	}

	// Motion-adapted blend: CPU mirrors of the motion-map shader (tests; the shader computes the
	// same in float). `speed` and `shearSpeed` in picture heights per second; `confidence` continuous in 0..1.
	float MotionSmoothstep(float lo, float hi, float x)
	{
		if (!std::isfinite(x) || !std::isfinite(lo) || !std::isfinite(hi))
			return 1.0f;
		if (!(hi > lo))
			return x < lo ? 0.0f : 1.0f;
		const float span = hi - lo;
		if (!std::isfinite(span) || !(span > 0.0f))
			return x < lo ? 0.0f : 1.0f;
		const float ratio = (x - lo) / span;
		if (!std::isfinite(ratio))
			return x < lo ? 0.0f : 1.0f;
		const float t = RampMath::Clamp01(ratio);
		return t * t * (3.0f - 2.0f * t);
	}

	// Continuous confidence + Option 4B rigid-pan protection: shear ramps across motionSpeedLo..motionSpeedHi,
	// while rigid cinema pans stay crisp up to the elementary power-of-2 ceiling (2*motionSpeedHi .. 4*motionSpeedHi).
	float MotionTarget(bool frameTrusted, float speed, float shearSpeed, float confidence, const Settings& s)
	{
		const float fl = MotionSanitizeUnit(s.motionFloor);
		const float c = frameTrusted ? MotionSanitizeUnit(confidence) : 0.0f;
		const float rampShear = MotionSmoothstep(s.motionSpeedLo, s.motionSpeedHi, shearSpeed);
		const float rampPan = MotionSmoothstep(2.0f * s.motionSpeedHi, 4.0f * s.motionSpeedHi, speed);
		const float ramp = (std::max)(rampShear, rampPan);
		return fl + (1.0f - fl) * c * (1.0f - ramp);
	}

	// The block's vector (source pixels per frame) as picture heights per second.
	float MotionSpeed(float vx, float vy, float cropHeight, float frameSeconds)
	{
		if (!std::isfinite(vx) || !std::isfinite(vy) || !std::isfinite(cropHeight) || !std::isfinite(frameSeconds) ||
			!(cropHeight > 0.0f) || !(frameSeconds > 0.0f))
			return 0.0f;
		const float denom = cropHeight * frameSeconds;
		if (!std::isfinite(denom) || !(denom > 0.0f))
			return 0.0f;
		return std::hypot(vx, vy) / denom;
	}

	// 4-neighbor cardinal motion-boundary shear speed (picture heights per second), weighted by each neighbor's
	// continuous confidence (clamped to 0..1) so untrusted neighbors cannot inject false shear.
	float MotionShearSpeed(const float* fieldRgba, int bw, int bh, int bx, int by, float cropHeight, float frameSeconds)
	{
		if (!fieldRgba || bw <= 0 || bh <= 0 ||
			!std::isfinite(cropHeight) || !std::isfinite(frameSeconds) ||
			!(cropHeight > 0.0f) || !(frameSeconds > 0.0f))
			return 0.0f;
		const float denom = cropHeight * frameSeconds;
		if (!std::isfinite(denom) || !(denom > 0.0f))
			return 0.0f;
		const int cx = (std::max)(0, (std::min)(bw - 1, bx));
		const int cy = (std::max)(0, (std::min)(bh - 1, by));
		const float* fb = fieldRgba + (static_cast<size_t>(cy) * static_cast<size_t>(bw) + static_cast<size_t>(cx)) * 4;
		if (!std::isfinite(fb[0]) || !std::isfinite(fb[1]))
			return 0.0f;
		static constexpr int kOffsets[4][2] = { { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 } };
		float maxDv = 0.0f;
		for (int i = 0; i < 4; ++i)
		{
			const int nx = (std::max)(0, (std::min)(bw - 1, cx + kOffsets[i][0]));
			const int ny = (std::max)(0, (std::min)(bh - 1, cy + kOffsets[i][1]));
			const float* fn = fieldRgba + (static_cast<size_t>(ny) * static_cast<size_t>(bw) + static_cast<size_t>(nx)) * 4;
			if (!std::isfinite(fn[2]) || !std::isfinite(fn[0]) || !std::isfinite(fn[1]))
				continue;
			const float c = RampMath::Clamp01(fn[2]);
			if (!(c > 0.0f))
				continue;
			const float dv = std::hypot(fn[0] - fb[0], fn[1] - fb[1]);
			if (!std::isfinite(dv))
				continue;
			const float wdv = c * dv;
			if (std::isfinite(wdv) && wdv > maxDv)
				maxDv = wdv;
		}
		const float shear = maxDv / denom;
		return std::isfinite(shear) ? shear : 0.0f;
	}

	float MotionAffineDiscontinuitySpeed(const float* fieldRgba, int bw, int bh, int bx, int by, float cropHeight, float frameSeconds)
	{
		if (!fieldRgba || bw <= 0 || bh <= 0 ||
			!std::isfinite(cropHeight) || !std::isfinite(frameSeconds) ||
			!(cropHeight > 0.0f) || !(frameSeconds > 0.0f))
			return 0.0f;
		const float denom = cropHeight * frameSeconds;
		if (!std::isfinite(denom) || !(denom > 0.0f))
			return 0.0f;
		auto cell = [&](int x, int y) -> const float* {
			const int cx = (std::max)(0, (std::min)(bw - 1, x));
			const int cy = (std::max)(0, (std::min)(bh - 1, y));
			return fieldRgba + (static_cast<size_t>(cy) * static_cast<size_t>(bw) + static_cast<size_t>(cx)) * 4;
		};
		const float* fc = cell(bx, by);
		const float* fl = cell(bx - 1, by);
		const float* fr = cell(bx + 1, by);
		const float* fu = cell(bx, by - 1);
		const float* fd = cell(bx, by + 1);
		const float discPx = HybridBlend::AffineInvariantDiscontinuity(
			fc[0], fc[1],
			fl[0], fl[1], fl[2],
			fr[0], fr[1], fr[2],
			fu[0], fu[1], fu[2],
			fd[0], fd[1], fd[2]);
		const float shear = discPx / denom;
		return std::isfinite(shear) ? shear : 0.0f;
	}

	// Bilinear temporal advection in the 16x16 block map (clamped to block-centre bounds [0, bw-1] x [0, bh-1]).
	float MotionAdvectBilinear(const float* map, int bw, int bh, float pcX, float pcY, int stride)
	{
		if (!map || bw <= 0 || bh <= 0 || stride <= 0 || !std::isfinite(pcX) || !std::isfinite(pcY))
			return 0.0f;
		const float pposX = (std::max)(0.0f, (std::min)(static_cast<float>(bw - 1), pcX / 16.0f - 0.5f));
		const float pposY = (std::max)(0.0f, (std::min)(static_cast<float>(bh - 1), pcY / 16.0f - 0.5f));
		const int x0 = static_cast<int>(std::floor(pposX));
		const int y0 = static_cast<int>(std::floor(pposY));
		const int x1 = (std::min)(bw - 1, x0 + 1);
		const int y1 = (std::min)(bh - 1, y0 + 1);
		const float tx = pposX - static_cast<float>(x0);
		const float ty = pposY - static_cast<float>(y0);
		const auto at = [&](int x, int y) {
			return MotionSanitizeUnit(map[(static_cast<size_t>(y) * static_cast<size_t>(bw) + static_cast<size_t>(x)) * static_cast<size_t>(stride)]);
		};
		const float top = at(x0, y0) + (at(x1, y0) - at(x0, y0)) * tx;
		const float bot = at(x0, y1) + (at(x1, y1) - at(x0, y1)) * tx;
		return top + (bot - top) * ty;
	}

	// Asymmetric one-pole coefficients: smooth release over smoothMs; fast attack over the elementary power-of-2
	// ratio smoothMs / 4 (framerate-invariant via OnePole::AlphaForMs; 0 ms -> 1.0).
	void MotionAttackReleaseAlphas(float frameSeconds, float smoothMs, float& alphaAttack, float& alphaRelease)
	{
		if (!std::isfinite(frameSeconds) || frameSeconds < 0.0f || !std::isfinite(smoothMs) || !(smoothMs > 0.0f))
		{
			alphaAttack = 1.0f;
			alphaRelease = 1.0f;
			return;
		}
		const float dtMs = frameSeconds * 1000.0f;
		if (!std::isfinite(dtMs))
		{
			alphaAttack = 1.0f;
			alphaRelease = 1.0f;
			return;
		}
		alphaRelease = OnePole::AlphaForMs(dtMs, smoothMs, OnePole::DtRule::AsGiven);
		alphaAttack = OnePole::AlphaForMs(dtMs, smoothMs * 0.25f, OnePole::DtRule::AsGiven);
	}

	// Asymmetric one-pole step: fast attack when factor drops (motion onset), smooth release when recovering.
	float MotionStepAsymmetric(float previousAlongVector, float target, float alphaAttack, float alphaRelease, bool reset)
	{
		const float tgt = MotionSanitizeUnit(target);
		if (reset || !std::isfinite(previousAlongVector))
			return tgt;
		const float prev = MotionSanitizeUnit(previousAlongVector);
		const float aA = MotionSanitizeUnit(alphaAttack);
		const float aR = MotionSanitizeUnit(alphaRelease);
		const float alpha = tgt < prev ? aA : aR;
		return prev + (tgt - prev) * alpha;
	}

	int UpscaleBaseRatioOf(float nativeW, float nativeH, float preW, float preH, int dw, int dh)
	{
		if (!std::isfinite(nativeW) || !std::isfinite(nativeH) || !std::isfinite(preW) || !std::isfinite(preH) ||
			!(nativeH > 0.0f) || !(preH > 0.0f) || !(preW > 0.0f))
			return 0;
		const bool hasW = nativeW > 0.0f;
		const bool is1x = std::fabs(preH - nativeH) <= 0.5f && (!hasW || std::fabs(preW - nativeW) <= 0.5f);
		const bool is2x = std::fabs(preH - 2.0f * nativeH) <= 0.5f && (!hasW || std::fabs(preW - 2.0f * nativeW) <= 0.5f);
		const int ratio = is1x ? 1 : (is2x ? 2 : 0);
		const bool upscales = nativeH + 0.5f < static_cast<float>(dh) ||
			(hasW && nativeW + 0.5f < static_cast<float>(dw));
		return upscales ? ratio : 0;
	}

	namespace
	{
		bool TaOrtho1DPass(pl_dispatch dispatch, pl_tex src, pl_tex dst, bool alongX,
			int axisLo, int axisHi, int otherLo, int otherHi,
			double a0, double srcSpan, int outDim,
			int kind, double baseRadius, double blur, double cut, double beta, double ar)
		{
			if (!dispatch || !src || !dst || outDim <= 0 || !(srcSpan > 1e-6))
				return false;
			const double scale = srcSpan / static_cast<double>(outDim);
			const double b = (std::max)(scale, 1.0) * (blur > 0.0 ? blur : 1.0);
			int taps = 0;
			if (kind == 3)
			{
				if (static_cast<int>(std::ceil(scale)) + 2 > HybridScalerArm::kMaxOrthoTaps)
					return false;
			}
			else
			{
				taps = static_cast<int>(std::ceil(baseRadius * b)) * 2;
				if (taps < 2 || taps > HybridScalerArm::kMaxOrthoTaps)
					return false;
			}
			const float arAxis = (ar > 0.0 && static_cast<double>(outDim) > srcSpan + 1e-4)
				? static_cast<float>(ar) : 0.0f;
			const int cfg0[4] = { alongX ? 1 : 0, kind, taps, 0 };
			const int bounds[4] = { axisLo, axisHi, otherLo, otherHi };
			const float geom[4] = { static_cast<float>(a0), static_cast<float>(scale),
				static_cast<float>(b), static_cast<float>(baseRadius) };
			const float filt[4] = { static_cast<float>(cut), static_cast<float>(beta), arAxis, 0.0f };
			const pl_shader_desc d[2] = { Sampled("src", src, false), Storage("dst", dst) };
			const pl_shader_var v[4] = {
				{ pl_var_ivec4("u_cfg0"), cfg0, true },
				{ pl_var_ivec4("u_bounds"), bounds, true },
				{ pl_var_vec4("u_geom"), geom, true },
				{ pl_var_vec4("u_filt"), filt, true },
			};
			static const std::string hdr = std::string(NONFINITE_GLSL) + HybridScalerArm::OrthoKernelGlsl();
			return Compute(dispatch, "VideoProcessor hybrid scaler test arm: ortho 1D", hdr.c_str(), TA_ORTHO_1D_BODY,
				d, 2, v, 4, (dst->params.w + 15) / 16, (dst->params.h + 15) / 16);
		}

		bool TaOrtho2DPass(pl_gpu gpu, pl_dispatch dispatch, pl_tex src, pl_tex& tmp, pl_tex dst,
			int srcX0, int srcY0, int srcW, int srcH,
			double sx0, double sy0, double sx1, double sy1, int dw, int dh,
			int kind, double baseRadius, double blur, double cut, double beta, double ar)
		{
			if (!gpu || !dispatch || !src || !dst || srcW <= 0 || srcH <= 0 || dw <= 0 || dh <= 0)
				return false;
			if (!Ensure(gpu, tmp, srcW, dh, 4, 32, false, false))
				return false;
			const int yLo = (std::max)(0, srcY0);
			const int yHi = (std::min)(src->params.h - 1, srcY0 + srcH - 1);
			const int xLo = (std::max)(0, srcX0);
			const int xHi = (std::min)(src->params.w - 1, srcX0 + srcW - 1);
			if (yHi < yLo || xHi < xLo)
				return false;
			// Exact model.py::ortho order: Y pass first (down), then X pass (across).
			if (!TaOrtho1DPass(dispatch, src, tmp, false, yLo, yHi, xLo, xHi,
				sy0, sy1 - sy0, dh, kind, baseRadius, blur, cut, beta, ar))
				return false;
			return TaOrtho1DPass(dispatch, tmp, dst, true, 0, srcW - 1, 0, dh - 1,
				sx0 - static_cast<double>(srcX0), sx1 - sx0, dw, kind, baseRadius, blur, cut, beta, ar);
		}

		bool TaRange1DPass(pl_dispatch dispatch, pl_tex src, pl_tex dst, bool alongX, bool firstPass,
			int axisLo, int axisHi, int otherLo, int otherHi,
			double a0, double srcSpan, int outDim, double rad)
		{
			if (!dispatch || !src || !dst || outDim <= 0 || !(srcSpan > 1e-6))
				return false;
			const double scale = srcSpan / static_cast<double>(outDim);
			const double b = (std::max)(scale, 1.0);
			const double r = (static_cast<double>(outDim) < srcSpan - 1e-4) ? (rad * b / 1.5) : 1.0;
			if (static_cast<int>(std::ceil(2.0 * r)) + 2 > HybridScalerArm::kMaxOrthoTaps)
				return false;
			const int cfg[4] = { alongX ? 1 : 0, firstPass ? 1 : 0, 0, 0 };
			const int bounds[4] = { axisLo, axisHi, otherLo, otherHi };
			const float geom[4] = { static_cast<float>(a0), static_cast<float>(scale), static_cast<float>(r), 0.0f };
			const pl_shader_desc d[2] = { Sampled("src", src, false), Storage("dst", dst) };
			const pl_shader_var v[3] = {
				{ pl_var_ivec4("u_cfg"), cfg, true },
				{ pl_var_ivec4("u_bounds"), bounds, true },
				{ pl_var_vec4("u_geom"), geom, true },
			};
			return Compute(dispatch, "VideoProcessor hybrid scaler test arm: local range 1D", NONFINITE_GLSL, TA_RANGE_1D_BODY,
				d, 2, v, 3, (dst->params.w + 15) / 16, (dst->params.h + 15) / 16);
		}
	}

	bool Module::MeasureTestArm(const pl_hook_params* p, pl_tex base, int ox, int oy, int w, int h,
		float sx0, float sy0, float sx1, float sy1, int dw, int dh)
	{
		if (!gpu || !p || !p->dispatch || !base || w <= 0 || h <= 0 || dw <= 0 || dh <= 0)
			return false;
		const bool isLinear = (p->color.transfer == PL_COLOR_TRC_LINEAR);
		const enum pl_color_transfer origTrc = p->orig_color ? p->orig_color->transfer : p->color.transfer;
		const bool isHdrPq = (origTrc == PL_COLOR_TRC_PQ);
		const float pqScale = static_cast<float>(HybridScalerArm::kPqRefWhiteScale);
		const int originI[2] = { ox, oy };
		const int flags[4] = { isLinear ? 1 : 0, isHdrPq ? 1 : 0, 0, 0 };
		const std::string splitHdr = "#define AD_KW " + LumaWeightsGlsl(domain) + "\n" +
			std::string(NONFINITE_GLSL) + HybridScalerArm::TransferGlsl();

		if (testArm == AdaptiveDownscale::TestArm::FixedShrink)
		{
			if (!Ensure(gpu, taSrcLin, w, h, 4, 32, false, false) ||
				!Ensure(gpu, taSrcNorm, w, h, 4, 32, false, false) ||
				!Ensure(gpu, taSrcCarry, w, h, 4, 32, false, false) ||
				!Ensure(gpu, taFixedLin, dw, dh, 4, 32, false, false) ||
				!Ensure(gpu, taFixedCode, dw, dh, 4, 32, false, false) ||
				!Ensure(gpu, taFixedRange, dw, dh, 4, 32, false, false) ||
				!Ensure(gpu, taCarryOut, dw, dh, 4, 32, false, false))
				return false;
			const pl_shader_desc sd[4] = {
				Sampled("src", base, false),
				Storage("lin_out", taSrcLin),
				Storage("code_out", taSrcNorm),
				Storage("carry_out", taSrcCarry),
			};
			const pl_shader_var sv[3] = {
				{ pl_var_ivec2("u_origin"), originI, true },
				{ pl_var_ivec4("u_flags"), flags, true },
				{ pl_var_float("u_pq_scale"), &pqScale, true },
			};
			if (!Compute(p->dispatch, "VideoProcessor hybrid scaler test arm: FixedShrink split",
				splitHdr.c_str(), TA_SPLIT_FIXED_BODY, sd, 4, sv, 3, (w + 15) / 16, (h + 15) / 16))
				return false;
			// S1.15 stretched Lanczos3 (radius 3, blur 1.15 -> r = 3.45).
			const double s115R = static_cast<double>(HybridScalerArm::kFixedShrinkLanczosRadius);
			const double s115B = HybridScalerArm::kFixedShrinkLanczosStretch;
			const double rsx0 = static_cast<double>(sx0) - static_cast<double>(ox);
			const double rsy0 = static_cast<double>(sy0) - static_cast<double>(oy);
			const double rsx1 = static_cast<double>(sx1) - static_cast<double>(ox);
			const double rsy1 = static_cast<double>(sy1) - static_cast<double>(oy);
			if (!TaOrtho2DPass(gpu, p->dispatch, taSrcLin, taTmp, taFixedLin, 0, 0, w, h,
				rsx0, rsy0, rsx1, rsy1, dw, dh, 0, s115R, s115B, 1.0, 0.0, 0.0))
				return false;
			if (!TaOrtho2DPass(gpu, p->dispatch, taSrcNorm, taTmp, taFixedCode, 0, 0, w, h,
				rsx0, rsy0, rsx1, rsy1, dw, dh, 0, s115R, s115B, 1.0, 0.0, 0.0))
				return false;
			// Area box average for BTB/WTW carry (model.py:25-26).
			if (!TaOrtho2DPass(gpu, p->dispatch, taSrcCarry, taTmp, taCarryOut, 0, 0, w, h,
				rsx0, rsy0, rsx1, rsy1, dw, dh, 3, 0.5, 1.0, 1.0, 0.0, 0.0))
				return false;
			// Local source linear range rng(p, h, w, rad=1.5) (model.py:41-50).
			if (!Ensure(gpu, taTmp, w, dh, 4, 32, false, false))
				return false;
			if (!TaRange1DPass(p->dispatch, taSrcLin, taTmp, false, true, 0, h - 1, 0, w - 1,
				rsy0, rsy1 - rsy0, dh, HybridScalerArm::kFixedShrinkRangeRadius))
				return false;
			if (!TaRange1DPass(p->dispatch, taTmp, taFixedRange, true, false, 0, w - 1, 0, dh - 1,
				rsx0, rsx1 - rsx0, dw, HybridScalerArm::kFixedShrinkRangeRadius))
				return false;
			faithful = taFixedLin;
			halfFloatPicture = false;
			taActive = true;
			taFixedMode = true;
			taLinearHook = isLinear;
			taHdrPq = isHdrPq;
			taEnlargePure = false;
			taEnlargeHasCarry = false;
			return true;
		}

		// Kaiser8EnlargeHybrid ("stN") or Kaiser8EnlargePure ("k4ar").
		const bool pure = (testArm == AdaptiveDownscale::TestArm::Kaiser8EnlargePure);
		if (!Ensure(gpu, taEnlargeSharp, dw, dh, 4, 32, false, false))
			return false;
		if (!pure && !Ensure(gpu, taEnlargeSafe, dw, dh, 4, 32, false, false))
			return false;
		if (isLinear)
		{
			if (!Ensure(gpu, taSrcNorm, w, h, 4, 32, false, false) ||
				!Ensure(gpu, taSrcCarry, w, h, 4, 32, false, false) ||
				!Ensure(gpu, taCarryOut, dw, dh, 4, 32, false, false))
				return false;
			const pl_shader_desc sd[3] = {
				Sampled("src", base, false),
				Storage("code_out", taSrcNorm),
				Storage("carry_out", taSrcCarry),
			};
			const pl_shader_var sv[3] = {
				{ pl_var_ivec2("u_origin"), originI, true },
				{ pl_var_ivec4("u_flags"), flags, true },
				{ pl_var_float("u_pq_scale"), &pqScale, true },
			};
			if (!Compute(p->dispatch, "VideoProcessor hybrid scaler test arm: Enlarge split",
				splitHdr.c_str(), TA_SPLIT_ENLARGE_BODY, sd, 3, sv, 3, (w + 15) / 16, (h + 15) / 16))
				return false;
			const double rsx0 = static_cast<double>(sx0) - static_cast<double>(ox);
			const double rsy0 = static_cast<double>(sy0) - static_cast<double>(oy);
			const double rsx1 = static_cast<double>(sx1) - static_cast<double>(ox);
			const double rsy1 = static_cast<double>(sy1) - static_cast<double>(oy);
			if (!TaOrtho2DPass(gpu, p->dispatch, taSrcNorm, taTmp, taEnlargeSharp, 0, 0, w, h,
				rsx0, rsy0, rsx1, rsy1, dw, dh, 2,
				static_cast<double>(HybridScalerArm::kKaiser8Radius), 1.0,
				HybridScalerArm::kKaiser8Cut, HybridScalerArm::kKaiser8Beta,
				HybridScalerArm::kEnlargeAntiring))
				return false;
			if (!pure && !TaOrtho2DPass(gpu, p->dispatch, taSrcNorm, taTmp, taEnlargeSafe, 0, 0, w, h,
				rsx0, rsy0, rsx1, rsy1, dw, dh, 1, 2.0, 1.0, 1.0, 0.0,
				HybridScalerArm::kEnlargeAntiring))
				return false;
			// Area box resampling for BTB/WTW carry (matches model.py:116 carry(o, x) and FixedShrink).
			if (!TaOrtho2DPass(gpu, p->dispatch, taSrcCarry, taTmp, taCarryOut, 0, 0, w, h,
				rsx0, rsy0, rsx1, rsy1, dw, dh, 3, 0.5, 1.0, 1.0, 0.0, 0.0))
				return false;
		}
		else
		{
			if (!TaOrtho2DPass(gpu, p->dispatch, base, taTmp, taEnlargeSharp, ox, oy, w, h,
				sx0, sy0, sx1, sy1, dw, dh, 2,
				static_cast<double>(HybridScalerArm::kKaiser8Radius), 1.0,
				HybridScalerArm::kKaiser8Cut, HybridScalerArm::kKaiser8Beta,
				HybridScalerArm::kEnlargeAntiring))
				return false;
			if (!pure && !TaOrtho2DPass(gpu, p->dispatch, base, taTmp, taEnlargeSafe, ox, oy, w, h,
				sx0, sy0, sx1, sy1, dw, dh, 1, 2.0, 1.0, 1.0, 0.0,
				HybridScalerArm::kEnlargeAntiring))
				return false;
		}
		faithful = taEnlargeSharp;
		halfFloatPicture = false;
		taActive = true;
		taFixedMode = false;
		taLinearHook = isLinear;
		taHdrPq = isHdrPq;
		taEnlargePure = pure;
		taEnlargeHasCarry = isLinear;
		return true;
	}

	pl_hook_res Module::BlendTestArm(const pl_hook_params* p, pl_tex out, int w, int h)
	{
		const pl_hook_res unchanged = Unchanged(p);
		const float dw = static_cast<float>(std::abs(dstRect.x1 - dstRect.x0));
		const float dh = static_cast<float>(std::abs(dstRect.y1 - dstRect.y0));
		const float srcOrigin[2] = { srcRect.x0, srcRect.y0 };
		const float srcPerDst[2] = { dw > 0.0f ? (srcRect.x1 - srcRect.x0) / dw : 1.0f,
			dh > 0.0f ? (srcRect.y1 - srcRect.y0) / dh : 1.0f };
		const float srcSize[2] = { srcRect.x1 - srcRect.x0, srcRect.y1 - srcRect.y0 };
		const int isLinearI = taLinearHook ? 1 : 0;
		const int isHdrPqI = taHdrPq ? 1 : 0;
		const float pqScale = static_cast<float>(HybridScalerArm::kPqRefWhiteScale);
		const float invPqScale = static_cast<float>(1.0 / HybridScalerArm::kPqRefWhiteScale);
		const GuardTransferParams rsTransfer = GuardTransfer(p->orig_color ? *p->orig_color : p->color);
		const float gdMode = (p->color.transfer == PL_COLOR_TRC_LINEAR) ? 1.0f : (domain.mode >= 0.5f ? 2.0f : 0.0f);
		const bool grainPublished = !taEnlargePure && grainLevel.level != nullptr;
		const bool grainHasOrigin = grainPublished && (grainLevel.originPx[0] != 0 || grainLevel.originPx[1] != 0);
		// Order B test-build arms strictly forbid motion vectors; never bind the vector-advected temporal grain map.
		const bool useMap = false;
		const bool useMapNls = useMap && mapNls.valid;
		const bool useGrainLevelNls = grainPublished && grainLevel.nls.valid;
		const bool anyNlsHelper = useMapNls || useGrainLevelNls;
		const NlsMaskMapping::Mapping& activeNls = useMapNls ? mapNls : grainLevel.nls;
		const float nlsActive = useMapNls ? 1.0f : 0.0f;
		const float grainNlsActive = useGrainLevelNls ? 1.0f : 0.0f;
		const float nlsCurve = static_cast<float>(activeNls.curve);
		const float nlsGeometry = static_cast<float>(activeNls.geometry);
		const float nlsScale[2] = { static_cast<float>(activeNls.xScale), static_cast<float>(activeNls.yScale) };
		const float nlsProtect[2] = { static_cast<float>(activeNls.xProtect), static_cast<float>(activeNls.yProtect) };
		const pl_rect2df& sc = mapSourceCrop;
		const float crop[4] = { sc.x0, sc.y0, sc.x1 - sc.x0, sc.y1 - sc.y0 };
		const float mapBlockPxVal = mapBlockPx > 0.0f ? mapBlockPx : 16.0f;
		const pl_rect2df& gc = grainLevel.sourceCrop;
		const float grainCrop[4] = { gc.x0, gc.y0, gc.x1 - gc.x0, gc.y1 - gc.y0 };
		const float grainLevelScale = GrainLevelEnergyScale(grainLevel.codeToEightBit);
		const float grainBlockPx = static_cast<float>(grainLevel.blockPx > 0 ? grainLevel.blockPx : 16);
		const float grainOrigin[2] = { static_cast<float>(grainLevel.originPx[0]), static_cast<float>(grainLevel.originPx[1]) };
		static const std::string nlsHeader = std::string("#define AD_HAS_NLS 1\n") + OcclusionMask::NlsMapGlsl();

		motionFloorUsed = false;
		motionFloorCause.clear();
		publishedGrainUsed = grainPublished;
		publishedGrainDomainRefused = false;
		stats.valid = true;
		stats.grainBound = grainPublished;
		stats.grainFromShared = grainPublished;
		stats.grainScale = grainPublished ? 1.0f : settings.grainFloor;
		stats.meanW = taFixedMode ? (static_cast<float>(HybridScalerArm::kFixedShrinkSsimWeight) * stats.grainScale)
			: (taEnlargePure ? 1.0f : stats.grainScale);
		stats.meanLuma = lastApl > 0.0f ? lastApl : 0.0f;

		{
			const Vpv::Hub::CurrentFrame cf = Vpv::Hub::ThisThreadFrame();
			if (cf.Valid() && cf.serial != 0u)
				paramSsboPool.BeginRenderFrame(cf.serial);
			else
				paramSsboPool.BeginFrame();
		}

		if (taFixedMode)
		{
			if (!Ensure(gpu, taFixedPreGb, w, h, 4, 32, false, false))
			{
				++failures;
				return unchanged;
			}
			std::vector<pl_shader_desc> d = {
				Sampled("hooked", p->tex, false),
				Sampled("fixed_lin", taFixedLin, false),
				Sampled("fixed_code", taFixedCode, false),
				Sampled("fixed_range", taFixedRange, false),
				Sampled("edge", edge, true),
				Storage("pre_gb_out", taFixedPreGb),
			};
			if (grainPublished) d.push_back(Sampled("grain_level", grainLevel.level, false));
			if (useMap) d.push_back(Sampled("grain_map", map[mapIndex], false));

			std::vector<pl_shader_var> v = {
				{ pl_var_vec2("src_origin"), srcOrigin, true },
				{ pl_var_vec2("src_per_dst"), srcPerDst, true },
				{ pl_var_vec2("edge_origin"), edgeOrigin, true },
				{ pl_var_int("is_linear"), &isLinearI, true },
				{ pl_var_int("is_hdr_pq"), &isHdrPqI, true },
				{ pl_var_float("pq_scale"), &pqScale, true },
				{ pl_var_float("grain_floor"), &settings.grainFloor, true },
			};
			if (useMap || grainPublished)
				v.push_back({ pl_var_vec2("src_size"), srcSize, true });
			if (useMap)
			{
				v.push_back({ pl_var_vec4("crop"), crop, true });
				v.push_back({ pl_var_float("map_block_px"), &mapBlockPxVal, true });
				v.push_back({ pl_var_float("nls_active"), &nlsActive, true });
			}
			if (useMap || anyNlsHelper)
			{
				v.push_back({ pl_var_float("nls_curve"), &nlsCurve, true });
				v.push_back({ pl_var_float("nls_geometry"), &nlsGeometry, true });
				v.push_back({ pl_var_vec2("nls_scale"), nlsScale, true });
				v.push_back({ pl_var_vec2("nls_protect"), nlsProtect, true });
			}
			if (grainPublished)
			{
				v.push_back({ pl_var_vec4("grain_crop"), grainCrop, true });
				v.push_back({ pl_var_float("grain_lo"), &settings.grainLo, true });
				v.push_back({ pl_var_float("grain_hi"), &settings.grainHi, true });
				v.push_back({ pl_var_float("grain_level_scale"), &grainLevelScale, true });
				v.push_back({ pl_var_float("grain_block_px"), &grainBlockPx, true });
				if (grainHasOrigin)
					v.push_back({ pl_var_vec2("grain_origin"), grainOrigin, true });
				v.push_back({ pl_var_float("grain_nls_active"), &grainNlsActive, true });
				v.push_back({ pl_var_float("gd_mode"), &gdMode, true });
				v.push_back({ pl_var_float("gd_trc"), &rsTransfer.mode, true });
				v.push_back({ pl_var_float("gd_a"), &rsTransfer.a, true });
				v.push_back({ pl_var_float("gd_b"), &rsTransfer.b, true });
				v.push_back({ pl_var_float("gd_g"), &rsTransfer.g, true });
			}
			const std::string hdr = "#define AD_KW " + LumaWeightsGlsl(domain) + "\n" +
				std::string(NONFINITE_GLSL) + HybridScalerArm::TransferGlsl() +
				(grainPublished ? (std::string("#define AD_GRAIN_PUBLISHED 1\n") +
					(grainHasOrigin ? "#define AD_GRAIN_ORG grain_origin\n" : "") +
					HybridBlend::EdgeRampGlsl() + HybridBlend::GrainDomainGlsl() + HybridBlend::GrainBlockGlsl()) : std::string()) +
				(useMap ? std::string("#define AD_USE_MAP 1\n") : std::string()) +
				(anyNlsHelper ? nlsHeader : std::string());
			if (!VpvGpu::PassWithParamSsboOverflow(gpu, p->dispatch, paramSsboPool,
				"VideoProcessor hybrid scaler test arm: FixedShrink pre-giveback",
				hdr, TA_FIXED_PREGB_BODY, d.data(), static_cast<int>(d.size()), v.data(), static_cast<int>(v.size()),
				(w + 15) / 16, (h + 15) / 16))
			{
				++failures;
				return unchanged;
			}
			const int gbFlags[4] = { isLinearI, isHdrPqI, 0, 0 };
			const pl_shader_desc gbd[6] = {
				Sampled("pre_gb", taFixedPreGb, false),
				Sampled("fixed_lin", taFixedLin, false),
				Sampled("fixed_range", taFixedRange, false),
				Sampled("carry_out", taCarryOut, false),
				Sampled("hooked", p->tex, false),
				Storage("dst", out),
			};
			const pl_shader_var gbv[2] = {
				{ pl_var_ivec4("u_flags"), gbFlags, true },
				{ pl_var_float("u_inv_pq_scale"), &invPqScale, true },
			};
			const std::string gbHdr = std::string(NONFINITE_GLSL) + HybridScalerArm::TransferGlsl();
			if (!Compute(p->dispatch, "VideoProcessor hybrid scaler test arm: FixedShrink giveback",
				gbHdr.c_str(), TA_FIXED_GIVEBACK_BODY, gbd, 6, gbv, 2, (w + 15) / 16, (h + 15) / 16))
			{
				++failures;
				return unchanged;
			}
		}
		else
		{
			std::vector<pl_shader_desc> d = {
				Sampled("hooked", p->tex, false),
				Sampled("enlarge_sharp", taEnlargeSharp, false),
				Storage("dst", out),
			};
			if (!taEnlargePure)
			{
				d.push_back(Sampled("enlarge_safe", taEnlargeSafe, false));
				d.push_back(Sampled("edge", edge, true));
				if (grainPublished)
					d.push_back(Sampled("grain_level", grainLevel.level, false));
			}
			if (taEnlargeHasCarry)
				d.push_back(Sampled("enlarge_carry", taCarryOut, false));

			std::vector<pl_shader_var> v;
			if (!taEnlargePure)
			{
				v.push_back({ pl_var_vec2("src_origin"), srcOrigin, true });
				v.push_back({ pl_var_vec2("src_per_dst"), srcPerDst, true });
				v.push_back({ pl_var_vec2("edge_origin"), edgeOrigin, true });
				v.push_back({ pl_var_float("grain_floor"), &settings.grainFloor, true });
				if (grainPublished)
				{
					v.push_back({ pl_var_vec2("src_size"), srcSize, true });
					v.push_back({ pl_var_vec4("grain_crop"), grainCrop, true });
					v.push_back({ pl_var_float("grain_lo"), &settings.grainLo, true });
					v.push_back({ pl_var_float("grain_hi"), &settings.grainHi, true });
					v.push_back({ pl_var_float("grain_level_scale"), &grainLevelScale, true });
					v.push_back({ pl_var_float("grain_block_px"), &grainBlockPx, true });
					if (grainHasOrigin)
						v.push_back({ pl_var_vec2("grain_origin"), grainOrigin, true });
					v.push_back({ pl_var_float("grain_nls_active"), &grainNlsActive, true });
					v.push_back({ pl_var_float("gd_mode"), &gdMode, true });
					v.push_back({ pl_var_float("gd_trc"), &rsTransfer.mode, true });
					v.push_back({ pl_var_float("gd_a"), &rsTransfer.a, true });
					v.push_back({ pl_var_float("gd_b"), &rsTransfer.b, true });
					v.push_back({ pl_var_float("gd_g"), &rsTransfer.g, true });
				}
				if (useGrainLevelNls)
				{
					v.push_back({ pl_var_float("nls_curve"), &nlsCurve, true });
					v.push_back({ pl_var_float("nls_geometry"), &nlsGeometry, true });
					v.push_back({ pl_var_vec2("nls_scale"), nlsScale, true });
					v.push_back({ pl_var_vec2("nls_protect"), nlsProtect, true });
				}
			}
			if (taEnlargeHasCarry)
			{
				v.push_back({ pl_var_int("is_hdr_pq"), &isHdrPqI, true });
				v.push_back({ pl_var_float("inv_pq_scale"), &invPqScale, true });
			}
			const std::string hdr = "#define AD_KW " + LumaWeightsGlsl(domain) + "\n" +
				std::string(NONFINITE_GLSL) +
				(taEnlargeHasCarry ? (std::string("#define TA_IS_LINEAR 1\n") + HybridScalerArm::TransferGlsl()) : std::string()) +
				(taEnlargePure ? std::string("#define TA_ENLARGE_PURE 1\n") : std::string()) +
				(grainPublished ? (std::string("#define AD_GRAIN_PUBLISHED 1\n") +
					(grainHasOrigin ? "#define AD_GRAIN_ORG grain_origin\n" : "") +
					HybridBlend::EdgeRampGlsl() + HybridBlend::GrainDomainGlsl() + HybridBlend::GrainBlockGlsl()) : std::string()) +
				(useGrainLevelNls ? nlsHeader : std::string());
			if (!VpvGpu::PassWithParamSsboOverflow(gpu, p->dispatch, paramSsboPool,
				taEnlargePure ? "VideoProcessor hybrid scaler test arm: Kaiser8 pure" : "VideoProcessor hybrid scaler test arm: Kaiser8 hybrid",
				hdr, TA_ENLARGE_BLEND_BODY, d.data(), static_cast<int>(d.size()), v.data(), static_cast<int>(v.size()),
				(w + 15) / 16, (h + 15) / 16))
			{
				++failures;
				return unchanged;
			}
		}

		grainFieldFreshForFrame = false;
		grainLevelFreshForFrame = false;
		motionFreshForFrame = false;
		pl_hook_res res{};
		res.output = PL_HOOK_SIG_TEX;
		res.tex = out;
		res.repr = p->repr;
		res.color = p->color;
		res.components = p->components;
		res.rect = p->rect;
		return res;
	}
}
