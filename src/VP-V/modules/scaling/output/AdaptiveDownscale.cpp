#include <pch.h>
#include "AdaptiveDownscale.h"
#include <GeneralRateLog.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/filters.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/sampling.h>

#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/OnePole.h>
#include <VP-V/core/Ramp.h>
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
#include <VP-V/modules/scaling/shared/ScalerPass.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/drive/led_measure/NativeReadback.h>

#include <algorithm>
#include <vector>
#include <cmath>
#include <cstdio>

namespace AdaptiveDownscale
{
	namespace
	{
		// Edges and per-workgroup sums for the grain term, from the edge map (CB slice 18 S3: P1 kEdgeMap, the stage variant;
		// design-EDGEMAP-DOMAIN-AXIS rev 2): em (RG32F, the WHOLE base picture) R = Sobel |G| and G = the measure luma in 8-bit
		// codes of the encoded picture, both in the measure domain of the picture's colour facts. X5's crop is applied HERE, where
		// the map is read (origin + q over region), not where it is made: the whole-picture map's taps are clamped to the whole
		// texture exactly as the former private Sobel's were, so every value read inside the crop equals the former one, and the
		// neighbours' luma (b, d, f, h) are the map's G at the clamped neighbour. The residual guard's noise limit, which is in
		// the source's own codes, uses the source transfer (GuardTransfer).
		const char* const MEASURE_HEADER = R"GLSL(
shared vec4 ad_sum[256];
shared float ad_tile[18][18];
)GLSL";

		// S9 (CF-2): on the upscale form, grain comes from kP10gGrainLevel (never the private Laplacian partial sums),
		// so skip the 4-tap Laplacian and workgroup reduction and write edge_out alone.
		const char* const MEASURE_EDGE_ONLY_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
if (q.x < int(region.x) && q.y < int(region.y)) {
    ivec2 p = ivec2(origin) + q;
    ivec2 lim = textureSize(em, 0) - ivec2(1);
    float grad = 0.25 * texelFetch(em, clamp(p, ivec2(0), lim), 0).x;
    imageStore(edge_out, q, vec4(smoothstep(edge_lo, edge_hi, grad)));
}
)GLSL";

		// S9 (CF-2): cut-flag state update for upscale.on (UpdateMotionMap reads state.a > 1.5 for cuts; no partial sums).
		const char* const UPSCALE_STATE_BODY = R"GLSL(
if (gl_LocalInvocationIndex == 0u && advance > 0.5) {
    imageStore(state_io, ivec2(0), vec4(grain_floor, 0.0, 0.0, cut_in > 0.5 ? 2.0 : 1.0));
}
)GLSL";

		// GEM-077: cache the 16x16 workgroup's 18x18 luma halo (em.y) in shared memory once so the 5-tap Laplacian reads
		// ad_tile instead of 4 redundant global texelFetch calls per pixel (320 vs 1280 fetches/workgroup; bit-identical).
		const char* const MEASURE_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
uint li = gl_LocalInvocationIndex;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
ivec2 p = ivec2(origin) + q;
ivec2 lim = textureSize(em, 0) - ivec2(1);
vec2 m = texelFetch(em, clamp(p, ivec2(0), lim), 0).xy;
ad_tile[ly + 1][lx + 1] = m.y;
if (ly == 0)
    ad_tile[0][lx + 1] = texelFetch(em, clamp(p + ivec2(0, -1), ivec2(0), lim), 0).y;
if (ly == 15)
    ad_tile[17][lx + 1] = texelFetch(em, clamp(p + ivec2(0, 1), ivec2(0), lim), 0).y;
if (lx == 0)
    ad_tile[ly + 1][0] = texelFetch(em, clamp(p + ivec2(-1, 0), ivec2(0), lim), 0).y;
if (lx == 15)
    ad_tile[ly + 1][17] = texelFetch(em, clamp(p + ivec2(1, 0), ivec2(0), lim), 0).y;
barrier();
vec4 v = vec4(0.0);
if (q.x < int(region.x) && q.y < int(region.y)) {
    float e = ad_tile[ly + 1][lx + 1];
    float b = ad_tile[ly][lx + 1];
    float d = ad_tile[ly + 1][lx];
    float f = ad_tile[ly + 1][lx + 2];
    float h = ad_tile[ly + 2][lx + 1];
    float grad = 0.25 * m.x;
    float ed = smoothstep(edge_lo, edge_hi, grad);
    imageStore(edge_out, q, vec4(ed));
    float lap = abs(4.0 * e - b - d - f - h);
    float flat_px = grad < edge_lo ? 1.0 : 0.0;
    float wgt = max(mix(1.0, 2.0 * (1.0 - clamp(e / 255.0, 0.0, 1.0)), shadow_bias), 0.0);
    v = vec4(lap * wgt * flat_px, flat_px, 1.0 - ed, 0.0);
}
ad_sum[li] = v;
barrier();
for (uint s = 128u; s > 0u; s >>= 1u) {
    if (li < s)
        ad_sum[li] += ad_sum[li + s];
    barrier();
}
if (li == 0u)
    imageStore(partial_out, ivec2(gl_WorkGroupID.xy), ad_sum[0]);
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
		// Shared by the P10 grain reduction shader (FinalHeader), the grain-map shader (MAP_BODY), and the motion-map shader (MotionHeader); separate passes.
		const char* const NONFINITE_GLSL =
			"bool ad_nonfinite(float x) { return (floatBitsToUint(x) & 0x7fffffffu) >= 0x7f800000u; }\n";

		// One workgroup: the frame's totals, the ramp, the smoothing and the
		// cut snap, into the persistent state (r grain_scale, g mean(1 - edge),
		// b unused (0; the frame's mean luma is the P4 APL, read on the CPU), a initialised).
		// The cut is the shared cut event (cut_in: the skeleton scene product's delivered cut, AdaptiveDownscaleCut.h).
		const char* const FINAL_HEADER = R"GLSL(
shared vec4 ad_total[256];
#ifdef AD_P10
shared vec2 ad_p10[256];
#endif
)GLSL";

		const std::string& FinalHeader()
		{
			static const std::string header = std::string(NONFINITE_GLSL) + FINAL_HEADER;
			return header;
		}

		// X5-GRAIN-P10 (AD_P10: the shared products are bound): the grain energy is derived from P10's per-block grain
		// level N (a variance, codes^2) as the mean sigma weighted by the shadow law of P11's block mean luma over P11's
		// flat coverage (picture share x off-edge share), in the Laplacian-per-sigma units the ramp uses. Without the
		// products (no AD_P10) the private Laplacian partial sums (MEASURE_BODY x / y) give the energy: the visible fallback.
		const char* const FINAL_BODY_A = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 n = textureSize(partial_in, 0);
vec4 acc = vec4(0.0);
for (int idx = int(li); idx < n.x * n.y; idx += 256)
    acc += texelFetch(partial_in, ivec2(idx % n.x, idx / n.x), 0);
ad_total[li] = acc;
#ifdef AD_P10
vec2 pacc = vec2(0.0);
ivec2 nb = textureSize(p11_s4, 0);
for (int idx = int(li); idx < nb.x * nb.y; idx += 256) {
    ivec2 bk = ivec2(idx % nb.x, idx / nb.x);
    vec2 ctr = (vec2(bk) + vec2(0.5)) * block_px;
    if (ctr.x < crop_lo.x || ctr.y < crop_lo.y || ctr.x >= crop_hi.x || ctr.y >= crop_hi.y)
        continue;
    float lvl = texelFetch(p10_blocks, clamp(bk, ivec2(0), textureSize(p10_blocks, 0) - ivec2(1)), 0).x;
    vec4 s4 = texelFetch(p11_s4, bk, 0);
    float cov = s4.x * s4.y;
    float my = texelFetch(p11_s0, clamp(bk, ivec2(0), textureSize(p11_s0, 0) - ivec2(1)), 0).x;
    if (ad_nonfinite(lvl) || lvl < 0.0 || ad_nonfinite(cov) || cov <= 0.0 || ad_nonfinite(my))
        continue;
    float wgt = max(mix(1.0, 2.0 * (1.0 - clamp(my * p10_scale / 255.0, 0.0, 1.0)), shadow_bias), 0.0);
    pacc += vec2(sqrt(lvl) * p10_scale * wgt * cov, cov);
}
ad_p10[li] = pacc;
#endif
barrier();
for (uint s = 128u; s > 0u; s >>= 1u) {
    if (li < s) {
        ad_total[li] += ad_total[li + s];
#ifdef AD_P10
        ad_p10[li] += ad_p10[li + s];
#endif
    }
    barrier();
}
if (li == 0u && advance > 0.5) {
    vec4 t = ad_total[0];
#ifdef AD_P10
    // No usable block (all vetoed or outside the crop): the private estimate stands in for this frame, and the stats tag
    // says so (1 = own estimate, 2 = the shared products), so the stage status is never "shared" on such a frame.
    bool p10_used = ad_p10[0].y > 1e-6;
    float energy = p10_used ? ENERGY_PER_SIGMA * ad_p10[0].x / ad_p10[0].y : t.x / max(t.y, 1.0);
    float stats_tag = p10_used ? 2.0 : 1.0;
#else
    float energy = t.x / max(t.y, 1.0);
    float stats_tag = 1.0;
#endif
    float free_mean = t.z / max(total_pixels, 1.0);
    float target = mix(grain_floor, 1.0, 1.0 - smoothstep(grain_lo, grain_hi, energy));
    vec4 prev = imageLoad(state_io, ivec2(0));
)GLSL";

		// A cut: the state was never initialised (first frame), the shared cut event (the scene product's delivered cut) says so,
		// or the stored grain scale is negative/non-finite (self-heal immediately; never isnan() since D3DCompile/FXC folds it).
		const char* const FINAL_BODY_B = R"GLSL(    bool cut = !(prev.a >= 0.5) || cut_in > 0.5 || !(prev.r >= 0.0) || ad_nonfinite(prev.r);
    float scale = cut ? target : mix(prev.r, target, smooth_alpha);
    // a: 1 initialised, 2 = a cut on this frame (the grain map resets too).
    imageStore(state_io, ivec2(0), vec4(scale, free_mean, 0.0, cut ? 2.0 : 1.0));
    if (write_stats > 0.5) {
#ifdef AD_STATS_IMG
        imageStore(ad_stats_img, ivec2(0), vec4(scale, free_mean, 0.0, stats_tag));
#else
        ad_out = vec4(scale, free_mean, 0.0, stats_tag);
#endif
    }
}
)GLSL";

		const std::string& FinalBody()
		{
			static const std::string body = std::string(FINAL_BODY_A) + FINAL_BODY_B;
			return body;
		}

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
    ivec2 pb = clamp(ivec2(floor(pc / bpx)), ivec2(0), blocks - ivec2(1));
    vec4 prev = texelFetch(map_in, pb, 0);
    float wgt = max(mix(1.0, 2.0 * (1.0 - clamp(ge.g / 255.0, 0.0, 1.0)), shadow_bias), 0.0);
    float energy = ge.r * temporal_to_spatial * wgt;
    float target = mix(grain_floor, 1.0, 1.0 - smoothstep(grain_lo, grain_hi, energy));
    vec4 o;
    if (!trusted) {
        float prev_self = texelFetch(map_in, b, 0).r;
        o = vec4((reset || !(prev_self >= 0.0) || ad_nonfinite(prev_self)) ? 1.0 : prev_self, 0.0, 0.0, 1.0);
    } else if (reset || !(prev.a >= 0.5) || !(prev.r >= 0.0) || ad_nonfinite(prev.r))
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
float ad_neighbor_dv(vec4 fn, vec2 fxy, bool f_xy_ok)
{
    if (!f_xy_ok || ad_nonfinite(fn.z) || ad_nonfinite(fn.x) || ad_nonfinite(fn.y))
        return 0.0;
    float nc = clamp(fn.z, 0.0, 1.0);
    if (!(nc > 0.0))
        return 0.0;
    float dv = length(fn.xy - fxy);
    return ad_nonfinite(dv) ? 0.0 : nc * dv;
}
)GLSL";

		const std::string& MotionHeader()
		{
			static const std::string header = std::string(NONFINITE_GLSL) + MOTION_HEADER_BODY;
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
    float fl = ad_unit_safe(motion_floor);
    // 4-neighbor cardinal motion-boundary shear weighted by each neighbor's continuous confidence.
    // W23-NEON-M3: clamp neighbor & temporal advection taps inside active crop blocks [crop_blk_lo, crop_blk_hi]
    // so static letterbox/pillarbox bars never cause false shear during rigid pans.
    vec4 fn0 = texelFetch(field, clamp(b + ivec2(-1, 0), crop_blk_lo, crop_blk_hi), 0);
    vec4 fn1 = texelFetch(field, clamp(b + ivec2( 1, 0), crop_blk_lo, crop_blk_hi), 0);
    vec4 fn2 = texelFetch(field, clamp(b + ivec2( 0,-1), crop_blk_lo, crop_blk_hi), 0);
    vec4 fn3 = texelFetch(field, clamp(b + ivec2( 0, 1), crop_blk_lo, crop_blk_hi), 0);
    float max_dv = 0.0;
    max_dv = max(max_dv, ad_neighbor_dv(fn0, f.xy, f_xy_ok));
    max_dv = max(max_dv, ad_neighbor_dv(fn1, f.xy, f_xy_ok));
    max_dv = max(max_dv, ad_neighbor_dv(fn2, f.xy, f_xy_ok));
    max_dv = max(max_dv, ad_neighbor_dv(fn3, f.xy, f_xy_ok));
    float denom = max(crop_h, 1e-3) * max(frame_seconds, 1e-6);
    float vscale = (!ad_nonfinite(field_vec_scale) && field_vec_scale > 0.0) ? field_vec_scale : 1.0;
    vec2 fxy = f.xy * vscale;
    float speed = f_xy_ok ? length(fxy) / denom : 0.0;
    float shear_speed = (max_dv * vscale) / denom;
    // Option 4B: shear ramp across speed_lo..speed_hi; rigid cinema pans stay crisp up to 2*speed_hi..4*speed_hi.
    float ramp_shear = ad_smoothstep_safe(speed_lo, speed_hi, shear_speed);
    float ramp_pan = ad_smoothstep_safe(2.0 * speed_hi, 4.0 * speed_hi, speed);
    float ramp = max(ramp_shear, ramp_pan);
    float target = fl + (1.0 - fl) * conf * (1.0 - ramp);
    float bpx = max(field_block_px, 1.0);
    vec2 c = (vec2(b) + vec2(0.5)) * bpx;
    vec2 pc = (conf > 0.0 && f_xy_ok) ? c - fxy : c;
    if (ad_nonfinite(pc.x) || ad_nonfinite(pc.y))
        pc = c;
    // Bilinear temporal advection across block centres in map_in (clamped within active crop blocks).
    vec2 ppos = clamp(pc / bpx - vec2(0.5), vec2(crop_blk_lo), vec2(crop_blk_hi));
    ivec2 p0 = ivec2(floor(ppos));
    ivec2 p1 = min(p0 + ivec2(1), crop_blk_hi);
    vec2 pt = ppos - vec2(p0);
    float m00 = texelFetch(map_in, p0, 0).r;
    float m10 = texelFetch(map_in, ivec2(p1.x, p0.y), 0).r;
    float m01 = texelFetch(map_in, ivec2(p0.x, p1.y), 0).r;
    float m11 = texelFetch(map_in, p1, 0).r;
    m00 = ad_nonfinite(m00) ? target : clamp(m00, 0.0, 1.0);
    m10 = ad_nonfinite(m10) ? target : clamp(m10, 0.0, 1.0);
    m01 = ad_nonfinite(m01) ? target : clamp(m01, 0.0, 1.0);
    m11 = ad_nonfinite(m11) ? target : clamp(m11, 0.0, 1.0);
    float prev = mix(mix(m00, m10, pt.x), mix(m01, m11, pt.x), pt.y);
    bool reset = first_map > 0.5 || texelFetch(state, ivec2(0), 0).a > 1.5;
    float alpha = ad_unit_safe(target < prev ? smooth_alpha_attack : smooth_alpha_release);
    float o = reset ? target : mix(prev, target, alpha);
    o = ad_nonfinite(o) ? fl : clamp(o, 0.0, 1.0);
    imageStore(map_out, b, vec4(o, conf, 0.0, 1.0));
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
    float g = texelFetch(state, ivec2(0), 0).r;
#ifdef AD_USE_MAP
    {
        vec2 u = (s - src_origin) / src_size;   // 0..1 over the source crop
#ifdef AD_HAS_NLS
        if (nls_active > 0.5)
            u = clamp(vec2(nls_coordinate(u.x, nls_scale.x, nls_protect.x),
                           nls_coordinate(u.y, nls_scale.y, nls_protect.y)), vec2(0.0), vec2(1.0));
#endif
        vec2 sp = crop.xy + u * crop.zw;          // source pixels of the whole frame
        ivec2 msize = textureSize(grain_map, 0);
        vec2 gpos = sp / max(map_block_px, 1.0) - vec2(0.5);
        ivec2 g0 = ivec2(floor(gpos));
        vec2 t = gpos - vec2(g0);
        float acc = 0.0;
        for (int y = 0; y <= 1; y++)
            for (int x = 0; x <= 1; x++) {
                vec4 m = texelFetch(grain_map, clamp(g0 + ivec2(x, y), ivec2(0), msize - ivec2(1)), 0);
                float wt = (x == 1 ? t.x : 1.0 - t.x) * (y == 1 ? t.y : 1.0 - t.y);
                acc += wt * (m.g > 0.5 ? m.r : g);
            }
        g = acc;
    }
#endif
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
        vec2 mpos = msp / max(mw_block_px, 1.0) - vec2(0.5);
        ivec2 m0 = ivec2(floor(mpos));
        vec2 mt = mpos - vec2(m0);
        float macc = 0.0;
        for (int y = 0; y <= 1; y++)
            for (int x = 0; x <= 1; x++)
                macc += (x == 1 ? mt.x : 1.0 - mt.x) * (y == 1 ? mt.y : 1.0 - mt.y) *
                    texelFetch(motion_map, clamp(m0 + ivec2(x, y), ivec2(0), mwsz - ivec2(1)), 0).r;
        mf = 1.0 - motion_strength * (1.0 - clamp(macc, 0.0, 1.0));
    }
#endif
#ifdef AD_UPSCALE
    // CF-2 B1 (refs/123 N1.2, HybridBlend.h): the sharp branch (POST_KERNEL) is the base (its chroma stays), luma
    // pulled toward the alias-safe branch by 1 - w; w = clamp(w_base (1 - e) g) x motion.
    // The grain term on this form is kP10gGrainLevel only (no private scalar or map): the block's N_b at this pixel's source
    // position, bilinear between block centres, through the grain ramp (energy -> target). M2 (grain-consumes-cb-u1):
    // grain_level_scale (GrainLevelEnergyScale = kEdgeEnergyPerSigma * codeToEightBit) takes sqrt(N_b) to the ramp's unit.
    // A block without a level (N_b < 0) and a frame without the product (or refused on linear/HDR) take grain_floor: the
    // alias-safe lean, shown by the stage (never silent).
#ifdef AD_GRAIN_PUBLISHED
    {
        vec2 gu = (s - src_origin) / max(src_size, vec2(1e-6));
#ifdef AD_HAS_NLS
        if (grain_nls_active > 0.5)
            gu = clamp(vec2(nls_coordinate(gu.x, nls_scale.x, nls_protect.x),
                            nls_coordinate(gu.y, nls_scale.y, nls_protect.y)), vec2(0.0), vec2(1.0));
#endif
        vec2 gsp = grain_crop.xy + gu * grain_crop.zw;
        ivec2 lsize = textureSize(grain_level, 0);
        vec2 lpos = gsp / max(grain_block_px, 1.0) - vec2(0.5);
        ivec2 l0 = ivec2(floor(lpos));
        vec2 lt = lpos - vec2(l0);
        // Separable bilinear interpolation (a + t * (b - a)): exact when all four neighbours agree
        // (e.g. clean gtarget == 1.0 -> exact 1.0f, avoiding 4-product sum drift to 0.99999988f).
        float g00, g10, g01, g11;
        {
            float nb00 = texelFetch(grain_level, clamp(l0 + ivec2(0, 0), ivec2(0), lsize - ivec2(1)), 0).x;
            float nb10 = texelFetch(grain_level, clamp(l0 + ivec2(1, 0), ivec2(0), lsize - ivec2(1)), 0).x;
            float nb01 = texelFetch(grain_level, clamp(l0 + ivec2(0, 1), ivec2(0), lsize - ivec2(1)), 0).x;
            float nb11 = texelFetch(grain_level, clamp(l0 + ivec2(1, 1), ivec2(0), lsize - ivec2(1)), 0).x;
            g00 = (!ad_nonfinite(nb00) && nb00 >= 0.0) ? mix(grain_floor, 1.0, 1.0 - smoothstep(grain_lo, grain_hi, sqrt(max(nb00, 0.0)) * grain_level_scale)) : grain_floor;
            g10 = (!ad_nonfinite(nb10) && nb10 >= 0.0) ? mix(grain_floor, 1.0, 1.0 - smoothstep(grain_lo, grain_hi, sqrt(max(nb10, 0.0)) * grain_level_scale)) : grain_floor;
            g01 = (!ad_nonfinite(nb01) && nb01 >= 0.0) ? mix(grain_floor, 1.0, 1.0 - smoothstep(grain_lo, grain_hi, sqrt(max(nb01, 0.0)) * grain_level_scale)) : grain_floor;
            g11 = (!ad_nonfinite(nb11) && nb11 >= 0.0) ? mix(grain_floor, 1.0, 1.0 - smoothstep(grain_lo, grain_hi, sqrt(max(nb11, 0.0)) * grain_level_scale)) : grain_floor;
        }
        float gx0 = g00 + lt.x * (g10 - g00);
        float gx1 = g01 + lt.x * (g11 - g01);
        g = gx0 + lt.y * (gx1 - gx0);
    }
#else
    g = grain_floor;
#endif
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
    float rs = r; \
    vec2 sps = rs_crop.xy + (s - src_origin) / src_size * rs_crop.zw; \
    ivec2 fsz = textureSize(rs_field, 0); \
    vec4 f = texelFetch(rs_field, clamp(ivec2(floor(sps / max(rs_block_px, 1.0))), ivec2(0), fsz - ivec2(1)), 0); \
    bool frame_ok = texelFetch(rs_trust, ivec2(0), 0).r >= rs_min_share; \
    if (rs_prev_valid > 0.5 && frame_ok && f.z > 0.5 && texelFetch(state, ivec2(0), 0).a < 1.5) { \
        vec2 sprev = s - (f.xy * rs_vec_scale) * src_size / rs_crop.zw; \
        vec2 qprev = (sprev - src_origin) / src_per_dst; \
        float rp = texture(rs_prev, qprev / vec2(size)).r; \
        rs = mix(rp, r, rs_alpha); \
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
		const char* const STABILISE_GUARD_DEFINE = R"GLSL(
float rs_lin(float c)
{
    c = max(c, 0.0);
    if (rs_trc < 0.5)
        return rs_a * pow(c + rs_b, rs_g);
    if (rs_trc < 1.5) {
        float e = pow(c, 1.0 / 78.84375);
        // Numerical singularity guard: for valid PQ c in [0, 1], 18.8515625 - 18.6875 * e >= 21/128 = 0.1640625 >> 1e-6;
        // clamping at 1e-6 prevents 0/0 or negative-base pow NaN on WTW/overshoot PQ codes c > 1.0.
        float n = max(e - 0.8359375, 0.0) / max(18.8515625 - 18.6875 * e, 1e-6);
        return pow(n, 1.0 / 0.1593017578125) * (10000.0 / 203.0);
    }
    float x = (1.0 - rs_b) * c + rs_b;
    float s = (x <= 0.5 ? 4.0 * x * x : exp((x - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
    return rs_a * pow(max(s, 0.0), rs_g);
}
float rs_code(float y)
{
    y = max(y, 0.0);
    if (rs_trc < 0.5)
        return max(pow(y / rs_a, 1.0 / rs_g) - rs_b, 0.0);
    if (rs_trc < 1.5) {
        float v = pow(y * (203.0 / 10000.0), 0.1593017578125);
        return pow((0.8359375 + 18.8515625 * v) / (1.0 + 18.6875 * v), 78.84375);
    }
    float v = pow(y / rs_a, 1.0 / rs_g) * 12.0;
    float x = v <= 1.0 ? 0.5 * sqrt(v) : 0.17883277 * log(max(v - 0.28466892, 1e-6)) + 0.55991073;
    return (x - rs_b) / max(1.0 - rs_b, 1e-6);
}
float rs_slope(float y)
{
    float c = max(rs_code(y), 1e-3);
    float lo = max(c - 1e-3, 0.0), hi = c + 1e-3;
    return (rs_lin(hi) - rs_lin(lo)) / (hi - lo);
}
#define STABILISE_AND_STORE { \
    const vec3 kr = AD_KW; \
    float r = dot(o.rgb, kr) - dot(fa.rgb, kr); \
    float rs = r; \
    vec2 sps = rs_crop.xy + (s - src_origin) / src_size * rs_crop.zw; \
    ivec2 fsz = textureSize(rs_field, 0); \
    vec4 f = texelFetch(rs_field, clamp(ivec2(floor(sps / max(rs_block_px, 1.0))), ivec2(0), fsz - ivec2(1)), 0); \
    bool frame_ok = texelFetch(rs_trust, ivec2(0), 0).r >= rs_min_share; \
    if (rs_prev_valid > 0.5 && frame_ok && f.z > 0.5 && texelFetch(state, ivec2(0), 0).a < 1.5) { \
        vec2 sprev = s - (f.xy * rs_vec_scale) * src_size / rs_crop.zw; \
        vec2 qprev = (sprev - src_origin) / src_per_dst; \
        ivec2 psz = textureSize(rs_prev, 0); \
        float rp = texelFetch(rs_prev, clamp(ivec2(floor(qprev)), ivec2(0), psz - ivec2(1)), 0).r; \
        rs = mix(rp, r, rs_alpha); \
        float grainy = clamp((1.0 - g) / max(1.0 - rs_grain_floor, 1e-3), 0.0, 1.0); \
        rs = mix(rs, r, smoothstep(0.25, 0.75, grainy)); \
        if (rs_noise > 0.0) { \
            float lim = rs_noise; \
            if (rs_linear > 0.5) { \
                float yl = max(dot(fa.rgb, kr), 0.0); \
                lim *= rs_slope(yl); \
            } \
            rs = r + clamp(rs - r, -lim, lim); \
        } \
    } \
    o.rgb += vec3(rs - r); \
    imageStore(rs_out, q, vec4(rs, 0.0, 0.0, 1.0)); \
    imageStore(dst, q, o); \
}
)GLSL";
		const char* const PLAIN_DEFINE = "#define STABILISE_AND_STORE imageStore(dst, q, o);\n";

		pl_shader_desc Sampled(const char* name, pl_tex tex, bool linear)
		{
			pl_shader_desc desc{};
			desc.desc.name = name;
			desc.desc.type = PL_DESC_SAMPLED_TEX;
			desc.binding.object = tex;
			desc.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			desc.binding.sample_mode = linear ? PL_TEX_SAMPLE_LINEAR : PL_TEX_SAMPLE_NEAREST;
			return desc;
		}

		pl_shader_desc Storage(const char* name, pl_tex tex, enum pl_desc_access access = PL_DESC_ACCESS_WRITEONLY)
		{
			pl_shader_desc desc{};
			desc.desc.name = name;
			desc.desc.type = PL_DESC_STORAGE_IMG;
			desc.desc.access = access;
			desc.binding.object = tex;
			return desc;
		}

		bool Ensure(pl_gpu gpu, pl_tex& tex, int w, int h, int components, int depth, bool renderable,
			bool linear, bool hostReadable = false)
		{
			// Audit 2026-10-16: at least the depth asked for (float32Picture can raise it). Never
			// "equal": a GPU format deeper than asked would recreate - and wipe - the texture
			// every frame (the per-frame state, the residual hold).
			if (tex && tex->params.w == w && tex->params.h == h && tex->params.format &&
				tex->params.format->component_depth[0] >= depth)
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
			pl_custom_shader custom{};
			custom.description = description;
			custom.header = header;
			custom.body = body;
			custom.input = PL_SHADER_SIG_NONE;
			custom.output = PL_SHADER_SIG_NONE;
			custom.descriptors = descriptors;
			custom.num_descriptors = numDescriptors;
			custom.variables = variables;
			custom.num_variables = numVariables;
			custom.compute = true;
			custom.compute_shmem = computeShmem;
			custom.compute_group_size[0] = 16;
			custom.compute_group_size[1] = 16;
			pl_shader sh = pl_dispatch_begin(dispatch);
			if (!pl_shader_custom(sh, &custom))
			{
				pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			pl_dispatch_compute_params compute{};
			compute.shader = &sh;
			compute.dispatch_size[0] = groupsX;
			compute.dispatch_size[1] = groupsY;
			compute.dispatch_size[2] = 1;
			return pl_dispatch_compute(dispatch, &compute);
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
		Release();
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

	void Module::Release()
	{
		if (gpu)
		{
			// The residual pair too (found 2026-10-31: it outlived Release and a new GPU recreated
			// it through the old one's texture).
			for (pl_tex* tex : { &lowres, &edge, &partial, &state, &map[0], &map[1], &motionMap[0], &motionMap[1],
				&residual[0], &residual[1], &edgeLocal })
				if (*tex)
					pl_tex_destroy(gpu, tex);
			if (readback)
				pl_buf_destroy(gpu, &readback);
			if (statsNative)
				statsNative->Release(gpu);
		}
		statsNative.reset();
		statsNativeTried = false;
		statsSchedule.Reset();
		faithfulScaler.Release(gpu);
		faithful = lowres = edge = partial = state = map[0] = map[1] = motionMap[0] = motionMap[1] = nullptr;
		residual[0] = residual[1] = nullptr;
		edgeLocal = nullptr;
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
		grainField = GrainField();
		grainSource = GrainSource();
		grainLevel = GrainLevelSource();
		motion = Motion();
		grainFromShared = false;
		grainDomainRefused = false;
		readback = nullptr;
		readbackPending = false;
		readbackBound = false;
		for (bool& b : statsSlotBound)
			b = false;
		gpu = nullptr;
		active = false;
		advancedSequence = 0;
		cutContinuous = false;   // a Release is a discontinuity (advancedSequence 0: the next frame is a first frame)
		cutResolved = false;
		stats = Stats();
	}

	// The cut event of the source frame about to advance: the shared one, the delivered cut of the skeleton's scene product (C5,
	// AdaptiveDownscaleCut.h; never a fade). Unavailable (no scene group for this frame): no cut verdict this frame, the cause is kept
	// and counted for the stage's status line and fallback entry.
	bool Module::ResolveCut()
	{
		// After a discontinuity (ForgetMap) only this frame's own group is read (previous = sequence - 1: no scan of skipped frames);
		// after a Release advancedSequence is 0 (the first frame).
		const uint64_t previous = cutContinuous || advancedSequence == 0 ? advancedSequence : (sequence > 0 ? sequence - 1 : 0);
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
		settings = value;
		sequence = sourceSequence;
		static GeneralRate::FallbackNotice fallback;   // fixed-constant batch B7 2026-10-18: logged
		frameSeconds = GeneralRate::NoteFallback(fallback, std::isfinite(seconds) && seconds > 0.0f, "adaptive downscale frame time", 24.0) ? // GENERAL-REF: measured-rate fallback reported via GeneralRate::NoteFallback
			seconds : 1.0f / 24.0f;
	}

	pl_hook_res Module::RunMeasure(void* priv, const pl_hook_params* params)
	{
		return static_cast<Module*>(priv)->Measuring(params);
	}

	pl_hook_res Module::RunBlend(void* priv, const pl_hook_params* params)
	{
		return static_cast<Module*>(priv)->Blending(params);
	}

	bool Module::NativeStatsReadback() const
	{
		return statsNative && statsNative->Active();
	}

	void Module::PollStats()
	{
		auto take = [this](const float values[4], bool bound)
		{
			stats.valid = true;
			stats.grainBound = bound;   // r2 NIT: the read-back frame's pass bound the shared products (else Pending)
			stats.grainScale = values[0];
			stats.meanW = upscale.on ? upscale.wBase * values[0] : settings.wBase * values[1] * values[0];
			stats.meanLuma = lastApl > 0.0f ? lastApl : 0.0f;   // the P4 APL of the newest advanced frame (not a private mean)
			stats.grainFromShared = values[3] > 1.5f;   // X5-GRAIN-P10 stats tag: 2 = energy from P10 / P11, 1 = own estimate
		};
		if (NativeStatsReadback())
		{
			// Never waits: a slot is read only once the fence reports its copy complete and the staging copy
			// maps (DO_NOT_WAIT), oldest first.
			// A slot whose copy reports an error is handed out too: released and counted as a failure
			// (the "output scaling" fallback), never kept busy forever.
			const std::vector<int> slots = statsSchedule.Collect(statsFrames, [this](int slot) {
				return statsNative->Poll(slot) != LedDrive::ReadState::Pending; });
			for (int slot : slots)
			{
				float values[4] = {};
				if (!statsNative->Read(slot, values, sizeof(values), 1))
				{
					++failures;   // shown by the "output scaling" fallback (the HRESULT is statsNative->LastError())
					statsSchedule.Release(slot);
					continue;
				}
				take(values, slot >= 0 && slot < kStatsSlots && statsSlotBound[slot]);
				statsSchedule.Release(slot);
			}
			return;
		}
		if (!readbackPending || !gpu || !readback || pl_buf_poll(gpu, readback, 0))
			return;
		float values[4] = {};
		if (pl_buf_read(gpu, readback, 0, values, sizeof(values)))
			take(values, readbackBound);
		readbackPending = false;
	}

	pl_hook_res Module::Measuring(const pl_hook_params* p)
	{
		const pl_hook_res unchanged = Unchanged(p);
		active = false;
		upscaleRatio = 0;
		motionState = MotionState::Off;   // set again by UpdateMotionMap when the measure runs
		motionFloorUsed = false;           // FIX1: set again by the blend (a frame it skips leaves no stale floor)
		motionFloorCause.clear();
		edgeMapStatus.clear();            // set again when the measure reads its edge map (CB-18 S3)
		if (!p->tex)
			return unchanged;
		float sx0 = std::fmin(p->src_rect.x0, p->src_rect.x1), sx1 = std::fmax(p->src_rect.x0, p->src_rect.x1);
		float sy0 = std::fmin(p->src_rect.y0, p->src_rect.y1), sy1 = std::fmax(p->src_rect.y0, p->src_rect.y1);
		const int dw = std::abs(p->dst_rect.x1 - p->dst_rect.x0), dh = std::abs(p->dst_rect.y1 - p->dst_rect.y0);
		if (dw <= 0 || dh <= 0)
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
		if (gpu && gpu != p->gpu)
			Release();
		gpu = p->gpu;
		if (!statsNativeTried)
		{
			// D3D11: the non-blocking statistics ring (once per GPU); elsewhere libplacebo's
			// buffer readback, whose poll reports "busy" there.
			statsNativeTried = true;
			statsNative.reset(new LedDrive::NativeTexReadback());
			if (!statsNative->Create(gpu, kStatsSlots, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT))
				statsNative.reset();
		}
		PollStats();
		pl_tex base = p->tex;
		if (ratio == 2)
		{
			const int hx0 = static_cast<int>(std::floor(sx0)), hy0 = static_cast<int>(std::floor(sy0));
			const int lw = std::max(1, (static_cast<int>(std::ceil(sx1)) - hx0 + 1) / 2);
			const int lh = std::max(1, (static_cast<int>(std::ceil(sy1)) - hy0 + 1) / 2);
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
		const int w = std::max(1, static_cast<int>(std::ceil(sx1)) - ox);
		const int h = std::max(1, static_cast<int>(std::ceil(sy1)) - oy);
		const int gx = (w + 15) / 16, gy = (h + 15) / 16;
		// GEM-077: one-axis upscale is faithful-only (w = 0, ga = 0 in BLEND_BODY), so it never reads edge, partial, or
		// motion_map; without residual hold it does not read state either, and with residual hold it only needs state.a (cut flag).
		const bool oneAxisUpscale = upscale.on && upscale.oneAxis;
		const bool oneAxisStabilise = oneAxisUpscale && settings.cnnResidualStabilise &&
			motion.field && motion.frameTrust && !motion.nls.valid &&
			motion.sourceCrop.x1 > motion.sourceCrop.x0 && motion.sourceCrop.y1 > motion.sourceCrop.y0;
		halfFloatPicture = false;
		if ((!oneAxisUpscale && !Ensure(gpu, edge, w, h, 1, 16, false, true)) ||
			(!upscale.on && !Ensure(gpu, partial, gx, gy, 4, 32, false, false)) ||
			((!oneAxisUpscale || oneAxisStabilise) && !Ensure(gpu, state, 1, 1, 4, 32, false, false)))
		{
			++failures;
			return unchanged;
		}
		if (!oneAxisUpscale && !readback && !NativeStatsReadback())
		{
			// The final pass writes the statistics straight into this storage
			// buffer (the LED measurement's pattern); polled frames later.
			pl_buf_params bp{};
			bp.size = sizeof(float) * 4;
			bp.storable = true;
			bp.host_readable = true;
			readback = pl_buf_create(gpu, &bp);
		}

		// 1. The faithful branch: libplacebo's polar ewa_lanczossharp, or
		// (adaptive_faithful ortho) two separable Lanczos passes; auto: separable when the
		// axes' ratios differ by more than 10 %.
		const double ratioX = (sx1 - sx0) / std::max(1, dw), ratioY = (sy1 - sy0) / std::max(1, dh);
		const bool unequal = std::max(ratioX, ratioY) > 1.1 * std::max(1e-6, std::min(ratioX, ratioY));
		// ScalerPass (refs/123 N1): ortho = Lanczos r3 down-first (vertical over whole source columns, then across),
		// polar = ewa_lanczossharp; the call sequence is the one this branch always made. 32-bit float unless
		// float32Picture is off (an explicit setting, announced by the unit's Note).
		{
			ScalerPass::Settings fs;
			fs.axis = ScalerPass::Axis::Both;
			fs.order = ScalerPass::Order::DownFirst;
			fs.antiring = settings.antiring;
			fs.precision = settings.float32Picture ? ScalerPass::Precision::F32 : ScalerPass::Precision::F16;
			if (settings.faithfulOrtho || (settings.faithfulAuto && unequal))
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
		const pl_color_system lumaSystem = p->orig_repr ? p->orig_repr->sys : p->repr.sys;
		const pl_color_primaries lumaPrimaries = p->orig_color ? p->orig_color->primaries : p->color.primaries;
		domain = MeasureDomainFor(p->color, lumaSystem, lumaPrimaries);
		const float origin[2] = { static_cast<float>(ox), static_cast<float>(oy) };
		const float region[2] = { static_cast<float>(w), static_cast<float>(h) };
		if (oneAxisUpscale)
		{
			// GEM-077: skip AcquireMeasureEdgeMap, MEASURE_EDGE_ONLY_BODY, and UpdateMotionMap on one-axis upscale
			// (AD_FAITHFUL_ONLY: w = 0, ga = 0). When residual hold is active, keep only the 1-thread cut-flag state update.
			if (oneAxisStabilise)
			{
				const float advance = sequence != advancedSequence ? 1.0f : 0.0f;
				float cutIn = 0.0f;
				if (advance > 0.5f)
					cutIn = ResolveCut() ? 1.0f : 0.0f;
				const pl_shader_desc d[1] = { Storage("state_io", state, PL_DESC_ACCESS_READWRITE) };
				const pl_shader_var v[3] = {
					{ pl_var_float("advance"), &advance, true },
					{ pl_var_float("cut_in"), &cutIn, true },
					{ pl_var_float("grain_floor"), &settings.grainFloor, true } };
				if (!Compute(p->dispatch, "VideoProcessor adaptive upscale: cut state", nullptr, UPSCALE_STATE_BODY,
					d, 1, v, 3, 1, 1))
				{
					++failures;
					return unchanged;
				}
				if (advance > 0.5f)
				{
					advancedSequence = sequence;
					cutContinuous = true;
				}
			}
		}
		else
		{
			// CB slice 18 S3: the edge map of the WHOLE base picture is P1's kEdgeMap stage variant (design-EDGEMAP-DOMAIN-AXIS
			// rev 2): this picture is offered to P13 as the stage after scaling.geometry and its edge map asked for under
			// (seq, stage, size, ordinal); EdgeMapStageOrdinal keeps two pictures of one seq (the de-judder extras, a repeat)
			// apart. The crop is applied where the map is read (MEASURE_BODY), so no crop axis is needed in the key.
			// The memo path, its visible Unavailable and the no-memo dispatch live in MeasureEdgeMap.h (CPU-tested seam,
			// tests/MeasureEdgeMapTests.cpp); the no-memo branch dispatches THE shared fill into the module's own texture.
			// GEM-077: AcquireMeasureEdgeMap already skips the private Sobel fill (edgeLocal) whenever the skeleton memo serves
			// kEdgeMap (edgeMapStatus.empty()). MEASURE_BODY / MEASURE_EDGE_ONLY_BODY still write edge_out (R16F smoothstepped
			// crop) because em holds raw un-ramped |G| + luma at full base size while BLEND_BODY linearly samples edge.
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
			if (upscale.on)
			{
				// S9 (CF-2): upscale uses kP10gGrainLevel (never the private Laplacian partial sums), so run edge_out alone.
				const pl_shader_desc d[2] = { Sampled("em", em, false), Storage("edge_out", edge) };
				const pl_shader_var v[4] = {
					{ pl_var_vec2("origin"), origin, true },
					{ pl_var_vec2("region"), region, true },
					{ pl_var_float("edge_lo"), &settings.edgeLo, true },
					{ pl_var_float("edge_hi"), &settings.edgeHi, true } };
				if (!Compute(p->dispatch, "VideoProcessor adaptive upscale: edge", nullptr, MEASURE_EDGE_ONLY_BODY,
					d, 2, v, 4, gx, gy))
				{
					++failures;
					return unchanged;
				}
			}
			else
			{
				const pl_shader_desc d[3] = { Sampled("em", em, false), Storage("edge_out", edge),
					Storage("partial_out", partial) };
				const pl_shader_var v[5] = {
					{ pl_var_vec2("origin"), origin, true },
					{ pl_var_vec2("region"), region, true },
					{ pl_var_float("edge_lo"), &settings.edgeLo, true },
					{ pl_var_float("edge_hi"), &settings.edgeHi, true },
					{ pl_var_float("shadow_bias"), &settings.shadowBias, true } };
				// Shared memory: ad_sum[256] (vec4) + ad_tile[18][18] (float) = 5392 bytes.
				const size_t measureShmem = sizeof(float) * (256u * 4u + 18u * 18u);
				if (!Compute(p->dispatch, "VideoProcessor adaptive downscale: measure", MEASURE_HEADER, MEASURE_BODY,
					d, 3, v, 5, gx, gy, measureShmem))
				{
					++failures;
					return unchanged;
				}
			}

			// 3. The frame's grain term (downscale) or cut flag (upscale, S9) into the state (once per source frame).
			if (upscale.on)
			{
				const float advance = sequence != advancedSequence ? 1.0f : 0.0f;
				float cutIn = 0.0f;
				if (advance > 0.5f)
					cutIn = ResolveCut() ? 1.0f : 0.0f;
				const pl_shader_desc d[1] = { Storage("state_io", state, PL_DESC_ACCESS_READWRITE) };
				const pl_shader_var v[3] = {
					{ pl_var_float("advance"), &advance, true },
					{ pl_var_float("cut_in"), &cutIn, true },
					{ pl_var_float("grain_floor"), &settings.grainFloor, true } };
				if (!Compute(p->dispatch, "VideoProcessor adaptive upscale: cut state", nullptr, UPSCALE_STATE_BODY,
					d, 1, v, 3, 1, 1))
				{
					++failures;
					return unchanged;
				}
				if (advance > 0.5f)
				{
					advancedSequence = sequence;
					cutContinuous = true;
				}
				if (!UpdateMotionMap(p->dispatch, advance > 0.5f))
					++failures;
			}
			else
			{
				const float advance = sequence != advancedSequence ? 1.0f : 0.0f;
				// FIX-X5-CUT-P4 / C5: the cut event of this new source frame is the shared one (the scene product), asked once per advance.
				float cutIn = 0.0f;
				if (advance > 0.5f)
					cutIn = ResolveCut() ? 1.0f : 0.0f;
				const bool native = NativeStatsReadback();
				// Native: a ring slot for this source frame's statistics (none free: skipped, never
				// waited for); otherwise the one libplacebo buffer when it is free.
				const int statsSlot = native && advance > 0.5f ? statsSchedule.Claim(++statsFrames) : -1;
				const bool writeStats = native ? statsSlot >= 0 : advance > 0.5f && readback && !readbackPending;
				const float writeStatsF = writeStats ? 1.0f : 0.0f;
				const float total = static_cast<float>(w) * static_cast<float>(h);
				const float alpha = OnePole::AlphaForMs(frameSeconds * 1000.0f, settings.grainSmoothMs, OnePole::DtRule::AsGiven);
				pl_buffer_var outVar{};
				outVar.var = pl_var_vec4("ad_out");
				outVar.layout = pl_std430_layout(0, &outVar.var);
				pl_shader_desc d[6] = { Sampled("partial_in", partial, false),
					Storage("state_io", state, PL_DESC_ACCESS_READWRITE), pl_shader_desc{} };
				int numDescriptors = 2;
				if (native)
				{
					// The image is always bound (the shader text stays one); written only when a slot
					// was claimed (write_stats).
					d[2] = Storage("ad_stats_img", statsNative->Target(statsSlot >= 0 ? statsSlot : 0));
					numDescriptors = 3;
				}
				else if (readback)
				{
					d[2].desc.name = "ad_stats";
					d[2].desc.type = PL_DESC_BUF_STORAGE;
					d[2].desc.access = PL_DESC_ACCESS_WRITEONLY;
					d[2].binding.object = readback;
					d[2].buffer_vars = &outVar;
					d[2].num_buffer_vars = 1;
					d[2].memory = PL_MEMORY_COHERENT;
					numDescriptors = 3;
				}
				// X5-GRAIN-P10: the shared products (P10 N, P11 meanY and flat coverage) when supplied; else the
				// private Laplacian estimate (visible: LastGrainFromSharedProducts() false, the stage status line).
				// Gate cb-u1 r1 MUST 6: P10 N is in the source code domain, so it maps onto the ramp's Laplacian units only when
				// the measure domain is the gamma code domain (mode 0). A linear or HDR measure keeps the private estimate, visibly.
				const bool supplied = grainSource.Valid();
				const bool shared = supplied && domain.mode < 0.5f;
				grainDomainRefused = supplied && !shared;
				const float blockPx = static_cast<float>(grainSource.blockPx);
				const float codeScale = grainSource.codeToEightBit;
				const float cropLo[2] = { (std::min)(grainSource.sourceCrop.x0, grainSource.sourceCrop.x1),
					(std::min)(grainSource.sourceCrop.y0, grainSource.sourceCrop.y1) };
				const float cropHi[2] = { (std::max)(grainSource.sourceCrop.x0, grainSource.sourceCrop.x1),
					(std::max)(grainSource.sourceCrop.y0, grainSource.sourceCrop.y1) };
				if (shared)
				{
					d[3] = Sampled("p10_blocks", grainSource.p10Blocks, false);
					d[4] = Sampled("p11_s0", grainSource.p11Stats0, false);
					d[5] = Sampled("p11_s4", grainSource.p11Stats4, false);
				}
				const pl_shader_var v[13] = {
					{ pl_var_float("write_stats"), &writeStatsF, true },
					{ pl_var_float("advance"), &advance, true },
					{ pl_var_float("cut_in"), &cutIn, true },
					{ pl_var_float("total_pixels"), &total, true },
					{ pl_var_float("grain_lo"), &settings.grainLo, true },
					{ pl_var_float("grain_hi"), &settings.grainHi, true },
					{ pl_var_float("grain_floor"), &settings.grainFloor, true },
					{ pl_var_float("smooth_alpha"), &alpha, true },
					{ pl_var_float("shadow_bias"), &settings.shadowBias, true },
					{ pl_var_float("block_px"), &blockPx, true },
					{ pl_var_float("p10_scale"), &codeScale, true },
					{ pl_var_vec2("crop_lo"), cropLo, true },
					{ pl_var_vec2("crop_hi"), cropHi, true } };
				static const std::string p10Define = std::string("#define AD_P10 1\n#define ENERGY_PER_SIGMA ") +
					std::to_string(kEdgeEnergyPerSigma) + "\n";
				static const std::string finalImgHeader = std::string("#define AD_STATS_IMG 1\n") + FinalHeader();
				static const std::string finalP10Header = p10Define + FinalHeader();
				static const std::string finalImgP10Header = p10Define + finalImgHeader;
				const char* finalHeader = shared ? (native ? finalImgP10Header.c_str() : finalP10Header.c_str()) :
					(native ? finalImgHeader.c_str() : FinalHeader().c_str());
				// Shared memory: ad_total[256] (vec4) [+ ad_p10[256] (vec2) when AD_P10].
				const size_t finalShmem = sizeof(float) * 256u * (shared ? 6u : 4u);
				if (numDescriptors != 3 || !Compute(p->dispatch, "VideoProcessor adaptive downscale: grain",
					finalHeader, FinalBody().c_str(), d, shared ? 6 : 3, v, shared ? 13 : 8, 1, 1, finalShmem))
				{
					if (statsSlot >= 0)
						statsSchedule.Release(statsSlot);
					++failures;
					return unchanged;
				}
				grainFromShared = shared;
				if (statsSlot >= 0 && statsSlot < kStatsSlots)
					statsSlotBound[statsSlot] = shared;
				if (statsSlot >= 0)
					statsNative->QueueDeferred(statsSlot);   // this pass runs inside libplacebo's frame: the native copy follows the frame (NativeReadback.h)
				if (advance > 0.5f)
				{
					advancedSequence = sequence;
					cutContinuous = true;   // C5: the next ask covers the frames since this one
					if (writeStats && !native)
					{
						readbackPending = true;
						readbackBound = shared;
					}
				}
				// 4. 8-3: the map, after the scalar (it reads the cut flag).
				if (!UpdateMap(p->dispatch, advance > 0.5f))
					++failures;
				// The motion-adapted factor map (after the scalar: it reads the cut flag).
				if (!UpdateMotionMap(p->dispatch, advance > 0.5f))
					++failures;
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
		const bool first = resized || mapSequence == 0 || !mapReady || sequence != mapSequence + 1;
		const int next = 1 - mapIndex;
		const float firstF = first ? 1.0f : 0.0f;
		const float alpha = OnePole::AlphaForMs(frameSeconds * 1000.0f, settings.grainMapSmoothMs, OnePole::DtRule::AsGiven);
		const pl_shader_desc d[6] = { Sampled("field", gf.field, false), Sampled("grain_error", gf.error, false),
			Sampled("frame_trust", gf.frameTrust, false), Sampled("state", state, false),
			Sampled("map_in", map[mapIndex], false), Storage("map_out", map[next]) };
		const float fieldBlockPx = static_cast<float>(gf.fieldBlockPx > 0 ? gf.fieldBlockPx : 16);
		const float fieldVecScale = (gf.scaleToSourcePx > 0.0f && std::isfinite(gf.scaleToSourcePx)) ? gf.scaleToSourcePx : 1.0f;
		const pl_shader_var v[10] = {
			{ pl_var_float("min_trusted_share"), &gf.minTrustedShare, true },
			{ pl_var_float("first_map"), &firstF, true },
			{ pl_var_float("shadow_bias"), &settings.shadowBias, true },
			{ pl_var_float("temporal_to_spatial"), &kTemporalToSpatial, true },
			{ pl_var_float("grain_lo"), &settings.grainLo, true },
			{ pl_var_float("grain_hi"), &settings.grainHi, true },
			{ pl_var_float("grain_floor"), &settings.grainFloor, true },
			{ pl_var_float("smooth_alpha"), &alpha, true },
			{ pl_var_float("field_block_px"), &fieldBlockPx, true },
			{ pl_var_float("field_vec_scale"), &fieldVecScale, true } };
		if (!Compute(dispatch, "VideoProcessor adaptive downscale: grain map", NONFINITE_GLSL, MAP_BODY, d, 6, v, 10,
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
		const bool resized = !motionMap[0] || motionMap[0]->params.w != bw || motionMap[0]->params.h != bh;
		if (!Ensure(gpu, motionMap[0], bw, bh, 4, 32, false, false, hostReadableMap) ||
			!Ensure(gpu, motionMap[1], bw, bh, 4, 32, false, false, hostReadableMap))
		{
			motionReady = false;
			motionSourceCrop = pl_rect2df{};
			motionNls = NlsMaskMapping::Mapping{};
			motionState = MotionState::NoVectors;
			return false;
		}
		// A gap in the source sequence (the measure paused, a drop) starts over: the old map no
		// longer follows the content.
		const bool first = resized || motionSequence == 0 || !motionReady || sequence != motionSequence + 1;
		const int next = 1 - motionIndex;
		const float firstF = first ? 1.0f : 0.0f;
		float alphaAttack = 1.0f, alphaRelease = 1.0f;
		MotionAttackReleaseAlphas(frameSeconds, settings.motionSmoothMs, alphaAttack, alphaRelease);
		const float cropH = motion.sourceCrop.y1 - motion.sourceCrop.y0;
		const pl_shader_desc d[5] = { Sampled("field", motion.field, false), Sampled("frame_trust", motion.frameTrust, false),
			Sampled("state", state, false), Sampled("map_in", motionMap[motionIndex], false), Storage("map_out", motionMap[next]) };
		const float fieldBlockPx = static_cast<float>(motion.fieldBlockPx > 0 ? motion.fieldBlockPx : 16);
		const float fieldVecScale = (motion.scaleToSourcePx > 0.0f && std::isfinite(motion.scaleToSourcePx)) ? motion.scaleToSourcePx : 1.0f;
		// W23-NEON-M3: active crop block bounds [cropBlkLo, cropBlkHi] in field block coordinates.
		int cropBlkLo[2] = { 0, 0 };
		int cropBlkHi[2] = { (std::max)(0, bw - 1), (std::max)(0, bh - 1) };
		if (motion.sourceCrop.x1 > motion.sourceCrop.x0 && motion.sourceCrop.y1 > motion.sourceCrop.y0)
		{
			const int lx = (std::max)(0, (std::min)(bw - 1, static_cast<int>(std::floor(motion.sourceCrop.x0 / fieldBlockPx))));
			const int ly = (std::max)(0, (std::min)(bh - 1, static_cast<int>(std::floor(motion.sourceCrop.y0 / fieldBlockPx))));
			const int hx = (std::max)(lx, (std::min)(bw - 1, static_cast<int>(std::ceil(motion.sourceCrop.x1 / fieldBlockPx)) - 1));
			const int hy = (std::max)(ly, (std::min)(bh - 1, static_cast<int>(std::ceil(motion.sourceCrop.y1 / fieldBlockPx)) - 1));
			cropBlkLo[0] = lx; cropBlkLo[1] = ly;
			cropBlkHi[0] = hx; cropBlkHi[1] = hy;
		}
		const pl_shader_var v[13] = {
			{ pl_var_float("min_trusted_share"), &motion.minTrustedShare, true },
			{ pl_var_float("first_map"), &firstF, true },
			{ pl_var_float("crop_h"), &cropH, true },
			{ pl_var_float("frame_seconds"), &frameSeconds, true },
			{ pl_var_float("speed_lo"), &settings.motionSpeedLo, true },
			{ pl_var_float("speed_hi"), &settings.motionSpeedHi, true },
			{ pl_var_float("motion_floor"), &settings.motionFloor, true },
			{ pl_var_float("smooth_alpha_attack"), &alphaAttack, true },
			{ pl_var_float("smooth_alpha_release"), &alphaRelease, true },
			{ pl_var_float("field_block_px"), &fieldBlockPx, true },
			{ pl_var_float("field_vec_scale"), &fieldVecScale, true },
			{ pl_var_ivec2("crop_blk_lo"), cropBlkLo, true },
			{ pl_var_ivec2("crop_blk_hi"), cropBlkHi, true } };
		if (!Compute(dispatch, "VideoProcessor adaptive scaling: motion-adapted weights", MotionHeader().c_str(), MOTION_BODY, d, 5, v, 13,
			(bw + 15) / 16, (bh + 15) / 16))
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
		motionBlockPx = fieldBlockPx;
		motionNls = motion.nls;
		motionState = MotionState::Used;
		return true;
	}

	pl_hook_res Module::Blending(const pl_hook_params* p)
	{
		const pl_hook_res unchanged = Unchanged(p);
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
		const bool stabiliseWanted = (upscale.on ? settings.cnnResidualStabilise : settings.ssimResidualStabilise) &&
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
			residualPrevValid = false;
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
			residualPrevValid = false;   // GEM-W1B V3 MUST-2: no valid previous residual for this size/crop (repeats included)
		}
		residualW = w;
		residualH = h;
		const float prevValid = stabilise && readIndex >= 0 ? 1.0f : 0.0f;
		const float rsCrop[4] = { motion.sourceCrop.x0, motion.sourceCrop.y0,
			motion.sourceCrop.x1 - motion.sourceCrop.x0, motion.sourceCrop.y1 - motion.sourceCrop.y0 };
		const float rsAlpha = 1.0f / 3.0f;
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
			// Switch-over + M2 (grain-consumes-cb-u1): kP10gGrainLevel is in the source gamma code domain; refuse visibly on
			// linear/HDR measure domains (domain.mode >= 0.5f) so N_b is never silently mis-scaled, falling back to grain_floor.
			const bool grainLevelSupplied = upscale.on && grainLevel.level != nullptr;
			const bool grainPublished = grainLevelSupplied && domain.mode < 0.5f;
			publishedGrainUsed = grainPublished;
			publishedGrainDomainRefused = grainLevelSupplied && !grainPublished;
			if (grainPublished) d.push_back(Sampled("grain_level", grainLevel.level, false));   // RGBA32F: texelFetch only
			if (stabilise)
			{
				d.push_back(Sampled("rs_field", motion.field, false));
				d.push_back(Sampled("rs_trust", motion.frameTrust, false));
				// With no previous residual (rs_prev_valid 0) it is bound but not read.
				d.push_back(Sampled("rs_prev", residual[1 - writeIndex], true));
				d.push_back(Storage("rs_out", residual[writeIndex]));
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
				(motionFloor ? "#define AD_MOTION_FLOOR 1\n" : "") +
				(grainPublished ? "#define AD_GRAIN_PUBLISHED 1\n" : "") : std::string();
			const bool guard = stabilise && settings.residualGrainGuard;
			const std::string header = "#define AD_KW " + LumaWeightsGlsl(domain) + "\n" +
				std::string(NONFINITE_GLSL) + upHeader +
				(useMotion ? std::string("#define AD_MOTION 1\n") : std::string()) +
				(useMap ? std::string("#define AD_USE_MAP 1\n") : std::string()) +
				(anyNlsHelper ? nlsHeader : std::string()) +
				(stabilise ? (guard ? STABILISE_GUARD_DEFINE : STABILISE_DEFINE) : PLAIN_DEFINE);
			const float wBase = upscale.on ? upscale.wBase : settings.wBase;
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
			if (guard)
			{
				v.push_back({ pl_var_float("rs_noise"), &rsNoise, true });
				v.push_back({ pl_var_float("rs_linear"), &rsLinear, true });
				v.push_back({ pl_var_float("rs_grain_floor"), &rsGrainFloor, true });
				v.push_back({ pl_var_float("rs_trc"), &rsTransfer.mode, true });
				v.push_back({ pl_var_float("rs_a"), &rsTransfer.a, true });
				v.push_back({ pl_var_float("rs_b"), &rsTransfer.b, true });
				v.push_back({ pl_var_float("rs_g"), &rsTransfer.g, true });
			}
			const float mwCrop[4] = { motionSourceCrop.x0, motionSourceCrop.y0,
				motionSourceCrop.x1 - motionSourceCrop.x0, motionSourceCrop.y1 - motionSourceCrop.y0 };
			if (useMotion)
			{
				v.push_back({ pl_var_vec2("mw_src_size"), srcSize, true });
				v.push_back({ pl_var_vec4("mw_crop"), mwCrop, true });
				v.push_back({ pl_var_float("mw_block_px"), &mwBlockPxVal, true });
				v.push_back({ pl_var_float("motion_strength"), &motionStrength, true });
				v.push_back({ pl_var_float("mw_nls_active"), &mwNlsActive, true });
			}
			const float motionFloorValue = HybridBlend::MotionTerm(false, 1.0f, settings.motionFloor, motionStrength);
			if (motionFloor)
				v.push_back({ pl_var_float("motion_floor"), &motionFloorValue, true });
			const pl_rect2df& gc = grainLevel.sourceCrop;
			const float grainCrop[4] = { gc.x0, gc.y0, gc.x1 - gc.x0, gc.y1 - gc.y0 };
			const float grainLevelScale = GrainLevelEnergyScale(grainLevel.codeToEightBit);
			const float grainBlockPx = static_cast<float>(grainLevel.blockPx > 0 ? grainLevel.blockPx : 16);
			if (upscale.on)
				v.push_back({ pl_var_float("grain_floor"), &settings.grainFloor, true });   // published or not (the floor)
			if (grainPublished)
			{
				v.push_back({ pl_var_vec4("grain_crop"), grainCrop, true });
				v.push_back({ pl_var_float("grain_lo"), &settings.grainLo, true });
				v.push_back({ pl_var_float("grain_hi"), &settings.grainHi, true });
				v.push_back({ pl_var_float("grain_level_scale"), &grainLevelScale, true });
				v.push_back({ pl_var_float("grain_block_px"), &grainBlockPx, true });
				v.push_back({ pl_var_float("grain_nls_active"), &grainNlsActive, true });
			}
			if (!Compute(p->dispatch, upscale.on ? "VideoProcessor adaptive upscale: blend" : "VideoProcessor adaptive downscale: blend",
				header.c_str(), BLEND_BODY, d.data(), static_cast<int>(d.size()), v.data(), static_cast<int>(v.size()),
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
		else if (!repeat)
		{
			residualSequence = 0;
			residualPrevValid = false;
			residualCropValid = false;
			lastResidualCrop = pl_rect2df{};
		}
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

	// Legacy overload forwarding cleanly to the continuous shear-aware law (exact equivalence when shearSpeed == speed).
	float MotionTarget(bool frameTrusted, bool blockTrusted, float speed, float confidence, const Settings& s)
	{
		return MotionTarget(frameTrusted, speed, speed, blockTrusted ? confidence : 0.0f, s);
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

	// The one-pole's coefficient per source frame is OnePole::AlphaForMs(frameSeconds * 1000.0f, smoothMs, AsGiven) (1 = no smoothing).
	// One source frame of the map for one block: reset (first map, a cut, a resize) takes the target.
	float MotionStep(float previousAlongVector, float target, float alpha, bool reset)
	{
		const float tgt = MotionSanitizeUnit(target);
		if (reset || !std::isfinite(previousAlongVector))
			return tgt;
		const float prev = MotionSanitizeUnit(previousAlongVector);
		const float a = MotionSanitizeUnit(alpha);
		return prev + (tgt - prev) * a;
	}
}
