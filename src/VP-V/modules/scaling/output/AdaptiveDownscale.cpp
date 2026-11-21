#include <pch.h>
#include "AdaptiveDownscale.h"
#include <GeneralRateLog.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/filters.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/sampling.h>

#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/OnePole.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>
#include <VP-V/modules/motion/consumers/OcclusionMaskHook.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/grain_split/GrainCameraRefine.h>
#include <VP-V/modules/motion/estimation/global_model/CameraAccessorGlsl.h>
#include <VP-V/modules/drive/led_measure/NativeReadback.h>

#include <algorithm>
#include <vector>
#include <cmath>
#include <cstdio>

namespace AdaptiveDownscale
{
	namespace
	{
		// Luma in 8-bit codes of the encoded picture (a linear PREKERNEL is
		// re-encoded with 1/2.2 so the code thresholds mean the same in both
		// light domains), edges, and per-workgroup sums for the grain term. That 1/2.2
		// is a fixed reference domain for the edge / grain thresholds (they were tuned in
		// it), not a claim about the source; the residual guard's noise limit, which is in
		// the source's own codes, uses the source transfer (GuardTransfer).
		// Bug hunt 33 F3 / F4: AD_KW = the source's luma weights; AD_HDR = a PQ / HLG picture
		// decoded to relative linear first (MeasureDomain; CPU mirror MeasureLumaCode).
		const char* const MEASURE_HEADER = R"GLSL(
shared vec4 ad_sum[256];
#ifdef AD_HDR
float ad_lin(float c)
{
    c = max(c, 0.0);
    if (ad_trc < 1.5) {
        float e = pow(c, 1.0 / 78.84375);
        float n = max(e - 0.8359375, 0.0) / (18.8515625 - 18.6875 * e);
        return pow(n, 1.0 / 0.1593017578125) * (10000.0 / 203.0);
    }
    float x = (1.0 - ad_b) * c + ad_b;
    float s = (x <= 0.5 ? 4.0 * x * x : exp((x - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
    return ad_a * pow(max(s, 0.0), ad_g);
}
#endif
float ad_luma(ivec2 p)
{
    ivec2 sz = textureSize(src, 0);
    vec3 c = texelFetch(src, clamp(p, ivec2(0), sz - ivec2(1)), 0).rgb;
#ifdef AD_HDR
    c = vec3(ad_lin(c.r), ad_lin(c.g), ad_lin(c.b));
#endif
    float y = dot(c, AD_KW);
    if (linear_in > 0.5)
        y = sign(y) * pow(abs(y), 1.0 / 2.2);
    return y * 255.0;
}
)GLSL";

		const char* const MEASURE_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
uint li = gl_LocalInvocationIndex;
vec4 v = vec4(0.0);
if (q.x < int(region.x) && q.y < int(region.y)) {
    ivec2 p = ivec2(origin) + q;
    float a = ad_luma(p + ivec2(-1, -1)), b = ad_luma(p + ivec2(0, -1)), c = ad_luma(p + ivec2(1, -1));
    float d = ad_luma(p + ivec2(-1, 0)), e = ad_luma(p), f = ad_luma(p + ivec2(1, 0));
    float g = ad_luma(p + ivec2(-1, 1)), h = ad_luma(p + ivec2(0, 1)), k = ad_luma(p + ivec2(1, 1));
    float gx = (c + 2.0 * f + k) - (a + 2.0 * d + g);
    float gy = (g + 2.0 * h + k) - (a + 2.0 * b + c);
    float grad = length(vec2(gx, gy)) * 0.25;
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

		// One workgroup: the frame's totals, the ramp, the smoothing and the
		// cut snap, into the persistent state (r grain_scale, g mean(1 - edge),
		// b unused (0; the frame's mean luma is the P4 APL, read on the CPU), a initialised).
		// The cut is the shared cut event (cut_in: the skeleton scene product's delivered cut, AdaptiveDownscaleCut.h).
		const char* const FINAL_HEADER = R"GLSL(
shared vec4 ad_total[256];
)GLSL";

		const char* const FINAL_BODY_A = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 n = textureSize(partial_in, 0);
vec4 acc = vec4(0.0);
for (int idx = int(li); idx < n.x * n.y; idx += 256)
    acc += texelFetch(partial_in, ivec2(idx % n.x, idx / n.x), 0);
ad_total[li] = acc;
barrier();
for (uint s = 128u; s > 0u; s >>= 1u) {
    if (li < s)
        ad_total[li] += ad_total[li + s];
    barrier();
}
if (li == 0u && advance > 0.5) {
    vec4 t = ad_total[0];
    float energy = t.x / max(t.y, 1.0);
    float free_mean = t.z / max(total_pixels, 1.0);
    float target = mix(grain_floor, 1.0, 1.0 - smoothstep(grain_lo, grain_hi, energy));
    vec4 prev = imageLoad(state_io, ivec2(0));
)GLSL";

		// A cut: the state was never initialised (first frame) or the shared cut event (the scene product's delivered cut) says so.
		const char* const FINAL_BODY_B = R"GLSL(    bool cut = prev.a < 0.5 || cut_in > 0.5;
    float scale = cut ? target : mix(prev.r, target, smooth_alpha);
    // a: 1 initialised, 2 = a cut on this frame (the grain map resets too).
    imageStore(state_io, ivec2(0), vec4(scale, free_mean, 0.0, cut ? 2.0 : 1.0));
    if (write_stats > 0.5) {
#ifdef AD_STATS_IMG
        imageStore(ad_stats_img, ivec2(0), vec4(scale, free_mean, 0.0, 1.0));
#else
        ad_out = vec4(scale, free_mean, 0.0, 1.0);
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
    vec2 c = (vec2(b) + vec2(0.5)) * 16.0;
    vec2 pc = trusted ? c - f.xy : c;
    ivec2 pb = clamp(ivec2(floor(pc / 16.0)), ivec2(0), blocks - ivec2(1));
    vec4 prev = texelFetch(map_in, pb, 0);
    float wgt = max(mix(1.0, 2.0 * (1.0 - clamp(ge.g / 255.0, 0.0, 1.0)), shadow_bias), 0.0);
    float energy = ge.r * temporal_to_spatial * wgt;
    float target = mix(grain_floor, 1.0, 1.0 - smoothstep(grain_lo, grain_hi, energy));
    vec4 o;
    if (!trusted)
        o = vec4(reset ? 1.0 : texelFetch(map_in, b, 0).r, 0.0, 0.0, 1.0);
    else if (reset || prev.a < 0.5)
        o = vec4(target, 1.0, 0.0, 1.0);
    else
        o = vec4(mix(prev.r, target, smooth_alpha), 1.0, 0.0, 1.0);
    imageStore(map_out, b, o);
}
)GLSL";

		// K5-2: the map pass with the camera-compensated previous position (GrainCameraRefine::GlslText). The ONLY difference from
		// MAP_BODY is the previous-centre line; built from MAP_BODY so the two cannot drift. Used only while camera_use_grain is on
		// and P8 is on time; the off path never builds this text (its shader and cache key are today's).
		const std::string& MapBodyCamera()
		{
			static const std::string body = []() {
				std::string t = MAP_BODY;
				const std::string from = "vec2 pc = trusted ? c - f.xy : c;";
				const std::string to = "bool cam_comp; vec2 pc = gcr_prev_centre(b, c, trusted ? f.xy : vec2(0.0), cam_comp);";
				const size_t at = t.find(from);
				if (at == std::string::npos)
					return std::string();   // audit S1: no match = no camera variant (empty); the caller then counts it as late
				t.replace(at, from.size(), to);
				return t;
			}();
			return body;
		}

		const std::string& MapHeaderCamera()
		{
			static const std::string header = std::string("#define camera_grid ivec2(camera_grid_w, camera_grid_h)\n") +
				CameraModel::CameraFieldVectorGlsl() + GrainCameraRefine::GlslText(true);
			return header;
		}

		// Motion-adapted blend (owner 2026-10-31): the factor per block, once per source frame.
		// A trusted block of a trusted frame ramps from 1 (steady) to the floor (fast) by its
		// speed in picture heights per second; an untrusted one targets the floor; the one-pole
		// follows the block's vector like the grain map; a cut (the scalar's flag) or the first
		// map takes the target. CPU mirror: MotionTarget / MotionStep (AdaptiveDownscale.h).
		const char* const MOTION_BODY = R"GLSL(
ivec2 b = ivec2(gl_GlobalInvocationID.xy);
ivec2 blocks = imageSize(map_out);
if (b.x < blocks.x && b.y < blocks.y) {
    vec4 f = texelFetch(field, b, 0);
    bool frame_ok = texelFetch(frame_trust, ivec2(0), 0).r >= min_trusted_share;
    bool trusted = frame_ok && f.z > 0.5;
    float fl = clamp(motion_floor, 0.0, 1.0);
    float speed = length(f.xy) / max(crop_h, 1e-3) / max(frame_seconds, 1e-6);
    float t = speed_hi > speed_lo ? clamp((speed - speed_lo) / (speed_hi - speed_lo), 0.0, 1.0) : (speed < speed_lo ? 0.0 : 1.0);
    float ramp = t * t * (3.0 - 2.0 * t);
    float target = trusted ? fl + (1.0 - fl) * (1.0 - ramp) : fl;
    vec2 c = (vec2(b) + vec2(0.5)) * 16.0;
    vec2 pc = trusted ? c - f.xy : c;
    ivec2 pb = clamp(ivec2(floor(pc / 16.0)), ivec2(0), blocks - ivec2(1));
    float prev = texelFetch(map_in, pb, 0).r;
    bool reset = first_map > 0.5 || texelFetch(state, ivec2(0), 0).a > 1.5;
    float o = reset ? target : mix(prev, target, smooth_alpha);
    imageStore(map_out, b, vec4(o, trusted ? 1.0 : 0.0, 0.0, 1.0));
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
    vec2 s = src_origin + (vec2(q) + vec2(0.5)) * src_per_dst;
    float e = texture(edge, (s - edge_origin) / vec2(textureSize(edge, 0))).r;
    float g = texelFetch(state, ivec2(0), 0).r;
#ifdef AD_USE_MAP
    {
        vec2 u = (s - src_origin) / src_size;   // 0..1 over the source crop
        if (nls_active > 0.5)
            u = clamp(vec2(nls_coordinate(u.x, nls_scale.x, nls_protect.x),
                           nls_coordinate(u.y, nls_scale.y, nls_protect.y)), vec2(0.0), vec2(1.0));
        vec2 sp = crop.xy + u * crop.zw;          // source pixels of the whole frame
        ivec2 msize = textureSize(grain_map, 0);
        vec2 gpos = sp / 16.0 - vec2(0.5);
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
    // between block centres (no hard block edges).
    float mf = 1.0;
    {
        vec2 mu = (s - src_origin) / mw_src_size;
        vec2 msp = mw_crop.xy + mu * mw_crop.zw;
        ivec2 mwsz = textureSize(motion_map, 0);
        vec2 mpos = msp / 16.0 - vec2(0.5);
        ivec2 m0 = ivec2(floor(mpos));
        vec2 mt = mpos - vec2(m0);
        float macc = 0.0;
        for (int y = 0; y <= 1; y++)
            for (int x = 0; x <= 1; x++)
                macc += (x == 1 ? mt.x : 1.0 - mt.x) * (y == 1 ? mt.y : 1.0 - mt.y) *
                    texelFetch(motion_map, clamp(m0 + ivec2(x, y), ivec2(0), mwsz - ivec2(1)), 0).r;
        mf = clamp(macc, 0.0, 1.0);
    }
#endif
#ifdef AD_UPSCALE
    // 8b: grain only; the CNN branch is the base (its chroma stays), luma
    // pulled toward the faithful branch by 1 - w.
    float w = clamp(w_base * g, 0.0, 1.0);
    float ga = g;   // the strength handed to SSimSuperRes
#ifdef AD_MOTION
    w *= mf;
    ga *= mf;
#endif
#ifdef AD_FAITHFUL_ONLY
    // 8b one-axis: faithful branch only, and no SuperRes correction.
    w = 0.0;
    ga = 0.0;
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
}
)GLSL";

		// Stage 12 §2c / S8-1: the luma residual (this output minus the faithful
		// branch) held along the trusted motion - the previous frame's residual
		// where this content was (source pixels of the field, mapped into the
		// hooked picture and the output) - a one-pole; the faithful part is
		// untouched; untrusted blocks, a failed frame trust or no previous
		// residual: this frame's own.
		const char* const STABILISE_DEFINE = R"GLSL(
#define STABILISE_AND_STORE { \
    const vec3 kr = AD_KW; \
    float r = dot(o.rgb, kr) - dot(fa.rgb, kr); \
    float rs = r; \
    vec2 sps = rs_crop.xy + (s - src_origin) / src_size * rs_crop.zw; \
    ivec2 fsz = textureSize(rs_field, 0); \
    vec4 f = texelFetch(rs_field, clamp(ivec2(floor(sps / 16.0)), ivec2(0), fsz - ivec2(1)), 0); \
    bool frame_ok = texelFetch(rs_trust, ivec2(0), 0).r >= rs_min_share; \
    if (rs_prev_valid > 0.5 && frame_ok && f.z > 0.5) { \
        vec2 sprev = s - f.xy * src_size / rs_crop.zw; \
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
        float n = max(e - 0.8359375, 0.0) / (18.8515625 - 18.6875 * e);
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
    vec4 f = texelFetch(rs_field, clamp(ivec2(floor(sps / 16.0)), ivec2(0), fsz - ivec2(1)), 0); \
    bool frame_ok = texelFetch(rs_trust, ivec2(0), 0).r >= rs_min_share; \
    if (rs_prev_valid > 0.5 && frame_ok && f.z > 0.5) { \
        vec2 sprev = s - f.xy * src_size / rs_crop.zw; \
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
			int numVariables, int groupsX, int groupsY)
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

	void Module::Release()
	{
		if (gpu)
		{
			// The residual pair too (found 2026-10-31: it outlived Release and a new GPU recreated
			// it through the old one's texture).
			for (pl_tex* tex : { &faithful, &faithfulMid, &lowres, &edge, &partial, &state, &map[0], &map[1], &motionMap[0], &motionMap[1],
				&residual[0], &residual[1] })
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
		if (polarLut)
			pl_shader_obj_destroy(&polarLut);
		for (pl_shader_obj& lut : orthoLut)
			if (lut)
				pl_shader_obj_destroy(&lut);
		faithful = faithfulMid = lowres = edge = partial = state = map[0] = map[1] = motionMap[0] = motionMap[1] = nullptr;
		residual[0] = residual[1] = nullptr;
		residualIndex = 0;
		residualPrevValid = false;
		residualSequence = 0;
		residualW = residualH = 0;
		motionIndex = 0;
		motionReady = false;
		motionSequence = 0;
		motionState = MotionState::Off;
		upscaleRatio = 0;
		mapIndex = 0;
		mapReady = false;
		mapSequence = 0;
		mapState = MapState::Off;
		grainField = GrainField();
		readback = nullptr;
		readbackPending = false;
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
		frameSeconds = GeneralRate::NoteFallback(fallback, seconds > 0.0f, "adaptive downscale frame time", 24.0) ?
			seconds : 1.0f / 24.0f;
	}

	GuardTransferParams GuardTransfer(const pl_color_space& source)
	{
		GuardTransferParams t;
		float cspMin = 0.0f, cspMax = 1.0f;
		pl_nominal_luma_params luma{};
		luma.color = &source;
		luma.metadata = PL_HDR_METADATA_HDR10;
		luma.scaling = PL_HDR_NORM;
		luma.out_min = &cspMin;
		luma.out_max = &cspMax;
		pl_color_space_nominal_luma_ex(&luma);
		if (!(cspMax > 0.0f)) cspMax = 1.0f;
		switch (source.transfer)
		{
		case PL_COLOR_TRC_LINEAR:
			t.g = 1.0f;
			break;
		case PL_COLOR_TRC_BT_1886:
		{
			const float lb = std::pow((std::max)(cspMin, 0.0f), 1.0f / 2.4f);
			const float lw = std::pow(cspMax, 1.0f / 2.4f);
			t.a = std::pow((std::max)(lw - lb, 1e-6f), 2.4f);
			t.b = lb / (std::max)(lw - lb, 1e-6f);
			t.g = 2.4f;
			break;
		}
		case PL_COLOR_TRC_GAMMA18: t.g = 1.8f; t.a = cspMax - cspMin; break;
		case PL_COLOR_TRC_GAMMA20: t.g = 2.0f; t.a = cspMax - cspMin; break;
		case PL_COLOR_TRC_GAMMA24: t.g = 2.4f; t.a = cspMax - cspMin; break;
		case PL_COLOR_TRC_GAMMA26: t.g = 2.6f; t.a = cspMax - cspMin; break;
		case PL_COLOR_TRC_GAMMA28: t.g = 2.8f; t.a = cspMax - cspMin; break;
		case PL_COLOR_TRC_PQ:
			t.mode = 1.0f;
			break;
		case PL_COLOR_TRC_HLG:
		{
			const float hlgRef = 1000.0f / PL_COLOR_SDR_WHITE;
			t.mode = 2.0f;
			t.a = cspMax;
			t.g = 1.2f * std::pow(1.111f, std::log2(cspMax / hlgRef));
			t.b = std::sqrt(3.0f * std::pow((std::max)(cspMin, 0.0f) / cspMax, 1.0f / t.g));
			break;
		}
		default:   // unknown, gamma 2.2, sRGB, the log curves: gamma 2.2
			t.g = 2.2f;
			t.a = (std::max)(cspMax - cspMin, 1e-6f);
			break;
		}
		if (!(t.a > 0.0f)) t.a = 1.0f;
		return t;
	}

	MeasureDomain MeasureDomainFor(const pl_color_space& hooked, enum pl_color_system system,
		enum pl_color_primaries primaries)
	{
		MeasureDomain d;
		double k[3];
		DetailPulse::LumaWeights(system, primaries, k);
		for (int i = 0; i < 3; ++i) d.w[i] = static_cast<float>(k[i]);
		d.bt709 = k[0] == LumaCoeff::kBt709Kr && k[2] == LumaCoeff::kBt709Kb;
		if (hooked.transfer == PL_COLOR_TRC_LINEAR)
			d.mode = 1.0f;
		else if (hooked.transfer == PL_COLOR_TRC_PQ || hooked.transfer == PL_COLOR_TRC_HLG)
		{
			d.mode = 2.0f;
			d.transfer = GuardTransfer(hooked);
		}
		return d;
	}

	std::string LumaWeightsGlsl(const MeasureDomain& d)
	{
		if (d.bt709)
			return VP_LUMA_BT709_VEC3_TEXT;
		char text[96];
		snprintf(text, sizeof(text), "vec3(%.9g, %.9g, %.9g)", d.w[0], d.w[1], d.w[2]);
		return text;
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
		auto take = [this](const float values[4])
		{
			stats.valid = true;
			stats.grainScale = values[0];
			stats.meanW = upscale.on ? upscale.wBase * values[0] : settings.wBase * values[1] * values[0];
			stats.meanLuma = lastApl > 0.0f ? lastApl : 0.0f;   // the P4 APL of the newest advanced frame (not a private mean)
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
				take(values);
				statsSchedule.Release(slot);
			}
			return;
		}
		if (!readbackPending || !gpu || !readback || pl_buf_poll(gpu, readback, 0))
			return;
		float values[4] = {};
		if (pl_buf_read(gpu, readback, 0, values, sizeof(values)))
			take(values);
		readbackPending = false;
	}

	pl_hook_res Module::Measuring(const pl_hook_params* p)
	{
		const pl_hook_res unchanged = Unchanged(p);
		active = false;
		upscaleRatio = 0;
		motionState = MotionState::Off;   // set again by UpdateMotionMap when the measure runs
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
			const float nativeH = upscale.nativeHeight;
			const float nativeW = upscale.nativeWidth;
			const float rh = nativeH > 0.0f ? (sy1 - sy0) / nativeH : 0.0f;
			const float rw = nativeW > 0.0f ? (sx1 - sx0) / nativeW : rh;
			ratio = std::fabs(rh - 1.0f) < 0.01f && std::fabs(rw - 1.0f) < 0.01f ? 1 :
				(std::fabs(rh - 2.0f) < 0.01f && std::fabs(rw - 2.0f) < 0.01f ? 2 : 0);
			const bool upscales = nativeH + 0.5f < static_cast<float>(dh) ||
				(nativeW > 0.0f && nativeW + 0.5f < static_cast<float>(dw));
			if (ratio == 0 || !upscales)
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
		// GEM-W1B V3 MUST-6: fbo_float32 switched off: the 32-bit textures are kept by Ensure's ">= depth"
		// rule, so recreate them once on the toggle (not every frame: the per-frame state rationale above).
		if (pictureWas32 && !settings.float32Picture)
		{
			if (faithful) pl_tex_destroy(gpu, &faithful);
			if (faithfulMid) pl_tex_destroy(gpu, &faithfulMid);
		}
		pictureWas32 = settings.float32Picture;
		halfFloatPicture = false;
		if (!EnsurePicture(gpu, faithful, dw, dh, settings.float32Picture, &halfFloatPicture) || !Ensure(gpu, edge, w, h, 1, 16, false, true) ||
			!Ensure(gpu, partial, gx, gy, 4, 32, false, false) || !Ensure(gpu, state, 1, 1, 4, 32, false, false))
		{
			++failures;
			return unchanged;
		}
		if (!readback && !NativeStatsReadback())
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
		if (settings.faithfulOrtho || (settings.faithfulAuto && unequal))
		{
			if (!EnsurePicture(gpu, faithfulMid, w, dh, settings.float32Picture, &halfFloatPicture))
			{
				++failures;
				return unchanged;
			}
			for (int pass = 0; pass < 2; ++pass)
			{
				pl_shader sh = pl_dispatch_begin(p->dispatch);
				pl_sample_src src{};
				src.components = 4;
				if (pass == 0)
				{
					// Vertical: whole source columns ox..ox+w, rows to dh.
					src.tex = base;
					src.rect = { static_cast<float>(ox), sy0, static_cast<float>(ox + w), sy1 };
					src.new_w = w;
					src.new_h = dh;
				}
				else
				{
					src.tex = faithfulMid;
					src.rect = { sx0 - ox, 0.0f, sx1 - ox, static_cast<float>(dh) };
					src.new_w = dw;
					src.new_h = dh;
				}
				pl_sample_filter_params filter{};
				filter.filter = pl_filter_lanczos;
				filter.antiring = settings.antiring;
				filter.lut = &orthoLut[pass];
				pl_dispatch_params dp{};
				dp.shader = &sh;
				dp.target = pass == 0 ? faithfulMid : faithful;
				if (!pl_shader_sample_ortho2(sh, &src, &filter) || !pl_dispatch_finish(p->dispatch, &dp))
				{
					if (sh)
						pl_dispatch_abort(p->dispatch, &sh);
					++failures;
					return unchanged;
				}
			}
		}
		else
		{
			pl_shader sh = pl_dispatch_begin(p->dispatch);
			pl_sample_src src{};
			src.tex = base;
			src.rect = { sx0, sy0, sx1, sy1 };
			src.new_w = dw;
			src.new_h = dh;
			src.components = 4;
			pl_sample_filter_params filter{};
			filter.filter = pl_filter_ewa_lanczossharp;
			filter.antiring = settings.antiring;
			filter.lut = &polarLut;
			pl_dispatch_params dp{};
			dp.shader = &sh;
			dp.target = faithful;
			if (!pl_shader_sample_polar(sh, &src, &filter) || !pl_dispatch_finish(p->dispatch, &dp))
			{
				if (sh)
					pl_dispatch_abort(p->dispatch, &sh);
				++failures;
				return unchanged;
			}
		}

		// 2. Edges and the per-workgroup grain sums (bug hunt 33 F3 / F4: the source's luma
		// weights; HDR decoded to relative linear, then the 2.2 reference as a linear picture).
		const pl_color_system lumaSystem = p->orig_repr ? p->orig_repr->sys : p->repr.sys;
		const pl_color_primaries lumaPrimaries = p->orig_color ? p->orig_color->primaries : p->color.primaries;
		domain = MeasureDomainFor(p->color, lumaSystem, lumaPrimaries);
		const float linearIn = domain.mode > 0.5f ? 1.0f : 0.0f;
		const bool hdrDecode = domain.mode > 1.5f;
		const std::string measureHeader = "#define AD_KW " + LumaWeightsGlsl(domain) + "\n" +
			(hdrDecode ? "#define AD_HDR 1\n" : "") + MEASURE_HEADER;
		const float origin[2] = { static_cast<float>(ox), static_cast<float>(oy) };
		const float region[2] = { static_cast<float>(w), static_cast<float>(h) };
		{
			const pl_shader_desc d[3] = { Sampled("src", base, false), Storage("edge_out", edge),
				Storage("partial_out", partial) };
			const pl_shader_var v[10] = {
				{ pl_var_float("linear_in"), &linearIn, true },
				{ pl_var_vec2("origin"), origin, true },
				{ pl_var_vec2("region"), region, true },
				{ pl_var_float("edge_lo"), &settings.edgeLo, true },
				{ pl_var_float("edge_hi"), &settings.edgeHi, true },
				{ pl_var_float("shadow_bias"), &settings.shadowBias, true },
				{ pl_var_float("ad_trc"), &domain.transfer.mode, true },
				{ pl_var_float("ad_a"), &domain.transfer.a, true },
				{ pl_var_float("ad_b"), &domain.transfer.b, true },
				{ pl_var_float("ad_g"), &domain.transfer.g, true } };
			if (!Compute(p->dispatch, "VideoProcessor adaptive downscale: measure", measureHeader.c_str(), MEASURE_BODY,
				d, 3, v, hdrDecode ? 10 : 6, gx, gy))
			{
				++failures;
				return unchanged;
			}
		}

		// 3. The frame's grain term into the state (once per source frame).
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
			pl_shader_desc d[3] = { Sampled("partial_in", partial, false),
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
			const pl_shader_var v[8] = {
				{ pl_var_float("write_stats"), &writeStatsF, true },
				{ pl_var_float("advance"), &advance, true },
				{ pl_var_float("cut_in"), &cutIn, true },
				{ pl_var_float("total_pixels"), &total, true },
				{ pl_var_float("grain_lo"), &settings.grainLo, true },
				{ pl_var_float("grain_hi"), &settings.grainHi, true },
				{ pl_var_float("grain_floor"), &settings.grainFloor, true },
				{ pl_var_float("smooth_alpha"), &alpha, true } };
			static const std::string finalImgHeader = std::string("#define AD_STATS_IMG 1\n") + FINAL_HEADER;
			if (numDescriptors != 3 || !Compute(p->dispatch, "VideoProcessor adaptive downscale: grain",
				native ? finalImgHeader.c_str() : FINAL_HEADER, FinalBody().c_str(), d, numDescriptors, v, 8, 1, 1))
			{
				if (statsSlot >= 0)
					statsSchedule.Release(statsSlot);
				++failures;
				return unchanged;
			}
			if (statsSlot >= 0)
				statsNative->QueueDeferred(statsSlot);   // this pass runs inside libplacebo's frame: the native copy follows the frame (NativeReadback.h)
			if (advance > 0.5f)
			{
				advancedSequence = sequence;
				cutContinuous = true;   // C5: the next ask covers the frames since this one
				if (writeStats && !native)
					readbackPending = true;
			}
			// 4. 8-3: the map, after the scalar (it reads the cut flag).
			if (!UpdateMap(p->dispatch, advance > 0.5f))
				++failures;
			// The motion-adapted factor map (after the scalar: it reads the cut flag).
			if (!UpdateMotionMap(p->dispatch, advance > 0.5f))
				++failures;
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
			mapState = MapState::NoField;
			return false;
		}
		const bool first = resized || mapSequence == 0;
		const int next = 1 - mapIndex;
		const float firstF = first ? 1.0f : 0.0f;
		const float alpha = OnePole::AlphaForMs(frameSeconds * 1000.0f, settings.grainMapSmoothMs, OnePole::DtRule::AsGiven);
		// K5-2: the camera variant needs P8 on time on the map's own block grid (RefineFrame's gridOk); wanted but not: the
		// uncompensated variant (today's), counted and shown as "grain: camera late". Not wanted: nothing changes.
		const CameraGrain& cg = cameraGrain;
		// Audit S1: a variant text that did not build (empty) is a late frame, never "compensated".
		const bool cameraVariant = cg.wanted && cg.labels && cg.gridW == bw && cg.gridH == bh && !MapBodyCamera().empty();
		const pl_shader_desc d[7] = { Sampled("field", gf.field, false), Sampled("grain_error", gf.error, false),
			Sampled("frame_trust", gf.frameTrust, false), Sampled("state", state, false),
			Sampled("map_in", map[mapIndex], false), Storage("map_out", map[next]),
			cameraVariant ? Sampled("camera_model", cg.labels, false) : pl_shader_desc{} };
		const int cameraEnabled = 1;
		const pl_shader_var v[15] = {
			{ pl_var_float("min_trusted_share"), &gf.minTrustedShare, true },
			{ pl_var_float("first_map"), &firstF, true },
			{ pl_var_float("shadow_bias"), &settings.shadowBias, true },
			{ pl_var_float("temporal_to_spatial"), &kTemporalToSpatial, true },
			{ pl_var_float("grain_lo"), &settings.grainLo, true },
			{ pl_var_float("grain_hi"), &settings.grainHi, true },
			{ pl_var_float("grain_floor"), &settings.grainFloor, true },
			{ pl_var_float("smooth_alpha"), &alpha, true },
			{ pl_var_int("camera_enabled"), &cameraEnabled, true },
			{ pl_var_float("camera_weight"), &cg.weight, true },
			{ pl_var_int("camera_prefer"), &cg.prefer, true },
			{ pl_var_float("camera_abs_thr"), &cg.absThr, true },
			{ pl_var_float("camera_rel_thr"), &cg.relThr, true },
			{ pl_var_int("camera_grid_w"), &cg.gridW, true },
			{ pl_var_int("camera_grid_h"), &cg.gridH, true } };
		if (!Compute(dispatch, cameraVariant ? "VideoProcessor adaptive downscale: grain map (camera)" : "VideoProcessor adaptive downscale: grain map",
			cameraVariant ? MapHeaderCamera().c_str() : nullptr, cameraVariant ? MapBodyCamera().c_str() : MAP_BODY,
			d, cameraVariant ? 7 : 6, v, cameraVariant ? 15 : 8, (bw + 15) / 16, (bh + 15) / 16))
		{
			mapReady = false;
			mapState = MapState::NoField;
			if (cameraVariant)
			{
				cameraGrainState = CameraGrainState::Late;   // the pass failed: counted with the misses, never silent
				++cameraGrainLate;
			}
			return false;
		}
		if (!cg.wanted)
			cameraGrainState = CameraGrainState::Off;
		else if (cameraVariant)
		{
			cameraGrainState = CameraGrainState::Compensated;
			++cameraGrainFrames;
		}
		else
		{
			cameraGrainState = CameraGrainState::Late;
			++cameraGrainLate;
		}
		mapVariantStamp = GrainCameraRefine::VariantStamp(cameraVariant ? GrainCameraRefine::Variant::Camera : GrainCameraRefine::Variant::Uncompensated);
		mapIndex = next;
		mapReady = true;
		mapSequence = sequence;
		mapState = MapState::Used;
		return true;
	}

	bool Module::UpdateMotionMap(pl_dispatch dispatch, bool advance)
	{
		const bool fieldPresent = motion.field && motion.frameTrust &&
			motion.sourceCrop.y1 > motion.sourceCrop.y0 && motion.sourceCrop.x1 > motion.sourceCrop.x0;
		if (!settings.motionAdaptive)
		{
			motionReady = false;
			motionSequence = 0;
			motionState = MotionState::Off;
			return true;
		}
		if (!fieldPresent)
		{
			// No vectors for this frame (none running, NLS, a discontinuity): factor 1 (today's
			// blend), visible as "no vectors"; the map starts over when they come back.
			if (advance)
			{
				motionReady = false;
				motionSequence = 0;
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
			motionState = MotionState::NoVectors;
			return false;
		}
		// A gap in the source sequence (the measure paused, a drop) starts over: the old map no
		// longer follows the content.
		const bool first = resized || motionSequence == 0 || !motionReady || sequence != motionSequence + 1;
		const int next = 1 - motionIndex;
		const float firstF = first ? 1.0f : 0.0f;
		const float alpha = OnePole::AlphaForMs(frameSeconds * 1000.0f, settings.motionSmoothMs, OnePole::DtRule::AsGiven);
		const float cropH = motion.sourceCrop.y1 - motion.sourceCrop.y0;
		const pl_shader_desc d[5] = { Sampled("field", motion.field, false), Sampled("frame_trust", motion.frameTrust, false),
			Sampled("state", state, false), Sampled("map_in", motionMap[motionIndex], false), Storage("map_out", motionMap[next]) };
		const pl_shader_var v[8] = {
			{ pl_var_float("min_trusted_share"), &motion.minTrustedShare, true },
			{ pl_var_float("first_map"), &firstF, true },
			{ pl_var_float("crop_h"), &cropH, true },
			{ pl_var_float("frame_seconds"), &frameSeconds, true },
			{ pl_var_float("speed_lo"), &settings.motionSpeedLo, true },
			{ pl_var_float("speed_hi"), &settings.motionSpeedHi, true },
			{ pl_var_float("motion_floor"), &settings.motionFloor, true },
			{ pl_var_float("smooth_alpha"), &alpha, true } };
		if (!Compute(dispatch, "VideoProcessor adaptive scaling: motion-adapted weights", nullptr, MOTION_BODY, d, 5, v, 8,
			(bw + 15) / 16, (bh + 15) / 16))
		{
			motionReady = false;
			motionState = MotionState::NoVectors;
			return false;
		}
		motionIndex = next;
		motionReady = true;
		motionSequence = sequence;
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
		const bool useMap = mapState == MapState::Used && mapReady && mapSequence == sequence;
		const float srcSize[2] = { srcRect.x1 - srcRect.x0, srcRect.y1 - srcRect.y0 };
		const pl_rect2df& sc = grainField.sourceCrop;
		const float crop[4] = { sc.x0, sc.y0, sc.x1 - sc.x0, sc.y1 - sc.y0 };
		const NlsMaskMapping::Mapping& nls = grainField.nls;
		const float nlsActive = useMap && nls.valid ? 1.0f : 0.0f;
		const float nlsCurve = static_cast<float>(nls.curve);
		const float nlsGeometry = static_cast<float>(nls.geometry);
		const float nlsScale[2] = { static_cast<float>(nls.xScale), static_cast<float>(nls.yScale) };
		const float nlsProtect[2] = { static_cast<float>(nls.xProtect), static_cast<float>(nls.yProtect) };
		// Stage 12 §2c / S8-1: the residual held along the vectors when they
		// exist for this frame. A source frame presented again is recomputed
		// against the same previous residual (never advancing).
		const bool stabiliseWanted = (upscale.on ? settings.cnnResidualStabilise : settings.ssimResidualStabilise) &&
			motion.field && motion.frameTrust && motion.sourceCrop.x1 > motion.sourceCrop.x0 && motion.sourceCrop.y1 > motion.sourceCrop.y0;
		const bool repeat = residualSequence != 0 && sequence == residualSequence;
		const bool consecutive = residualSequence != 0 && sequence == residualSequence + 1;
		int readIndex = -1, writeIndex = 1 - residualIndex;
		if (repeat) { writeIndex = residualIndex; readIndex = residualPrevValid ? 1 - residualIndex : -1; }
		else if (consecutive) readIndex = residualIndex;
		// Both residual textures exist while stabilising: the one not written is
		// bound as rs_prev even when it is not read (a texture may be bound only
		// once per pass - binding another in its place broke the write).
		bool stabilise = stabiliseWanted && Ensure(gpu, residual[writeIndex], w, h, 1, 16, false, true) &&
			Ensure(gpu, residual[1 - writeIndex], w, h, 1, 16, false, true);
		if (readIndex >= 0 && readIndex != 1 - writeIndex)
			readIndex = -1;   // (never: the previous residual is always the other texture)
		// A new size recreated the textures: nothing previous to read (audit 2026-10-16: an
		// undefined texture was mixed in for one frame after a resize / zoom / crop change).
		if (w != residualW || h != residualH)
		{
			readIndex = -1;
			residualPrevValid = false;   // GEM-W1B V3 MUST-2: both textures were recreated; a later repeat has no previous
		}
		residualW = w;
		residualH = h;
		const float prevValid = stabilise && readIndex >= 0 ? 1.0f : 0.0f;
		const float rsCrop[4] = { motion.sourceCrop.x0, motion.sourceCrop.y0,
			motion.sourceCrop.x1 - motion.sourceCrop.x0, motion.sourceCrop.y1 - motion.sourceCrop.y0 };
		const float rsAlpha = 1.0f / 3.0f;
		const float rsMinShare = motion.minTrustedShare;
		// Without the map the pass has no `grain_map` binding and no map code
		// (a texture may be bound only once per pass).
		std::vector<pl_shader_desc> d = { Sampled("hooked", p->tex, false), Sampled("faithful", faithful, false),
			Sampled("edge", edge, true), Sampled("state", state, false), Storage("dst", out) };
		if (useMap) d.push_back(Sampled("grain_map", map[mapIndex], false));
		// Motion-adapted blend: the factor map for this source frame (else no binding, no code).
		const bool useMotion = settings.motionAdaptive && motionState == MotionState::Used && motionReady &&
			motionSequence == sequence && motionMap[motionIndex];
		if (useMotion) d.push_back(Sampled("motion_map", motionMap[motionIndex], false));
		if (stabilise)
		{
			d.push_back(Sampled("rs_field", motion.field, false));
			d.push_back(Sampled("rs_trust", motion.frameTrust, false));
			// With no previous residual (rs_prev_valid 0) it is bound but not read.
			d.push_back(Sampled("rs_prev", residual[1 - writeIndex], true));
			d.push_back(Storage("rs_out", residual[writeIndex]));
		}
		static const std::string mapHeader = std::string("#define AD_USE_MAP 1\n") + OcclusionMask::NlsMapGlsl();
		// 8b: the upscale form (and alpha for SSimSuperRes) as defines.
		const std::string upHeader = upscale.on ? std::string("#define AD_UPSCALE 1\n") +
			(upscale.superresAlpha ? "#define AD_SUPERRES_ALPHA 1\n" : "") +
			(upscale.oneAxis ? "#define AD_FAITHFUL_ONLY 1\n" : "") : std::string();
		const bool guard = stabilise && settings.residualGrainGuard;
		const std::string header = "#define AD_KW " + LumaWeightsGlsl(domain) + "\n" + upHeader +
			(useMotion ? std::string("#define AD_MOTION 1\n") : std::string()) +
			(useMap ? mapHeader : std::string()) +
			(stabilise ? (guard ? STABILISE_GUARD_DEFINE : STABILISE_DEFINE) : PLAIN_DEFINE);
		const float wBase = upscale.on ? upscale.wBase : settings.wBase;
		std::vector<pl_shader_var> v = {
			{ pl_var_vec2("src_origin"), srcOrigin, true },
			{ pl_var_vec2("src_per_dst"), srcPerDst, true },
			{ pl_var_vec2("edge_origin"), edgeOrigin, true },
			{ pl_var_float("w_base"), &wBase, true },
			{ pl_var_float("chroma_ssim"), &chroma, true },
			{ pl_var_vec2("src_size"), srcSize, true },
			{ pl_var_vec4("crop"), crop, true },
			{ pl_var_float("nls_active"), &nlsActive, true },
			{ pl_var_float("nls_curve"), &nlsCurve, true },
			{ pl_var_float("nls_geometry"), &nlsGeometry, true },
			{ pl_var_vec2("nls_scale"), nlsScale, true },
			{ pl_var_vec2("nls_protect"), nlsProtect, true } };
		if (!useMap) v.resize(5);
		if (stabilise)
		{
			if (!useMap)
				v.push_back({ pl_var_vec2("src_size"), srcSize, true });   // the map path already has it
			v.push_back({ pl_var_vec4("rs_crop"), rsCrop, true });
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
		const float mwCrop[4] = { motion.sourceCrop.x0, motion.sourceCrop.y0,
			motion.sourceCrop.x1 - motion.sourceCrop.x0, motion.sourceCrop.y1 - motion.sourceCrop.y0 };
		if (useMotion)
		{
			v.push_back({ pl_var_vec2("mw_src_size"), srcSize, true });
			v.push_back({ pl_var_vec4("mw_crop"), mwCrop, true });
		}
		if (!Compute(p->dispatch, upscale.on ? "VideoProcessor adaptive upscale: blend" : "VideoProcessor adaptive downscale: blend",
			header.c_str(), BLEND_BODY, d.data(), static_cast<int>(d.size()), v.data(), static_cast<int>(v.size()),
			(w + 15) / 16, (h + 15) / 16))
		{
			++failures;
			return unchanged;
		}
		if (stabilise)
		{
			if (!repeat)
			{
				residualPrevValid = consecutive && readIndex >= 0;   // GEM-W1B V3 MUST-2: a resize frame wrote no previous
				residualIndex = writeIndex;
				residualSequence = sequence;
			}
			if (prevValid > 0.5f) ++stabilised;
		}
		else if (!repeat)
		{
			residualSequence = 0;
			residualPrevValid = false;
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

	// Test-only: the map pass texts exactly as the pass uses them (camera = the camera variant body; empty when it did not build).
	std::string MapBodyTextForTest(bool camera)
	{
		return camera ? MapBodyCamera() : std::string(MAP_BODY);
	}
	std::string MapHeaderCameraTextForTest()
	{
		return MapHeaderCamera();
	}
}
