// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CF-D red A (R-A3): a TEST-SIDE frozen copy of the debander's main-pass shader text at 953515e85
// (src/VP-V/modules/repair/deband/VpDebander.cpp: BODY :33-294, MAX_COMP_HELPER_GLSL :507-519, P10_BASE_HELPER_GLSL :521-534,
// SPLIT_FOOT_HELPER_GLSL :561-591, copied verbatim; AlongWeightsGlsl :604-621 re-stated below from the same production
// constants). It is the oracle of the pre-change behaviour on the lane-ON path (shared P10 + lane P11 + lane P12): that path runs
// no private pass at 953515e85, so this one pass reproduces it exactly. Never production code; never edited to follow the
// production shader (a change there that alters the lane-ON picture is exactly what the bit-identity test must catch).
// ORACLE UPDATE (Owner-approved 2026-12-09, pending Claude Code register entry; NOT a verbatim 953515e85 copy any more): the
// SPLIT lane-ON (P10_GRAIN) text carries the Milestone 4 (29e5ab846) hunks vs the true 953515e85 copy (3652c6112): the P10
// band-slope bound uses the P10 base's own sigma (kSigmaBase = 2.5 -> thr^2 / (3.125 pi), the kBandMemo branch keeps
// kSigmaLow = 6 -> thr^2 / (18 pi)), split_foot_low reads the P10 base bilinearly (p10_base_at / p10_base_dual_at) and
// split_base_cov is the 4x4 central-difference tensor of GrainModel::DebandSplit. Every other line is still verbatim.
#pragma once

#include <VP-V/core/vprenderer/GrainPreserve.h>

#include <cstdio>
#include <string>

namespace FrozenDebander953515e85
{
	const char* const BODY = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(dst);
if (p.x < sz.x && p.y < sz.y) {
    vec2 inv = 1.0 / vec2(textureSize(src, 0));
    vec2 pos = vec2(p) + vec2(0.5);
    vec4 c = texture(src, pos * inv);
    // POD2-H4: skip texels outside active picture rect and clamp ring/along taps inside active rect.
    if (pos.x < active_rect.x || pos.x > active_rect.z || pos.y < active_rect.y || pos.y > active_rect.w) {
        imageStore(dst, p, c);
        if (write_w != 0)
            imageStore(w_out, p, vec4(0.0, 0.0, 0.0, 1.0));
        return;
    }
    vec2 ar_lo = active_rect.xy + vec2(0.5);
    vec2 ar_hi = max(ar_lo, active_rect.zw - vec2(0.5));
    uint h = uint(p.x) * 1973u + uint(p.y) * 9277u + 26699u;
    h = (h ^ (h >> 13u)) * 1540483477u;
    h ^= h >> 15u;
    float r1 = float(h & 65535u) / 65535.0;
    float r2 = float(h >> 16u) / 65535.0;
    float d = mix(1.0, radius, r1);
    vec2 o = vec2(cos(r2 * 6.2831853), sin(r2 * 6.2831853)) * d;
    vec2 q = vec2(-o.y, o.x);
    vec2 po1 = clamp(pos + o, ar_lo, ar_hi);
    vec2 po2 = clamp(pos - o, ar_lo, ar_hi);
    vec2 pq1 = clamp(pos + q, ar_lo, ar_hi);
    vec2 pq2 = clamp(pos - q, ar_lo, ar_hi);
#ifdef P11_TENSOR
    // P11 re_s1 stores (jxx, jyy, jxy, lap_e) per block in codes^2.
#ifdef P11_CROP
    vec4 J_p11 = texture(p11_tensor, pos * p11_scale - p11_org);
#else
    vec4 J_p11 = texture(p11_tensor, pos * p11_scale);
#endif
#endif
    // W4-6.1 (T1#1): P11/P12 perceptual JND local threshold bounded strictly to [0.5, 1.5] * thr.
    float thr_local = thr;
#if defined(P12_JND) || defined(P11_TENSOR)
    {
        float jnd_scale = 1.0;
#ifdef P12_JND
        // P12 channel layout (LightLevelBlocks.h): (J_surround, J_local, V, conf).
        // Derived from Barten/Weber contrast visibility V (JNDs per 10-bit code): scale inversely
        // with V, blended by conf so uncalibrated/low-confidence blocks remain light-neutral (1.0).
#ifdef P12_CROP
        vec4 ll = texture(p12_light, pos * p12_scale - p12_org);
#else
        vec4 ll = texture(p12_light, pos * p12_scale);
#endif
        jnd_scale = mix(1.0, clamp(ll.z / max(p12_v_ref, 1e-4), 0.5, 1.5), clamp(ll.w, 0.0, 1.0));
#endif
        float tex_damp = 1.0;
#if defined(P11_TENSOR) && !defined(SPLIT)
        // P11 re_s1.w = mean Laplacian^2 in 10-bit codes^2 (RegionEvidence.h).
        // Suppress local threshold toward 0.5x when RMS Laplacian exceeds [1x, 2x] thr_codes10 (true texture).
        // Non-SPLIT only: in SPLIT mode grain passes additively by construction, so raw-luma Laplacian must not damp thr_local.
        float lap_rms = sqrt(max(J_p11.w, 0.0));
        tex_damp = mix(1.0, 0.5, smoothstep(1.0, 2.0, lap_rms / max(thr_codes10, 1e-3)));
#endif
        thr_local = thr * clamp(jnd_scale * tex_damp, 0.5, 1.5);
        if (thr >= q_step_unit)
            thr_local = max(thr_local, min(thr, 1.05 * q_step_unit));
    }
#endif
#ifdef SPLIT
    // Shared grain guard (15b A3): reads P10/P10c via gs_fetch (when P10_GRAIN) and P11
    // structure tensor re_s1 = (jxx, jyy, jxy, lap_e) (when P11_TENSOR); visibly falls back
    // to kBandMemo / low-band and local low-band gradient covariance when absent. BTB/WTW
    // values pass unclamped via additive c + w * (avg - base).
    ivec2 hi = sz - ivec2(1);
#ifdef P10_GRAIN
#ifdef P10_GRAIN_DUAL
    vec4 lowc = vec4(gs_fetch(p).w * p10_cu, gs_fetch_cr(p).w * p10_cu_cr, 0.0, 0.0);
    vec4 s1 = p10_base_dual_at(po1, hi, p10_cu, p10_cu_cr);
    vec4 s2 = p10_base_dual_at(po2, hi, p10_cu, p10_cu_cr);
    vec4 s3 = p10_base_dual_at(pq1, hi, p10_cu, p10_cu_cr);
    vec4 s4 = p10_base_dual_at(pq2, hi, p10_cu, p10_cu_cr);
#else
    vec4 lowc = vec4(gs_fetch(p).w * p10_cu, 0.0, 0.0, 0.0);
    vec4 s1 = p10_base_at(po1, hi, p10_cu);
    vec4 s2 = p10_base_at(po2, hi, p10_cu);
    vec4 s3 = p10_base_at(pq1, hi, p10_cu);
    vec4 s4 = p10_base_at(pq2, hi, p10_cu);
#endif
#else
    vec2 linv = 0.5 / vec2(textureSize(split_low, 0));
    vec4 lowc = texture(split_low, pos * linv);
    vec4 s1 = texture(split_low, po1 * linv);
    vec4 s2 = texture(split_low, po2 * linv);
    vec4 s3 = texture(split_low, pq1 * linv);
    vec4 s4 = texture(split_low, pq2 * linv);
#endif
#ifdef P10_GRAIN_DUAL
#define SPLIT_CU_ARGS p10_cu, p10_cu_cr, 0.0
#elif defined(P10_GRAIN)
#define SPLIT_CU_ARGS p10_cu, 0.0, 0.0
#else
#define SPLIT_CU_ARGS 0.0, 0.0, 0.0
#endif
#define SPLIT_FOOT_ARGS ar_lo, ar_hi, foot_r, SPLIT_CU_ARGS
#ifdef P11_TENSOR
    float tr_p11 = max(J_p11.x + J_p11.y, 0.0);
    float jd_p11 = J_p11.x - J_p11.y;
    float eig_diff_p11 = sqrt(jd_p11 * jd_p11 + 4.0 * J_p11.z * J_p11.z);
    float lmin_p11 = 0.5 * max(tr_p11 - eig_diff_p11, 0.0);
    vec3 J = J_p11.xyz;
    if (eig_diff_p11 < coh_hi * (tr_p11 + coh_eps)) {
        vec3 J_low = split_base_cov(pos, ar_lo, ar_hi, along_step, code_scale * along_step, SPLIT_CU_ARGS);
        float thr_codes = thr * code_scale;
#ifdef P10_GRAIN
        float band_j_max = (thr_codes * thr_codes) / (3.125 * 3.14159265);
#else
        float band_j_max = (thr_codes * thr_codes) / (18.0 * 3.14159265);
#endif
        if (lmin_p11 > coh_eps || (J_low.x + J_low.y) <= band_j_max)
            J = J_low;
    }
#else
    // Coarse per-block fallback tensor prepass (SPLIT_TENSOR_BODY) storing (jxx, jyy, jxy, 1.0) in codes^2.
    vec3 J = texture(split_tensor, pos / tensor_px / vec2(textureSize(split_tensor, 0))).xyz;
#endif
    float jd = J.x - J.y;
    float coh = sqrt(jd * jd + 4.0 * J.z * J.z) / (J.x + J.y + coh_eps);
    float theta = (abs(jd) + abs(J.z) > 0.0) ? 0.5 * atan(2.0 * J.z, jd) : 0.0;
    vec2 along = vec2(-sin(theta), cos(theta)) * along_step;
    vec4 ra = vec4(0.0), ra2 = vec4(0.0);
    for (int k = -ALONG_N; k <= ALONG_N; k++) {
        vec2 sp = clamp(pos + float(k) * along, ar_lo, ar_hi);
#ifdef P10_GRAIN
#ifdef P10_GRAIN_DUAL
        vec4 rv = vec4(texture(src, sp * inv).xy, 0.0, 0.0) - p10_base_dual_at(sp, hi, p10_cu, p10_cu_cr);
#else
        vec4 rv = vec4(texture(src, sp * inv).x, 0.0, 0.0, 0.0) - p10_base_at(sp, hi, p10_cu);
#endif
#else
        vec4 rv = texture(src, sp * inv) - texture(split_low, sp * linv);
#endif
        ra += along_w(k) * rv;
        ra2 += along_w(k) * rv * rv;
    }
    // The mean's significance: |mean| over its standard error (GrainPreserve::SplitConsistency).
    vec4 rho = abs(ra) / sqrt(max(ra2 - ra * ra, vec4(0.0)) * along_inv_neff + rho_eps);
    vec4 base = lowc + ra * (smoothstep(coh_lo, coh_hi, coh) * smoothstep(rho_lo, rho_hi, rho));
    // In SPLIT mode, `base` is contour-reconstructed while s1..s4 sample blurred `low`. BBAND's source-domain tap check stays
    // !SPLIT-only because it would veto grain; this edge stop reads the grain-free base domain instead: the blur reach of
    // each probe (the corners at foot_r) must stay within 0.75 * thr_local (5-point second differences) of the probe's own base, else that pair is dropped.
    float foot_bnd = 0.75 * thr_local;
    float wo = 0.0, wq = 0.0;
    if (split_foot(pos, lowc, SPLIT_FOOT_ARGS) <= foot_bnd) {
        float foot_o = max(split_foot(po1, s1, SPLIT_FOOT_ARGS), split_foot(po2, s2, SPLIT_FOOT_ARGS));
        float foot_q = max(split_foot(pq1, s3, SPLIT_FOOT_ARGS), split_foot(pq2, s4, SPLIT_FOOT_ARGS));
        wo = (foot_o <= foot_bnd) ? 1.0 : 0.0;
        wq = (foot_q <= foot_bnd) ? 1.0 : 0.0;
    }
    float wsum = wo + wq;
    vec4 avg = (wsum > 0.0) ? ((wo * 0.5 * (s1 + s2) + wq * 0.5 * (s3 + s4)) / wsum) : base;
    float m = (wsum > 0.0) ? v_max_comp(abs(base - avg)) : thr_local;
    float w = (wsum > 0.0) ? (1.0 - smoothstep(0.6 * thr_local, thr_local, m)) : 0.0;
#else
    vec4 center = c;
    // W4-6.1 (T1#1) + REP-15: symmetric opposite-pair edge-stopped cross check (BBAND) with exact bilinear-footprint
    // texelFetch guard, reusing the already-fetched corners for fp32 bilinear s1..s4 (eliminates 4 redundant texture() fetches).
    ivec2 src_hi = textureSize(src, 0) - ivec2(1);
    float foot_o = 0.0, foot_q = 0.0;
    vec4 s[4];
    {
        vec2 pts[4] = vec2[4](po1, po2, pq1, pq2);
        for (int ti = 0; ti < 4; ++ti) {
            vec2 fp = clamp(pts[ti] - vec2(0.5), vec2(0.0), vec2(src_hi));
            ivec2 i0 = ivec2(floor(fp));
            vec2 fr = fp - vec2(i0);
            ivec2 i1 = min(i0 + ivec2(greaterThan(fr, vec2(1e-4))), src_hi);
            vec4 c00 = texelFetch(src, i0, 0);
            float fd = v_max_comp(abs(c00 - center));
            vec4 c10 = c00;
            if (i1.x != i0.x) {
                c10 = texelFetch(src, ivec2(i1.x, i0.y), 0);
                fd = max(fd, v_max_comp(abs(c10 - center)));
            }
            vec4 c01 = c00;
            if (i1.y != i0.y) {
                c01 = texelFetch(src, ivec2(i0.x, i1.y), 0);
                fd = max(fd, v_max_comp(abs(c01 - center)));
            }
            vec4 c11 = (i1.x != i0.x) ? c10 : c01;
            if (i1.x != i0.x && i1.y != i0.y) {
                c11 = texelFetch(src, i1, 0);
                fd = max(fd, v_max_comp(abs(c11 - center)));
            }
            s[ti] = mix(mix(c00, c10, fr.x), mix(c01, c11, fr.x), fr.y);
            if (ti < 2) foot_o = max(foot_o, fd); else foot_q = max(foot_q, fd);
        }
    }
    vec4 s1 = s[0], s2 = s[1], s3 = s[2], s4 = s[3];
    float span_o = v_max_comp(abs(s1 - s2));
    float span_q = v_max_comp(abs(s3 - s4));
    float tap_o = max(v_max_comp(abs(s1 - center)), v_max_comp(abs(s2 - center)));
    float tap_q = max(v_max_comp(abs(s3 - center)), v_max_comp(abs(s4 - center)));
    float mid_o = v_max_comp(abs(0.5 * (s1 + s2) - center));
    float mid_q = v_max_comp(abs(0.5 * (s3 + s4) - center));
    bool keep_o = (span_o <= 2.0 * thr_local) && (tap_o <= 1.5 * thr_local) && (mid_o <= thr_local) && (foot_o <= 1.5 * thr_local);
    bool keep_q = (span_q <= 2.0 * thr_local) && (tap_q <= 1.5 * thr_local) && (mid_q <= thr_local) && (foot_q <= 1.5 * thr_local);
#ifdef EDGE_MAP
    // kEdgeMap (BusyEdgeGlsl.h) stores 3x3 Sobel |G| = 4 * step in 10-bit codes;
    // normalized edge stop (0.25 * |G|) / (2 * thr_local_codes10) > 0.5 <=> |G| > 4 * thr_local_codes10.
    float thr_local_codes10 = thr_codes10 * (thr_local / max(thr, 1e-12));
    float em_thr = 4.0 * thr_local_codes10;
    float em_o = max(max(texture(edge_map, po1 * to_edge).r, texture(edge_map, po2 * to_edge).r),
                     max(texture(edge_map, 0.5 * (pos + po1) * to_edge).r, texture(edge_map, 0.5 * (pos + po2) * to_edge).r));
    float em_q = max(max(texture(edge_map, pq1 * to_edge).r, texture(edge_map, pq2 * to_edge).r),
                     max(texture(edge_map, 0.5 * (pos + pq1) * to_edge).r, texture(edge_map, 0.5 * (pos + pq2) * to_edge).r));
    if (em_o > em_thr) keep_o = false;
    if (em_q > em_thr) keep_q = false;
#endif
    float wo = keep_o ? 1.0 : 0.0;
    float wq = keep_q ? 1.0 : 0.0;
    float wsum = wo + wq;
    vec4 avg = (wsum > 0.0) ? ((wo * 0.5 * (s1 + s2) + wq * 0.5 * (s3 + s4)) / wsum) : center;
    float m = (wsum > 0.0) ? v_max_comp(abs(center - avg)) : thr_local;
    float w = (wsum > 0.0) ? (1.0 - smoothstep(0.6 * thr_local, thr_local, m)) : 0.0;
#endif
#if defined(HOLD) || defined(GRAIN)
    // The plane position in the de-judder field's source pixels.
    vec2 lp = pos * to_field;
    ivec2 fs = textureSize(field, 0);
    ivec2 blk = clamp(ivec2(floor(lp / 16.0)), ivec2(0), fs - ivec2(1));
    vec4 f = texelFetch(field, blk, 0);
#endif
#ifdef GRAIN
    if (f.z > 0.5) {
        ivec2 gs = textureSize(grain, 0);
        float g = texelFetch(grain, clamp(ivec2(floor(lp / 16.0)), ivec2(0), gs - ivec2(1)), 0).r;
        if (g > grain_codes) w = 0.0;   // texture or grain: never blurred
    }
#endif
#ifdef HOLD
    // Held only inside this frame's own blur band (below the threshold): the
    // hold steadies the near-threshold decisions that flicker, and never
    // blurs a pixel this frame sees as texture (block vectors are not
    // pixel-exact in fine grain).
    if (f.z > 0.5 && m < thr_local && wsum > 0.0) {
        // W4-6.1 (T1#1): 4-neighbor P3 velocity-shear guard prevents stale blur weights from
        // leaking across moving-object boundaries / disocclusions.
        ivec2 fhi = fs - ivec2(1);
        vec4 f_l = texelFetch(field, clamp(blk + ivec2(-1, 0), ivec2(0), fhi), 0);
        vec4 f_r = texelFetch(field, clamp(blk + ivec2(1, 0), ivec2(0), fhi), 0);
        vec4 f_u = texelFetch(field, clamp(blk + ivec2(0, -1), ivec2(0), fhi), 0);
        vec4 f_d = texelFetch(field, clamp(blk + ivec2(0, 1), ivec2(0), fhi), 0);
        float shear = 0.0;
        shear = max(shear, (f_l.z > 0.5) ? length(f.xy - f_l.xy) : 2.0);
        shear = max(shear, (f_r.z > 0.5) ? length(f.xy - f_r.xy) : 2.0);
        shear = max(shear, (f_u.z > 0.5) ? length(f.xy - f_u.xy) : 2.0);
        shear = max(shear, (f_d.z > 0.5) ? length(f.xy - f_d.xy) : 2.0);
        // 0.5..2.0 source px: sub-pixel motion stability vs object occlusion boundary.
        float hold_alpha_eff = mix(hold_alpha, 1.0, smoothstep(0.5, 2.0, shear));
        // The previous frame's weight where this content was (constant motion).
        vec2 prev = (lp - f.xy) / to_field;
        float wp = texture(prev_w, prev / vec2(textureSize(prev_w, 0))).r;
        w = mix(wp, w, hold_alpha_eff);
    }
#endif
#ifdef SPATIAL_GUARD
    // deband_vp_grain_guard (owner 2026-10-17): this frame's own grain estimate, no
    // vectors needed - the share of busy pixels per 16x16 block (the regions busy share:
    // Laplacian above bz_lap or a local extremum; a band is flat but for its edges, grain is busy
    // everywhere), bilinear between block centres; blur vetoed from veto_lo to veto_hi.
    {
        float share = texture(grain_spatial, pos / 16.0 / vec2(textureSize(grain_spatial, 0))).r;
        w *= 1.0 - smoothstep(veto_lo, veto_hi, share);
    }
#endif
#ifdef SPLIT
    imageStore(dst, p, c + w * (avg - base));
#else
    imageStore(dst, p, mix(c, avg, w));
#endif
    if (write_w != 0)
        imageStore(w_out, p, vec4(w, 0.0, 0.0, 1.0));
}
)GLSL";

	const char* const MAX_COMP_HELPER_GLSL = R"GLSL(
float v_max_comp(vec4 v)
{
    float m = v.x;
#if NCOMP > 1
    m = max(m, v.y);
#endif
#if NCOMP > 2
    m = max(m, v.z);
#endif
    return m;
}
)GLSL";

	const char* const P10_BASE_HELPER_GLSL = R"GLSL(
vec4 p10_base_at(vec2 sp, ivec2 hi, float cu)
{
    vec2 q = clamp(sp - vec2(0.5), vec2(0.0), vec2(hi));
    ivec2 i0 = ivec2(floor(q));
    ivec2 i1 = min(i0 + ivec2(1), hi);
    vec2 fr = q - vec2(i0);
    float a = gs_fetch(i0).w;
    float b = gs_fetch(ivec2(i1.x, i0.y)).w;
    float c0 = gs_fetch(ivec2(i0.x, i1.y)).w;
    float d0 = gs_fetch(i1).w;
    return vec4(mix(mix(a, b, fr.x), mix(c0, d0, fr.x), fr.y) * cu, 0.0, 0.0, 0.0);
}
)GLSL";

	const char* const SPLIT_FOOT_HELPER_GLSL = R"GLSL(
vec4 split_foot_low(vec2 cp, ivec2 hi_i, float cu, float cu_cr, float cu_b)
{
#ifdef P10_GRAIN
#ifdef P10_GRAIN_DUAL
    return p10_base_dual_at(cp, hi_i, cu, cu_cr);
#else
    return p10_base_at(cp, hi_i, cu);
#endif
#else
    return texture(split_low, cp * 0.5 / vec2(textureSize(split_low, 0)));
#endif
}
vec3 split_base_cov(vec2 pos, vec2 lo, vec2 hi, float astep, float cs, float cu, float cu_cr, float cu_b)
{
    vec4 cmask = vec4(1.0, (NCOMP > 1) ? 1.0 : 0.0, (NCOMP > 2) ? 1.0 : 0.0, 0.0);
    ivec2 hi_i = ivec2(floor(hi));
#ifdef P10_GRAIN
    float hstep = astep;
#else
    float hstep = 1.5 * astep;
#endif
    float xs[6];
    float ys[6];
    for (int i = 0; i < 6; ++i) {
        float off = (float(i) - 2.5) * hstep;
        xs[i] = clamp(pos.x + off, lo.x, hi.x);
        ys[i] = clamp(pos.y + off, lo.y, hi.y);
    }
    vec4 g[36];
    for (int j = 0; j < 6; ++j) {
        for (int i = 0; i < 6; ++i) {
            if ((i == 0 || i == 5) && (j == 0 || j == 5)) {
                g[j * 6 + i] = vec4(0.0);
            } else {
                g[j * 6 + i] = split_foot_low(vec2(xs[i], ys[j]), hi_i, cu, cu_cr, cu_b) * cmask;
            }
        }
    }
    vec3 J = vec3(0.0);
    float cnt = 0.0;
    for (int j = 1; j <= 4; ++j) {
        float dy = ys[j + 1] - ys[j - 1];
        if (dy <= 0.5) continue;
        float ky = cs / dy;
        for (int i = 1; i <= 4; ++i) {
            float dx = xs[i + 1] - xs[i - 1];
            if (dx <= 0.5) continue;
            vec4 gx = (cs / dx) * (g[j * 6 + (i + 1)] - g[j * 6 + (i - 1)]);
            vec4 gy = ky * (g[(j + 1) * 6 + i] - g[(j - 1) * 6 + i]);
            J += vec3(dot(gx, gx), dot(gy, gy), dot(gx, gy));
            cnt += 1.0;
        }
    }
    return J / max(cnt, 1.0);
}
float split_foot(vec2 sp, vec4 ref, vec2 lo, vec2 hi, float r, float cu, float cu_cr, float cu_b)
{
    ivec2 hi_i = ivec2(floor(hi));
    float f = 0.0;
    for (int k = 0; k < 2; ++k) {
        vec2 d = r * vec2(1.0, (k == 0) ? 1.0 : -1.0);
        vec4 vm1 = split_foot_low(clamp(sp - d, lo, hi), hi_i, cu, cu_cr, cu_b);
        vec4 vm5 = split_foot_low(clamp(sp - 0.5 * d, lo, hi), hi_i, cu, cu_cr, cu_b);
        vec4 vp5 = split_foot_low(clamp(sp + 0.5 * d, lo, hi), hi_i, cu, cu_cr, cu_b);
        vec4 vp1 = split_foot_low(clamp(sp + d, lo, hi), hi_i, cu, cu_cr, cu_b);
        float dm = v_max_comp(abs(vm5 - 0.5 * (vm1 + ref)));
        float d0 = v_max_comp(abs(ref - 0.5 * (vm1 + vp1)));
        float dp = v_max_comp(abs(vp5 - 0.5 * (ref + vp1)));
        f = max(f, max(dm, max(d0, dp)));
    }
    return f;
}
)GLSL";

	// along_w(k), k in -ALONG_N..ALONG_N: GrainPreserve::SplitAlongWeight (953515e85 AlongWeightsGlsl, same text).
	inline std::string AlongWeightsGlsl()
	{
		const int n = GrainPreserve::kSplitAlongTaps;
		const std::string taps = std::to_string(2 * n + 1);
		std::string s = "#define ALONG_N " + std::to_string(n) + "\nfloat along_w(int k)\n{\n    float w[" + taps + "] = float[" + taps + "](";
		for (int k = -n; k <= n; ++k)
		{
			char number[32];
			snprintf(number, sizeof(number), "%.9g", GrainPreserve::SplitAlongWeight(k));
			s += number;
			if (k < n)
				s += ", ";
		}
		return s + ");\n    return w[k + ALONG_N];\n}\n";
	}
}
