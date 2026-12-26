// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/repair/deband/VpDebander.h>

#include <VP-V/core/vprenderer/GrainPreserve.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/core/ChromaSiting.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/input/source_analysis/light_level/LightLevelLut.h>
#include <VP-V/modules/input/source_analysis/regions/BusyEdgeGlsl.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/input/source_analysis/regions/EdgeMapFill.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/P12CropFill.h>
#include <VP-V/modules/repair/grain_split/BandMemo.h>
#include <VP-V/modules/repair/grain_split/BandMemoFill.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>

#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace VpDebander
{
	namespace
	{
		// One invocation per plane pixel. `src` is sampled bilinearly (a texel
		// centre reads the texel itself); four samples at a fixed random angle
		// and distance (a hash of the position); the mean replaces the pixel by
		// the soft decision w (1 at 0.6 x threshold, 0 at the threshold).
		const char* const BODY_PART1A = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(dst);
if (p.x < sz.x && p.y < sz.y) {
    vec2 inv = 1.0 / vec2(textureSize(src, 0));
    vec2 pos = vec2(p) + vec2(0.5);
    vec4 c = texture(src, pos * inv);
    // POD2-H4: skip texels outside active picture rect and clamp ring/along taps inside active rect.
    if (pos.x < active_rect.x || pos.x > active_rect.z || pos.y < active_rect.y || pos.y > active_rect.w) {
        imageStore(dst, p, texelFetch(src, p, 0));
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
    vec2 q = vec2(-o.y * RX_SCALE, o.x);
    o.x *= RX_SCALE;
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
#if defined(P12_JND) || (defined(P11_TENSOR) && !defined(SPLIT))
    {
        float jnd_scale = 1.0;
#ifdef P12_JND
        // P12 channel layout (LightLevelBlocks.h): (J_surround, J_local, V, conf).
        // Derived from Barten/Weber contrast visibility V (JNDs per 10-bit code): scale directly
        // with V (stronger in dark scenes where V is high, gentler in bright scenes, F16 / Owner 2026-11-01),
        // blended by conf so uncalibrated/low-confidence blocks remain light-neutral (1.0).
#ifdef P12_CROP
        vec4 ll = texture(p12_light, pos * p12_scale - p12_org);
#else
        vec4 ll = texture(p12_light, pos * p12_scale);
#endif
        // F16: normalize V (ll.z) by mid-grey reference V_mid (p12_v_ref) on the same transfer/range curve,
        // keeping [0.5, 1.5] bounds so shadows boost up to 1.5x and bright skies stay smooth rather than dropping to 0.5x.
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
        // M3-02: never shrink an active >= 1-step deband threshold below one 8-bit quantization step.
        if (thr >= q_step_unit)
            thr_local = max(thr_local, min(thr, 1.05 * q_step_unit));
    }
#endif
#ifdef SPLIT
    // Shared grain guard (15b A3, CF-D A): the low band is the shared P10/P10c (gs_fetch, P10_GRAIN) or the shared kBandMemo low
    // band (band_memo_low); the host requires both the low band and shared P11 (P11_TENSOR) and returns any unserved plane unchanged
    // with a visible reason. Coherent P11 edges (eig_diff_p11 >= coh_hi * (tr_p11 + coh_eps)) use J_p11 directly; when P11 is
    // incoherent (either swamped by isotropic grain lmin_p11 > coh_eps or flat inside a wide low-contrast band plateau where
    // low-band gradient energy stays within a 1-threshold step's Gaussian peak slope^2 = thr_codes^2 / (pi * SPLIT_BAND_HALF_SIGMA_SQ)), contour orientation
    // and coherence fall back inline to split_base_cov on the already-bound grain-free low band (clamped to active_rect, zero extra
    // pass, zero private texture). BTB/WTW values pass unclamped via additive c + w * (avg - base).
#ifndef P11_TENSOR
#error SPLIT needs the shared P11 tensor
#endif
    ivec2 hi = ivec2(floor(ar_hi));
#ifdef P10_GRAIN
#ifdef P10_GRAIN_RGB
    vec4 lowc = vec4(gs_fetch(p).w * p10_cu, gs_fetch_cr(p).w * p10_cu_cr, gs_fetch_b(p).w * p10_cu_b, 0.0);
    vec4 s1 = p10_base_rgb_at(po1, hi, p10_cu, p10_cu_cr, p10_cu_b);
    vec4 s2 = p10_base_rgb_at(po2, hi, p10_cu, p10_cu_cr, p10_cu_b);
    vec4 s3 = p10_base_rgb_at(pq1, hi, p10_cu, p10_cu_cr, p10_cu_b);
    vec4 s4 = p10_base_rgb_at(pq2, hi, p10_cu, p10_cu_cr, p10_cu_b);
#elif defined(P10_GRAIN_DUAL)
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
    vec2 linv = 0.5 / vec2(textureSize(band_memo_low, 0));
    vec4 lowc = bm_low_at(pos * linv);
    vec4 s1 = bm_low_at(po1 * linv);
    vec4 s2 = bm_low_at(po2 * linv);
    vec4 s3 = bm_low_at(pq1 * linv);
    vec4 s4 = bm_low_at(pq2 * linv);
#endif
#ifdef P10_GRAIN_RGB
#define SPLIT_CU_ARGS p10_cu, p10_cu_cr, p10_cu_b
#elif defined(P10_GRAIN_DUAL)
#define SPLIT_CU_ARGS p10_cu, p10_cu_cr, 0.0
#elif defined(P10_GRAIN)
#define SPLIT_CU_ARGS p10_cu, 0.0, 0.0
#else
#define SPLIT_CU_ARGS 0.0, 0.0, 0.0
#endif
#define SPLIT_FOOT_ARGS ar_lo, ar_hi, foot_r, SPLIT_CU_ARGS
    float tr_p11 = max(J_p11.x + J_p11.y, 0.0);
    float jd_p11 = J_p11.x - J_p11.y;
    float eig_diff_p11 = sqrt(jd_p11 * jd_p11 + 4.0 * J_p11.z * J_p11.z);
    float lmin_p11 = 0.5 * max(tr_p11 - eig_diff_p11, 0.0);
#if defined(SEMI_CHROMA) && defined(P10_GRAIN_DUAL)
    // Semi-planar 2-component chroma (P010/P210/NV12/NV21): evaluate SPLIT contour orientation,
    // along-contour residual integration, 5-point edge-stop footprint, and blend weights independently
    // on component .x and component .y so packed chroma matches planar YUV420P/422P without cross-talk.
    vec3 J0 = J_p11.xyz, J1 = J_p11.xyz;
    if (eig_diff_p11 < coh_hi * (tr_p11 + coh_eps)) {
        mat2x3 J_low2 = split_base_cov_dual(pos, ar_lo, ar_hi, along_step, code_scale * along_step, p10_cu, p10_cu_cr);
        float thr_codes = thr * code_scale;
        float band_j_max = (thr_codes * thr_codes) / (SPLIT_BAND_HALF_SIGMA_SQ * 3.14159265);
        if (lmin_p11 > coh_eps || (J_low2[0].x + J_low2[0].y) <= band_j_max)
            J0 = J_low2[0];
        if (lmin_p11 > coh_eps || (J_low2[1].x + J_low2[1].y) <= band_j_max)
            J1 = J_low2[1];
    }
    float jd0 = J0.x - J0.y, jd1 = J1.x - J1.y;
    vec2 coh_c = vec2(
        sqrt(jd0 * jd0 + 4.0 * J0.z * J0.z) / (J0.x + J0.y + coh_eps),
        sqrt(jd1 * jd1 + 4.0 * J1.z * J1.z) / (J1.x + J1.y + coh_eps));
    float theta0 = (abs(jd0) + abs(J0.z) > 0.0) ? 0.5 * atan(2.0 * J0.z, jd0) : 0.0;
    float theta1 = (abs(jd1) + abs(J1.z) > 0.0) ? 0.5 * atan(2.0 * J1.z, jd1) : 0.0;
    vec2 along0 = vec2(-sin(theta0) * RX_SCALE, cos(theta0)) * along_step;
    vec2 along1 = vec2(-sin(theta1) * RX_SCALE, cos(theta1)) * along_step;
    vec2 ra_c = vec2(0.0), ra2_c = vec2(0.0);
    for (int k = -ALONG_N; k <= ALONG_N; k++) {
        vec2 sp0 = clamp(pos + float(k) * along0, ar_lo, ar_hi);
        vec2 sp1 = clamp(pos + float(k) * along1, ar_lo, ar_hi);
        float rv0 = texture(src, sp0 * inv).x - p10_base_at(sp0, hi, p10_cu).x;
        float rv1 = texture(src, sp1 * inv).y - p10_base_cr_at(sp1, hi, p10_cu_cr);
        vec2 rv = vec2(rv0, rv1);
        float wk = along_w(k);
        ra_c += wk * rv;
        ra2_c += wk * rv * rv;
    }
    vec2 rho_c = abs(ra_c) / sqrt(max(ra2_c - ra_c * ra_c, vec2(0.0)) * along_inv_neff + rho_eps);
    vec2 base_c = lowc.xy + ra_c * (smoothstep(vec2(coh_lo), vec2(coh_hi), coh_c) * smoothstep(vec2(rho_lo), vec2(rho_hi), rho_c));
    vec4 base = vec4(base_c, 0.0, 0.0);
    float foot_bnd = 0.75 * thr_local;
    vec2 fc_center = split_foot_dual(pos, lowc.xy, ar_lo, ar_hi, foot_r, p10_cu, p10_cu_cr);
    vec2 foot_o = max(
        split_foot_dual(po1, s1.xy, ar_lo, ar_hi, foot_r, p10_cu, p10_cu_cr),
        split_foot_dual(po2, s2.xy, ar_lo, ar_hi, foot_r, p10_cu, p10_cu_cr));
    vec2 foot_q = max(
        split_foot_dual(pq1, s3.xy, ar_lo, ar_hi, foot_r, p10_cu, p10_cu_cr),
        split_foot_dual(pq2, s4.xy, ar_lo, ar_hi, foot_r, p10_cu, p10_cu_cr));
    vec2 wo_c = vec2(
        (fc_center.x <= foot_bnd && foot_o.x <= foot_bnd) ? 1.0 : 0.0,
        (fc_center.y <= foot_bnd && foot_o.y <= foot_bnd) ? 1.0 : 0.0);
    vec2 wq_c = vec2(
        (fc_center.x <= foot_bnd && foot_q.x <= foot_bnd) ? 1.0 : 0.0,
        (fc_center.y <= foot_bnd && foot_q.y <= foot_bnd) ? 1.0 : 0.0);
    vec2 wsum_c = wo_c + wq_c;
    vec2 avg_c = vec2(
        (wsum_c.x > 0.0) ? ((wo_c.x * 0.5 * (s1.x + s2.x) + wq_c.x * 0.5 * (s3.x + s4.x)) / wsum_c.x) : base_c.x,
        (wsum_c.y > 0.0) ? ((wo_c.y * 0.5 * (s1.y + s2.y) + wq_c.y * 0.5 * (s3.y + s4.y)) / wsum_c.y) : base_c.y);
    vec2 m_c = vec2(
        (wsum_c.x > 0.0) ? abs(base_c.x - avg_c.x) : thr_local,
        (wsum_c.y > 0.0) ? abs(base_c.y - avg_c.y) : thr_local);
    vec2 w_c = vec2(
        (wsum_c.x > 0.0) ? (1.0 - smoothstep(0.6 * thr_local, thr_local, m_c.x)) : 0.0,
        (wsum_c.y > 0.0) ? (1.0 - smoothstep(0.6 * thr_local, thr_local, m_c.y)) : 0.0);
    vec4 avg = vec4(avg_c, c.z, c.w);
    float m = min(m_c.x, m_c.y);
    float wsum = max(wsum_c.x, wsum_c.y);
    float w = 0.5 * (w_c.x + w_c.y);
#else
    vec3 J = J_p11.xyz;
    // On incoherent P11 blocks, query the bound grain-free low band: accept unconditionally when P11 carries
    // isotropic noise (lmin_p11 > coh_eps), or on flat P11 blocks within a 1-threshold banding step's peak
    // low-band half-res gradient squared (2 * thr_codes / (sqrt(2*pi) * sigma))^2 = thr_codes^2 / (pi * sigma^2 / 2), with sigma the
    // bound low band's own full-res sigma (A-L1: host-injected SPLIT_BAND_HALF_SIGMA_SQ = sigma^2 / 2 from BandFromBase, never a
    // GLSL literal): P10 base -> kSigmaBase = 2.5 (sigma^2 / 2 = 3.125); kBandMemo low -> kSigmaLow = 6.0 (sigma^2 / 2 = 18).
    if (eig_diff_p11 < coh_hi * (tr_p11 + coh_eps)) {
        vec3 J_low = split_base_cov(pos, ar_lo, ar_hi, along_step, code_scale * along_step, SPLIT_CU_ARGS);
        float thr_codes = thr * code_scale;
        float band_j_max = (thr_codes * thr_codes) / (SPLIT_BAND_HALF_SIGMA_SQ * 3.14159265);
        if (lmin_p11 > coh_eps || (J_low.x + J_low.y) <= band_j_max)
            J = J_low;
    }
    float jd = J.x - J.y;
    float coh = sqrt(jd * jd + 4.0 * J.z * J.z) / (J.x + J.y + coh_eps);
    float theta = (abs(jd) + abs(J.z) > 0.0) ? 0.5 * atan(2.0 * J.z, jd) : 0.0;
    vec2 along = vec2(-sin(theta) * RX_SCALE, cos(theta)) * along_step;
    vec4 ra = vec4(0.0), ra2 = vec4(0.0);
    for (int k = -ALONG_N; k <= ALONG_N; k++) {
        vec2 sp = clamp(pos + float(k) * along, ar_lo, ar_hi);
#ifdef P10_GRAIN
#ifdef P10_GRAIN_RGB
        vec4 rv = vec4(texture(src, sp * inv).xyz, 0.0) - p10_base_rgb_at(sp, hi, p10_cu, p10_cu_cr, p10_cu_b);
#elif defined(P10_GRAIN_DUAL)
        vec4 rv = vec4(texture(src, sp * inv).xy, 0.0, 0.0) - p10_base_dual_at(sp, hi, p10_cu, p10_cu_cr);
#elif defined(P10_MULTI_SPLIT)
        vec4 rv = vec4(p10_multi_clean_at(sp, hi, p10_cu), 0.0, 0.0, 0.0);
#else
        vec4 rv = vec4(texture(src, sp * inv).x, 0.0, 0.0, 0.0) - p10_base_at(sp, hi, p10_cu);
#endif
#else
        vec4 rv = texture(src, sp * inv) - bm_low_at(sp * linv);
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
        // F117: require at least one foot-kept orthogonal pair in the same low-band domain as s1..s4
        // to cross a strict level change (dot < 0.0). On noise-free thin straight lines (dot > 0.0
        // across, == 0.0 along tangent) and isolated peaks no pair crosses a level change, so both
        // pairs are rejected; on noisy 2D ramps and bands the gradient pair crosses strictly (< 0.0),
        // keeping both foot-safe pairs so SPLIT matches the CPU reference model instead of skewing
        // when soft grain flips the contour-aligned pair positive. NaN-safe via exponent bits.
        float mo = dot((s1 - lowc).rgb, (s2 - lowc).rgb);
        float mq = dot((s3 - lowc).rgb, (s4 - lowc).rgb);
        bool fin_o = (floatBitsToUint(mo) & 0x7f800000u) != 0x7f800000u;
        bool fin_q = (floatBitsToUint(mq) & 0x7f800000u) != 0x7f800000u;
        if (!(fin_o && fin_q && ((wo > 0.0 && mo < 0.0) || (wq > 0.0 && mq < 0.0)))) {
            wo = 0.0;
            wq = 0.0;
        }
    }
    float wsum = wo + wq;
    vec4 avg = (wsum > 0.0) ? ((wo * 0.5 * (s1 + s2) + wq * 0.5 * (s3 + s4)) / wsum) : base;
    float m = (wsum > 0.0) ? v_max_comp(abs(base - avg)) : thr_local;
    float w = (wsum > 0.0) ? (1.0 - smoothstep(0.6 * thr_local, thr_local, m)) : 0.0;
#endif
)GLSL";
		const char* const BODY_PART1B = R"GLSL(#else
#ifdef SEMI_CHROMA
    // Semi-planar CbCr (P010/P210): evaluate BBAND independently on .x (Cb) and .y (Cr)
    // so packed chroma matches planar YUV420P10/422P10 without cross-channel noise coupling.
    vec4 center = c;
    ivec2 src_hi = textureSize(src, 0) - ivec2(1);
    vec2 foot_o = vec2(0.0), foot_q = vec2(0.0), box_o = vec2(0.0), box_q = vec2(0.0);
    vec2 s_c[4];
    {
        vec2 pts[4] = vec2[4](po1, po2, pq1, pq2);
        for (int ti = 0; ti < 4; ++ti) {
            vec2 fp = clamp(pts[ti] - vec2(0.5), vec2(0.0), vec2(src_hi));
            ivec2 i0 = ivec2(floor(fp));
            vec2 fr = fp - vec2(i0);
            ivec2 i1 = min(i0 + ivec2(greaterThan(fr, vec2(1e-4))), src_hi);
            vec2 c00 = texelFetch(src, i0, 0).xy;
            vec2 fd = abs(c00 - center.xy);
            vec2 c10 = c00;
            if (i1.x != i0.x) {
                c10 = texelFetch(src, ivec2(i1.x, i0.y), 0).xy;
                fd = max(fd, abs(c10 - center.xy));
            }
            vec2 c01 = c00;
            if (i1.y != i0.y) {
                c01 = texelFetch(src, ivec2(i0.x, i1.y), 0).xy;
                fd = max(fd, abs(c01 - center.xy));
            }
            vec2 c11 = (i1.x != i0.x) ? c10 : c01;
            if (i1.x != i0.x && i1.y != i0.y) {
                c11 = texelFetch(src, i1, 0).xy;
                fd = max(fd, abs(c11 - center.xy));
            }
            vec2 bd = max(max(c00, c10), max(c01, c11)) - min(min(c00, c10), min(c01, c11));
            s_c[ti] = mix(mix(c00, c10, fr.x), mix(c01, c11, fr.x), fr.y);
            if (ti < 2) { foot_o = max(foot_o, fd); box_o = max(box_o, bd); } else { foot_q = max(foot_q, fd); box_q = max(box_q, bd); }
        }
    }
    vec2 s1 = s_c[0], s2 = s_c[1], s3 = s_c[2], s4 = s_c[3];
    vec2 span_o = abs(s1 - s2);
    vec2 span_q = abs(s3 - s4);
    vec2 tap_o = max(abs(s1 - center.xy), abs(s2 - center.xy));
    vec2 tap_q = max(abs(s3 - center.xy), abs(s4 - center.xy));
    vec2 mid_o = abs(0.5 * (s1 + s2) - center.xy);
    vec2 mid_q = abs(0.5 * (s3 + s4) - center.xy);
    bvec2 ramp_o = bvec2(
        (box_o.x <= thr_local) && (mid_o.x <= 0.5 * thr_local) && (span_o.x <= 3.0 * thr_local) && (tap_o.x <= 1.75 * thr_local) && (foot_o.x <= 2.0 * thr_local),
        (box_o.y <= thr_local) && (mid_o.y <= 0.5 * thr_local) && (span_o.y <= 3.0 * thr_local) && (tap_o.y <= 1.75 * thr_local) && (foot_o.y <= 2.0 * thr_local));
    bvec2 ramp_q = bvec2(
        (box_q.x <= thr_local) && (mid_q.x <= 0.5 * thr_local) && (span_q.x <= 3.0 * thr_local) && (tap_q.x <= 1.75 * thr_local) && (foot_q.x <= 2.0 * thr_local),
        (box_q.y <= thr_local) && (mid_q.y <= 0.5 * thr_local) && (span_q.y <= 3.0 * thr_local) && (tap_q.y <= 1.75 * thr_local) && (foot_q.y <= 2.0 * thr_local));
    bvec2 keep_o = bvec2(
        ((span_o.x <= 2.0 * thr_local) && (tap_o.x <= 1.5 * thr_local) && (mid_o.x <= thr_local) && (foot_o.x <= 1.5 * thr_local)) || ramp_o.x,
        ((span_o.y <= 2.0 * thr_local) && (tap_o.y <= 1.5 * thr_local) && (mid_o.y <= thr_local) && (foot_o.y <= 1.5 * thr_local)) || ramp_o.y);
    bvec2 keep_q = bvec2(
        ((span_q.x <= 2.0 * thr_local) && (tap_q.x <= 1.5 * thr_local) && (mid_q.x <= thr_local) && (foot_q.x <= 1.5 * thr_local)) || ramp_q.x,
        ((span_q.y <= 2.0 * thr_local) && (tap_q.y <= 1.5 * thr_local) && (mid_q.y <= thr_local) && (foot_q.y <= 1.5 * thr_local)) || ramp_q.y);
    // F117 (SEMI_CHROMA sibling): per-component signed opposite-tap monotonicity (reject strict extrema > 0.0, allow flat-to-step == 0.0; NaN-safe).
    if (!((s1.x - center.x) * (s2.x - center.x) <= 0.0)) keep_o.x = false;
    if (!((s1.y - center.y) * (s2.y - center.y) <= 0.0)) keep_o.y = false;
    if (!((s3.x - center.x) * (s4.x - center.x) <= 0.0)) keep_q.x = false;
    if (!((s3.y - center.y) * (s4.y - center.y) <= 0.0)) keep_q.y = false;
    vec2 wo_c = vec2(keep_o.x ? 1.0 : 0.0, keep_o.y ? 1.0 : 0.0);
    vec2 wq_c = vec2(keep_q.x ? 1.0 : 0.0, keep_q.y ? 1.0 : 0.0);
    vec2 wsum_c = wo_c + wq_c;
    vec2 avg_c = vec2(
        (wsum_c.x > 0.0) ? ((wo_c.x * 0.5 * (s1.x + s2.x) + wq_c.x * 0.5 * (s3.x + s4.x)) / wsum_c.x) : center.x,
        (wsum_c.y > 0.0) ? ((wo_c.y * 0.5 * (s1.y + s2.y) + wq_c.y * 0.5 * (s3.y + s4.y)) / wsum_c.y) : center.y);
    vec2 m_c = vec2(
        (wsum_c.x > 0.0) ? abs(center.x - avg_c.x) : thr_local,
        (wsum_c.y > 0.0) ? abs(center.y - avg_c.y) : thr_local);
    vec2 w_c = vec2(
        (wsum_c.x > 0.0) ? (1.0 - smoothstep(0.6 * thr_local, thr_local, m_c.x)) : 0.0,
        (wsum_c.y > 0.0) ? (1.0 - smoothstep(0.6 * thr_local, thr_local, m_c.y)) : 0.0);
    vec4 avg = vec4(avg_c, center.z, center.w);
    float m = min(m_c.x, m_c.y);
    float wsum = max(wsum_c.x, wsum_c.y);
    float w = 0.5 * (w_c.x + w_c.y);
#else
    vec4 center = c;
    // W4-6.1 (T1#1) + REP-15: symmetric opposite-pair edge-stopped cross check (BBAND) with exact bilinear-footprint
    // texelFetch guard, reusing the already-fetched corners for fp32 bilinear s1..s4 (eliminates 4 redundant texture() fetches).
    ivec2 src_hi = textureSize(src, 0) - ivec2(1);
    float foot_o = 0.0, foot_q = 0.0, box_o = 0.0, box_q = 0.0;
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
            float bd = v_max_comp(max(max(c00, c10), max(c01, c11)) - min(min(c00, c10), min(c01, c11)));
            s[ti] = mix(mix(c00, c10, fr.x), mix(c01, c11, fr.x), fr.y);
            if (ti < 2) { foot_o = max(foot_o, fd); box_o = max(box_o, bd); } else { foot_q = max(foot_q, fd); box_q = max(box_q, bd); }
        }
    }
    vec4 s1 = s[0], s2 = s[1], s3 = s[2], s4 = s[3];
    float span_o = v_max_comp(abs(s1 - s2));
    float span_q = v_max_comp(abs(s3 - s4));
    float tap_o = max(v_max_comp(abs(s1 - center)), v_max_comp(abs(s2 - center)));
    float tap_q = max(v_max_comp(abs(s3 - center)), v_max_comp(abs(s4 - center)));
    float mid_o = v_max_comp(abs(0.5 * (s1 + s2) - center));
    float mid_q = v_max_comp(abs(0.5 * (s3 + s4) - center));
    bool ramp_o = (box_o <= thr_local) && (mid_o <= 0.5 * thr_local) && (span_o <= 3.0 * thr_local) && (tap_o <= 1.75 * thr_local) && (foot_o <= 2.0 * thr_local);
    bool ramp_q = (box_q <= thr_local) && (mid_q <= 0.5 * thr_local) && (span_q <= 3.0 * thr_local) && (tap_q <= 1.75 * thr_local) && (foot_q <= 2.0 * thr_local);
    bool keep_o = ((span_o <= 2.0 * thr_local) && (tap_o <= 1.5 * thr_local) && (mid_o <= thr_local) && (foot_o <= 1.5 * thr_local)) || ramp_o;
    bool keep_q = ((span_q <= 2.0 * thr_local) && (tap_q <= 1.5 * thr_local) && (mid_q <= thr_local) && (foot_q <= 1.5 * thr_local)) || ramp_q;
    // F117: evaluate monotonicity on signed opposite-tap differences (reject strict extrema > 0.0,
    // allow monotonic ramps and flat-to-step banding transitions == 0.0; NaN-safe).
    bool mono_o = (dot((s1 - center).rgb, (s2 - center).rgb) <= 0.0);
    bool mono_q = (dot((s3 - center).rgb, (s4 - center).rgb) <= 0.0);
    if (!mono_o) keep_o = false;
    if (!mono_q) keep_q = false;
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
#endif
)GLSL";
		const char* const BODY_PART2 = R"GLSL(
#if defined(HOLD) || defined(GRAIN)
    // The plane position in the de-judder field's source pixels.
    vec2 lp = pos * to_field;
    ivec2 fs = textureSize(field, 0);
    ivec2 blk = clamp(ivec2(floor(lp / 16.0)), ivec2(0), fs - ivec2(1));
    vec4 f = texelFetch(field, blk, 0);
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
        bool fl_ok = all(notEqual(floatBitsToUint(f_l.xyz) & uvec3(0x7f800000u), uvec3(0x7f800000u))) && f_l.z > 0.5;
        bool fr_ok = all(notEqual(floatBitsToUint(f_r.xyz) & uvec3(0x7f800000u), uvec3(0x7f800000u))) && f_r.z > 0.5;
        bool fu_ok = all(notEqual(floatBitsToUint(f_u.xyz) & uvec3(0x7f800000u), uvec3(0x7f800000u))) && f_u.z > 0.5;
        bool fd_ok = all(notEqual(floatBitsToUint(f_d.xyz) & uvec3(0x7f800000u), uvec3(0x7f800000u))) && f_d.z > 0.5;
        float shear = 0.0;
        shear = max(shear, fl_ok ? length(f.xy - f_l.xy) : 2.0);
        shear = max(shear, fr_ok ? length(f.xy - f_r.xy) : 2.0);
        shear = max(shear, fu_ok ? length(f.xy - f_u.xy) : 2.0);
        shear = max(shear, fd_ok ? length(f.xy - f_d.xy) : 2.0);
        // 0.5..2.0 source px: sub-pixel motion stability vs object occlusion boundary.
        float hold_alpha_eff = mix(hold_alpha, 1.0, smoothstep(0.5, 2.0, shear));
        // The previous frame's weight where this content was (constant motion).
        vec2 prev = (lp - f.xy) / to_field;
        if (all(notEqual(floatBitsToUint(f.xyz) & uvec3(0x7f800000u), uvec3(0x7f800000u)))
            && prev.x >= prev_active_rect.x && prev.x <= prev_active_rect.z
            && prev.y >= prev_active_rect.y && prev.y <= prev_active_rect.w) {
            vec2 prev_sz = vec2(textureSize(prev_w, 0));
            vec2 par_lo = min(prev_active_rect.xy + vec2(0.5), max(vec2(0.5), prev_sz - vec2(0.5)));
            vec2 par_hi = max(par_lo, prev_active_rect.zw - vec2(0.5));
            vec2 prev_uv = clamp(prev, par_lo, par_hi) / prev_sz;
#ifdef SEMI_CHROMA
            vec2 wp_c = clamp(texture(prev_w, prev_uv).rg, vec2(0.0), vec2(1.0));
            if (m_c.x < thr_local && wsum_c.x > 0.0) w_c.x = mix(wp_c.x, w_c.x, hold_alpha_eff);
            if (m_c.y < thr_local && wsum_c.y > 0.0) w_c.y = mix(wp_c.y, w_c.y, hold_alpha_eff);
            w = 0.5 * (w_c.x + w_c.y);
#else
            float wp = clamp(texture(prev_w, prev_uv).r, 0.0, 1.0);
            w = mix(wp, w, hold_alpha_eff);
#endif
        }
    }
#endif
#ifdef GRAIN
    if ((floatBitsToUint(f.z) & 0x7f800000u) != 0x7f800000u && f.z > 0.5) {
        ivec2 gs = textureSize(grain, 0);
        if (texelFetch(grain, clamp(ivec2(floor(lp / 16.0)), ivec2(0), gs - ivec2(1)), 0).r > grain_codes) {
            w = 0.0;
#ifdef SEMI_CHROMA
            w_c = vec2(0.0);
#endif
        }
    }
#endif
#ifdef SPATIAL_GUARD
    // deband_vp_grain_guard (owner 2026-10-17): this frame's own grain estimate, no
    // vectors needed - the share of busy pixels per 16x16 block (the regions busy share:
    // Laplacian above bz_lap or a local extremum; a band is flat but for its edges, grain is busy
    // everywhere), bilinear between block centres; blur vetoed from veto_lo to veto_hi.
    {
        vec2 gp_lo = floor(ar_lo / 16.0) * 16.0 + vec2(8.0);
        vec2 gp = (active_rect != vec4(0.0, 0.0, vec2(sz))) ? clamp(pos, gp_lo, max(gp_lo, floor(ar_hi / 16.0) * 16.0 + vec2(8.0))) : pos;
        float share = texture(grain_spatial, gp / 16.0 / vec2(textureSize(grain_spatial, 0))).r;
        float sg = 1.0 - smoothstep(veto_lo, veto_hi, share);
        w *= sg;
#ifdef SEMI_CHROMA
        w_c *= sg;
#endif
    }
#endif
#ifdef SEMI_CHROMA
    if ((floatBitsToUint(w_c.x) & 0x7f800000u) == 0x7f800000u) w_c.x = 0.0;
    if ((floatBitsToUint(w_c.y) & 0x7f800000u) == 0x7f800000u) w_c.y = 0.0;
    // F116: suppress stale source-measured deband delta on Temporal Detail-repaired frames
    // until a repaired-domain re-measurement pass is bound (never compute avg - c against source low).
    if (td_repaired != 0) w_c = vec2(0.0);
    w = 0.5 * (w_c.x + w_c.y);
    if ((floatBitsToUint(w) & 0x7f800000u) == 0x7f800000u) w = 0.0;
#ifdef SPLIT
    vec4 outPix = vec4(c.x + w_c.x * (avg.x - base.x), c.y + w_c.y * (avg.y - base.y), c.z, c.w);
#else
    vec4 outPix = vec4(mix(c.x, avg.x, w_c.x), mix(c.y, avg.y, w_c.y), c.z, c.w);
#endif
#else
    if ((floatBitsToUint(w) & 0x7f800000u) == 0x7f800000u) w = 0.0;
    // F116: suppress stale source-measured deband delta on Temporal Detail-repaired frames.
    if (td_repaired != 0) w = 0.0;
#ifdef SPLIT
    vec4 outPix = c + w * (avg - base);
#else
    vec4 outPix = mix(c, avg, w);
#endif
#endif
    if ((floatBitsToUint(outPix.x) & 0x7f800000u) == 0x7f800000u ||
        (floatBitsToUint(outPix.y) & 0x7f800000u) == 0x7f800000u ||
        (floatBitsToUint(outPix.z) & 0x7f800000u) == 0x7f800000u)
        outPix = c;
    imageStore(dst, p, outPix);
    if (write_w != 0)
#ifdef SEMI_CHROMA
        imageStore(w_out, p, vec4(w_c, 0.0, 1.0));
#else
        imageStore(w_out, p, vec4(w, 0.0, 0.0, 1.0));
#endif
}
)GLSL";
		const std::string& BodyGlsl()
		{
			static const std::string body = std::string(BODY_PART1A) + BODY_PART1B + BODY_PART2;
			return body;
		}

		// The spatial grain estimate per 16x16 block (one workgroup) is the owner's busy share
		// (input.source_analysis/regions, RegionEvidence::BusyShareHeaderGlsl / BusyShareBodyGlsl,
		// CPU oracle BusyEdge::BusyShare): the share of the block's busy pixels, Laplacian
		// |4c - n - s - e - w| (largest channel) above bz_lap, or a strict local extremum along x,
		// y or a diagonal by more than bz_ext on both sides (GrainPreserve::GuardLaplacianCodes /
		// GuardExtremumCodes; a quantised smooth gradient is monotone along every line: never).
		// The guard reads the debander's own input planes (any depth, float or a shifted
		// container), so the taps stay in the plane's normalised units (bz_scale 1) and the
		// thresholds are passed in those units: the comparisons are the ones the private copy made.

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
		const char* const P10_MULTI_CLEAN_HELPER_GLSL = R"GLSL(
float p10_multi_clean_at(vec2 sp, ivec2 hi, float cu)
{
    vec2 q = clamp(sp - vec2(0.5), vec2(0.0), vec2(hi));
    ivec2 i0 = ivec2(floor(q));
    ivec2 i1 = min(i0 + ivec2(1), hi);
    vec2 fr = q - vec2(i0);
    float a = gs_clean_d(i0);
    float b = gs_clean_d(ivec2(i1.x, i0.y));
    float c0 = gs_clean_d(ivec2(i0.x, i1.y));
    float d0 = gs_clean_d(i1);
    return mix(mix(a, b, fr.x), mix(c0, d0, fr.x), fr.y) * cu;
}
)GLSL";
		const char* const P10_BASE_DUAL_HELPER_GLSL = R"GLSL(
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
float p10_base_cr_at(vec2 sp, ivec2 hi, float cu1)
{
    vec2 q = clamp(sp - vec2(0.5), vec2(0.0), vec2(hi));
    ivec2 i0 = ivec2(floor(q));
    ivec2 i1 = min(i0 + ivec2(1), hi);
    vec2 fr = q - vec2(i0);
    float a1 = gs_fetch_cr(i0).w;
    float b1 = gs_fetch_cr(ivec2(i1.x, i0.y)).w;
    float c1 = gs_fetch_cr(ivec2(i0.x, i1.y)).w;
    float d1 = gs_fetch_cr(i1).w;
    return mix(mix(a1, b1, fr.x), mix(c1, d1, fr.x), fr.y) * cu1;
}
vec4 p10_base_dual_at(vec2 sp, ivec2 hi, float cu0, float cu1)
{
    vec2 q = clamp(sp - vec2(0.5), vec2(0.0), vec2(hi));
    ivec2 i0 = ivec2(floor(q));
    ivec2 i1 = min(i0 + ivec2(1), hi);
    vec2 fr = q - vec2(i0);
    float a0 = gs_fetch(i0).w;
    float b0 = gs_fetch(ivec2(i1.x, i0.y)).w;
    float c0 = gs_fetch(ivec2(i0.x, i1.y)).w;
    float d0 = gs_fetch(i1).w;
    float a1 = gs_fetch_cr(i0).w;
    float b1 = gs_fetch_cr(ivec2(i1.x, i0.y)).w;
    float c1 = gs_fetch_cr(ivec2(i0.x, i1.y)).w;
    float d1 = gs_fetch_cr(i1).w;
    return vec4(
        mix(mix(a0, b0, fr.x), mix(c0, d0, fr.x), fr.y) * cu0,
        mix(mix(a1, b1, fr.x), mix(c1, d1, fr.x), fr.y) * cu1,
        0.0, 0.0);
}
)GLSL";
		const char* const P10_BASE_RGB_HELPER_GLSL = R"GLSL(
vec4 p10_base_rgb_at(vec2 sp, ivec2 hi, float cu0, float cu1, float cu2)
{
    vec2 q = clamp(sp - vec2(0.5), vec2(0.0), vec2(hi));
    ivec2 i0 = ivec2(floor(q));
    ivec2 i1 = min(i0 + ivec2(1), hi);
    vec2 fr = q - vec2(i0);
    float a0 = gs_fetch(i0).w;
    float b0 = gs_fetch(ivec2(i1.x, i0.y)).w;
    float c0 = gs_fetch(ivec2(i0.x, i1.y)).w;
    float d0 = gs_fetch(i1).w;
    float a1 = gs_fetch_cr(i0).w;
    float b1 = gs_fetch_cr(ivec2(i1.x, i0.y)).w;
    float c1 = gs_fetch_cr(ivec2(i0.x, i1.y)).w;
    float d1 = gs_fetch_cr(i1).w;
    float a2 = gs_fetch_b(i0).w;
    float b2 = gs_fetch_b(ivec2(i1.x, i0.y)).w;
    float c2 = gs_fetch_b(ivec2(i0.x, i1.y)).w;
    float d2 = gs_fetch_b(i1).w;
    return vec4(
        mix(mix(a0, b0, fr.x), mix(c0, d0, fr.x), fr.y) * cu0,
        mix(mix(a1, b1, fr.x), mix(c1, d1, fr.x), fr.y) * cu1,
        mix(mix(a2, b2, fr.x), mix(c2, d2, fr.x), fr.y) * cu2,
        0.0);
}
)GLSL";

		// SPLIT edge-tail stop (detrended second differences): along each diagonal d of sp (t * r * d, t in -1, -0.5, +0.5, +1,
		// clamped to lo..hi; v(0) = ref) the three 5-point second differences Dm, D0, Dp; the result is the largest of the six.
		// r = the blur reach of one base read (host foot_r). A linear gradient gives 0 on every term.
		// Same low as the body: P10 base (+ Cr) or the half-resolution band.
		// The shared kBandMemo low band at q (normalised half-plane coordinates): one R32F band for a luma plane (as before: the texture read
		// itself), the three component bands of a one-plane RGB frame (CF-D D3; BAND_LOW_RGB) packed as x, y, z with w = 1 like a luma read.
		// The read is an exact fp32 bilinear (texelFetch + mix, clamp-to-edge: the sampler's address mode) rather than the hardware
		// linear filter: D3D11 hardware filters with only D3D11_SUBTEXEL_FRACTIONAL_BIT_COUNT = 8 fractional weight bits (WARP
		// filters in fp32), so on hardware every low-band read carried a weight error of up to 2^-9 of the local texel step and the
		// split's binary foot/edge-stop decisions flipped against GrainModel::DebandSplit (exact Bilinear) - the lane-OFF
		// "within a code on 99 %" bound failed on the RTX 3050 Ti while passing on WARP. Same values as the P10 path's p10_base_at.
		const char* const BM_LOW_AT_GLSL = R"GLSL(
vec4 bm_low_tap(ivec2 i)
{
#ifdef BAND_LOW_RGB
    return vec4(texelFetch(band_memo_low, i, 0).x, texelFetch(band_memo_low_g, i, 0).x, texelFetch(band_memo_low_b, i, 0).x, 1.0);
#else
    return texelFetch(band_memo_low, i, 0);
#endif
}
vec4 bm_low_at(vec2 q)
{
    ivec2 bsz = textureSize(band_memo_low, 0);
    vec2 t = clamp(q * vec2(bsz) - vec2(0.5), vec2(bm_lo), vec2(bm_hi));
    ivec2 i0 = ivec2(floor(t));
    ivec2 i1 = min(i0 + ivec2(1), bm_hi);
    vec2 fr = t - vec2(i0);
    vec4 a = bm_low_tap(i0);
    vec4 b = bm_low_tap(ivec2(i1.x, i0.y));
    vec4 c0 = bm_low_tap(ivec2(i0.x, i1.y));
    vec4 d0 = bm_low_tap(i1);
    return mix(mix(a, b, fr.x), mix(c0, d0, fr.x), fr.y);
}
)GLSL";

		const char* const SPLIT_FOOT_HELPER_GLSL = R"GLSL(
vec4 split_foot_low(vec2 cp, ivec2 hi_i, float cu, float cu_cr, float cu_b)
{
#ifdef P10_GRAIN
#ifdef P10_GRAIN_RGB
    return p10_base_rgb_at(cp, hi_i, cu, cu_cr, cu_b);
#elif defined(P10_GRAIN_DUAL)
    return p10_base_dual_at(cp, hi_i, cu, cu_cr);
#else
    return p10_base_at(cp, hi_i, cu);
#endif
#else
    return bm_low_at(cp * 0.5 / vec2(textureSize(band_memo_low, 0)));
#endif
}
vec3 split_base_cov(vec2 pos, vec2 lo, vec2 hi, float astep, float cs, float cu, float cu_cr, float cu_b)
{
    vec4 cmask = vec4(1.0, (NCOMP > 1) ? 1.0 : 0.0, (NCOMP > 2) ? 1.0 : 0.0, 0.0);
    // 4x4 central-difference structure tensor over the bound low band (matching GrainModel::DebandSplit's
    // gx = 0.5 * (low(x+1,y) - low(x-1,y)) scaled by cs = code_scale * astep):
    // P10 base uses kSigmaBase = 2.5 full-res px (BandFromBase.h:76; stride 1.0 * astep = 2 * scale);
    // kBandMemo low uses kSigmaLow = 6.0 full-res px (BandFromBase.h:77; stride 1.5 * astep = 3 * scale,
    // matching GrainModel::DebandSplit's 2x2-block bilinear support over 8x8 half-res px).
    // Clamped active-rect coordinates with exact span normalization keep borders unbiased.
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
        xs[i] = clamp(pos.x + off * RX_SCALE, lo.x, hi.x);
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
            float dx = (xs[i + 1] - xs[i - 1]) / RX_SCALE;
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
        vec2 d = r * vec2(RX_SCALE, (k == 0) ? 1.0 : -1.0);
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
#if defined(SEMI_CHROMA) && defined(P10_GRAIN_DUAL)
mat2x3 split_base_cov_dual(vec2 pos, vec2 lo, vec2 hi, float astep, float cs, float cu0, float cu1)
{
    ivec2 hi_i = ivec2(floor(hi));
    float xs[6];
    float ys[6];
    for (int i = 0; i < 6; ++i) {
        float off = (float(i) - 2.5) * astep;
        xs[i] = clamp(pos.x + off * RX_SCALE, lo.x, hi.x);
        ys[i] = clamp(pos.y + off, lo.y, hi.y);
    }
    vec2 g[36];
    for (int j = 0; j < 6; ++j) {
        for (int i = 0; i < 6; ++i) {
            if ((i == 0 || i == 5) && (j == 0 || j == 5)) {
                g[j * 6 + i] = vec2(0.0);
            } else {
                g[j * 6 + i] = p10_base_dual_at(vec2(xs[i], ys[j]), hi_i, cu0, cu1).xy;
            }
        }
    }
    vec3 J0 = vec3(0.0), J1 = vec3(0.0);
    float cnt = 0.0;
    for (int j = 1; j <= 4; ++j) {
        float dy = ys[j + 1] - ys[j - 1];
        if (dy <= 0.5) continue;
        float ky = cs / dy;
        for (int i = 1; i <= 4; ++i) {
            float dx = (xs[i + 1] - xs[i - 1]) / RX_SCALE;
            if (dx <= 0.5) continue;
            vec2 gx = (cs / dx) * (g[j * 6 + (i + 1)] - g[j * 6 + (i - 1)]);
            vec2 gy = ky * (g[(j + 1) * 6 + i] - g[(j - 1) * 6 + i]);
            J0 += vec3(gx.x * gx.x, gy.x * gy.x, gx.x * gy.x);
            J1 += vec3(gx.y * gx.y, gy.y * gy.y, gx.y * gy.y);
            cnt += 1.0;
        }
    }
    float invCnt = 1.0 / max(cnt, 1.0);
    return mat2x3(J0 * invCnt, J1 * invCnt);
}
vec2 split_foot_dual(vec2 sp, vec2 ref, vec2 lo, vec2 hi, float r, float cu0, float cu1)
{
    ivec2 hi_i = ivec2(floor(hi));
    vec2 f = vec2(0.0);
    for (int k = 0; k < 2; ++k) {
        vec2 d = r * vec2(RX_SCALE, (k == 0) ? 1.0 : -1.0);
        vec2 vm1 = p10_base_dual_at(clamp(sp - d, lo, hi), hi_i, cu0, cu1).xy;
        vec2 vm5 = p10_base_dual_at(clamp(sp - 0.5 * d, lo, hi), hi_i, cu0, cu1).xy;
        vec2 vp5 = p10_base_dual_at(clamp(sp + 0.5 * d, lo, hi), hi_i, cu0, cu1).xy;
        vec2 vp1 = p10_base_dual_at(clamp(sp + d, lo, hi), hi_i, cu0, cu1).xy;
        vec2 dm = abs(vm5 - 0.5 * (vm1 + ref));
        vec2 d0 = abs(ref - 0.5 * (vm1 + vp1));
        vec2 dp = abs(vp5 - 0.5 * (ref + vp1));
        f = max(f, max(dm, max(d0, dp)));
    }
    return f;
}
#endif
)GLSL";

		using VpvGpu::Pass;
		using VpvGpu::Sampled;
		using VpvGpu::Storage;
		using VpvGpu::StorableLike;

		// along_w(k), k in -ALONG_N..ALONG_N: GrainPreserve::SplitAlongWeight (cached once; constant across frames).
		const std::string& AlongWeightsGlsl()
		{
			static const std::string cached = [] {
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
			}();
			return cached;
		}

		const std::string& ViewFullGlsl()
		{
			static const std::string cached = GrainSplit::Gpu::ViewGlsl(GrainSplit::Storage::Full, 1.0);
			return cached;
		}

		const std::string& ViewFullCrGlsl()
		{
			static const std::string cached = GrainSplit::Gpu::ViewGlslCr(GrainSplit::Storage::Full, 1.0);
			return cached;
		}

		std::string ViewGlslB(GrainSplit::Storage storage, double codeUnit)
		{
			if (storage != GrainSplit::Storage::Compact)
				return "vec4 gs_fetch_b(ivec2 p) { return texelFetch(split_b, p, 0); }\n";
			return "const float gs_cu_b = " + VpvGpu::Num(codeUnit) + ";\n"
				"vec4 gs_fetch_b(ivec2 p)\n{\n    vec2 a = texelFetch(gs_a_b, p, 0).xy;\n    vec2 b = texelFetch(gs_b_b, p, 0).xy;\n"
				"    return vec4(a.x, a.y, b.x, b.y / gs_cu_b);\n}\n";
		}

		const std::string& ViewFullBGlsl()
		{
			static const std::string cached = ViewGlslB(GrainSplit::Storage::Full, 1.0);
			return cached;
		}

		void BindViewB(const GrainSplit::Gpu::Frame& f, std::vector<pl_shader_desc>& out)
		{
			if (GrainSplit::Gpu::Compact(&f))
			{
				out.push_back(Sampled("gs_a_b", f.split));
				out.push_back(Sampled("gs_b_b", f.splitB));
			}
			else
				out.push_back(Sampled("split_b", f.split));
		}

		const char* NcompDefine(int ncomp)
		{
			static const char* const kDefs[3] = { "#define NCOMP 1\n", "#define NCOMP 2\n", "#define NCOMP 3\n" };
			return kDefs[(std::max)(1, (std::min)(3, ncomp)) - 1];
		}
	}

	double Strength(double effectiveBits, int colorDepth, double bitrateQuality, bool useQuality, bool snapLevels)
	{
		if (!std::isfinite(effectiveBits) || colorDepth <= 0 || colorDepth > 16) return 0.0;
		if (!std::isfinite(bitrateQuality)) bitrateQuality = 1.0;
		double threshold = 0.0;
		// The content's own level step: a band is one step high.
		if (snapLevels)
		{
			if (effectiveBits > 0.0 && effectiveBits < colorDepth - 0.5)
				threshold = 1.5 * std::pow(2.0, colorDepth - std::floor(effectiveBits + 0.1));
		}
		else if (effectiveBits > 0.0 && effectiveBits < colorDepth - 0.25)
			threshold = 1.5 * std::pow(2.0, colorDepth - effectiveBits);
		// Low bitrate (spec 2b): up to three 8-bit steps at quality 0, from
		// nothing at 0.8 and above.
		if (useQuality && bitrateQuality < 0.8)
		{
			const double eightBitStep = std::pow(2.0, (std::max)(0, colorDepth - 8));
			threshold = (std::max)(threshold, 3.0 * eightBitStep * (0.8 - (std::max)(0.0, bitrateQuality)) / 0.8);
		}
		return threshold;
	}

	unsigned long long Module::BandMemoHits() const { return bandMemoHits; }
	unsigned long long Module::BandMemoFallbacks() const { return bandMemoFallbacks; }
	const std::string& Module::LastBandMemoFallback() const { return lastBandMemoFallback; }
	unsigned long long Module::GrainGuardHits() const { return grainGuardHits; }
	unsigned long long Module::GrainGuardFallbacks() const { return grainGuardFallbacks; }
	const std::string& Module::LastGrainGuardFallback() const { return lastGrainGuardFallback; }
	unsigned long long Module::JndHits() const { return jndHits; }
	unsigned long long Module::JndFallbacks() const { return jndFallbacks; }
	const std::string& Module::LastJndFallback() const { return lastJndFallback; }
	const std::string& Module::LastCropProductNote() const { return lastCropNote; }
	bool Module::LastCropBandsMissing() const { return lastCropBandsMissing; }
	const std::string& Module::LastRgbLumaNote() const { return lastRgbLumaNote; }
	unsigned long long Module::EdgeMapHits() const { return edgeMapHits; }
	unsigned long long Module::EdgeMapFallbacks() const { return edgeMapFallbacks; }
	const std::string& Module::LastEdgeMapFallback() const { return lastEdgeMapFallback; }

	bool Module::HoldsTextures() const
	{
		if (weightDummy || weightDummy2)
			return true;
		for (int s = 0; s < kSlots; ++s)
			if (paramSsboPool[s].AnyAllocated())
				return true;
		for (int s = 0; s < kSlots; ++s)
			for (int p = 0; p < PL_MAX_PLANES; ++p)
				if (out[s][p] || guard[s][p])
					return true;
		for (int i = 0; i < 2; ++i)
			for (int p = 0; p < PL_MAX_PLANES; ++p)
				if (weight[i][p])
					return true;
		return false;
	}

	std::string Module::ProductFallbackReason() const
	{
		std::string joined;
		for (const std::string* reason : { &lastGrainGuardFallback, &lastBandMemoFallback, &lastJndFallback, &lastEdgeMapFallback })
		{
			if (reason->empty())
				continue;
			if (!joined.empty())
				joined += "; ";
			joined += *reason;
		}
		return joined;
	}

	std::string Module::ExtraProductFallbackReason() const
	{
		std::string joined;
		for (const std::string* reason : { &extraGrainGuardFallback, &extraBandMemoFallback, &extraJndFallback, &extraEdgeMapFallback })
		{
			if (reason->empty())
				continue;
			if (!joined.empty())
				joined += "; ";
			joined += *reason;
		}
		return joined;
	}

	void Module::ForgetGpuHandles()
	{
		for (int s = 0; s < kSlots; ++s)
			for (int p = 0; p < PL_MAX_PLANES; ++p)
			{
				out[s][p] = nullptr;
				guard[s][p] = nullptr;
			}
		for (int i = 0; i < 2; ++i)
			for (int p = 0; p < PL_MAX_PLANES; ++p)
				weight[i][p] = nullptr;
		weightDummy = nullptr;
		weightDummy2 = nullptr;
		for (int s = 0; s < kSlots; ++s)
			paramSsboPool[s].Forget();
		ownerGpu = nullptr;
		weightSequence = 0;
		prevValid = false;
		for (int p = 0; p < PL_MAX_PLANES; ++p)
		{
			weightW[0][p] = weightW[1][p] = weightH[0][p] = weightH[1][p] = 0;
			for (int c = 0; c < 4; ++c)
				weightRect[0][p][c] = weightRect[1][p][c] = 0.0f;
		}
	}

	Module::StatusScope Module::ResolveStatusScope(int slot, StatusScope scope)
	{
		if (scope != StatusScope::Auto)
			return scope;
		if (slot == 0)
			return StatusScope::Main;
		if (slot == 1)
			return StatusScope::Extra;
		return StatusScope::None;
	}

	void Module::Release(pl_gpu gpu)
	{
		lastApplyFailed = false;
		const bool sameGpu = gpu != nullptr && (ownerGpu == nullptr || ownerGpu == gpu);
		for (int s = 0; s < kSlots; ++s)
			for (int p = 0; p < PL_MAX_PLANES; ++p)
			{
				if (out[s][p] && sameGpu) pl_tex_destroy(gpu, &out[s][p]);
				out[s][p] = nullptr;
			}
		for (int i = 0; i < 2; ++i)
			for (int p = 0; p < PL_MAX_PLANES; ++p)
			{
				if (weight[i][p] && sameGpu) pl_tex_destroy(gpu, &weight[i][p]);
				weight[i][p] = nullptr;
			}
		if (weightDummy && sameGpu) pl_tex_destroy(gpu, &weightDummy);
		weightDummy = nullptr;
		if (weightDummy2 && sameGpu) pl_tex_destroy(gpu, &weightDummy2);
		weightDummy2 = nullptr;
		for (int s = 0; s < kSlots; ++s)
			for (int p = 0; p < PL_MAX_PLANES; ++p)
			{
				if (guard[s][p] && sameGpu) pl_tex_destroy(gpu, &guard[s][p]);
				guard[s][p] = nullptr;
			}
		for (int s = 0; s < kSlots; ++s)
		{
			if (sameGpu)
				paramSsboPool[s].Destroy(gpu);
			else
				paramSsboPool[s].Forget();
		}
		ownerGpu = nullptr;
		weightSequence = 0;
		prevValid = false;
		for (int p = 0; p < PL_MAX_PLANES; ++p)
		{
			weightW[0][p] = weightW[1][p] = weightH[0][p] = weightH[1][p] = 0;
			for (int c = 0; c < 4; ++c)
				weightRect[0][p][c] = weightRect[1][p][c] = 0.0f;
		}
		lastFailureError.clear();
		lastGrainGuardFallback.clear();
		lastBandMemoFallback.clear();
		lastJndFallback.clear();
		lastCropNote.clear();
		lastRgbLumaNote.clear();
		lastCropBandsMissing = false;
		lastEdgeMapFallback.clear();
		lastGrainProductsMissing.clear();
		extraGrainGuardFallback.clear();
		extraBandMemoFallback.clear();
		extraJndFallback.clear();
		extraEdgeMapFallback.clear();
	}

	bool Module::Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& params, pl_frame& result, int slot,
		StatusScope statusScope)
	{
		const bool ok = ApplyImpl(gpu, dispatch, source, params, result, slot, statusScope);
		if (ResolveStatusScope((std::max)(0, (std::min)(slot, kSlots - 1)), statusScope) == StatusScope::Main)
			lastApplyFailed = !ok;
		return ok;
	}

	bool Module::ApplyImpl(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& inP, pl_frame& result, int slot,
		StatusScope statusScope)
	{
		error.clear();
		tdRead = TdProducts::ReadToday(TdProducts::Consumer::Deband);   // absent in reset 1: nothing below changes
		if (!gpu || !dispatch || source.num_planes <= 0 || !std::isfinite(inP.thresholdCodes) || !(inP.thresholdCodes > 0.0))
		{
			error = "nothing to deband";
			return false;
		}
		if (source.num_planes > PL_MAX_PLANES) { error = lastFailureError = "invalid plane count"; ++failures; return false; }
		Params params = inP;
		if (params.colorDepth < 1 || params.colorDepth > 16) params.colorDepth = GrainSplit::DefaultParams().sourceBits;
		auto cs = [](double v, double d) { return (std::isfinite(v) && v > 0.0) ? (std::min)(64.0, v) : d; };
		params.fieldScale = cs(params.fieldScale, 1.0); params.fieldScaleX = cs(params.fieldScaleX, 0.0); params.radiusScale = cs(params.radiusScale, 1.0);
		params.holdAlpha = std::isfinite(params.holdAlpha) ? (std::max)(0.0, (std::min)(1.0, params.holdAlpha)) : 0.5;
		if (!std::isfinite(static_cast<float>(params.grainCodes))) params.grainCodes = 2.0;
		if (ownerGpu != nullptr && ownerGpu != gpu)
			ForgetGpuHandles();
		ownerGpu = gpu;
		slot = (std::max)(0, (std::min)(slot, kSlots - 1));
		{
			const Vpv::Hub::CurrentFrame cf = Vpv::Hub::ThisThreadFrame();
			if (cf.Valid() && cf.serial != 0u)
				paramSsboPool[slot].BeginRenderFrame(cf.serial);
			else
				paramSsboPool[slot].BeginFrame();
		}
		const bool mainFrame = slot == 0;
		const StatusScope resolvedScope = ResolveStatusScope(slot, statusScope);
		const pl_tex luma = source.planes[0].texture;
		if (!luma)
		{
			error = "no luma plane";
			lastFailureError = error;
			++failures;
			return false;
		}
		// Holding needs this frame's field and the previous source frame's
		// weights. A source frame presented again (a cadence repeat) is
		// recomputed against the same previous weights, never advancing.
		const bool haveField = params.field != nullptr;
		const bool repeat = mainFrame && params.sequence != 0 && params.sequence == weightSequence;
		const bool consecutive = mainFrame && weightSequence != 0 && params.sequence == weightSequence + 1;
		int readIndex = -1, writeIndex = 1 - curIndex;
		if (repeat) { writeIndex = curIndex; readIndex = prevValid ? 1 - curIndex : -1; }
		else if (consecutive) readIndex = curIndex;
		const bool hold = haveField && readIndex >= 0;
		const int next = writeIndex;
		const bool cropFinite = std::isfinite(0.0 + source.crop.x0 + source.crop.y0 + source.crop.x1 + source.crop.y1);
		auto cc = [cropFinite](float v, int m) { return cropFinite ? (std::max)(0.0f, (std::min)(float((std::max)(0, m)), v)) : 0.0f; };
		const float rawCx0 = cc((std::min)(source.crop.x0, source.crop.x1), luma->params.w), rawCx1 = cc((std::max)(source.crop.x0, source.crop.x1), luma->params.w);
		const float rawCy0 = cc((std::min)(source.crop.y0, source.crop.y1), luma->params.h), rawCy1 = cc((std::max)(source.crop.y0, source.crop.y1), luma->params.h);
		const bool hasSourceCrop = cropFinite && (rawCx1 > rawCx0) && (rawCy1 > rawCy0);

		pl_frame frame = source;
		VpvGpu::AnchorOutputFrameBitEncoding(luma, frame.repr.bits);
		bool anyHeld = false;   // a plane really read the previous weights (finding D5)
		std::string frameGuardFallback, frameBandFallback, frameJndFallback, frameEdgeMapFallback, frameGrainMissing, frameCropNote, frameRgbLumaNote;
		bool frameCropBandsMissing = false;
		for (int plane = 0; plane < source.num_planes; ++plane)
		{
			const pl_tex in = source.planes[plane].texture;
			if (!in || !in->params.sampleable)
			{
				error = "plane " + std::to_string(plane) + " is not sampleable";
				lastFailureError = error;
				++failures;
				return false;
			}
			const int w = in->params.w, h = in->params.h;
			// POD2-H4 + W23-NEON-L3: derive one code of the signal in THIS plane's normalised texture units (guard colorDepth <= 0).
			const int safeDepth = (params.colorDepth >= 1 && params.colorDepth <= 16) ? params.colorDepth : GrainSplit::DefaultParams().sourceBits;
			const double codeUnit = VpvGpu::CodeUnit(in, source.repr.bits, safeDepth);
			const float thr = static_cast<float>(params.thresholdCodes * codeUnit);
			if (!(std::isfinite(thr) && thr > 1e-6f)) { if (mainFrame) for (int p = 0; p < plane; ++p) weightW[next][p] = weightH[next][p] = 0; error = "nothing to deband"; return false; }
			// Active picture rect in this plane's pixel coordinates (empty source.crop -> full plane).
			float activeRect[4] = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
			if (hasSourceCrop && luma->params.w > 0 && luma->params.h > 0)
			{
				const int lw = luma->params.w, lh = luma->params.h;
				const int lumaX0 = (std::max)(0, (std::min)(lw - 1, static_cast<int>(std::floor(rawCx0))));
				const int lumaY0 = (std::max)(0, (std::min)(lh - 1, static_cast<int>(std::floor(rawCy0))));
				const int lumaX1 = (std::max)(lumaX0 + 1, (std::min)(lw, static_cast<int>(std::ceil(rawCx1))));
				const int lumaY1 = (std::max)(lumaY0 + 1, (std::min)(lh, static_cast<int>(std::ceil(rawCy1))));
				float ax0 = 0.0f, ax1 = static_cast<float>(w);
				float ay0 = 0.0f, ay1 = static_cast<float>(h);
				if (plane > 0 && w < lw)
				{
					int cLoX = 0, cHiX = w;
					ChromaSiting::SubsampledActiveSpan(
						static_cast<double>(lumaX0), static_cast<double>(lumaX1),
						lw, w, static_cast<double>(source.planes[plane].shift_x), cLoX, cHiX);
					ax0 = static_cast<float>(cLoX);
					ax1 = static_cast<float>(cHiX);
				}
				else
				{
					const float sx = static_cast<float>(w) / static_cast<float>(lw);
					ax0 = (std::max)(0.0f, (std::min)(static_cast<float>(w - 1), std::ceil(rawCx0 * sx - 1e-4f)));
					ax1 = (std::max)(ax0 + 1.0f, (std::min)(static_cast<float>(w), std::floor(rawCx1 * sx + 1e-4f)));
				}
				if (plane > 0 && h < lh)
				{
					int cLoY = 0, cHiY = h;
					ChromaSiting::SubsampledActiveSpan(
						static_cast<double>(lumaY0), static_cast<double>(lumaY1),
						lh, h, static_cast<double>(source.planes[plane].shift_y), cLoY, cHiY);
					ay0 = static_cast<float>(cLoY);
					ay1 = static_cast<float>(cHiY);
				}
				else
				{
					const float sy = static_cast<float>(h) / static_cast<float>(lh);
					ay0 = (std::max)(0.0f, (std::min)(static_cast<float>(h - 1), std::ceil(rawCy0 * sy - 1e-4f)));
					ay1 = (std::max)(ay0 + 1.0f, (std::min)(static_cast<float>(h), std::floor(rawCy1 * sy + 1e-4f)));
				}
				activeRect[0] = ax0;
				activeRect[1] = ay0;
				activeRect[2] = ax1;
				activeRect[3] = ay1;
			}
			const int activePxLo[2] = {
				(std::max)(0, (std::min)(w - 1, static_cast<int>(std::floor(activeRect[0])))),
				(std::max)(0, (std::min)(h - 1, static_cast<int>(std::floor(activeRect[1])))) };
			const int activePxHi[2] = {
				(std::max)(activePxLo[0], (std::min)(w - 1, static_cast<int>(std::ceil(activeRect[2])) - 1)),
				(std::max)(activePxLo[1], (std::min)(h - 1, static_cast<int>(std::ceil(activeRect[3])) - 1)) };
			const bool hasActiveCrop = hasSourceCrop
				&& (activePxLo[0] > 0 || activePxLo[1] > 0 || activePxHi[0] < w - 1 || activePxHi[1] < h - 1);
			// E3b: the active picture rect in LUMA pixels (the one rect every plane's P11 / kEdgeMap crop request shares; floor / ceil
			// of the raw crop, as the plane rect above). A rect that covers the whole luma plane is no crop (the uncropped products).
			GrainSplit::Gpu::ActiveRect lumaRect;
			if (hasActiveCrop && luma->params.w > 0 && luma->params.h > 0)
			{
				const int lw = luma->params.w, lh = luma->params.h;
				lumaRect.x0 = (std::max)(0, (std::min)(lw - 1, static_cast<int>(std::floor(rawCx0))));
				lumaRect.y0 = (std::max)(0, (std::min)(lh - 1, static_cast<int>(std::floor(rawCy0))));
				lumaRect.x1 = (std::max)(lumaRect.x0 + 1, (std::min)(lw, static_cast<int>(std::ceil(rawCx1))));
				lumaRect.y1 = (std::max)(lumaRect.y0 + 1, (std::min)(lh, static_cast<int>(std::ceil(rawCy1))));
			}
			const bool cropServe = hasActiveCrop && !GrainSplit::Gpu::IsFull(lumaRect, luma->params.w, luma->params.h);
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = StorableLike(gpu, in->params.format);
			tp.sampleable = true;
			tp.storable = true;
			tp.blit_src = tp.format && (tp.format->caps & PL_FMT_CAP_BLITTABLE) != 0;
			if (tp.format && !tp.blit_src)
				error = "plane " + std::to_string(plane) + " format lacks PL_FMT_CAP_BLITTABLE; blit_src disabled";
			if (!tp.format || !pl_tex_recreate(gpu, &out[slot][plane], &tp))
			{
				error = "no storable texture for plane " + std::to_string(plane);
				lastFailureError = error;
				++failures;
				return false;
			}
			// deband_vp_grain_guard split: grain passes by construction, so neither veto runs
			// (the vector grain veto read band pumping on a starved stream as grain: H1).
			const bool useSplit = params.grainGuard && params.grainSplit;
			const bool ycbcr = pl_color_system_is_ycbcr_like(source.repr.sys);
			const int ncomp = (std::max)(1, (std::min)(3, source.planes[plane].components));
			const bool useSemiChroma = ycbcr && plane > 0 && ncomp == 2
				&& (!useSplit || (in->params.format != nullptr && in->params.format->num_components == 2 && source.num_planes == 2));
			pl_fmt weightFmt = StorableLike(gpu, pl_find_named_fmt(gpu, useSemiChroma ? "rg32f" : "r32f"));
			if (!weightFmt && useSemiChroma)
				weightFmt = StorableLike(gpu, pl_find_named_fmt(gpu, "rgba32f"));
			pl_tex& activeWeightDummy = useSemiChroma ? weightDummy2 : weightDummy;
			pl_tex weightOut = nullptr, weightIn = nullptr;
			if (mainFrame)
			{
				pl_tex_params wp{};
				wp.w = w;
				wp.h = h;
				wp.format = weightFmt;
				wp.sampleable = true;
				wp.storable = true;
				weightW[next][plane] = weightH[next][plane] = 0;
				for (int c = 0; c < 4; ++c)
					weightRect[next][plane][c] = 0.0f;
				if (!wp.format || !pl_tex_recreate(gpu, &weight[next][plane], &wp))
				{
					error = "no weight texture";
					lastFailureError = error;
					++failures;
					return false;
				}
				weightOut = weight[next][plane];
				if (hold && weight[readIndex][plane] &&
					weight[readIndex][plane]->params.format == wp.format &&
					weightW[readIndex][plane] == w && weightH[readIndex][plane] == h)
					weightIn = weight[readIndex][plane];
			}
			else if (!activeWeightDummy)
			{
				pl_tex_params dp{};
				dp.w = 1;
				dp.h = 1;
				dp.format = weightFmt;
				dp.storable = true;
				if (!dp.format || !pl_tex_recreate(gpu, &activeWeightDummy, &dp))
				{
					error = "no dummy weight texture";
					lastFailureError = error;
					++failures;
					return false;
				}
			}
			bool useHold = weightIn != nullptr;
			const bool useGrain = haveField && params.grainError != nullptr && !useSplit;
			// The plane's pixels in field (native luma) pixels.
			const float toField[2] = {
				static_cast<float>((params.fieldScaleX > 0.0 ? params.fieldScaleX : params.fieldScale) * luma->params.w / (std::max)(1, w)),
				static_cast<float>(params.fieldScale * luma->params.h / (std::max)(1, h)) };
			const float radius = static_cast<float>((std::max)(2.0, (std::min)(64.0, 16.0 * params.radiusScale * h / (std::max)(1, luma->params.h))));
			const float alpha = static_cast<float>(params.holdAlpha);
			const float grainCodes = static_cast<float>(params.grainCodes);

			// deband_vp_grain_guard: the plane's spatial grain estimate first.
			const bool useGuard = params.grainGuard && !useSplit;
			// The split's distances: grain scale (GrainPreserve::GrainScale) of this plane's
			// lines in the picture (radiusScale = the source's lines / 1080).
			// B7 M-5 / PROD-BUG-10 + HIGH #6: unify YCbCr luma split scale with the canonical
			// analysis-lane P10 scale BlockSizeFor(h) / 16.0 across all resolutions (0.5 at
			// 480p/720p, 1.0 at 1080p, 2.0 at 4K, 4.0 at 8K), independent of LaneBound() so
			// analysis_lane=on and analysis_lane=off are bit-identical with zero duplicate P10
			// splits while preserving baseSplitScale for synthetic small planes with planeLines >= 1080.
			// CF-D D2 / D3: a re-based plane (field scale != 1) asks the grain owners at the stage after scaling.rebase (their planes are the
			// re-base stage's published ones); a one-plane RGB frame is served per component (kBandMemo) and by its luma-equivalent Y' (P11 / P12).
			const bool rebasedPlane = params.fieldScale != 1.0 || (params.fieldScaleX > 0.0 && params.fieldScaleX != 1.0);
			const void* const frameHost = Vpv::Hub::ThisThreadFrame().host;
			const bool useRebasedStage = rebasedPlane
				&& VpRebase::OwnerFills::HasPublishedRebasedPlane(params.sequence, plane, in, w, h, frameHost);
			const uint8_t planeStage = useRebasedStage ? VpRebase::OwnerFills::RebasedStage() : uint8_t(0);
			const bool rgbPlane = !ycbcr && source.repr.sys == PL_COLOR_SYSTEM_RGB && plane == 0 && source.num_planes == 1
				&& in->params.format != nullptr && in->params.format->num_components >= 3;
			const double planeLines = 1080.0 * params.radiusScale * h / (std::max)(1, luma->params.h);
			const double baseSplitScale = GrainPreserve::GrainScale(planeLines);
			// A2 / F17: ONE shared luma split-scale law (>= 1.0 at <= 1080p, 2.0 at 4K, 4.0 at 8K) across all P10 readers.
			const double laneSplitScale = GrainSplit::Gpu::LumaSplitScaleForHeight(h);
			const double splitScale = (plane == 0 && ycbcr)
				? (std::max)(baseSplitScale, laneSplitScale)
				: baseSplitScale;
			const float alongStep = static_cast<float>(GrainPreserve::kSplitAlongStep * splitScale);
			const float cohEps = static_cast<float>(GrainPreserve::kSplitTensorEps);
			const float rhoEps = static_cast<float>(1e-12 * codeUnit * codeUnit);
			const float cohLo = static_cast<float>(GrainPreserve::kSplitCoherenceLo), cohHi = static_cast<float>(GrainPreserve::kSplitCoherenceHi);
			const float rhoLo = static_cast<float>(GrainPreserve::kSplitConsistencyLo), rhoHi = static_cast<float>(GrainPreserve::kSplitConsistencyHi);
			const float alongInvNeff = static_cast<float>(GrainPreserve::SplitAlongInvNeff());
			VpSkeleton::AcquireResult memoBand, memoBandG, memoBandB, memoGrain, memoGrainCr, memoGrainB, memoP11, memoP12, memoEdgeMap;
			pl_tex bandMemoLowTex = nullptr;   // the shared kBandMemo low band (half resolution), when P10 / P10c did not serve the plane
			pl_tex bandMemoLowTexG = nullptr, bandMemoLowTexB = nullptr;   // the G and B component bands of a one-plane RGB frame (D3)
			const GrainSplit::Gpu::Frame* p10Frame = nullptr;
			const GrainSplit::Gpu::Frame* p10FrameCr = nullptr;
			const GrainSplit::Gpu::Frame* p10FrameB = nullptr;
			pl_tex p11TensorTex = nullptr;
			pl_tex p12LightTex = nullptr;
			pl_tex edgeMapTex = nullptr;
			float p11Scale[2] = { 0.0f, 0.0f };
			float p11Org[2] = { 0.0f, 0.0f };   // E3b: the crop grid origin in normalised grid units (zero = the lane grid)
			bool p11Crop = false;
			float p12Scale[2] = { 0.0f, 0.0f };
			float p12Org[2] = { 0.0f, 0.0f };   // E3b-2: the P12 crop grid origin in normalised grid units
			bool p12Crop = false;
			const float toEdge[2] = { 1.0f / static_cast<float>((std::max)(1, w)), 1.0f / static_cast<float>((std::max)(1, h)) };
			const float thrCodes10 = static_cast<float>(params.thresholdCodes * std::ldexp(1.0, 10 - safeDepth));
			const float qStepUnit = static_cast<float>(std::ldexp(1.0, (std::max)(0, safeDepth - 8)) * codeUnit);
			float p10Cu = static_cast<float>(codeUnit);
			float p10CuCr = static_cast<float>(codeUnit);
			float p10CuB = static_cast<float>(codeUnit);
			const int nativeH = (std::max)(1, static_cast<int>(std::lround(params.fieldScale * luma->params.h)));
			const int nativeW = (std::max)(1, static_cast<int>(std::lround((params.fieldScaleX > 0.0 ? params.fieldScaleX : params.fieldScale)
				* luma->params.w)));
			const int regionBlock = RegionEvidence::BlockSizeFor(nativeH);
			std::string p11Why, cropNoteP11, cropNoteP12;   // M3: the success lines of the crop products this plane read
			std::string p12Why;   // why no P12 light level reached the shader (set where a read is declined; read after the acquisitions)

			// CF-D A: when no lane slot answers the default key (analysis_lane off, the default), ask the owner's SIZED full-plane key
			// (P11VariantFor(w, h), no rect): the same P11 / P12 kernels as the crop variants with the whole-plane rect, computed once
			// per (frame, key). The product's tensor is read like the lane's (plane position x p11_scale; no crop origin).
			VpSkeleton::ProductId p11Prod = VpSkeleton::kSkeletonProductEnd;
			for (uint8_t pid = 0; pid < VpSkeleton::kSkeletonProductEnd; ++pid)
			{
				if (static_cast<VpSkeleton::ProductId>(pid) == VpSkeleton::kP11RegionBlockStats)
				{
					p11Prod = static_cast<VpSkeleton::ProductId>(pid);
					break;
				}
			}
			auto tryFullPlaneP11 = [&](int askW, int askH, int askBlock, double scaleX, double scaleY) -> bool {
				GrainSplit::Gpu::ActiveRect askRect;
				askRect.x1 = askW;
				askRect.y1 = askH;
				memoP11 = params.memo->Acquire(VpSkeleton::kP11RegionBlockStats, params.sequence, VpSkeleton::AcquireForm::Gpu,
					Vpv::Regions::P11VariantFor(askW, askH));
				const Vpv::Regions::P11CropProduct* cp = Vpv::Regions::P11CropOf(memoP11);
				pl_tex s1 = cp != nullptr ? cp->terms[Vpv::Regions::kP11CropTensorTerm] : nullptr;
				if (cp == nullptr)
				{
					const std::string detail = p11Prod < VpSkeleton::kSkeletonProductEnd ? params.memo->LastFallbackCause(p11Prod) : std::string();
					p11Why = std::string("P11 unavailable (") + VpSkeleton::Token(memoP11.cause) + (detail.empty() ? ")" : ": " + detail + ")");
				}
				else if (!Vpv::Regions::P11CropMatches(*cp, askRect) || cp->block != askBlock)
					p11Why = "P11 full-plane product is stamped for another rect or block size (not read)";
				else if (s1 == nullptr || !s1->params.sampleable || s1->params.w != cp->gw || s1->params.h != cp->gh
					|| s1->params.format == nullptr || s1->params.format->num_components < 3)
					p11Why = "P11 full-plane re_s1 texture missing/unusable";
				else
				{
					p11TensorTex = s1;
					p11Scale[0] = static_cast<float>(scaleX / (static_cast<double>(askBlock) * cp->gw));
					p11Scale[1] = static_cast<float>(scaleY / (static_cast<double>(askBlock) * cp->gh));
					p11Why.clear();
					return true;
				}
				memoP11 = VpSkeleton::AcquireResult();
				return false;
			};
			auto askFullPlaneP11 = [&]() -> bool {
				if (tryFullPlaneP11(nativeW, nativeH, regionBlock, static_cast<double>(toField[0]), static_cast<double>(toField[1])))
					return true;
				// Native stage-0 plane carrying a non-unit fieldScale (e.g. kSlotCrossfade with no published rebased plane):
				// fall back to the stage-0 luma plane's own dimensions and 1:1 field scale, preserving primaryWhy if both fail.
				if (rebasedPlane && !useRebasedStage && (luma->params.w != nativeW || luma->params.h != nativeH))
				{
					const std::string primaryWhy = p11Why;
					const int stage0W = luma->params.w;
					const int stage0H = luma->params.h;
					const int stage0Block = RegionEvidence::BlockSizeFor(stage0H);
					const double stage0ScaleX = static_cast<double>(stage0W) / static_cast<double>((std::max)(1, w));
					const double stage0ScaleY = static_cast<double>(stage0H) / static_cast<double>((std::max)(1, h));
					if (tryFullPlaneP11(stage0W, stage0H, stage0Block, stage0ScaleX, stage0ScaleY))
						return true;
					if (!primaryWhy.empty() && p11Why != primaryWhy)
						p11Why = p11Why.empty() ? primaryWhy : (primaryWhy + "; stage-0 fallback: " + p11Why);
				}
				return false;
			};
			const auto canAcquireP12Variant = [&](const VpSkeleton::VariantKey& vk) -> bool {
				if (!params.memo->HasOwnerFill(VpSkeleton::kP12LightLevel, VpSkeleton::AcquireForm::Gpu, vk))
					return false;
				Vpv::Skeleton::IExternalDemand* const dem = Vpv::Skeleton::Demand();
				const void* const mh = params.memo->Host();
				return dem == nullptr || mh == nullptr || dem->LightLevelKernelOf(mh) != nullptr;
			};
			auto tryFullPlaneP12 = [&](int askW, int askH, int askBlock, double scaleX, double scaleY) -> bool {
				GrainSplit::Gpu::ActiveRect askRect;
				askRect.x1 = askW;
				askRect.y1 = askH;
				const VpSkeleton::VariantKey askVar = Vpv::Regions::P12VariantFor(askW, askH);
				const bool askLive = canAcquireP12Variant(askVar);
				memoP12 = askLive
					? params.memo->Acquire(VpSkeleton::kP12LightLevel, params.sequence, VpSkeleton::AcquireForm::Gpu, askVar)
					: params.memo->TryReadPublishedGpu(VpSkeleton::kP12LightLevel, params.sequence, askVar);
				const Vpv::Regions::P12CropProduct* lp = Vpv::Regions::P12CropOf(memoP12);
				pl_tex s12 = lp != nullptr ? lp->light : nullptr;
				if (lp == nullptr)
				{
					const VpSkeleton::AcquireCause effCause = (!askLive && memoP12.cause == VpSkeleton::AcquireCause::None)
						? VpSkeleton::AcquireCause::NoOwnerFill : memoP12.cause;
					const std::string detail = askLive ? params.memo->LastFallbackCause(VpSkeleton::kP12LightLevel) : std::string();
					p12Why = std::string("P12 unavailable (") + VpSkeleton::Token(effCause) + (detail.empty() ? ")" : ": " + detail + ")");
				}
				else if (!Vpv::Regions::P12CropMatches(*lp, askRect) || lp->block != askBlock)
					p12Why = "P12 full-plane product is stamped for another rect or block size (not read)";
				else if (s12 == nullptr || !s12->params.sampleable || s12->params.w != lp->gw || s12->params.h != lp->gh
					|| s12->params.format == nullptr || s12->params.format->num_components < 4)
					p12Why = "P12 full-plane light-level texture missing/unusable";
				else
				{
					p12LightTex = s12;
					p12Scale[0] = static_cast<float>(scaleX / (static_cast<double>(askBlock) * lp->gw));
					p12Scale[1] = static_cast<float>(scaleY / (static_cast<double>(askBlock) * lp->gh));
					p12Why.clear();
					return true;
				}
				memoP12 = VpSkeleton::AcquireResult();
				return false;
			};
			auto askFullPlaneP12 = [&]() -> bool {
				if (tryFullPlaneP12(nativeW, nativeH, regionBlock, static_cast<double>(toField[0]), static_cast<double>(toField[1])))
					return true;
				if (rebasedPlane && !useRebasedStage && (luma->params.w != nativeW || luma->params.h != nativeH))
				{
					const std::string primaryWhy = p12Why;
					const int stage0W = luma->params.w;
					const int stage0H = luma->params.h;
					const int stage0Block = RegionEvidence::BlockSizeFor(stage0H);
					const double stage0ScaleX = static_cast<double>(stage0W) / static_cast<double>((std::max)(1, w));
					const double stage0ScaleY = static_cast<double>(stage0H) / static_cast<double>((std::max)(1, h));
					if (tryFullPlaneP12(stage0W, stage0H, stage0Block, stage0ScaleX, stage0ScaleY))
						return true;
					if (!primaryWhy.empty() && p12Why != primaryWhy)
						p12Why = p12Why.empty() ? primaryWhy : (primaryWhy + "; stage-0 fallback: " + p12Why);
				}
				return false;
			};

			// Acquire shared P11 (re_s1: structure tensor + lap_e), P12 (light-level visibility V/conf), and kEdgeMap
			// (3x3 Sobel |G| in 10-bit codes) when memo/sequence are active and uncropped.
			if (params.memo != nullptr && params.sequence != 0u && (ycbcr || rgbPlane))
			{
				if (cropServe)
				{
					// E3b: the CROP variants of the active picture rect: nothing outside the rect enters a measure, so the bars never bleed
					// (S5-H1). A decline keeps the shader's neutral read with its reason (never a silent read of the uncropped product).
					// CF-D A: P11 / P12 are asked at the NATIVE luma size (the grid the lane and the P13 source ring are on) with the rect
					// converted to native pixels, and sampled through the same toField mapping the uncropped lane read uses; a re-based
					// plane (field scale != 1) needs no separate case. The kEdgeMap request below stays on the luma plane's own pixels.
					const int lw = luma->params.w, lh = luma->params.h;
					GrainSplit::Gpu::ActiveRect fullRect;
					fullRect.x1 = nativeW;
					fullRect.y1 = nativeH;
					GrainSplit::Gpu::ActiveRect nativeRect;
					nativeRect.x0 = (std::max)(0, (std::min)(nativeW - 1, static_cast<int>(std::floor(lumaRect.x0 * (double(nativeW) / lw)))));
					nativeRect.y0 = (std::max)(0, (std::min)(nativeH - 1, static_cast<int>(std::floor(lumaRect.y0 * (double(nativeH) / lh)))));
					nativeRect.x1 = (std::max)(nativeRect.x0 + 1, (std::min)(nativeW, static_cast<int>(std::ceil(lumaRect.x1 * (double(nativeW) / lw)))));
					nativeRect.y1 = (std::max)(nativeRect.y0 + 1, (std::min)(nativeH, static_cast<int>(std::ceil(lumaRect.y1 * (double(nativeH) / lh)))));
					if (GrainSplit::Gpu::IsFull(nativeRect, nativeW, nativeH))
						nativeRect = fullRect;
					auto tryCropP11 = [&](int askW, int askH, const GrainSplit::Gpu::ActiveRect& askRect, int askBlock,
						double scaleX, double scaleY) -> bool {
						memoP11 = params.memo->Acquire(VpSkeleton::kP11RegionBlockStats, params.sequence, VpSkeleton::AcquireForm::Gpu,
							Vpv::Regions::P11VariantFor(askW, askH, askRect));
						const Vpv::Regions::P11CropProduct* cp = Vpv::Regions::P11CropOf(memoP11);
						pl_tex s1 = cp != nullptr ? cp->terms[Vpv::Regions::kP11CropTensorTerm] : nullptr;
						if (cp == nullptr)
						{
							const std::string detail = p11Prod < VpSkeleton::kSkeletonProductEnd ? params.memo->LastFallbackCause(p11Prod) : std::string();
							p11Why = std::string("P11 crop variant unavailable (") + VpSkeleton::Token(memoP11.cause)
								+ (detail.empty() ? ")" : ": " + detail + ")");
						}
						else if (!Vpv::Regions::P11CropMatches(*cp, askRect) || cp->block != askBlock)
							p11Why = "P11 crop product is stamped for another rect or block size (not read)";
						else if (s1 == nullptr || !s1->params.sampleable || s1->params.w != cp->gw || s1->params.h != cp->gh
							|| s1->params.format == nullptr || s1->params.format->num_components < 3)
							p11Why = "P11 crop re_s1 texture missing/unusable";
						else
						{
							p11TensorTex = s1;
							p11Crop = true;
							const double spanX = static_cast<double>(askBlock) * static_cast<double>(cp->gw);
							const double spanY = static_cast<double>(askBlock) * static_cast<double>(cp->gh);
							p11Scale[0] = static_cast<float>(scaleX / spanX);
							p11Scale[1] = static_cast<float>(scaleY / spanY);
							p11Org[0] = static_cast<float>(static_cast<double>(askRect.x0) / spanX);
							p11Org[1] = static_cast<float>(static_cast<double>(askRect.y0) / spanY);
							cropNoteP11 = "P11 crop rect (" + std::to_string(askRect.x0) + "," + std::to_string(askRect.y0) + ")-("
								+ std::to_string(askRect.x1) + "," + std::to_string(askRect.y1) + ") block " + std::to_string(askBlock)
								+ ": " + cp->note;
							p11Why.clear();
							if (!cp->bands)
								frameCropBandsMissing = true;
							return true;
						}
						memoP11 = VpSkeleton::AcquireResult();
						return false;
					};
					if (params.grainGuard &&
						!tryCropP11(nativeW, nativeH, nativeRect, regionBlock, static_cast<double>(toField[0]), static_cast<double>(toField[1]))
						&& rebasedPlane && !useRebasedStage && (lw != nativeW || lh != nativeH))
					{
						const std::string primaryWhy = p11Why;
						const int stage0Block = RegionEvidence::BlockSizeFor(lh);
						const double stage0ScaleX = static_cast<double>(lw) / static_cast<double>((std::max)(1, w));
						const double stage0ScaleY = static_cast<double>(lh) / static_cast<double>((std::max)(1, h));
						if (!tryCropP11(lw, lh, lumaRect, stage0Block, stage0ScaleX, stage0ScaleY)
							&& !primaryWhy.empty() && p11Why != primaryWhy)
							p11Why = p11Why.empty() ? primaryWhy : (primaryWhy + "; stage-0 fallback: " + p11Why);
					}
					// E3b-2: the P12 crop owner (computed from the P11 crop product of the same rect, its own per-rect one-pole). A decline
					// says why (never the uncropped product).
					auto tryCropP12 = [&](int askW, int askH, const GrainSplit::Gpu::ActiveRect& askRect, int askBlock,
						double scaleX, double scaleY) -> bool {
						const VpSkeleton::VariantKey askCropVar = Vpv::Regions::P12VariantFor(askW, askH, askRect);
						const bool askCropLive = canAcquireP12Variant(askCropVar);
						memoP12 = askCropLive
							? params.memo->Acquire(VpSkeleton::kP12LightLevel, params.sequence, VpSkeleton::AcquireForm::Gpu, askCropVar)
							: params.memo->TryReadPublishedGpu(VpSkeleton::kP12LightLevel, params.sequence, askCropVar);
						const Vpv::Regions::P12CropProduct* lp = Vpv::Regions::P12CropOf(memoP12);
						pl_tex s12c = lp != nullptr ? lp->light : nullptr;
						if (lp == nullptr)
						{
							const VpSkeleton::AcquireCause effCause = (!askCropLive && memoP12.cause == VpSkeleton::AcquireCause::None)
								? VpSkeleton::AcquireCause::NoOwnerFill : memoP12.cause;
							const std::string detail = askCropLive ? params.memo->LastFallbackCause(VpSkeleton::kP12LightLevel) : std::string();
							p12Why = std::string("P12 crop variant unavailable (") + VpSkeleton::Token(effCause)
								+ (detail.empty() ? ")" : ": " + detail + ")");
						}
						else if (!Vpv::Regions::P12CropMatches(*lp, askRect) || lp->block != askBlock)
							p12Why = "P12 crop product is stamped for another rect or block size (not read)";
						else if (s12c == nullptr || !s12c->params.sampleable || s12c->params.w != lp->gw || s12c->params.h != lp->gh
							|| s12c->params.format == nullptr || s12c->params.format->num_components < 4)
							p12Why = "P12 crop light-level texture missing/unusable";
						else
						{
							p12LightTex = s12c;
							p12Crop = true;
							const double spanX = static_cast<double>(askBlock) * static_cast<double>(lp->gw);
							const double spanY = static_cast<double>(askBlock) * static_cast<double>(lp->gh);
							p12Scale[0] = static_cast<float>(scaleX / spanX);
							p12Scale[1] = static_cast<float>(scaleY / spanY);
							p12Org[0] = static_cast<float>(static_cast<double>(askRect.x0) / spanX);
							p12Org[1] = static_cast<float>(static_cast<double>(askRect.y0) / spanY);
							cropNoteP12 = lp->note;
							p12Why.clear();
							++jndHits;
							return true;
						}
						memoP12 = VpSkeleton::AcquireResult();
						return false;
					};
					if (!tryCropP12(nativeW, nativeH, nativeRect, regionBlock, static_cast<double>(toField[0]), static_cast<double>(toField[1]))
						&& rebasedPlane && !useRebasedStage && (lw != nativeW || lh != nativeH))
					{
						const std::string primaryWhy = p12Why;
						const int stage0Block = RegionEvidence::BlockSizeFor(lh);
						const double stage0ScaleX = static_cast<double>(lw) / static_cast<double>((std::max)(1, w));
						const double stage0ScaleY = static_cast<double>(lh) / static_cast<double>((std::max)(1, h));
						if (!tryCropP12(lw, lh, lumaRect, stage0Block, stage0ScaleX, stage0ScaleY)
							&& !primaryWhy.empty() && p12Why != primaryWhy)
							p12Why = p12Why.empty() ? primaryWhy : (primaryWhy + "; stage-0 fallback: " + p12Why);
					}
					if (!p12Crop)
					{
						++jndFallbacks;
						if (frameJndFallback.empty())
							frameJndFallback = p12Why + "; private JND path";
					}
					if (frameCropNote.empty() && (!cropNoteP11.empty() || !cropNoteP12.empty()))
						frameCropNote = cropNoteP11 + (cropNoteP11.empty() || cropNoteP12.empty() ? "" : "; ")
							+ (cropNoteP12.empty() ? "" : "P12 crop: ") + cropNoteP12;
					if (!ycbcr || plane == 0)
					{
						bool edgeMapSizeMismatch = false;
						auto tryCropEdgeMap = [&](int askW, int askH, const GrainSplit::Gpu::ActiveRect& askRect) -> pl_tex {
							memoEdgeMap = params.memo->Acquire(VpSkeleton::kEdgeMap, params.sequence, VpSkeleton::AcquireForm::Gpu,
								Vpv::Regions::EdgeMapVariantFor(askW, askH, askRect));
							pl_tex cand = (memoEdgeMap.Ok() && memoEdgeMap.gpu.Valid())
								? static_cast<pl_tex>(memoEdgeMap.gpu.resource != nullptr ? memoEdgeMap.gpu.resource : memoEdgeMap.gpu.view) : nullptr;
							if (cand != nullptr)
							{
								if (cand->params.sampleable && cand->params.format != nullptr && cand->params.w == askW && cand->params.h == askH)
									return cand;
								edgeMapSizeMismatch = true;
							}
							return nullptr;
						};
						pl_tex emc = tryCropEdgeMap(nativeW, nativeH, nativeRect);
						if (emc == nullptr && rebasedPlane && !useRebasedStage && (lw != nativeW || lh != nativeH))
							emc = tryCropEdgeMap(lw, lh, lumaRect);
						if (emc != nullptr)
						{
							edgeMapTex = emc;
							++edgeMapHits;
						}
						else
						{
							++edgeMapFallbacks;
							if (frameEdgeMapFallback.empty())
							{
								const std::string detail = params.memo->LastFallbackCause(VpSkeleton::kEdgeMap);
								frameEdgeMapFallback = edgeMapSizeMismatch ? std::string("kEdgeMap crop texture is not the luma plane size (not read)")
									: std::string("kEdgeMap crop variant unavailable (") + VpSkeleton::Token(memoEdgeMap.cause)
										+ (detail.empty() ? ")" : ": " + detail + ")");
							}
							memoEdgeMap = VpSkeleton::AcquireResult();
						}
					}
				}
				else
				{
					if (params.grainGuard)
					{
					memoP11 = params.memo->Acquire(VpSkeleton::kP11RegionBlockStats, params.sequence, VpSkeleton::AcquireForm::Gpu);
					if (memoP11.Ok() && memoP11.gpu.Valid())
					{
						pl_tex s1 = nullptr;
						if (memoP11.gpu.textureSet != nullptr && memoP11.gpu.index >= 0)
						{
							const auto* set11 = static_cast<const VpLaneProducts::GpuProductTextures*>(memoP11.gpu.textureSet);
							s1 = memoP11.gpu.ringSlot
								? set11->Ring(static_cast<size_t>(memoP11.gpu.index), 1)
								: set11->Live(static_cast<size_t>(memoP11.gpu.index), 1);
						}
						else if (memoP11.gpu.view != nullptr)
							s1 = static_cast<pl_tex>(memoP11.gpu.view);
						else if (memoP11.gpu.resource != nullptr)
							s1 = static_cast<pl_tex>(memoP11.gpu.resource);

						if (s1 != nullptr && s1->params.sampleable && s1->params.w > 0 && s1->params.h > 0
							&& s1->params.format != nullptr && s1->params.format->num_components >= 3)
						{
							p11TensorTex = s1;
							const double spanX = static_cast<double>(regionBlock) * static_cast<double>(s1->params.w);
							const double spanY = static_cast<double>(regionBlock) * static_cast<double>(s1->params.h);
							p11Scale[0] = static_cast<float>(static_cast<double>(toField[0]) / spanX);
							p11Scale[1] = static_cast<float>(static_cast<double>(toField[1]) / spanY);
						}
						else
						{
							p11Why = "P11 re_s1 texture missing/unusable";
							memoP11 = VpSkeleton::AcquireResult();
						}
					}
					else
					{
						p11Why = std::string("P11 unavailable (") + VpSkeleton::Token(memoP11.cause) + ")";
						memoP11 = VpSkeleton::AcquireResult();
					}
					if (p11TensorTex == nullptr)
						askFullPlaneP11();
					}

					const bool canAskDefaultP12 = params.memo->HasOwnerFill(VpSkeleton::kP12LightLevel, VpSkeleton::AcquireForm::Gpu)
						|| params.memo->HasLaneSource();
					memoP12 = canAskDefaultP12
						? params.memo->Acquire(VpSkeleton::kP12LightLevel, params.sequence, VpSkeleton::AcquireForm::Gpu)
						: params.memo->TryReadPublishedGpu(VpSkeleton::kP12LightLevel, params.sequence);
					if (memoP12.Ok() && memoP12.gpu.Valid())
					{
						pl_tex s12 = nullptr;
						if (memoP12.gpu.textureSet != nullptr && memoP12.gpu.index >= 0)
						{
							const auto* set12 = static_cast<const VpLaneProducts::GpuProductTextures*>(memoP12.gpu.textureSet);
							s12 = memoP12.gpu.ringSlot
								? set12->Ring(static_cast<size_t>(memoP12.gpu.index), 0)
								: set12->Live(static_cast<size_t>(memoP12.gpu.index), 0);
						}
						else if (memoP12.gpu.view != nullptr)
							s12 = static_cast<pl_tex>(memoP12.gpu.view);
						else if (memoP12.gpu.resource != nullptr)
							s12 = static_cast<pl_tex>(memoP12.gpu.resource);

						if (s12 != nullptr && s12->params.sampleable && s12->params.w > 0 && s12->params.h > 0
							&& s12->params.format != nullptr && s12->params.format->num_components >= 4)
						{
							p12LightTex = s12;
							const double spanX = static_cast<double>(regionBlock) * static_cast<double>(s12->params.w);
							const double spanY = static_cast<double>(regionBlock) * static_cast<double>(s12->params.h);
							p12Scale[0] = static_cast<float>(static_cast<double>(toField[0]) / spanX);
							p12Scale[1] = static_cast<float>(static_cast<double>(toField[1]) / spanY);
							++jndHits;
						}
						else
						{
							p12Why = "P12 light-level texture missing/unusable";
							memoP12 = VpSkeleton::AcquireResult();
						}
					}
					else
					{
						const VpSkeleton::AcquireCause effP12Cause = (!canAskDefaultP12 && memoP12.cause == VpSkeleton::AcquireCause::None)
							? VpSkeleton::AcquireCause::NoOwnerFill : memoP12.cause;
						p12Why = std::string("P12 unavailable (") + VpSkeleton::Token(effP12Cause) + ")";
						memoP12 = VpSkeleton::AcquireResult();
					}
					if (p12LightTex == nullptr && askFullPlaneP12())
						++jndHits;
					else if (p12LightTex == nullptr)
					{
						++jndFallbacks;
						if (frameJndFallback.empty())
							frameJndFallback = p12Why;
					}

					if (!ycbcr || plane == 0)
					{
						memoEdgeMap = params.memo->Acquire(VpSkeleton::kEdgeMap, params.sequence, VpSkeleton::AcquireForm::Gpu);
						if (memoEdgeMap.Ok() && memoEdgeMap.gpu.Valid())
						{
							pl_tex em = nullptr;
							if (memoEdgeMap.gpu.resource != nullptr)
								em = static_cast<pl_tex>(memoEdgeMap.gpu.resource);
							else if (memoEdgeMap.gpu.view != nullptr)
								em = static_cast<pl_tex>(memoEdgeMap.gpu.view);

							if (em != nullptr && em->params.sampleable && em->params.format != nullptr && em->params.w > 0 && em->params.h > 0)
							{
								edgeMapTex = em;
								++edgeMapHits;
							}
							else
							{
								++edgeMapFallbacks;
								if (frameEdgeMapFallback.empty())
									frameEdgeMapFallback = "kEdgeMap texture missing/unusable";
								memoEdgeMap = VpSkeleton::AcquireResult();
							}
						}
						else
						{
							++edgeMapFallbacks;
							if (frameEdgeMapFallback.empty())
								frameEdgeMapFallback = std::string("kEdgeMap unavailable (") + VpSkeleton::Token(memoEdgeMap.cause) + ")";
							memoEdgeMap = VpSkeleton::AcquireResult();
						}
					}
				}
			}
			else
			{
				const char* reason = !ycbcr ? "plane is neither YCbCr nor a one-plane RGB frame (P11/P12/kEdgeMap serve those)"
					: (params.memo == nullptr ? "no skeleton memo bound" : "frame sequence 0 (unkeyed)");
				++jndFallbacks;
				if (frameJndFallback.empty())
					frameJndFallback = reason;
				if (!ycbcr || plane == 0)
				{
					++edgeMapFallbacks;
					if (frameEdgeMapFallback.empty())
						frameEdgeMapFallback = reason;
				}
			}

			// CF-D D3: say which luma weights the RGB frame's shared P11 / P12 were measured with (untagged primaries included): the owner's note.
			if (rgbPlane && frameRgbLumaNote.empty())
			{
				const Vpv::Regions::P11CropProduct* rgbP11 = (memoP11.source == VpSkeleton::AcquireSource::Memo ? Vpv::Regions::P11CropOf(memoP11) : nullptr);
				const Vpv::Regions::P12CropProduct* rgbP12 = (memoP12.source == VpSkeleton::AcquireSource::Memo ? Vpv::Regions::P12CropOf(memoP12) : nullptr);
				const std::string* noteSrc = rgbP11 != nullptr ? &rgbP11->note : (rgbP12 != nullptr ? &rgbP12->note : nullptr);
				const size_t at = noteSrc != nullptr ? noteSrc->find("luma-equivalent") : std::string::npos;
				if (at != std::string::npos)
					frameRgbLumaNote = noteSrc->substr(at);
			}
			if (useSplit)
			{
				const int inComps = in->params.format->num_components;
				const bool semiPlanarCbCr = (plane == 1 && inComps == 2 && ncomp == 2 && source.num_planes == 2);
				std::string guardFbReason;

				// 15b A3 + HIGH-NEW-02: acquire shared P10 (luma) / P10c (planar Cb/Cr or semi-planar P010/P210 CbCr) grain split.
				// E3a: on a cropped plane the reader asks for the CROP variant of this plane's active rect (the owner clamps the
				// split to exactly that rect and stamps it on the Frame; CheckFit below demands the same rect), so the bars never
				// bleed into the grain measure and the lane's uncropped P10 can never be taken for it (VariantKey aliasing).
				GrainSplit::Gpu::ActiveRect planeRect;
				if (hasActiveCrop)
				{
					planeRect.x0 = activePxLo[0];
					planeRect.y0 = activePxLo[1];
					planeRect.x1 = activePxHi[0] + 1;
					planeRect.y1 = activePxHi[1] + 1;
				}
				if (params.memo != nullptr && params.sequence != 0u && (ycbcr || rgbPlane))
				{
					const double planeCu = VpvGpu::CodeUnit(in, source.repr.bits, safeDepth);
					const int expectedB = GrainSplit::Gpu::BlockFor(splitScale);
					// P3-OPPORTUNITY-1b: allow depth-scaled reuse of uncropped Q6 LaneSlot P10 on 8/12-bit limited-range UNORM luma.
					const bool unorm1 = (plane == 0 && in->params.format != nullptr
						&& in->params.format->type == PL_FMT_UNORM && in->params.format->num_components == 1);
					const int compDepth = unorm1 ? in->params.format->component_depth[0] : 0;
					const int sampleDepth = (source.repr.bits.sample_depth > 0)
						? source.repr.bits.sample_depth
						: compDepth;
					const int bitShift = source.repr.bits.bit_shift;
					const bool q6DepthLayoutOk = unorm1 && source.repr.levels != PL_COLOR_LEVELS_FULL && (
						(safeDepth == 12 && compDepth == 16 && sampleDepth == 16 && bitShift == 4) ||
						(safeDepth == 8 && ((compDepth == 16 && sampleDepth == 16 && bitShift == 8) ||
							(compDepth == 8 && sampleDepth == 8 && bitShift == 0))));
					constexpr double kLaneQ6CodeUnit = 64.0 / 65535.0;

					auto tryAcquireP10 = [&](VpSkeleton::ProductId grainProd, const VpSkeleton::VariantKey& gKey, double candScale, int candB, int comp,
						const char* prodName, VpSkeleton::AcquireResult& slotRes, const GrainSplit::Gpu::Frame*& outFrame, float& outCu) -> bool {
						slotRes = params.memo->Acquire(grainProd, params.sequence, VpSkeleton::AcquireForm::Gpu, gKey);
						if (slotRes.Ok() && slotRes.gpu.resource != nullptr)
						{
							const GrainSplit::Gpu::Frame* candidate = GrainSplit::Gpu::FrameOf(slotRes);
							const GrainSplit::Gpu::FitResult fit = GrainSplit::Gpu::CheckFit(
								candidate, w, h, candB, candScale, planeCu, comp, params.sequence, planeRect);
							const bool floatPlaneCompact = (candidate != nullptr
								&& candidate->storage == GrainSplit::Storage::Compact
								&& in->params.format != nullptr && in->params.format->type == PL_FMT_FLOAT);
							if (fit == GrainSplit::Gpu::FitResult::Fits && !floatPlaneCompact)
							{
								outFrame = candidate;
								outCu = static_cast<float>(candidate->codeUnit);
								return true;
							}
							if (grainProd == VpSkeleton::kP10GrainSplit && slotRes.source == VpSkeleton::AcquireSource::LaneSlot
								&& q6DepthLayoutOk && !floatPlaneCompact && !hasActiveCrop
								&& GrainSplit::Gpu::CheckFit(candidate, w, h, candB, candScale, kLaneQ6CodeUnit, comp, params.sequence)
									== GrainSplit::Gpu::FitResult::Fits)
							{
								outFrame = candidate;
								outCu = static_cast<float>(planeCu * GrainSplit::DepthScale(safeDepth));
								return true;
							}
							if (floatPlaneCompact)
								guardFbReason = std::string(prodName) + " Compact storage cannot represent float BTB/WTW";
							else if (fit == GrainSplit::Gpu::FitResult::Stale)
								guardFbReason = std::string(prodName) + " stale (version/sequence mismatch)";
							else if (fit == GrainSplit::Gpu::FitResult::WrongSize)
								guardFbReason = std::string(prodName) + " geometry/codeUnit/component mismatch";
							else
								guardFbReason = std::string(prodName) + " frame textures missing";
							slotRes = VpSkeleton::AcquireResult();
							return false;
						}
						const std::string detail = params.memo->LastFallbackCause(grainProd);
						guardFbReason = std::string(prodName)
							+ " unavailable (" + VpSkeleton::Token(slotRes.cause)
							+ (detail.empty() ? ")" : ": " + detail + ")");
						slotRes = VpSkeleton::AcquireResult();
						return false;
					};

					// A1 / S7: ONE unified range-stamping rule shared across P10g and every P10/P10c reader.
					const uint8_t sourceRangeStamp = GrainSplit::Gpu::RangeStampOf(source.repr.levels);

					if (ycbcr && inComps == 1 && plane <= 2)
					{
						int logicalChromaPlane = plane;
						if (plane > 0)
						{
							const int cm0 = source.planes[plane].component_mapping[0];
							if (cm0 == PL_CHANNEL_CB)
								logicalChromaPlane = 1;
							else if (cm0 == PL_CHANNEL_CR)
								logicalChromaPlane = 2;
							else
								logicalChromaPlane = -1;
						}
						if (logicalChromaPlane < 0)
						{
							guardFbReason = "planar chroma component_mapping is neither PL_CHANNEL_CB nor PL_CHANNEL_CR";
						}
						else
						{
							const VpSkeleton::ProductId grainProd = (plane == 0) ? VpSkeleton::kP10GrainSplit : VpSkeleton::kP10cGrainSplitChroma;
							uint8_t frameSplitLaw = VpSkeleton::kSplitLawSingle;
							if (plane == 0)
							{
								// F34 Review Point 2: ONE shared FrameSplitFormOf helper decides/reads the latched split law per frame.
								const VpSkeleton::FrameSplitForm latchedForm =
									GrainSplit::Gpu::FrameSplitFormOf(*params.memo, params.sequence);
								frameSplitLaw = latchedForm.splitLaw;
								// F34 Review Point 3 (HIGH #4): enforce cross-frame pair symmetry on temporal hold (weightSequence <-> sequence).
								if (useHold && weightSequence != 0u && weightSequence != params.sequence)
								{
									bool prevLatched = false;
									const VpSkeleton::FrameSplitForm prevForm = params.memo->FrameSplitFormOf(weightSequence, &prevLatched);
									if (prevLatched)
									{
										const char* pairFallback = "";
										const uint8_t symLaw = VpSkeleton::ResolveSymmetricPairSplitLaw(frameSplitLaw, prevForm.splitLaw, &pairFallback);
										if (pairFallback != nullptr && pairFallback[0] != '\0')
										{
											params.memo->NoteMixedPairFallback();
											// Never blend Single and Multi weights across a transition frame.
											useHold = false;
										}
										else
										{
											frameSplitLaw = symLaw;
										}
									}
								}
							}
							// Chroma stays kSplitLawSingle by design; luma uses the frame's latched splitLaw.
							const VpSkeleton::VariantKey gKey = (plane == 0)
								? GrainSplit::Gpu::VariantFor(w, h, splitScale, params.colorDepth, planeRect, planeStage,
									sourceRangeStamp, VpSkeleton::kPlaneFormDefault, frameSplitLaw)
								: GrainSplit::Gpu::ChromaVariantFor(logicalChromaPlane, w, h, splitScale, params.colorDepth, planeRect, planeStage,
									sourceRangeStamp, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
							tryAcquireP10(grainProd, gKey, splitScale, expectedB, 0, plane == 0 ? "kP10GrainSplit" : "kP10cGrainSplitChroma", memoGrain, p10Frame, p10Cu);
						}
					}
					else if (ycbcr && semiPlanarCbCr)
					{
						// Resolve physical texture component indices for logical Cb and Cr (0/1 on NV12/P010/P210; 1/0 on NV21).
						const int cm0 = source.planes[plane].component_mapping[0];
						const int cm1 = source.planes[plane].component_mapping[1];
						const int cbComp = (cm0 == PL_CHANNEL_CB) ? 0 : ((cm1 == PL_CHANNEL_CB) ? 1 : -1);
						const int crComp = (cm0 == PL_CHANNEL_CR) ? 0 : ((cm1 == PL_CHANNEL_CR) ? 1 : -1);
						if (cbComp < 0 || crComp < 0 || cbComp == crComp)
						{
							guardFbReason = "semi-planar chroma component_mapping is missing distinct Cb/Cr channels";
						}
						else
						{
							const bool swappedVu = (cbComp == 1 && crComp == 0);
							// P3-OPPORTUNITY-1c: try the packed semi-planar vec2 CbCr variant first (7 passes instead of 14);
							// chroma stays kSplitLawSingle by design; fall back cleanly to separate Cb/Cr acquires if declined.
							bool pairOk = false;
							{
								const VpSkeleton::VariantKey pairKey = GrainSplit::Gpu::ChromaPairVariantFor(
									w, h, splitScale, params.colorDepth, planeRect, planeStage,
									sourceRangeStamp, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
								VpSkeleton::AcquireResult pairRes = params.memo->Acquire(
									VpSkeleton::kP10cGrainSplitChroma, params.sequence, VpSkeleton::AcquireForm::Gpu, pairKey);
								if (pairRes.Ok() && pairRes.gpu.resource != nullptr)
								{
									const GrainSplit::Gpu::ChromaPairFrame* pair = GrainSplit::Gpu::ChromaPairFrameOf(pairRes);
									const bool fitCb = pair != nullptr
										&& GrainSplit::Gpu::Fits(&pair->cb, w, h, expectedB, splitScale, planeCu, cbComp, params.sequence, planeRect);
									const bool fitCr = pair != nullptr
										&& GrainSplit::Gpu::Fits(&pair->cr, w, h, expectedB, splitScale, planeCu, crComp, params.sequence, planeRect);
									const bool floatPlaneCompact = (pair != nullptr
										&& (pair->cb.storage == GrainSplit::Storage::Compact || pair->cr.storage == GrainSplit::Storage::Compact)
										&& in->params.format != nullptr && in->params.format->type == PL_FMT_FLOAT);
									if (fitCb && fitCr && !floatPlaneCompact)
									{
										memoGrain = std::move(pairRes);
										const GrainSplit::Gpu::Frame* const comp0Frame = swappedVu ? &pair->cr : &pair->cb;
										const GrainSplit::Gpu::Frame* const comp1Frame = swappedVu ? &pair->cb : &pair->cr;
										p10Frame = comp0Frame;
										p10FrameCr = comp1Frame;
										p10Cu = static_cast<float>(comp0Frame->codeUnit);
										p10CuCr = static_cast<float>(comp1Frame->codeUnit);
										pairOk = true;
									}
								}
							}
							if (!pairOk)
							{
								// Fallback: map texture component 0 -> p10Frame (gs_fetch) and texture component 1 -> p10FrameCr (gs_fetch_cr).
								const int comp0LogicalPlane = swappedVu ? 2 : 1;
								const int comp1LogicalPlane = swappedVu ? 1 : 2;
								const VpSkeleton::VariantKey c0Key = GrainSplit::Gpu::ChromaVariantFor(
									comp0LogicalPlane, w, h, splitScale, params.colorDepth, planeRect, planeStage,
									sourceRangeStamp, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
								const VpSkeleton::VariantKey c1Key = GrainSplit::Gpu::ChromaVariantFor(
									comp1LogicalPlane, w, h, splitScale, params.colorDepth, planeRect, planeStage,
									sourceRangeStamp, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
								const bool c0Ok = tryAcquireP10(VpSkeleton::kP10cGrainSplitChroma, c0Key, splitScale, expectedB, 0,
									swappedVu ? "kP10cGrainSplitChroma(Cr)" : "kP10cGrainSplitChroma(Cb)", memoGrain, p10Frame, p10Cu);
								const bool c1Ok = c0Ok && tryAcquireP10(VpSkeleton::kP10cGrainSplitChroma, c1Key, splitScale, expectedB, 1,
									swappedVu ? "kP10cGrainSplitChroma(Cb)" : "kP10cGrainSplitChroma(Cr)", memoGrainCr, p10FrameCr, p10CuCr);
								if (!c1Ok)
								{
									p10Frame = nullptr;
									p10FrameCr = nullptr;
									memoGrain = VpSkeleton::AcquireResult();
									memoGrainCr = VpSkeleton::AcquireResult();
								}
							}
						}
					}
					else if (rgbPlane)
					{
						// CF-D D3: try per-component kP10GrainSplit (plane 1..3 = R, G, B mapped to texture components 0..2);
						// fall back cleanly to the three per-component kBandMemo low bands when P10 is unavailable.
						VpSkeleton::AcquireResult* const grainSlots[3] = { &memoGrain, &memoGrainCr, &memoGrainB };
						const GrainSplit::Gpu::Frame** const frameSlots[3] = { &p10Frame, &p10FrameCr, &p10FrameB };
						float* const cuSlots[3] = { &p10Cu, &p10CuCr, &p10CuB };
						static const char* const kRgbNames[3] = { "kP10GrainSplit(RGB0)", "kP10GrainSplit(RGB1)", "kP10GrainSplit(RGB2)" };
						bool allRgbP10 = true;
						for (int tc = 0; tc < 3 && allRgbP10; ++tc)
						{
							const int logical = source.planes[0].component_mapping[tc];
							if (logical < 0 || logical > 2)
							{
								guardFbReason = "RGB plane component_mapping is missing R/G/B channel";
								allRgbP10 = false;
								break;
							}
							VpSkeleton::VariantKey gKey = GrainSplit::Gpu::VariantFor(
								w, h, splitScale, params.colorDepth, planeRect, planeStage,
								sourceRangeStamp, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
							gKey.plane = static_cast<uint8_t>(logical + 1);
							if (!tryAcquireP10(VpSkeleton::kP10GrainSplit, gKey, splitScale, expectedB, tc,
								kRgbNames[tc], *grainSlots[tc], *frameSlots[tc], *cuSlots[tc]))
								allRgbP10 = false;
						}
						if (!allRgbP10)
						{
							p10Frame = p10FrameCr = p10FrameB = nullptr;
							memoGrain = memoGrainCr = memoGrainB = VpSkeleton::AcquireResult();
						}
					}
					else
					{
						guardFbReason = "multi-component/unsupported plane index (P10/P10c serves Y, planar Cb/Cr, and semi-planar CbCr)";
					}

					if (!p11Why.empty())
						guardFbReason = guardFbReason.empty() ? p11Why : (guardFbReason + "; " + p11Why);
				}
				else
				{
					if (!ycbcr && !rgbPlane)
						guardFbReason = "plane is neither YCbCr nor a one-plane RGB frame (P10 / P10c serve those)";
					else if (params.memo == nullptr)
						guardFbReason = "no skeleton memo bound";
					else
						guardFbReason = "frame sequence 0 (unkeyed)";
				}

				if (!rgbPlane)
				{
					if (p10Frame != nullptr && p11TensorTex != nullptr)
					{
						++grainGuardHits;
					}
					else
					{
						++grainGuardFallbacks;
						if (frameGuardFallback.empty())
							frameGuardFallback = guardFbReason.empty() ? "shared P10/P11 grain guard unavailable" : guardFbReason;
					}
				}

				// When P10/P10c is unavailable, the shared kBandMemo low band serves the luma plane (asked only when the shared P11 tensor
				// is there too: with no tensor the plane is not debanded, so no band is computed for it).
				std::string bandFbReason;
				if (p10Frame == nullptr)
				{
					const int hw = (in->params.w + 1) / 2, hh = (in->params.h + 1) / 2;
					// CF-D D2 / D3: the key's stage is the plane's (after scaling.rebase for a re-based plane); a one-plane RGB frame asks one band per
					// component (plane 0..2 = R, G, B) and the shader reads the three (BAND_LOW_RGB). Any band missing = no low band for the plane.
					if (plane == 0 && ((inComps == 1 && ycbcr) || rgbPlane) && params.memo != nullptr && params.sequence != 0u
						&& p11TensorTex != nullptr)
					{
						VpSkeleton::AcquireResult* const holders[3] = { &memoBand, &memoBandG, &memoBandB };
						pl_tex* const texs[3] = { &bandMemoLowTex, &bandMemoLowTexG, &bandMemoLowTexB };
						const int bandCount = rgbPlane ? 3 : 1;
						bool allBands = true;
						for (int chan = 0; chan < bandCount && allBands; ++chan)
						{
							int logical = 0;
							if (rgbPlane)
							{
								logical = source.planes[0].component_mapping[chan];
								if (logical < 0 || logical > 2)
								{
									++bandMemoFallbacks;
									bandFbReason = "RGB plane component_mapping is missing R/G/B channel";
									allBands = false;
									break;
								}
							}
							VpUnit::BandMemo::BandKey key;
							key.resolution = VpUnit::BandMemo::Stage::Half;
							key.pipelineStage = planeStage;
							key.plane = static_cast<uint8_t>(rgbPlane ? logical : 0);
							key.width = static_cast<uint32_t>(hw);
							key.height = static_cast<uint32_t>(hh);
							key.sigmaPx = VpUnit::BandFromBase::kSigmaLow * splitScale;
							key.law = VpUnit::BandMemo::Law::Low;
							key.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
							// E3b: on a cropped plane the CROP key of this plane's active rect in HALF-plane pixels (floor / ceil: a half sample
							// that straddles the crop edge is inside the rect; the product is 0 outside it and every tap clamps to it).
							GrainSplit::Gpu::ActiveRect halfRect;
							if (hasActiveCrop)
							{
								halfRect.x0 = planeRect.x0 / 2;
								halfRect.y0 = planeRect.y0 / 2;
								halfRect.x1 = (std::min)(hw, (planeRect.x1 + 1) / 2);
								halfRect.y1 = (std::min)(hh, (planeRect.y1 + 1) / 2);
							}
							VpSkeleton::AcquireResult& holder = *holders[chan];
							holder = params.memo->Acquire(VpSkeleton::kBandMemo, params.sequence, VpSkeleton::AcquireForm::Gpu,
								hasActiveCrop ? Vpv::GrainBand::BandMemoVariantFor(key, halfRect) : VpUnit::BandMemo::ToVariant(key));
							if (holder.Ok() && holder.gpu.Valid() && holder.gpu.resource != nullptr)
							{
								pl_tex t = static_cast<pl_tex>(holder.gpu.resource);
								if (t->params.w == hw && t->params.h == hh && t->params.sampleable
									&& t->params.format != nullptr && (t->params.format->caps & PL_FMT_CAP_LINEAR))
								{
									*texs[chan] = t;
									++bandMemoHits;
								}
								else
								{
									++bandMemoFallbacks;
									bandFbReason = "kBandMemo texture layout/linear-cap mismatch";
									allBands = false;
								}
							}
							else
							{
								++bandMemoFallbacks;
								const std::string detail = params.memo->LastFallbackCause(VpSkeleton::kBandMemo);
								bandFbReason = std::string("kBandMemo unavailable (") + VpSkeleton::Token(holder.cause)
									+ (detail.empty() ? ")" : ": " + detail + ")");
								allBands = false;
							}
						}
						if (!allBands)
						{
							bandMemoLowTex = bandMemoLowTexG = bandMemoLowTexB = nullptr;
							memoBand = memoBandG = memoBandB = VpSkeleton::AcquireResult();
						}
					}
					else
					{
						++bandMemoFallbacks;
						if (plane != 0 || (inComps != 1 && !rgbPlane) || (!ycbcr && !rgbPlane))
							bandFbReason = "chroma/multi-component plane (band_memo serves the luma plane and the components of a one-plane RGB frame)";
						else if (params.memo == nullptr)
							bandFbReason = "no skeleton memo bound";
						else if (params.sequence == 0u)
							bandFbReason = "frame sequence 0 (unkeyed)";
						else
							bandFbReason = "kBandMemo not asked: the shared P11 tensor is unavailable";
					}
					if (frameBandFallback.empty())
						frameBandFallback = bandFbReason;
				}

				// CF-D D3: a one-plane RGB frame is served when shared P11 plus either per-component P10 or the three
				// per-component kBandMemo bands succeeded; record a grain-guard fallback only when RGB actually fails.
				if (rgbPlane)
				{
					if ((p10Frame != nullptr || bandMemoLowTex != nullptr) && p11TensorTex != nullptr)
					{
						++grainGuardHits;
					}
					else
					{
						++grainGuardFallbacks;
						if (frameGuardFallback.empty())
							frameGuardFallback = guardFbReason.empty() ? "shared P10/P11 grain guard unavailable" : guardFbReason;
					}
				}

				// CF-D A (owner decision 11-29: no private grain split, no private tensor): a plane without the shared grain products
				// ((P10 | P10c | kBandMemo) AND P11) is returned bit-exact unchanged, never debanded without the grain split, and the plane
				// says so (deband.grain_products_missing, with the P10 / P11 / kBandMemo reasons). The hold weights of this plane are void.
				if ((p10Frame == nullptr && bandMemoLowTex == nullptr) || p11TensorTex == nullptr)
				{
					std::string why = "plane " + std::to_string(plane) + ": "
						+ (guardFbReason.empty() ? std::string("shared P10/P11 grain guard unavailable") : guardFbReason);
					if (!bandFbReason.empty())
						why += "; " + bandFbReason;
					if (frameGrainMissing.empty())
						frameGrainMissing = why;
					if (mainFrame)
					{
						weightW[next][plane] = weightH[next][plane] = 0;
					}
					continue;
				}
			}
			anyHeld = anyHeld || useHold;
			const float lapMin = static_cast<float>(GrainPreserve::GuardLaplacianCodes(params.thresholdCodes, safeDepth) * codeUnit);
			const float extMin = static_cast<float>(GrainPreserve::GuardExtremumCodes(params.thresholdCodes, safeDepth) * codeUnit);
			const float vetoLo = static_cast<float>(GrainPreserve::kVetoLo);
			const float vetoHi = static_cast<float>(GrainPreserve::kVetoHi);
			if (useGuard)
			{
				pl_tex_params gp{};
				gp.w = (w + 15) / 16;
				gp.h = (h + 15) / 16;
				gp.format = StorableLike(gpu, pl_find_named_fmt(gpu, "r32f"));
				gp.sampleable = true;
				gp.storable = true;
				gp.blit_src = gp.format && (gp.format->caps & PL_FMT_CAP_BLITTABLE) != 0;   // read back by the guard parity test where blittable
				if (!gp.format || !pl_tex_recreate(gpu, &guard[slot][plane], &gp))
				{
					error = "no grain guard texture";
					lastFailureError = error;
					++failures;
					return false;
				}
				const pl_shader_desc gd[2] = { Sampled("bz_src", in, false), Storage("bz_out", guard[slot][plane]) };
				// The owner kernel: one 16 x 16 workgroup per 16 px cell, the plane's components (bz_ncomp),
				// taps in the plane's normalised units (scale 1), thresholds in the same units. When cropped,
				// BusyShareCropHeaderGlsl clamps taps to bz_rect and normalises each cell by its active pixels.
				const int busyBlock = 16;
				const float busyScale = 1.0f;
				const int bzRect[4] = { activePxLo[0], activePxLo[1], activePxHi[0] + 1, activePxHi[1] + 1 };
				pl_shader_var gv[6] = { { pl_var_int("bz_block"), &busyBlock, true }, { pl_var_int("bz_ncomp"), &ncomp, true },
					{ pl_var_float("bz_scale"), &busyScale, true }, { pl_var_float("bz_lap"), &lapMin, true }, { pl_var_float("bz_ext"), &extMin, true }, {} };
				int gnv = 5;
				if (hasActiveCrop) gv[gnv++] = { pl_var_ivec4("bz_rect"), bzRect, true };
				static const std::string guardHeader = RegionEvidence::BusyShareHeaderGlsl();
				static const std::string guardCropHeader = RegionEvidence::BusyShareCropHeaderGlsl();
				static const std::string guardBody = RegionEvidence::BusyShareBodyGlsl();
				const VpvGpu::PassStatus guardStatus = VpvGpu::PassDetailed(dispatch,
					"VideoProcessor deband: grain guard (regions busy share)",
					(hasActiveCrop ? guardCropHeader : guardHeader).c_str(), guardBody.c_str(), gd, 2, gv, gnv, gp.w, gp.h, sizeof(float) * 256 * 2);
				if (guardStatus != VpvGpu::PassStatus::Ok)
				{
					error = guardStatus == VpvGpu::PassStatus::DispatchFailed
						? "the grain guard pass failed" : "the grain guard shader was refused";
					lastFailureError = error;
					++failures;
					return false;
				}
			}

			const bool useP10 = useSplit && p10Frame != nullptr;
			const bool useP10Rgb = useP10 && p10FrameCr != nullptr && p10FrameB != nullptr;
			const bool useP10Dual = useP10 && p10FrameCr != nullptr && !useP10Rgb;
			const bool useP10Multi = useP10 && !useP10Dual && !useP10Rgb && p10Frame->HasMultiFrameSplit();
			// Blur reach of one base read in full px: 2r + 1 (odd edge) + 1 (low bilinear) + 1 (base bilinear).
			const int footHalf = useP10 ? GrainSplit::V3HalfRadius(GrainSplit::DefaultParams().sigmaBase * splitScale)
				: GrainPreserve::LowRadius(VpUnit::BandFromBase::kSigmaLow * splitScale);
			const float footR = static_cast<float>(2 * footHalf + 3);
			// In non-SPLIT mode, P11's re_s1.w is ONLY used for Laplacian texture/grain damping;
			// skip binding P11 when grainGuard is explicitly off so grain_guard: off cannot silently
			// damp threshold on film grain. kEdgeMap is luma 3x3 Sobel |G_Y| so keep it on luma/RGB
			// only (chroma has exact chroma-domain BBAND edge-stopping).
			const bool useP11 = params.grainGuard && p11TensorTex != nullptr;
			const bool useP12 = p12LightTex != nullptr;
			const bool useEdgeMap = !useSplit && edgeMapTex != nullptr && (!ycbcr || plane == 0);
			const float codeScale = static_cast<float>(1.0 / codeUnit);
			descScratch.clear();
			descScratch.push_back(Sampled("src", in, true));
			descScratch.push_back(Storage("dst", out[slot][plane]));
			descScratch.push_back(Storage("w_out", weightOut ? weightOut : activeWeightDummy));
			if (useHold || useGrain) descScratch.push_back(Sampled("field", params.field, false));
			if (useHold) descScratch.push_back(Sampled("prev_w", weightIn, true));
			if (useGrain) descScratch.push_back(Sampled("grain", params.grainError, false));
			if (useGuard) descScratch.push_back(Sampled("grain_spatial", guard[slot][plane], true));
			if (useP11)
				descScratch.push_back(Sampled("p11_tensor", p11TensorTex, (p11TensorTex->params.format->caps & PL_FMT_CAP_LINEAR) != 0));
			if (useP12)
				descScratch.push_back(Sampled("p12_light", p12LightTex, (p12LightTex->params.format->caps & PL_FMT_CAP_LINEAR) != 0));
			if (useEdgeMap)
				descScratch.push_back(Sampled("edge_map", edgeMapTex, (edgeMapTex->params.format->caps & PL_FMT_CAP_LINEAR) != 0));
			if (useSplit)
			{
				if (useP10)
				{
					// F34 M4: unified pixel accessor (reads multiCleanD/multiGrainD when latched Multi, single otherwise).
					if (!useP10Dual && !useP10Rgb)
						GrainSplit::Gpu::BindViewPixels(*p10Frame, descScratch);
					else
						GrainSplit::Gpu::BindView(*p10Frame, descScratch);
					if (useP10Dual || useP10Rgb)
						GrainSplit::Gpu::BindViewCr(*p10FrameCr, descScratch);
					if (useP10Rgb)
						BindViewB(*p10FrameB, descScratch);
				}
				else
				{
					descScratch.push_back(Sampled("band_memo_low", bandMemoLowTex, true));
					if (rgbPlane)
					{
						descScratch.push_back(Sampled("band_memo_low_g", bandMemoLowTexG, true));
						descScratch.push_back(Sampled("band_memo_low_b", bandMemoLowTexB, true));
					}
				}
			}
			const int writeW = weightOut ? 1 : 0;
			const int tdRepaired = tdRead.usable ? 1 : 0;
			pl_shader_var v[39];
			int nv = 0;
			v[nv++] = { pl_var_float("thr"), &thr, true };
			v[nv++] = { pl_var_float("radius"), &radius, true };
			v[nv++] = { pl_var_int("write_w"), &writeW, true };
			v[nv++] = { pl_var_int("td_repaired"), &tdRepaired, true };
			v[nv++] = { pl_var_vec4("active_rect"), activeRect, true };
			if (useHold || useGrain) v[nv++] = { pl_var_vec2("to_field"), toField, true };
			if (useHold)
			{
				v[nv++] = { pl_var_float("hold_alpha"), &alpha, true };
				v[nv++] = { pl_var_vec4("prev_active_rect"), weightRect[readIndex][plane], true };
			}
			if (useGrain) v[nv++] = { pl_var_float("grain_codes"), &grainCodes, true };
			if (useGuard)
			{
				v[nv++] = { pl_var_float("veto_lo"), &vetoLo, true };
				v[nv++] = { pl_var_float("veto_hi"), &vetoHi, true };
			}
			if (useP11)
				v[nv++] = { pl_var_vec2("p11_scale"), p11Scale, true };
			if (useP11 && p11Crop)
				v[nv++] = { pl_var_vec2("p11_org"), p11Org, true };
			// F16: mid-grey (18% diffuse reflectance) reference visibility V_mid on the active transfer & range curve.
			float p12VRef = 1.0f;
			if (useP12)
			{
				LightLevel::Settings llSettings;
				LightLevel::Context llCtx;
				llCtx.fullRange = (source.repr.levels == PL_COLOR_LEVELS_FULL);
				if (source.color.transfer == PL_COLOR_TRC_PQ || source.color.transfer == PL_COLOR_TRC_HLG)
				{
					llCtx.kind = LightLevel::Context::HdrPassthrough;
				}
				else
				{
					llCtx.kind = LightLevel::Context::Sdr;
					llSettings.transfer = (source.color.transfer == PL_COLOR_TRC_SRGB)
						? LightLevel::Transfer::Srgb
						: LightLevel::Transfer::Bt1886;
				}
				const LightLevel::detail::Evaluator llEv(llSettings, llCtx);
				const double refWhiteNits = (llCtx.kind == LightLevel::Context::HdrPassthrough)
					? 203.0
					: llSettings.displayWhiteNits;
				const double midNits = 0.18 * refWhiteNits;
				const double sigMid = (llCtx.kind == LightLevel::Context::HdrPassthrough)
					? LightLevel::pq::Oetf(midNits)
					: llEv.display.Inverse(midNits);
				const double codeMid = llCtx.fullRange ? (sigMid * 1023.0) : (64.0 + 876.0 * sigMid);
				const double lo = (std::max)(0.0, codeMid - 0.5);
				const double hi = (std::min)(1023.0, codeMid + 0.5);
				const double span = (std::max)(1e-6, hi - lo);
				const double lMid = llEv.L(codeMid);
				const double dL = std::fabs(llEv.L(hi) - llEv.L(lo)) / span;
				const double lowestStep = LightLevel::pq::Eotf(1.0 / (LightLevel::kLutSize - 1));
				const double denom = llSettings.weber * (std::max)(lMid + llSettings.ambientNits, lowestStep);
				const double vMid = (denom > 0.0) ? (dL / denom) : 1.0;
				if (std::isfinite(vMid) && vMid > 1e-4)
					p12VRef = static_cast<float>(vMid);
				v[nv++] = { pl_var_vec2("p12_scale"), p12Scale, true };
				v[nv++] = { pl_var_float("p12_v_ref"), &p12VRef, true };
			}
			if (useP12 && p12Crop)
				v[nv++] = { pl_var_vec2("p12_org"), p12Org, true };
			if (useEdgeMap)
				v[nv++] = { pl_var_vec2("to_edge"), toEdge, true };
			if ((useP11 && !useSplit) || useEdgeMap)
				v[nv++] = { pl_var_float("thr_codes10"), &thrCodes10, true };
			if (useP12 || (useP11 && !useSplit))
				v[nv++] = { pl_var_float("q_step_unit"), &qStepUnit, true };
			if (useSplit)
			{
				if (useP10)
				{
					v[nv++] = { pl_var_float("p10_cu"), &p10Cu, true };
					if (useP10Dual || useP10Rgb)
						v[nv++] = { pl_var_float("p10_cu_cr"), &p10CuCr, true };
					if (useP10Rgb)
						v[nv++] = { pl_var_float("p10_cu_b"), &p10CuB, true };
				}
				v[nv++] = { pl_var_float("along_step"), &alongStep, true };
				v[nv++] = { pl_var_float("code_scale"), &codeScale, true };
				v[nv++] = { pl_var_float("coh_eps"), &cohEps, true };
				v[nv++] = { pl_var_float("rho_eps"), &rhoEps, true };
				v[nv++] = { pl_var_float("coh_lo"), &cohLo, true };
				v[nv++] = { pl_var_float("coh_hi"), &cohHi, true };
				v[nv++] = { pl_var_float("rho_lo"), &rhoLo, true };
				v[nv++] = { pl_var_float("rho_hi"), &rhoHi, true };
				v[nv++] = { pl_var_float("along_inv_neff"), &alongInvNeff, true };
				v[nv++] = { pl_var_float("foot_r"), &footR, true };
			}
			const int hw = (w + 1) / 2, hh = (h + 1) / 2;
			int bmLo[2] = { hasActiveCrop ? activePxLo[0] / 2 : 0, hasActiveCrop ? activePxLo[1] / 2 : 0 };
			int bmHi[2] = { (std::max)(bmLo[0], (hasActiveCrop ? (std::min)(hw, (activePxHi[0] + 2) / 2) : hw) - 1),
				(std::max)(bmLo[1], (hasActiveCrop ? (std::min)(hh, (activePxHi[1] + 2) / 2) : hh) - 1) };
			if (useSplit && !useP10) { v[nv++] = { pl_var_ivec2("bm_lo"), bmLo, true }; v[nv++] = { pl_var_ivec2("bm_hi"), bmHi, true }; }
			const float rxScale = static_cast<float>((double(w) * (std::max)(1, luma->params.h)) / (double((std::max)(1, luma->params.w)) * (std::max)(1, h)));
			const bool anisoX = std::fabs(rxScale - 1.0f) > 1e-5f;
			if (anisoX) v[nv++] = { pl_var_float("rx_scale"), &rxScale, true };
			headerScratch.clear();
			headerScratch += NcompDefine(ncomp);
			headerScratch += anisoX ? "#define RX_SCALE rx_scale\n" : "#define RX_SCALE 1.0\n";
			headerScratch += MAX_COMP_HELPER_GLSL;
			if (useHold) headerScratch += "#define HOLD 1\n";
			if (useGrain) headerScratch += "#define GRAIN 1\n";
			if (useGuard) headerScratch += "#define SPATIAL_GUARD 1\n";
			if (useP11) headerScratch += "#define P11_TENSOR 1\n";
			if (useP11 && p11Crop) headerScratch += "#define P11_CROP 1\n";
			if (useP12) headerScratch += "#define P12_JND 1\n";
			if (useP12 && p12Crop) headerScratch += "#define P12_CROP 1\n";
			if (useEdgeMap) headerScratch += "#define EDGE_MAP 1\n";
			if (useSemiChroma && (!useSplit || useP10Dual)) headerScratch += "#define SEMI_CHROMA 1\n";
			if (useSplit)
			{
				headerScratch += "#define SPLIT 1\n";
				{
					// A-L1: the band-slope bound's sigma^2 / 2 from the bound low band's own sigma (BandFromBase), never a GLSL literal:
					// the P10 base is G(kSigmaBase) (2.5 -> 3.125), the kBandMemo low band G(kSigmaLow) (6 -> 18). %.9e round-trips the
					// float exactly (3.125 -> 3.125000000e+00, 18 -> 1.800000000e+01), so the folded constant equals the former literals.
					const double sigma = useP10 ? VpUnit::BandFromBase::kSigmaBase : VpUnit::BandFromBase::kSigmaLow;
					char def[96];
					snprintf(def, sizeof(def), "#define SPLIT_BAND_HALF_SIGMA_SQ %.9e\n", 0.5 * sigma * sigma);
					headerScratch += def;
				}
				headerScratch += AlongWeightsGlsl();
				if (useP10)
				{
					headerScratch += "#define P10_GRAIN 1\n";
					if (!useP10Dual && !useP10Rgb)
						headerScratch += GrainSplit::Gpu::ViewGlslPixels(*p10Frame);
					else if (p10Frame->storage == GrainSplit::Storage::Full)
						headerScratch += ViewFullGlsl();
					else
						headerScratch += GrainSplit::Gpu::ViewGlsl(p10Frame->storage, p10Frame->codeUnit);
					if (useP10Dual || useP10Rgb)
					{
						headerScratch += useP10Rgb ? "#define P10_GRAIN_RGB 1\n" : "#define P10_GRAIN_DUAL 1\n";
						if (p10FrameCr->storage == GrainSplit::Storage::Full)
							headerScratch += ViewFullCrGlsl();
						else
							headerScratch += GrainSplit::Gpu::ViewGlslCr(p10FrameCr->storage, p10FrameCr->codeUnit);
						if (useP10Rgb)
						{
							if (p10FrameB->storage == GrainSplit::Storage::Full)
								headerScratch += ViewFullBGlsl();
							else
								headerScratch += ViewGlslB(p10FrameB->storage, p10FrameB->codeUnit);
							headerScratch += P10_BASE_RGB_HELPER_GLSL;
						}
						else
							headerScratch += P10_BASE_DUAL_HELPER_GLSL;
					}
					else
					{
						headerScratch += P10_BASE_HELPER_GLSL;
						if (useP10Multi)
						{
							headerScratch += "#define P10_MULTI_SPLIT 1\n";
							headerScratch += P10_MULTI_CLEAN_HELPER_GLSL;
						}
					}
				}
				if (!useP10)
				{
					if (rgbPlane)
						headerScratch += "#define BAND_LOW_RGB 1\n";
					headerScratch += BM_LOW_AT_GLSL;
				}
				headerScratch += SPLIT_FOOT_HELPER_GLSL;
			}
			const char* debandDesc = useHold ?
				(useSplit ? "VideoProcessor deband, grain split (held along the vectors)" : "VideoProcessor deband (held along the vectors)") :
				(useSplit ? "VideoProcessor deband, grain split" : "VideoProcessor deband");
			const VpvGpu::PassStatus debandStatus = VpvGpu::PassDetailedWithParamSsboOverflow(gpu, dispatch, paramSsboPool[slot],
				debandDesc, headerScratch.c_str(), BodyGlsl().c_str(),
				descScratch.data(), static_cast<int>(descScratch.size()), v, nv, (w + 15) / 16, (h + 15) / 16);
			if (debandStatus != VpvGpu::PassStatus::Ok)
			{
				error = debandStatus == VpvGpu::PassStatus::DispatchFailed
					? "the deband pass failed" : "the deband shader was refused";
				lastFailureError = error;
				++failures;
				return false;
			}
			frame.planes[plane].texture = out[slot][plane];
			if (mainFrame)
			{
				weightW[next][plane] = w;
				weightH[next][plane] = h;
				for (int c = 0; c < 4; ++c)
					weightRect[next][plane][c] = activeRect[c];
			}
		}
		// W23-NX-S5-L2 / D-L2 / D5 #11: commit per-Apply fallback status strictly to its own scope so
		// Path::Extra (slot 1) never aliases or clobbers main-path status latches, while phasePicture
		// (Path::Main on slot 1) updates main-path status without touching slot-0 hold weights.
		if (resolvedScope == StatusScope::Main)
		{
			lastGrainGuardFallback = frameGuardFallback;
			lastBandMemoFallback = frameBandFallback;
			lastJndFallback = frameJndFallback;
			lastEdgeMapFallback = frameEdgeMapFallback;
			lastCropNote = frameCropNote;
			lastRgbLumaNote = frameRgbLumaNote;
			lastCropBandsMissing = frameCropBandsMissing;
			lastGrainProductsMissing = frameGrainMissing;   // released by the next main frame every plane of which was served
		}
		else if (resolvedScope == StatusScope::Extra)
		{
			extraGrainGuardFallback = frameGuardFallback;
			extraBandMemoFallback = frameBandFallback;
			extraJndFallback = frameJndFallback;
			extraEdgeMapFallback = frameEdgeMapFallback;
		}
		if (mainFrame)
		{
			if (!repeat)
			{
				prevValid = consecutive;
				curIndex = next;
				weightSequence = params.sequence;
			}
			if (anyHeld)
				++held;
		}
		result = frame;
		return true;
	}
}
