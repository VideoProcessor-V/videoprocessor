// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/motion/consumers/RenderedWarp.h>
#include <VP-V/core/Ramp.h>

#include <VP-V/modules/motion/estimation/composed/WarpSampler.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTypes.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/motion/consumers/OcclusionMaskHook.h>
#include <VP-V/core/GpuAttributionPl.h>
#include <VP-V/core/ShaderHeaderCache.h>
#include <DebugLog.h>

#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <string>

namespace DejudderRendered
{
	namespace
	{
		const char* const COPY_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
if (q.x < imageSize(dst).x && q.y < imageSize(dst).y)
    imageStore(dst, q, texelFetch(src, q, 0));
)GLSL";

		// The source position an output (cache) pixel shows, and a 4-tap
		// Catmull-Rom sample of the cached picture (edge clamp, no value
		// clamp).
#define RW_SOURCE_GLSL R"GLSL(
vec2 rw_source(vec2 p)
{
    vec2 s = src_origin + (p - dst_origin) * src_per_dst;
    if (nls_active > 0.5) {
        vec2 u = (s - nls_domain.xy) / nls_domain.zw;
        u = clamp(vec2(nls_coordinate(u.x, nls_scale.x, nls_protect.x),
                       nls_coordinate(u.y, nls_scale.y, nls_protect.y)), vec2(0.0), vec2(1.0));
        s = nls_domain.xy + u * nls_domain.zw;
    }
    return s;
}
// The output displacement whose source moves by d (source pixels): the
// sample is at p - rw_moved(...). Without NLS the map is linear and the local
// slope is exact (d / slope, as before). With NLS (owner 2026-10-14) two
// Newton steps on the separable map make it exact near the sides, where the
// slope changes across a large displacement.
bool rw_nonfinite(float v) { return (floatBitsToUint(v) & 0x7f800000u) == 0x7f800000u; }
bool rw_nonfinite2(vec2 v) { return rw_nonfinite(v.x) || rw_nonfinite(v.y); }
vec2 rw_safe_slope(vec2 s) { return vec2(s.x < 0.0 ? min(s.x, -1e-4) : max(s.x, 1e-4), s.y < 0.0 ? min(s.y, -1e-4) : max(s.y, 1e-4)); }
vec2 rw_local_slope(vec2 p) { return rw_safe_slope(rw_source(p + vec2(0.5)) - rw_source(p - vec2(0.5))); }
vec2 rw_moved(vec2 p, vec2 sp, vec2 slope, vec2 d)
{
    if (all(equal(d, vec2(0.0))))
        return vec2(0.0);
    vec2 q0 = p - d / slope;
    vec2 q = q0;
    if (nls_active > 0.5) {
        vec2 target = sp - d;
        for (int k = 0; k < 2; k++) {
            vec2 sl = rw_local_slope(q);
            q -= (rw_source(q) - target) / sl;
        }
        if (rw_nonfinite2(q) || any(greaterThan(abs(q - q0), abs(d / slope) + vec2(2.0))))
            q = q0;
    }
    // POD1-M5: guard non-finite displacement unconditionally (both NLS and linear paths).
    vec2 moved = p - q;
    if (rw_nonfinite2(moved))
        return vec2(0.0);
    return moved;
}
)GLSL"
		const char* const WARP_FUNCTIONS_SOURCE_ONLY = RW_SOURCE_GLSL;
		// The held rectangles (Geometry::holds), source pixels (x0, y0, x1, y1).
		const char* const HOLDS_GLSL = R"GLSL(
#define HOLDS 1
bool rw_in(vec2 s, vec4 r) { return r.x < r.z && s.x >= r.x && s.y >= r.y && s.x < r.z && s.y < r.w; }
bool rw_held(vec2 s) { return rw_in(s, hold0) || rw_in(s, hold1) || rw_in(s, hold2) || rw_in(s, hold3) || rw_in(s, hold4) || rw_in(s, hold5) || rw_in(s, hold6) || rw_in(s, hold7); }
)GLSL";
		// Wave-2 Step 5B: phase-advected fast-object shutter capsules (Geometry::fastObjects).
		// Translates flying ball capsules smoothly from p0 to pShift (eliminating frozen hold judder)
		// and fills frame-A's vacated capsule footprint from adjacent unoccluded background (zero ghost ball).
		const char* const FAST_OBJECTS_RW_GLSL = R"GLSL(
#define RW_FAST_OBJECTS 1
float rw_fo_dist2_seg(vec2 p, vec2 a, vec2 b)
{
    vec2 ab = b - a;
    float l2 = dot(ab, ab);
    float u = (l2 > 1e-12) ? clamp(dot(p - a, ab) / l2, 0.0, 1.0) : 0.0;
    vec2 d = p - (a + u * ab);
    return dot(d, d);
}
float rw_fo_dist2_pill(vec2 p, vec2 c, vec2 hAxis)
{
    return (dot(hAxis, hAxis) > 1e-12)
        ? rw_fo_dist2_seg(p, c - hAxis, c + hAxis)
        : dot(p - c, p - c);
}
vec2 rw_fo_rotate(vec2 dp, vec2 hFrom, vec2 hTo)
{
    float lFrom = length(hFrom);
    float lTo = length(hTo);
    if (lFrom <= 1e-4 || lTo <= 1e-4)
        return dp;
    vec2 eFrom = hFrom / lFrom;
    vec2 eTo = hTo / lTo;
    if (dot(eFrom, eTo) < 0.0)
        eTo = -eTo;
    vec2 nFrom = vec2(-eFrom.y, eFrom.x);
    vec2 nTo = vec2(-eTo.y, eTo.x);
    return eTo * (dot(dp, eFrom) * (lTo / lFrom)) + nTo * dot(dp, nFrom);
}
vec4 rw_fo_get_pos(int i)
{
    if (i < 4) return (i == 0) ? rw_fo_pos0 : ((i == 1) ? rw_fo_pos1 : ((i == 2) ? rw_fo_pos2 : rw_fo_pos3));
    return (i == 4) ? rw_fo_pos4 : ((i == 5) ? rw_fo_pos5 : ((i == 6) ? rw_fo_pos6 : rw_fo_pos7));
}
vec4 rw_fo_get_axis(int i)
{
    if (i < 4) return (i == 0) ? rw_fo_axis0 : ((i == 1) ? rw_fo_axis1 : ((i == 2) ? rw_fo_axis2 : rw_fo_axis3));
    return (i == 4) ? rw_fo_axis4 : ((i == 5) ? rw_fo_axis5 : ((i == 6) ? rw_fo_axis6 : rw_fo_axis7));
}
float rw_fo_get_rad(int i)
{
    if (i < 4) return (i == 0) ? rw_fo_rad0.x : ((i == 1) ? rw_fo_rad0.y : ((i == 2) ? rw_fo_rad0.z : rw_fo_rad0.w));
    return (i == 4) ? rw_fo_rad1.x : ((i == 5) ? rw_fo_rad1.y : ((i == 6) ? rw_fo_rad1.z : rw_fo_rad1.w));
}
int rw_fo_eval(vec2 sp, vec2 bgD, out vec2 outD)
{
    outD = bgD;
    int n = int(rw_fo_count + 0.5);
    for (int i = 0; i < 8; i++) {
        if (i >= n) break;
        float r = rw_fo_get_rad(i);
        if (!(r > 0.0)) continue;
        vec4 pi = rw_fo_get_pos(i);
        vec4 ai = rw_fo_get_axis(i);
        vec2 p0 = pi.xy;
        vec2 pS = pi.zw;
        vec2 h0 = ai.xy;
        vec2 hS = ai.zw;
        if (rw_fo_dist2_pill(sp, pS, hS) <= r * r) {
            vec2 dp0 = rw_fo_rotate(sp - pS, hS, h0);
            // Sample cached frame A at (p0 + dp0), i.e., sp - d = p0 + dp0 => d = sp - (p0 + dp0).
            outD = sp - (p0 + dp0);
            return 1;
        }
    }
    vec2 srcSample = sp - bgD;
    for (int i = 0; i < 8; i++) {
        if (i >= n) break;
        float r = rw_fo_get_rad(i);
        if (!(r > 0.0)) continue;
        vec4 pi = rw_fo_get_pos(i);
        vec4 ai = rw_fo_get_axis(i);
        vec2 p0 = pi.xy;
        vec2 pS = pi.zw;
        vec2 h0 = ai.xy;
        if (rw_fo_dist2_pill(srcSample, p0, h0) <= r * r) {
            vec2 moveDir = pS - p0;
            float moveLen = length(moveDir);
            vec2 e0 = (length(h0) > 1e-4)
                ? normalize(h0)
                : ((moveLen > 1e-3) ? (moveDir / moveLen) : vec2(1.0, 0.0));
            vec2 perp = vec2(-e0.y, e0.x);
            float shiftDist = 2.0 * r + 2.0;
            vec2 probePos = p0 + perp * shiftDist;
            vec2 probeNeg = p0 - perp * shiftDist;
            float penPos = 0.0;
            float penNeg = 0.0;
            if (probePos.x < active_src_rect.x || probePos.y < active_src_rect.y ||
                probePos.x > active_src_rect.z || probePos.y > active_src_rect.w)
                penPos += 4.0;
            if (probeNeg.x < active_src_rect.x || probeNeg.y < active_src_rect.y ||
                probeNeg.x > active_src_rect.z || probeNeg.y > active_src_rect.w)
                penNeg += 4.0;
            for (int j = 0; j < 8; j++) {
                if (j >= n) break;
                float rj = rw_fo_get_rad(j);
                if (!(rj > 0.0)) continue;
                vec4 pj = rw_fo_get_pos(j);
                vec4 aj = rw_fo_get_axis(j);
                float rj2 = (rj + 1.0) * (rj + 1.0);
                if (rw_fo_dist2_pill(probePos, pj.xy, aj.xy) <= rj2)
                    penPos += 2.0;
                if (rw_fo_dist2_pill(probeNeg, pj.xy, aj.xy) <= rj2)
                    penNeg += 2.0;
            }
            float sgn = (penPos <= penNeg) ? 1.0 : -1.0;
            vec2 pick = clamp(srcSample + sgn * perp * shiftDist, active_src_rect.xy, active_src_rect.zw);
            outD = sp - pick;
            return 2;
        }
    }
    return 0;
}
)GLSL";
		// W4-6.8 (T2#5): exact per-pixel 3x3 projective camera flow on P8==Camera
		// and exact camera subtraction for object_scale under zoom/rotation.
		const char* const CAMERA_HOMOGRAPHY_GLSL = R"GLSL(
bool rw_cam_flow(vec2 sp, out vec2 v_cam)
{
    vec3 hp = vec3(dot(cam_h0, vec3(sp, 1.0)), dot(cam_h1, vec3(sp, 1.0)), dot(cam_h2, vec3(sp, 1.0)));
    if (!(hp.z > 1e-6)) {
        v_cam = vec2(0.0);
        return false;
    }
    vec2 d = hp.xy / hp.z - sp;
    if (((floatBitsToUint(d.x) & 0x7f800000u) == 0x7f800000u) || ((floatBitsToUint(d.y) & 0x7f800000u) == 0x7f800000u)) {
        v_cam = vec2(0.0);
        return false;
    }
    v_cam = d;
    return true;
}
bool rw_is_camera(vec2 sp)
{
#ifdef CAMERA_LABELS
    ivec2 lsize = textureSize(cam_labels, 0);
    ivec2 lb = clamp(ivec2(floor(sp / label_pitch)), ivec2(0), lsize - ivec2(1));
#ifdef CAMERA_LABELS_RGBA
    float code = texelFetch(cam_labels, lb, 0).a;
#else
    float code = texelFetch(cam_labels, lb, 0).r;
#endif
    return (int(floor(code + 0.5)) & 3) == 1;
#else
    return true;
#endif
}
#ifdef OBJECT
vec2 rw_object_scale(vec2 sp, vec2 va)
{
    vec2 vc;
    if (rw_cam_flow(sp, vc))
        return cam_weight >= 1.0 ? (vc + object_strength * (va - vc))
                                 : mix(object_scale(va), vc + object_strength * (va - vc), cam_weight);
    return object_scale(va);
}
#endif
)GLSL";
		// W4-3b-D2 (near-dup D2): rw_cubic GLSL body is shared from VpComposed::CubicGlslClamped() (WarpSampler.h).
		const char* const WARP_CUBIC_CLAMP_GLSL = R"GLSL(
vec4 rw_c(vec2 p)
{
    ivec2 hi = textureSize(cached, 0) - ivec2(1);
    ivec2 actLo = clamp(ivec2(floor(active_min + vec2(1e-4))), ivec2(0), hi);
    ivec2 actHi = max(actLo, clamp(ivec2(ceil(active_max - vec2(1e-4))) - ivec2(1), actLo, hi));
    vec2 a = active_min + vec2(0.5), f = clamp(p, a, max(a, active_max - vec2(0.5))) - vec2(0.5), i = floor(f), t = f - i;
    vec2 w0 = t * (-0.5 + t * (1.0 - 0.5 * t)), w1 = 1.0 + t * t * (-2.5 + 1.5 * t);
    vec2 w2 = t * (0.5 + t * (2.0 - 1.5 * t)), w3 = t * t * (-0.5 + 0.5 * t);
    vec2 wx[4] = vec2[4](vec2(w0.x, 0.0), vec2(w1.x, 0.0), vec2(w2.x, 0.0), vec2(w3.x, 0.0));
    float ky[4] = float[4](w0.y, w1.y, w2.y, w3.y);
    vec4 sum = vec4(0.0);
    for (int y = 0; y < 4; y++) {
        int yy = clamp(int(i.y) + y - 1, actLo.y, actHi.y);
        for (int x = 0; x < 4; x++)
            sum += wx[x].x * ky[y] * texelFetch(cached, ivec2(clamp(int(i.x) + x - 1, actLo.x, actHi.x), yy), 0);
    }
    return sum;
}
#define rw_cubic(p) rw_c(p)
)GLSL";

		const char* const WARP_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    vec2 p = vec2(q) + vec2(0.5);
    vec2 v;
    vec4 o;
    // Planner D2: the displacement this pixel's content was moved by (output
    // pixels from A), for the sigma-delta's per-pixel carry; zero = held.
    vec2 moved = vec2(0.0);
#ifdef WRITE_DISP
#define STORE_DISP() imageStore(disp, q, vec4(moved * step_fraction, any(notEqual(moved, vec2(0.0))) ? 1.0 : 0.0, 0.0))
#else
#define STORE_DISP()
#endif
    if (any(lessThan(p, crop_min)) || any(greaterThanEqual(p, crop_max)) ||
        any(lessThan(p, active_min)) || any(greaterThanEqual(p, active_max))) {
        imageStore(dst, q, texelFetch(cached, q, 0)); STORE_DISP(); return;
    }
#ifdef PIXEL_TRUST
    // M6: the vector where the pixel comes from (two fixed-point steps),
    // blended with the hold by A's pixel weight there; a cut holds.
    if (shift != 0.0 && texelFetch(frame_trust, ivec2(0), 0).r >= min_trusted_share) {
        vec2 sp = rw_source(p);
        float sc = shift * strength_scale();
        vec2 va;
#ifdef CAMERA_HOMOGRAPHY
        vec2 vc;
        if (rw_is_camera(sp) && rw_cam_flow(sp, vc)) {
            vec2 vc1;
            if (rw_cam_flow(sp - sc * vc, vc1)) vc = vc1;
            if (rw_cam_flow(sp - sc * vc, vc1)) vc = vc1;
            if (cam_weight >= 1.0) {
                va = vc;
            } else {
                vec2 vm = field_vector_all(sp);
                {
                    vec2 vm1 = field_vector_all(sp - sc * vm);
                    float vl2 = dot(vm, vm);
                    if (((floatBitsToUint(vm1.x) & 0x7f800000u) != 0x7f800000u) &&
                        ((floatBitsToUint(vm1.y) & 0x7f800000u) != 0x7f800000u) &&
                        !(vl2 >= 4.0 && (dot(vm1, vm1) < 0.00390625 || (dot(vm1, vm1) < 0.5 * vl2 && abs(sc) * length(vm - vm1) > 2.0))))
                        vm = vm1;
                    vm1 = field_vector_all(sp - sc * vm);
                    vl2 = dot(vm, vm);
                    if (((floatBitsToUint(vm1.x) & 0x7f800000u) != 0x7f800000u) &&
                        ((floatBitsToUint(vm1.y) & 0x7f800000u) != 0x7f800000u) &&
                        !(vl2 >= 4.0 && (dot(vm1, vm1) < 0.00390625 || (dot(vm1, vm1) < 0.5 * vl2 && abs(sc) * length(vm - vm1) > 2.0))))
                        vm = vm1;
                }
#ifdef OBJECT
                vm = rw_object_scale(sp, vm);
#endif
                va = mix(vm, vc, cam_weight);
            }
        } else {
            va = field_vector_all(sp);
            {
                vec2 va1 = field_vector_all(sp - sc * va);
                float vl2 = dot(va, va);
                if (((floatBitsToUint(va1.x) & 0x7f800000u) != 0x7f800000u) &&
                    ((floatBitsToUint(va1.y) & 0x7f800000u) != 0x7f800000u) &&
                    !(vl2 >= 4.0 && (dot(va1, va1) < 0.00390625 || (dot(va1, va1) < 0.5 * vl2 && abs(sc) * length(va - va1) > 2.0))))
                    va = va1;
                va1 = field_vector_all(sp - sc * va);
                vl2 = dot(va, va);
                if (((floatBitsToUint(va1.x) & 0x7f800000u) != 0x7f800000u) &&
                    ((floatBitsToUint(va1.y) & 0x7f800000u) != 0x7f800000u) &&
                    !(vl2 >= 4.0 && (dot(va1, va1) < 0.00390625 || (dot(va1, va1) < 0.5 * vl2 && abs(sc) * length(va - va1) > 2.0))))
                    va = va1;
            }
#ifdef OBJECT
            va = rw_object_scale(sp, va);
#endif
        }
#else
        va = field_vector_all(sp);
        {
            vec2 va1 = field_vector_all(sp - sc * va);
            float vl2 = dot(va, va);
            if (((floatBitsToUint(va1.x) & 0x7f800000u) != 0x7f800000u) &&
                ((floatBitsToUint(va1.y) & 0x7f800000u) != 0x7f800000u) &&
                !(vl2 >= 4.0 && (dot(va1, va1) < 0.00390625 || (dot(va1, va1) < 0.5 * vl2 && abs(sc) * length(va - va1) > 2.0))))
                va = va1;
            va1 = field_vector_all(sp - sc * va);
            vl2 = dot(va, va);
            if (((floatBitsToUint(va1.x) & 0x7f800000u) != 0x7f800000u) &&
                ((floatBitsToUint(va1.y) & 0x7f800000u) != 0x7f800000u) &&
                !(vl2 >= 4.0 && (dot(va1, va1) < 0.00390625 || (dot(va1, va1) < 0.5 * vl2 && abs(sc) * length(va - va1) > 2.0))))
                va = va1;
        }
#ifdef OBJECT
        va = object_scale(va);   // delta 14 R-B (audit 2026-10-14)
#endif
#endif
        vec2 d = sc * va;
#ifdef RW_FAST_OBJECTS
        vec2 foD = d;
        int foMode = rw_fo_eval(sp, d, foD);
        if (foMode != 0) {
            vec2 slope = rw_local_slope(p);
            moved = rw_moved(p, sp, slope, foD);
            o = all(equal(moved, vec2(0.0))) ? texelFetch(cached, q, 0) : rw_cubic(p - moved);
            if (foMode == 2) moved = vec2(0.0);
            imageStore(dst, q, o);
            STORE_DISP();
            return;
        }
#endif
#ifdef HOLDS
        if (rw_held(sp) || rw_held(sp - d))
            o = texelFetch(cached, q, 0);
        else
#endif
        {
            vec2 slope = rw_local_slope(p);
            vec2 msz = vec2(textureSize(pix_mask, 0));
            vec2 mlo = clamp(floor(pix_mask_src_rect.xy * 0.5) + vec2(0.5), vec2(0.5), max(vec2(0.5), msz - vec2(0.5)));
            vec2 mhi = clamp(ceil(pix_mask_src_rect.zw * 0.5) - vec2(0.5), mlo, max(mlo, msz - vec2(0.5)));
            float m = texture(pix_mask, clamp((sp - d) * 0.5, mlo, mhi) / msz).r;
#ifdef LAND_A
            {
                // The landing check (as the source warp): the pixel taken
                // must be carried back here by its own motion.
                vec2 vl;
#ifdef CAMERA_HOMOGRAPHY
                if (rw_is_camera(sp - d) && rw_cam_flow(sp - d, vl)) {
                    if (cam_weight < 1.0) {
                        vec2 vlm = field_vector_all(sp - d);
#ifdef OBJECT
                        vlm = rw_object_scale(sp - d, vlm);
#endif
                        vl = mix(vlm, vl, cam_weight);
                    }
                } else {
                    vl = field_vector_all(sp - d);
#ifdef OBJECT
                    vl = rw_object_scale(sp - d, vl);
#endif
                }
#else
                vl = field_vector_all(sp - d);
#ifdef OBJECT
                vl = object_scale(vl);
#endif
#endif
                if (land_a > 0.0 && length(sc * vl - d) > land_a) m = 0.0;
            }
#endif
#ifdef PIXEL_MOTION
            moved = rw_moved(p, sp, slope, m * d);
            // Zero displacement lands on exact pixel centre q + 0.5, where Catmull-Rom weights are (0, 1, 0, 0).
            o = all(equal(moved, vec2(0.0))) ? texelFetch(cached, q, 0) : rw_cubic(p - moved);   // the weight's share of the motion
#else
            vec2 dm_ = rw_moved(p, sp, slope, d);
            if (all(equal(dm_, vec2(0.0))) || m == 0.0) {
                o = texelFetch(cached, q, 0);
            } else {
                vec4 w = rw_cubic(p - dm_);
                o = m == 1.0 ? w : mix(texelFetch(cached, q, 0), w, m);
            }
            moved = m > 0.5 ? dm_ : vec2(0.0);   // a crossfade: the dominant part
#endif
        }
    } else
        o = texelFetch(cached, q, 0);
    imageStore(dst, q, o);
    STORE_DISP();
    return;
#endif
    bool has_vec = false;
    if (shift != 0.0) {
        vec2 sp = rw_source(p);
        vec2 d = vec2(0.0);
#ifdef CAMERA_HOMOGRAPHY
        // M1: mirror PIXEL_TRUST & FIELD_BODY identically on P8==Camera blocks (independent of block field.z/block_strength).
        if (texelFetch(frame_trust, ivec2(0), 0).r >= min_trusted_share) {
            vec2 vc;
            if (rw_is_camera(sp) && rw_cam_flow(sp, vc)) {
                float sc = shift * strength_scale();
                vec2 vc1;
                if (rw_cam_flow(sp - sc * vc, vc1)) vc = vc1;
                if (rw_cam_flow(sp - sc * vc, vc1)) vc = vc1;
                vec2 dc = sc * vc;
                if (cam_weight >= 1.0) {
                    d = dc;
                } else {
                    vec2 dm = vec2(0.0);
#ifdef OBJECT
                    bool has_m = field_vector_raw(sp, v);
#else
                    bool has_m = field_vector(sp, v);
#endif
                    if (has_m) {
#ifdef OBJECT
                        v = rw_object_scale(sp, v);
#endif
                        dm = shift * strength_scale() * block_strength(sp) * v;
                    }
                    d = mix(dm, dc, cam_weight);
                }
                has_vec = true;
            } else {
#ifdef OBJECT
                bool has_field = field_vector_raw(sp, v);
#else
                bool has_field = field_vector(sp, v);
#endif
                if (has_field) {
#ifdef OBJECT
                    v = rw_object_scale(sp, v);
#endif
                    d = shift * strength_scale() * block_strength(sp) * v;
                    has_vec = true;
                }
            }
        }
#else
        if (field_vector(sp, v)) {
            has_vec = true;
            d = shift * strength_scale() * block_strength(sp) * v;
        }
#endif
#ifdef RW_FAST_OBJECTS
        if (texelFetch(frame_trust, ivec2(0), 0).r >= min_trusted_share) {
            vec2 foD = has_vec ? d : vec2(0.0);
            int foMode = rw_fo_eval(sp, foD, foD);
            if (foMode != 0) {
                vec2 slope = rw_local_slope(p);
                moved = rw_moved(p, sp, slope, foD);
                o = all(equal(moved, vec2(0.0))) ? texelFetch(cached, q, 0) : rw_cubic(p - moved);
                if (foMode == 2) moved = vec2(0.0);
                imageStore(dst, q, o);
                STORE_DISP();
                return;
            }
        }
#endif
        if (has_vec) {
#ifdef HOLDS
            // A moved subtitle (and its fill) stays still, and nothing around it
            // samples from it.
            if (rw_held(sp) || rw_held(sp - d)) {
                o = texelFetch(cached, q, 0);
            } else
#endif
            {
                // The source displacement in output pixels: the map's local slope
                // per axis (the maps are separable).
                vec2 slope = rw_local_slope(p);
                moved = rw_moved(p, sp, slope, d);
                if (all(equal(moved, vec2(0.0)))) {
                    o = texelFetch(cached, q, 0);
                } else {
#ifdef FEATHER
                    // Delta 9 H1 + POD1-M5: per-axis output feather mapped into source pixels by slope.
                    float hw = hold_weight_xy(sp, feather_px * abs(slope));
                    if (hw == 0.0) {
                        o = texelFetch(cached, q, 0);
                    } else {
                        o = rw_cubic(p - moved);
                        if (hw != 1.0)
                            o = mix(texelFetch(cached, q, 0), o, hw);
                    }
                    moved = hw > 0.5 ? moved : vec2(0.0);   // a crossfade: the dominant part
#else
                    o = rw_cubic(p - moved);
#endif
                }
            }
        }
    }
    if (!has_vec) {
        o = texelFetch(cached, q, 0);   // hard hold of A
    }
    imageStore(dst, q, o);
    STORE_DISP();
}
)GLSL";

		// Delta 8 R1: one invocation per 16x16 output block (VectorField).
		const char* const FIELD_BODY = R"GLSL(
ivec2 b = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (b.x < size.x && b.y < size.y) {
    vec2 p = vec2(b * 16) + vec2(8.0);
    vec4 o = vec4(0.0, 0.0, 1.0, 0.0);   // held or outside the picture: no motion
    if (all(greaterThanEqual(p, crop_min)) && all(lessThan(p, crop_max)) &&
        all(greaterThanEqual(p, active_min)) && all(lessThan(p, active_max))) {
        vec2 sp = rw_source(p);
        vec2 v;
        bool held = false;
#ifdef HOLDS
        held = rw_held(sp);
#endif
#ifdef TO_NEXT
        // B's first present: B is at the full vector, the last picture of A
        // was at shift x the strength scale.
        if (!held) {
            vec2 d = vec2(0.0);
            bool has_field = false;
#ifdef CAMERA_HOMOGRAPHY
            if (texelFetch(frame_trust, ivec2(0), 0).r >= min_trusted_share) {
                vec2 vc;
                if (rw_is_camera(sp) && rw_cam_flow(sp, vc)) {
                    vec2 vc1;
                    if (rw_cam_flow(sp - vc, vc1)) vc = vc1;
                    if (rw_cam_flow(sp - vc, vc1)) vc = vc1;
                    vec2 dc = (1.0 - shift * strength_scale()) * vc;
                    if (cam_weight >= 1.0) {
                        d = dc;
                    } else {
                        vec2 dm = vec2(0.0);
#ifdef OBJECT
                        bool has_m = field_vector_raw(sp, v);
#else
                        bool has_m = field_vector(sp, v);
#endif
                        if (has_m) {
#ifdef OBJECT
                            v = rw_object_scale(sp, v);
#endif
                            dm = (1.0 - shift * strength_scale() * block_strength(sp)) * v;
                        }
                        d = mix(dm, dc, cam_weight);
                    }
                    has_field = true;
                } else {
#ifdef OBJECT
                    has_field = field_vector_raw(sp, v);
#else
                    has_field = field_vector(sp, v);
#endif
                    if (has_field) {
#ifdef OBJECT
                        v = rw_object_scale(sp, v);
#endif
                        d = (1.0 - shift * strength_scale() * block_strength(sp)) * v;
                    }
                }
            }
#else
            if (field_vector(sp, v)) {
                has_field = true;
                d = (1.0 - shift * strength_scale() * block_strength(sp)) * v;
            }
#endif
            if (has_field) {
                vec2 slope = rw_local_slope(p);
                o.xy = rw_moved(p, sp, slope, d);
            }
        }
#else
        if (!held && shift != 0.0) {
            vec2 d = vec2(0.0);
            bool has_field = false;
#ifdef CAMERA_HOMOGRAPHY
            if (texelFetch(frame_trust, ivec2(0), 0).r >= min_trusted_share) {
                vec2 vc;
                if (rw_is_camera(sp) && rw_cam_flow(sp, vc)) {
                    float sc = shift * strength_scale();
                    vec2 vc1;
                    if (rw_cam_flow(sp - sc * vc, vc1)) vc = vc1;
                    if (rw_cam_flow(sp - sc * vc, vc1)) vc = vc1;
                    vec2 dc = sc * vc;
                    if (cam_weight >= 1.0) {
                        d = dc;
                    } else {
                        vec2 dm = vec2(0.0);
#ifdef OBJECT
                        bool has_m = field_vector_raw(sp, v);
#else
                        bool has_m = field_vector(sp, v);
#endif
                        if (has_m) {
#ifdef OBJECT
                            v = rw_object_scale(sp, v);
#endif
                            dm = shift * strength_scale() * block_strength(sp) * v;
                        }
                        d = mix(dm, dc, cam_weight);
                    }
                    has_field = true;
                } else {
#ifdef OBJECT
                    has_field = field_vector_raw(sp, v);
#else
                    has_field = field_vector(sp, v);
#endif
                    if (has_field) {
#ifdef OBJECT
                        v = rw_object_scale(sp, v);
#endif
                        d = shift * strength_scale() * block_strength(sp) * v;
                    }
                }
            }
#else
            if (field_vector(sp, v)) {
                has_field = true;
                d = shift * strength_scale() * block_strength(sp) * v;
            }
#endif
#ifdef RW_FAST_OBJECTS
            if (texelFetch(frame_trust, ivec2(0), 0).r >= min_trusted_share) {
                vec2 foD = has_field ? d : vec2(0.0);
                int foMode = rw_fo_eval(sp, foD, foD);
                if (foMode == 1) {
                    vec2 slope = rw_local_slope(p);
                    o.xy = rw_moved(p, sp, slope, foD);
                    has_field = false;
                } else if (foMode == 2) {
                    o.xy = vec2(0.0);
                    has_field = false;
                }
            }
#endif
            if (has_field) {
                vec2 slope = rw_local_slope(p);
                o.xy = rw_moved(p, sp, slope, d);
            }
        }
#endif
    }
    if (rw_nonfinite2(o.xy))
        o = vec4(0.0);
    imageStore(dst, b, o);
}
)GLSL";

		// picture: the cached rendered picture and the warped extra built from
		// it, rgba32f (2026-10-15: rgba16f resolved ~1/2048 near white, about 11
		// bits; rgba16f where 32-bit is not storable). The motion field and the
		// displacement stay rgba16f.
		pl_fmt StorageFormat(pl_gpu gpu, bool picture = false)
		{
			const enum pl_fmt_caps caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_STORABLE | PL_FMT_CAP_SAMPLEABLE);
			if (picture)
				if (pl_fmt f32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(caps | PL_FMT_CAP_LINEAR)))
					return f32;
			return pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 16, caps);
		}

		bool Ensure(pl_gpu gpu, pl_tex& tex, int w, int h, bool hostReadable = false, bool picture = false, bool blitDst = false)
		{
			pl_fmt fmt = StorageFormat(gpu, picture);
			if (!fmt)
				return false;
			const bool wantBlitDst = blitDst && (fmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			if (tex && tex->params.w == w && tex->params.h == h && tex->params.format == fmt &&
				(!wantBlitDst || tex->params.blit_dst))
				return true;
			pl_tex_params params{};
			params.w = w;
			params.h = h;
			params.format = fmt;
			params.sampleable = true;
			params.storable = true;
			params.blit_dst = wantBlitDst;
			params.host_readable = hostReadable && (fmt->caps & PL_FMT_CAP_HOST_READABLE);
			return pl_tex_recreate(gpu, &tex, &params);
		}

		pl_shader_desc Sampled(const char* name, pl_tex tex)
		{
			pl_shader_desc desc{};
			desc.desc.name = name;
			desc.desc.type = PL_DESC_SAMPLED_TEX;
			desc.binding.object = tex;
			desc.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			desc.binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
			return desc;
		}

		pl_shader_desc Storage(pl_tex tex)
		{
			pl_shader_desc desc{};
			desc.desc.name = "dst";
			desc.desc.type = PL_DESC_STORAGE_IMG;
			desc.desc.access = PL_DESC_ACCESS_WRITEONLY;
			desc.binding.object = tex;
			return desc;
		}

		bool Compute(pl_dispatch dispatch, const char* description, const char* header, const char* body,
			const pl_shader_desc* descriptors, int numDescriptors, const pl_shader_var* variables,
			int numVariables, int w, int h)
		{
			pl_custom_shader custom{};
			custom.description = description;
			custom.header = (header && header[0]) ? header : nullptr;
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
			compute.dispatch_size[0] = (w + 15) / 16;
			compute.dispatch_size[1] = (h + 15) / 16;
			compute.dispatch_size[2] = 1;
			return pl_dispatch_compute(dispatch, &compute);
		}

		// LS-MO-CONS item 1 (MOB-8): the label grid's cell pitch in source pixels, derived from the picture extent the
		// warp maps (the source crop) and the label grid size. The extent is used only while it is consistent with the
		// field's 16 px grid (ceil(extent / 16) == field size, the shader's field pitch); else the field's own extent.
		// 264 x 136, field 17 x 9, labels 33 x 17: crop 264 x 136 -> b = 8 (ceil(264/8) = 33, ceil(136/8) = 17), pitch 8.
		void LabelGridPitch(const Geometry& g, pl_tex field, pl_tex labels, float pitchOut[2])
		{
			const int cropW = RampMath::ClampFiniteSpanToInt(g.sourceCrop.x0, g.sourceCrop.x1, true);
			const int cropH = RampMath::ClampFiniteSpanToInt(g.sourceCrop.y0, g.sourceCrop.y1, true);
			const int fp = static_cast<int>(kFieldPitchPx);
			const bool cropMatchesField = cropW > 0 && cropH > 0 &&
				(cropW + fp - 1) / fp == field->params.w && (cropH + fp - 1) / fp == field->params.h;
			const int extentW = cropMatchesField ? cropW : static_cast<int>(static_cast<float>(field->params.w) * kFieldPitchPx);
			const int extentH = cropMatchesField ? cropH : static_cast<int>(static_cast<float>(field->params.h) * kFieldPitchPx);
			DeriveGridPitch(extentW, extentH, labels->params.w, labels->params.h, pitchOut);
		}

		bool HasFiniteHomography(const float* h)
		{
			if (!h)
				return false;
			for (int i = 0; i < 9; ++i)
				if (!std::isfinite(h[i]))
					return false;
			return true;
		}

		void ActiveSourceRectInset(const Geometry& g, float outRect[4])
		{
			const bool hasAct = g.hasActiveSourceRect &&
				std::isfinite(g.activeSourceRect.x0) && std::isfinite(g.activeSourceRect.y0) &&
				std::isfinite(g.activeSourceRect.x1) && std::isfinite(g.activeSourceRect.y1);
			const pl_rect2df& r = hasAct ? g.activeSourceRect : g.sourceCrop;
			const float x0 = (std::min)(r.x0, r.x1), x1 = (std::max)(r.x0, r.x1);
			const float y0 = (std::min)(r.y0, r.y1), y1 = (std::max)(r.y0, r.y1);
			const float ix0 = x0 + 0.5f, iy0 = y0 + 0.5f;
			outRect[0] = ix0;
			outRect[1] = iy0;
			outRect[2] = (std::max)(ix0, x1 - 0.5f);
			outRect[3] = (std::max)(iy0, y1 - 0.5f);
		}
	}

	Cache::Cache()
	{
		hook.stages = PL_HOOK_PRE_OUTPUT;
		hook.input = PL_HOOK_SIG_TEX;
		hook.priv = this;
		hook.hook = &Cache::Run;
		hook.signature = 0x5650444A43414348ull;   // "VPDJCACH"
	}

	Cache::~Cache()
	{
		Release();
	}

	void Cache::Release()
	{
		if (gpu && tex)
			pl_tex_destroy(gpu, &tex);
		tex = nullptr;
		gpu = nullptr;
		armed = 0;
		armedEpoch = 0;
		valid = 0;
		validEpoch = 0;
	}

	uint64_t Cache::Blits() const
	{
		return blits;
	}

	Rects Rounded(const pl_rect2df& source, const pl_rect2df& target, float framebufferW, float framebufferH)
	{
		Rects r;
		const float w = framebufferW > 0.0f ? framebufferW : 1e9f;
		const float h = framebufferH > 0.0f ? framebufferH : 1e9f;
		const float x0 = std::fmin(target.x0, target.x1), x1 = std::fmax(target.x0, target.x1);
		const float y0 = std::fmin(target.y0, target.y1), y1 = std::fmax(target.y0, target.y1);
		const float rx0 = std::roundf(std::fmin(std::fmax(x0, 0.0f), w));
		const float ry0 = std::roundf(std::fmin(std::fmax(y0, 0.0f), h));
		const float rx1 = std::roundf(std::fmin(std::fmax(x1, 0.0f), w));
		const float ry1 = std::roundf(std::fmin(std::fmax(y1, 0.0f), h));
		const float sx0 = target.x1 < target.x0 ? source.x1 : source.x0, sx1 = target.x1 < target.x0 ? source.x0 : source.x1;
		const float sy0 = target.y1 < target.y0 ? source.y1 : source.y0, sy1 = target.y1 < target.y0 ? source.y0 : source.y1;
		const float scaleX = x1 > x0 ? (sx1 - sx0) / (x1 - x0) : 1.0f;
		const float scaleY = y1 > y0 ? (sy1 - sy0) / (y1 - y0) : 1.0f;
		r.source = { sx0 + (rx0 - x0) * scaleX, sy0 + (ry0 - y0) * scaleY,
			sx0 + (rx1 - x0) * scaleX, sy0 + (ry1 - y0) * scaleY };
		r.target = { rx0, ry0, rx1, ry1 };
		return r;
	}

	pl_hook_res Cache::Run(void* priv, const pl_hook_params* params)
	{
		const GpuAttribution::OwnerScope ownerScope("dejudder_cache");
		return static_cast<Cache*>(priv)->Apply(params);
	}

	pl_hook_res Cache::Apply(const pl_hook_params* params)
	{
		pl_hook_res none{};
		none.output = PL_HOOK_SIG_NONE;
		if (armed == 0 || !params->tex)
			return none;
		if (gpu && gpu != params->gpu)
			tex = nullptr;   // SCO-S-3: old gpu may already be destroyed; forget without dereferencing it
		gpu = params->gpu;
		const pl_tex src = params->tex;
		const int w = src->params.w, h = src->params.h;
		if (!Ensure(gpu, tex, w, h, false, true, true))
		{
			++failed;
			armed = 0;
			armedEpoch = 0;
			return none;
		}
		const bool canBlit = src->params.format && src->params.format == tex->params.format &&
			(src->params.format->caps & PL_FMT_CAP_BLITTABLE) != 0 &&
			src->params.blit_src && tex->params.blit_dst &&
			src->params.d == 0 && tex->params.d == 0;
		if (canBlit)
		{
			pl_tex_blit_params bp{};
			bp.src = src;
			bp.dst = tex;
			bp.src_rc = { 0, 0, 0, w, h, 1 };
			bp.dst_rc = bp.src_rc;
			bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
			pl_tex_blit(gpu, &bp);
			++blits;
		}
		else
		{
			// W23-IR-M4: the cache pass is attributed by Cache::Run's OwnerScope (Watch() on params->dispatch would replace
			// libplacebo's own callback for the rest of the frame).
			const pl_shader_desc all[2] = { Sampled("src", src), Storage(tex) };
			if (!Compute(params->dispatch, "VideoProcessor de-judder: cache A at PRE_OUTPUT", nullptr,
				COPY_BODY, all, 2, nullptr, 0, w, h))
			{
				++failed;
				armed = 0;
				armedEpoch = 0;
				return none;
			}
		}
		repr = params->repr;
		color = params->color;
		valid = armed;
		validEpoch = armedEpoch;
		armed = 0;
		armedEpoch = 0;
		++copies;
		// The picture goes on unchanged (SIG_NONE: handing a pooled texture
		// back would count as resizing a non-resizable stage).
		return none;
	}

	void Fp16Copy::Release()
	{
		if (gpu && tex)
			pl_tex_destroy(gpu, &tex);
		if (dispatch)
			pl_dispatch_destroy(&dispatch);
		tex = nullptr;
		gpu = nullptr;
	}

	pl_tex Fp16Copy::Copy(pl_gpu gpuIn, pl_tex src)
	{
		if (!gpuIn || !src)
			return nullptr;
		if (gpu && gpu != gpuIn)
		{
			// SCO-S-3 / Opus A-L4: never dereference a potentially-dead prior pl_gpu on device change;
			// normal teardown releases via Release() while the prior GPU is still live (PhaseTimeline.inl's
			// release-before-teardown contract). Reaching this branch means that contract was violated: the prior
			// texture / dispatch are dropped unreleased (a leak if that GPU is still alive, and a stale
			// GpuAttribution watch), so it is counted (DeviceChangeDrops) and logged every time, never silent.
			++deviceChangeDrops;
			// VPV-FALLBACK repeat-reuse-fp16-device-change: counted (Fp16Copy::DeviceChangeDrops) + logged on every occurrence
			DebugLog::Log("RepeatReuse: fp16 copy saw a pl_gpu change without Release() (occurrence %llu); prior texture/dispatch dropped unreleased (release-before-teardown contract violated)",
				static_cast<unsigned long long>(deviceChangeDrops));
			tex = nullptr;
			dispatch = nullptr;
			gpu = nullptr;
		}
		gpu = gpuIn;
		if (!dispatch)
		{
			dispatch = pl_dispatch_create(gpu->log, gpu);
			if (!dispatch)
				return nullptr;
			GpuAttribution::Watch(dispatch, "repeat_reuse_fp16");
		}
		const int w = src->params.w, h = src->params.h;
		if (!Ensure(gpu, tex, w, h, false, false, false))
			return nullptr;
		const pl_shader_desc all[2] = { Sampled("src", src), Storage(tex) };
		if (!Compute(dispatch, "VideoProcessor repeat reuse: fp16 copy", nullptr,
			COPY_BODY, all, 2, nullptr, 0, w, h))
			return nullptr;
		return tex;
	}

	Warp::Warp(pl_log log, pl_gpu gpuIn, bool hostReadableIn)
		: gpu(gpuIn), hostReadable(hostReadableIn)
	{
		dispatch = pl_dispatch_create(log, gpu);
		GpuAttribution::Watch(dispatch, "rendered_warp");
	}

	Warp::~Warp()
	{
		if (warped)
			pl_tex_destroy(gpu, &warped);
		if (displacement)
			pl_tex_destroy(gpu, &displacement);   // D2 (audit 2026-10-14b: leaked)
		if (dispatch)
			pl_dispatch_destroy(&dispatch);
	}

	bool Warp::Run(pl_tex cached, pl_tex field, pl_tex frameTrust, float minTrustedShare,
		float shift, const Geometry& g, pl_tex& out, pl_tex subField, const Dejudder::Settings* matcher, pl_tex camera,
		pl_tex pixelMask, pl_tex vectorOk, pl_tex* displacementOut, float stepFraction,
		const float* homography, pl_tex cameraLabels, float cameraWeight)
	{
		out = nullptr;
		if (!dispatch || !cached || !field || !frameTrust)
		{
			error = "no cached picture or motion field";
			return false;
		}
		const int w = cached->params.w, h = cached->params.h;
		if (w <= 0 || h <= 0)
		{
			error = "invalid cached picture dimensions";
			return false;
		}
		if (!Ensure(gpu, warped, w, h, hostReadable, true))
		{
			error = "no storable rgba32f texture";
			return false;
		}
		// The cache is either the destination rectangle itself or the whole
		// target with the picture at the destination rectangle.
		const float targetW = std::fabs(g.targetCrop.x1 - g.targetCrop.x0);
		const float targetH = std::fabs(g.targetCrop.y1 - g.targetCrop.y0);
		const bool cropSized = std::fabs(targetW - static_cast<float>(w)) < 1.0f &&
			std::fabs(targetH - static_cast<float>(h)) < 1.0f;
		const float dstOrigin[2] = { cropSized ? 0.0f : std::fmin(g.targetCrop.x0, g.targetCrop.x1),
			cropSized ? 0.0f : std::fmin(g.targetCrop.y0, g.targetCrop.y1) };
		const float cropMin[2] = { std::fmax(0.0f, std::fmin(static_cast<float>(w), dstOrigin[0])),
			std::fmax(0.0f, std::fmin(static_cast<float>(h), dstOrigin[1])) };
		const float cropMax[2] = { std::fmax(cropMin[0], std::fmin(static_cast<float>(w), dstOrigin[0] + (targetW > 0.0f ? targetW : static_cast<float>(w)))),
			std::fmax(cropMin[1], std::fmin(static_cast<float>(h), dstOrigin[1] + (targetH > 0.0f ? targetH : static_cast<float>(h)))) };
		const bool flipTx = g.targetCrop.x1 < g.targetCrop.x0, flipTy = g.targetCrop.y1 < g.targetCrop.y0;
		const float srcOrigin[2] = { flipTx ? g.sourceCrop.x1 : g.sourceCrop.x0, flipTy ? g.sourceCrop.y1 : g.sourceCrop.y0 };
		const float srcPerDst[2] = {
			targetW > 0.0f ? ((flipTx ? (g.sourceCrop.x0 - g.sourceCrop.x1) : (g.sourceCrop.x1 - g.sourceCrop.x0)) / targetW) : 1.0f,
			targetH > 0.0f ? ((flipTy ? (g.sourceCrop.y0 - g.sourceCrop.y1) : (g.sourceCrop.y1 - g.sourceCrop.y0)) / targetH) : 1.0f };
		const float nlsActive = g.nls.valid ? 1.0f : 0.0f;
		const float nlsCurve = static_cast<float>(g.nls.curve);
		const float nlsGeometry = static_cast<float>(g.nls.geometry);
		const float nlsScale[2] = { static_cast<float>(g.nls.xScale), static_cast<float>(g.nls.yScale) };
		const float nlsProtect[2] = { static_cast<float>(g.nls.xProtect), static_cast<float>(g.nls.yProtect) };
		const float domSx = std::fabs(g.nlsDomain.x1 - g.nlsDomain.x0);
		const float domSy = std::fabs(g.nlsDomain.y1 - g.nlsDomain.y0);
		const float domain[4] = { (std::min)(g.nlsDomain.x0, g.nlsDomain.x1), (std::min)(g.nlsDomain.y0, g.nlsDomain.y1),
			domSx > 0.0f ? domSx : 1.0f, domSy > 0.0f ? domSy : 1.0f };
		const Dejudder::Settings none;
		const Dejudder::Settings& ms = matcher ? *matcher : none;
		const float featherPx = ms.holdFeatherPx;
		const float taperTol = ms.matchTolerance;
		const float taperSad = Dejudder::EffectiveTaperSad(ms.matchTolerance, ms.taperSad);
		static const char* const kHoldNames[Geometry::kMaxHolds] = {
			"hold0", "hold1", "hold2", "hold3", "hold4", "hold5", "hold6", "hold7"
		};
		float holds[Geometry::kMaxHolds][4] = {};
		for (int i = 0; i < Geometry::kMaxHolds && i < g.numHolds; ++i)
		{
			const pl_rect2df& r = g.holds[i];
			holds[i][0] = (std::min)(r.x0, r.x1);
			holds[i][1] = (std::min)(r.y0, r.y1);
			holds[i][2] = (std::max)(r.x0, r.x1);
			holds[i][3] = (std::max)(r.y0, r.y1);
		}
		const pl_shader_var variables[14] = {
			{ pl_var_vec2("dst_origin"), dstOrigin, true },
			{ pl_var_vec2("src_origin"), srcOrigin, true },
			{ pl_var_vec2("src_per_dst"), srcPerDst, true },
			{ pl_var_float("nls_active"), &nlsActive, true },
			{ pl_var_float("nls_curve"), &nlsCurve, true },
			{ pl_var_float("nls_geometry"), &nlsGeometry, true },
			{ pl_var_vec2("nls_scale"), nlsScale, true },
			{ pl_var_vec2("nls_protect"), nlsProtect, true },
			{ pl_var_vec4("nls_domain"), domain, true },
			{ pl_var_float("shift"), &shift, true },
			{ pl_var_float("min_trusted_share"), &minTrustedShare, true },
			{ pl_var_float("feather_px"), &featherPx, true },
			{ pl_var_float("taper_tol"), &taperTol, true },
			{ pl_var_float("taper_sad"), &taperSad, true } };
		float activeMin[2] = { cropMin[0], cropMin[1] }, activeMax[2] = { cropMax[0], cropMax[1] };
		if (g.hasActiveSourceRect && std::isfinite(g.activeSourceRect.x0) && std::isfinite(g.activeSourceRect.y0) &&
			std::isfinite(g.activeSourceRect.x1) && std::isfinite(g.activeSourceRect.y1) &&
			std::fabs(srcPerDst[0]) > 1e-8f && std::fabs(srcPerDst[1]) > 1e-8f)
		{
			auto invA = [&](int a, float sT) -> float {
				if (!g.nls.valid) return dstOrigin[a] + (sT - srcOrigin[a]) / srcPerDst[a];
				double lo = cropMin[a], hi = cropMax[a];
				auto ev = [&](double pV) {
					double u = ((srcOrigin[a] + (pV - dstOrigin[a]) * srcPerDst[a]) - domain[a]) / domain[a + 2];
					return domain[a] + std::fmax(0.0, std::fmin(1.0, NlsMaskMapping::MapCoordinate(
						u, a ? g.nls.yScale : g.nls.xScale, g.nls.curve, g.nls.geometry,
						a ? g.nls.yProtect : g.nls.xProtect))) * domain[a + 2];
				};
				const bool inc = ev(hi) >= ev(lo);
				for (int it = 0; it < 22; ++it) { const double m = 0.5 * (lo + hi); if ((ev(m) < sT) == inc) lo = m; else hi = m; }
				return static_cast<float>(0.5 * (lo + hi));
			};
			const float px0 = invA(0, g.activeSourceRect.x0), px1 = invA(0, g.activeSourceRect.x1);
			const float py0 = invA(1, g.activeSourceRect.y0), py1 = invA(1, g.activeSourceRect.y1);
			const float mx0 = std::fmax(cropMin[0], std::fmin(cropMax[0], std::fmin(px0, px1)));
			const float mx1 = std::fmax(cropMin[0], std::fmin(cropMax[0], std::fmax(px0, px1)));
			const float my0 = std::fmax(cropMin[1], std::fmin(cropMax[1], std::fmin(py0, py1)));
			const float my1 = std::fmax(cropMin[1], std::fmin(cropMax[1], std::fmax(py0, py1)));
			if (mx1 > mx0 && my1 > my0) { activeMin[0] = mx0; activeMin[1] = my0; activeMax[0] = mx1; activeMax[1] = my1; }
		}
		// The variables in use, in order (feather, then taper).
		pl_shader_var used[64];   // 11 + bounds 4 + feather 1 + taper 2 + holds 8 + object 1 + land 1 + step 1 + homography 5 + fastObjects 19 = 53
		int n = 0;
		for (int i = 0; i < 11; ++i) used[n++] = variables[i];
		used[n++] = { pl_var_vec2("crop_min"), cropMin, true };
		used[n++] = { pl_var_vec2("crop_max"), cropMax, true };
		used[n++] = { pl_var_vec2("active_min"), activeMin, true };
		used[n++] = { pl_var_vec2("active_max"), activeMax, true };
		if (ms.holdFeatherPx > 0.0f) used[n++] = variables[11];
		if (ms.blockTaper) { used[n++] = variables[12]; used[n++] = variables[13]; }
		if (g.numHolds > 0)
		{
			for (int i = 0; i < Geometry::kMaxHolds; ++i)
				used[n++] = { pl_var_vec4(kHoldNames[i]), holds[i], true };
		}
		// Delta 14 R-B: object_strength, and the camera when given.
		const float objectStrength = ms.objectStrength;
		const bool object = ms.objectStrength < 1.0f;
		if (object) used[n++] = { pl_var_float("object_strength"), &objectStrength, true };
		pl_shader_desc descriptors[10];
		int numDesc = 0;
		descriptors[numDesc++] = Sampled("cached", cached);
		descriptors[numDesc++] = Sampled("field", field);
		descriptors[numDesc++] = Sampled("frame_trust", frameTrust);
		descriptors[numDesc++] = Storage(warped);
		if (subField) descriptors[numDesc++] = Sampled("sub_field", subField);
		if (object && camera) descriptors[numDesc++] = Sampled("camera", camera);
		// M6: the pixel weights (bilinear).
		const bool pixel = ms.pixelTrust && pixelMask;
		float pixMaskSrcRect[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		if (pixel)
		{
			pl_shader_desc mask = Sampled("pix_mask", pixelMask);
			mask.binding.sample_mode = PL_TEX_SAMPLE_LINEAR;
			descriptors[numDesc++] = mask;
			if (vectorOk)
				descriptors[numDesc++] = Sampled("vector_ok", vectorOk);
			const pl_rect2df& mr = (g.hasActiveSourceRect &&
				std::isfinite(g.activeSourceRect.x0) && std::isfinite(g.activeSourceRect.y0) &&
				std::isfinite(g.activeSourceRect.x1) && std::isfinite(g.activeSourceRect.y1) &&
				std::fabs(g.activeSourceRect.x1 - g.activeSourceRect.x0) > 0.0f &&
				std::fabs(g.activeSourceRect.y1 - g.activeSourceRect.y0) > 0.0f)
				? g.activeSourceRect
				: g.sourceCrop;
			const float fallbackW = static_cast<float>(pixelMask->params.w * 2);
			const float fallbackH = static_cast<float>(pixelMask->params.h * 2);
			if (std::isfinite(mr.x0) && std::isfinite(mr.y0) && std::isfinite(mr.x1) && std::isfinite(mr.y1) &&
			    std::fabs(mr.x1 - mr.x0) > 0.0f && std::fabs(mr.y1 - mr.y0) > 0.0f)
			{
				pixMaskSrcRect[0] = (std::min)(mr.x0, mr.x1);
				pixMaskSrcRect[1] = (std::min)(mr.y0, mr.y1);
				pixMaskSrcRect[2] = (std::max)(mr.x0, mr.x1);
				pixMaskSrcRect[3] = (std::max)(mr.y0, mr.y1);
			}
			else
			{
				pixMaskSrcRect[2] = fallbackW;
				pixMaskSrcRect[3] = fallbackH;
			}
			used[n++] = { pl_var_vec4("pix_mask_src_rect"), pixMaskSrcRect, true };
		}
		const bool landCheck = pixel && ms.landingCheck > 0.0f;
		const float landA = ms.landingCheck;
		if (landCheck) used[n++] = { pl_var_float("land_a"), &landA, true };
		// Planner D2: the per-pixel displacement (rgba16f, the cache's size).
		const bool writeDisp = displacementOut != nullptr;
		if (writeDisp)
		{
			*displacementOut = nullptr;
			if (!Ensure(gpu, displacement, w, h, hostReadable))
			{
				error = "no storable rgba16f texture for the displacement";
				return false;
			}
			pl_shader_desc d{};
			d.desc.name = "disp";
			d.desc.type = PL_DESC_STORAGE_IMG;
			d.desc.access = PL_DESC_ACCESS_WRITEONLY;
			d.binding.object = displacement;
			descriptors[numDesc++] = d;
			used[n++] = { pl_var_float("step_fraction"), &stepFraction, true };
		}
		// W4-6.8 (T2#5) + D3 #7: optional 3x3 P7/P9 camera homography + P8 camera labels + StrictPolicy blend weight.
		const float camWeight = (std::isfinite(cameraWeight) && cameraWeight > 0.0f) ? (std::min)(1.0f, cameraWeight) : 0.0f;
		const bool useHomography = HasFiniteHomography(homography) && camWeight > 0.0f;
		const bool hasLabels = useHomography && cameraLabels != nullptr && cameraLabels->params.format != nullptr &&
			cameraLabels->params.w > 0 && cameraLabels->params.h > 0;
		const bool labelsRgba = hasLabels && cameraLabels->params.format->num_components >= 4;
		float camH0[3] = { 1.0f, 0.0f, 0.0f };
		float camH1[3] = { 0.0f, 1.0f, 0.0f };
		float camH2[3] = { 0.0f, 0.0f, 1.0f };
		float labelPitch[2] = { 16.0f, 16.0f };
		if (useHomography)
		{
			camH0[0] = homography[0]; camH0[1] = homography[1]; camH0[2] = homography[2];
			camH1[0] = homography[3]; camH1[1] = homography[4]; camH1[2] = homography[5];
			camH2[0] = homography[6]; camH2[1] = homography[7]; camH2[2] = homography[8];
			used[n++] = { pl_var_vec3("cam_h0"), camH0, true };
			used[n++] = { pl_var_vec3("cam_h1"), camH1, true };
			used[n++] = { pl_var_vec3("cam_h2"), camH2, true };
			used[n++] = { pl_var_float("cam_weight"), &camWeight, true };
			if (hasLabels)
			{
				LabelGridPitch(g, field, cameraLabels, labelPitch);
				used[n++] = { pl_var_vec2("label_pitch"), labelPitch, true };
				descriptors[numDesc++] = Sampled("cam_labels", cameraLabels);
			}
		}
		const int rawFoCount = (g.numFastObjects > 0)
			? (std::min)(g.numFastObjects, Geometry::kMaxFastObjects) : 0;   // VPV-FALLBACK none: fixed uniform array bound
		float foPos[8][4] = {};
		float foAxis[8][4] = {};
		float foRad[2][4] = {};
		int foCount = 0;
		for (int i = 0; i < rawFoCount; ++i)
		{
			const Geometry::FastObjectWarpCapsule& c = g.fastObjects[static_cast<size_t>(i)];
			if (!std::isfinite(c.p0X) || !std::isfinite(c.p0Y) ||
				!std::isfinite(c.pShiftX) || !std::isfinite(c.pShiftY) ||
				!std::isfinite(c.radiusPx) || !(c.radiusPx > 0.0f))
				continue;
			foPos[foCount][0] = c.p0X; foPos[foCount][1] = c.p0Y;
			foPos[foCount][2] = c.pShiftX; foPos[foCount][3] = c.pShiftY;
			foAxis[foCount][0] = std::isfinite(c.h0X) ? c.h0X : 0.0f;
			foAxis[foCount][1] = std::isfinite(c.h0Y) ? c.h0Y : 0.0f;
			foAxis[foCount][2] = std::isfinite(c.hShiftX) ? c.hShiftX : foAxis[foCount][0];
			foAxis[foCount][3] = std::isfinite(c.hShiftY) ? c.hShiftY : foAxis[foCount][1];
			foRad[foCount / 4][foCount % 4] = c.radiusPx;
			++foCount;
		}
		float activeSrcRect[4] = {};
		const float foCountF = static_cast<float>(foCount);
		if (foCount > 0)
		{
			ActiveSourceRectInset(g, activeSrcRect);
			static const char* const kRwFoPosNames[8] = { "rw_fo_pos0", "rw_fo_pos1", "rw_fo_pos2", "rw_fo_pos3", "rw_fo_pos4", "rw_fo_pos5", "rw_fo_pos6", "rw_fo_pos7" };
			static const char* const kRwFoAxisNames[8] = { "rw_fo_axis0", "rw_fo_axis1", "rw_fo_axis2", "rw_fo_axis3", "rw_fo_axis4", "rw_fo_axis5", "rw_fo_axis6", "rw_fo_axis7" };
			used[n++] = { pl_var_vec4("active_src_rect"), activeSrcRect, true };
			used[n++] = { pl_var_float("rw_fo_count"), &foCountF, true };
			for (int i = 0; i < 8; ++i) used[n++] = { pl_var_vec4(kRwFoPosNames[i]), foPos[i], true };
			for (int i = 0; i < 8; ++i) used[n++] = { pl_var_vec4(kRwFoAxisNames[i]), foAxis[i], true };
			used[n++] = { pl_var_vec4("rw_fo_rad0"), foRad[0], true };
			used[n++] = { pl_var_vec4("rw_fo_rad1"), foRad[1], true };
		}
		const uint32_t headerKey =
			(pixel ? 1u : 0u) |
			(writeDisp ? 2u : 0u) |
			(pixel && ms.pixelTrustedVectors ? 4u : 0u) |
			(pixel && vectorOk ? 8u : 0u) |
			(pixel && ms.pixelTrustMotion ? 16u : 0u) |
			(landCheck ? 32u : 0u) |
			(object ? 64u : 0u) |
			(object && camera ? 128u : 0u) |
			(subField != nullptr ? 256u : 0u) |
			(ms.holdFeatherPx > 0.0f ? 512u : 0u) |
			(ms.blockTaper ? 1024u : 0u) |
			(g.numHolds > 0 ? 2048u : 0u) |
			(useHomography ? 4096u : 0u) |
			(hasLabels ? 8192u : 0u) |
			(labelsRgba ? 16384u : 0u) |
			(foCount > 0 ? 32768u : 0u);
		static Vpv::ShaderHeaderCache warpHeaderCache;
		const char* header = warpHeaderCache.Get(headerKey, [&]() {
			return std::string(pixel ? "#define PIXEL_TRUST\n" : "") + (writeDisp ? "#define WRITE_DISP 1\n" : "") +
				(pixel && ms.pixelTrustedVectors ? "#define PIXEL_TRUSTED_VECTORS 1\n" : "") +
				(pixel && vectorOk ? "#define PIXEL_OWN_VECTORS 1\n" : "") +
				(pixel && ms.pixelTrustMotion ? "#define PIXEL_MOTION 1\n" : "") +
				(landCheck ? "#define LAND_A 1\n" : "") +
				(useHomography ? "#define CAMERA_HOMOGRAPHY 1\n" : "") +
				(hasLabels ? "#define CAMERA_LABELS 1\n" : "") +
				(labelsRgba ? "#define CAMERA_LABELS_RGBA 1\n" : "") +
				OcclusionMask::NlsMapGlsl() +
				Dejudder::WarpHeader(ms, subField != nullptr, object && camera) + (g.numHolds > 0 ? HOLDS_GLSL : "") +
				(pixel ? Dejudder::FieldAllGlsl() : "") +
				(useHomography ? CAMERA_HOMOGRAPHY_GLSL : "") +
				(foCount > 0 ? FAST_OBJECTS_RW_GLSL : "") +
				WARP_FUNCTIONS_SOURCE_ONLY +
				VpComposed::CubicGlslClamped() +
				WARP_CUBIC_CLAMP_GLSL;
		});
		if (!Compute(dispatch, "VideoProcessor de-judder: warp the rendered picture (6d)", header, WARP_BODY,
			descriptors, numDesc, used, n, w, h))
		{
			error = "rendered warp rejected or failed";
			return false;
		}
		out = warped;
		if (writeDisp)
			*displacementOut = displacement;
		return true;
	}

	VectorField::VectorField(pl_log log, pl_gpu gpuIn, bool hostReadableIn)
		: gpu(gpuIn), hostReadable(hostReadableIn)
	{
		dispatch = pl_dispatch_create(log, gpu);
		GpuAttribution::Watch(dispatch, "rendered_warp_field");
	}

	VectorField::~VectorField()
	{
		if (vectors)
			pl_tex_destroy(gpu, &vectors);
		if (dispatch)
			pl_dispatch_destroy(&dispatch);
	}

	bool VectorField::Run(pl_tex field, pl_tex frameTrust, float minTrustedShare, float shiftStep, const Geometry& g,
		int w, int h, pl_tex& out, pl_tex subField, const Dejudder::Settings* matcher, pl_tex camera, bool toNext,
		const float* homography, pl_tex cameraLabels, float cameraWeight)
	{
		out = nullptr;
		if (!dispatch || !field || !frameTrust || w <= 0 || h <= 0)
		{
			error = "no motion field";
			return false;
		}
		const int bw = Blocks(w), bh = Blocks(h);
		if (!Ensure(gpu, vectors, bw, bh, hostReadable))
		{
			error = "no storable rgba16f texture";
			return false;
		}
		// The OUTPUT picture is the cache's size: the destination rectangle
		// itself or the whole target (as in Warp::Run).
		const float targetW = std::fabs(g.targetCrop.x1 - g.targetCrop.x0);
		const float targetH = std::fabs(g.targetCrop.y1 - g.targetCrop.y0);
		const bool cropSized = std::fabs(targetW - static_cast<float>(w)) < 1.0f &&
			std::fabs(targetH - static_cast<float>(h)) < 1.0f;
		const bool flipTx = g.targetCrop.x1 < g.targetCrop.x0, flipTy = g.targetCrop.y1 < g.targetCrop.y0;
		const float dstOrigin[2] = { cropSized ? 0.0f : std::fmin(g.targetCrop.x0, g.targetCrop.x1),
			cropSized ? 0.0f : std::fmin(g.targetCrop.y0, g.targetCrop.y1) };
		const float cropMin[2] = { std::fmax(0.0f, std::fmin(static_cast<float>(w), dstOrigin[0])),
			std::fmax(0.0f, std::fmin(static_cast<float>(h), dstOrigin[1])) };
		const float cropMax[2] = { std::fmax(cropMin[0], std::fmin(static_cast<float>(w), dstOrigin[0] + (targetW > 0.0f ? targetW : static_cast<float>(w)))),
			std::fmax(cropMin[1], std::fmin(static_cast<float>(h), dstOrigin[1] + (targetH > 0.0f ? targetH : static_cast<float>(h)))) };
		const float srcOrigin[2] = { flipTx ? g.sourceCrop.x1 : g.sourceCrop.x0, flipTy ? g.sourceCrop.y1 : g.sourceCrop.y0 };
		const float srcPerDst[2] = {
			targetW > 0.0f ? ((flipTx ? (g.sourceCrop.x0 - g.sourceCrop.x1) : (g.sourceCrop.x1 - g.sourceCrop.x0)) / targetW) : 1.0f,
			targetH > 0.0f ? ((flipTy ? (g.sourceCrop.y0 - g.sourceCrop.y1) : (g.sourceCrop.y1 - g.sourceCrop.y0)) / targetH) : 1.0f };
		const float nlsActive = g.nls.valid ? 1.0f : 0.0f;
		const float nlsCurve = static_cast<float>(g.nls.curve);
		const float nlsGeometry = static_cast<float>(g.nls.geometry);
		const float nlsScale[2] = { static_cast<float>(g.nls.xScale), static_cast<float>(g.nls.yScale) };
		const float nlsProtect[2] = { static_cast<float>(g.nls.xProtect), static_cast<float>(g.nls.yProtect) };
		const float domSx = std::fabs(g.nlsDomain.x1 - g.nlsDomain.x0);
		const float domSy = std::fabs(g.nlsDomain.y1 - g.nlsDomain.y0);
		const float domain[4] = { (std::min)(g.nlsDomain.x0, g.nlsDomain.x1), (std::min)(g.nlsDomain.y0, g.nlsDomain.y1),
			domSx > 0.0f ? domSx : 1.0f, domSy > 0.0f ? domSy : 1.0f };
		const Dejudder::Settings none;
		const Dejudder::Settings& ms = matcher ? *matcher : none;
		const float taperTol = ms.matchTolerance;
		const float taperSad = Dejudder::EffectiveTaperSad(ms.matchTolerance, ms.taperSad);
		// The feather is the warp's blend toward A; the field uses each
		// block's own vector (the per-pixel gate checks the rest), so it
		// is left out (no FEATHER define).
		Dejudder::Settings fieldSettings = ms;
		fieldSettings.holdFeatherPx = 0.0f;
		static const char* const kHoldNames[Geometry::kMaxHolds] = {
			"hold0", "hold1", "hold2", "hold3", "hold4", "hold5", "hold6", "hold7"
		};
		float holds[Geometry::kMaxHolds][4] = {};
		for (int i = 0; i < Geometry::kMaxHolds && i < g.numHolds; ++i)
		{
			const pl_rect2df& r = g.holds[i];
			holds[i][0] = (std::min)(r.x0, r.x1);
			holds[i][1] = (std::min)(r.y0, r.y1);
			holds[i][2] = (std::max)(r.x0, r.x1);
			holds[i][3] = (std::max)(r.y0, r.y1);
		}
		float activeMin[2] = { cropMin[0], cropMin[1] }, activeMax[2] = { cropMax[0], cropMax[1] };
		if (g.hasActiveSourceRect && std::isfinite(g.activeSourceRect.x0) && std::isfinite(g.activeSourceRect.y0) &&
			std::isfinite(g.activeSourceRect.x1) && std::isfinite(g.activeSourceRect.y1) &&
			std::fabs(srcPerDst[0]) > 1e-8f && std::fabs(srcPerDst[1]) > 1e-8f)
		{
			auto invA = [&](int a, float sT) -> float {
				if (!g.nls.valid) return dstOrigin[a] + (sT - srcOrigin[a]) / srcPerDst[a];
				double lo = cropMin[a], hi = cropMax[a];
				auto ev = [&](double pV) {
					double u = ((srcOrigin[a] + (pV - dstOrigin[a]) * srcPerDst[a]) - domain[a]) / domain[a + 2];
					return domain[a] + std::fmax(0.0, std::fmin(1.0, NlsMaskMapping::MapCoordinate(
						u, a ? g.nls.yScale : g.nls.xScale, g.nls.curve, g.nls.geometry, a ? g.nls.yProtect : g.nls.xProtect))) * domain[a + 2];
				};
				const bool inc = ev(hi) >= ev(lo);
				for (int it = 0; it < 22; ++it) { const double m = 0.5 * (lo + hi); if ((ev(m) < sT) == inc) lo = m; else hi = m; }
				return static_cast<float>(0.5 * (lo + hi));
			};
			const float px0 = invA(0, g.activeSourceRect.x0), px1 = invA(0, g.activeSourceRect.x1);
			const float py0 = invA(1, g.activeSourceRect.y0), py1 = invA(1, g.activeSourceRect.y1);
			const float mx0 = std::fmax(cropMin[0], std::fmin(cropMax[0], std::fmin(px0, px1)));
			const float mx1 = std::fmax(cropMin[0], std::fmin(cropMax[0], std::fmax(px0, px1)));
			const float my0 = std::fmax(cropMin[1], std::fmin(cropMax[1], std::fmin(py0, py1)));
			const float my1 = std::fmax(cropMin[1], std::fmin(cropMax[1], std::fmax(py0, py1)));
			if (mx1 > mx0 && my1 > my0) { activeMin[0] = mx0; activeMin[1] = my0; activeMax[0] = mx1; activeMax[1] = my1; }
		}
		pl_shader_var used[64];   // 15 + taper 2 + holds 8 + object 1 + homography 5 + fastObjects 20 = 51
		int n = 0;
		used[n++] = { pl_var_vec2("dst_origin"), dstOrigin, true };
		used[n++] = { pl_var_vec2("src_origin"), srcOrigin, true };
		used[n++] = { pl_var_vec2("src_per_dst"), srcPerDst, true };
		used[n++] = { pl_var_float("nls_active"), &nlsActive, true };
		used[n++] = { pl_var_float("nls_curve"), &nlsCurve, true };
		used[n++] = { pl_var_float("nls_geometry"), &nlsGeometry, true };
		used[n++] = { pl_var_vec2("nls_scale"), nlsScale, true };
		used[n++] = { pl_var_vec2("nls_protect"), nlsProtect, true };
		used[n++] = { pl_var_vec4("nls_domain"), domain, true };
		used[n++] = { pl_var_float("shift"), &shiftStep, true };
		used[n++] = { pl_var_float("min_trusted_share"), &minTrustedShare, true };
		used[n++] = { pl_var_vec2("crop_min"), cropMin, true };
		used[n++] = { pl_var_vec2("crop_max"), cropMax, true };
		used[n++] = { pl_var_vec2("active_min"), activeMin, true };
		used[n++] = { pl_var_vec2("active_max"), activeMax, true };
		if (fieldSettings.blockTaper)
		{
			used[n++] = { pl_var_float("taper_tol"), &taperTol, true };
			used[n++] = { pl_var_float("taper_sad"), &taperSad, true };
		}
		if (g.numHolds > 0)
		{
			for (int i = 0; i < Geometry::kMaxHolds; ++i)
				used[n++] = { pl_var_vec4(kHoldNames[i]), holds[i], true };
		}
		// Delta 14 R-B: the extra's picture moved by the split vector, so its
		// motion for the sigma-delta is the split vector too.
		const float objectStrength = fieldSettings.objectStrength;
		const bool object = fieldSettings.objectStrength < 1.0f;
		if (object) used[n++] = { pl_var_float("object_strength"), &objectStrength, true };
		pl_shader_desc descriptors[6];
		int numDesc = 0;
		descriptors[numDesc++] = Sampled("field", field);
		descriptors[numDesc++] = Sampled("frame_trust", frameTrust);
		descriptors[numDesc++] = Storage(vectors);
		if (subField) descriptors[numDesc++] = Sampled("sub_field", subField);
		if (object && camera) descriptors[numDesc++] = Sampled("camera", camera);
		// W4-6.8 (T2#5) + D3 #7: optional 3x3 P7/P9 camera homography + P8 camera labels + StrictPolicy blend weight.
		const float camWeight = (std::isfinite(cameraWeight) && cameraWeight > 0.0f) ? (std::min)(1.0f, cameraWeight) : 0.0f;
		const bool useHomography = HasFiniteHomography(homography) && camWeight > 0.0f;
		const bool hasLabels = useHomography && cameraLabels != nullptr && cameraLabels->params.format != nullptr &&
			cameraLabels->params.w > 0 && cameraLabels->params.h > 0;
		const bool labelsRgba = hasLabels && cameraLabels->params.format->num_components >= 4;
		float camH0[3] = { 1.0f, 0.0f, 0.0f };
		float camH1[3] = { 0.0f, 1.0f, 0.0f };
		float camH2[3] = { 0.0f, 0.0f, 1.0f };
		float labelPitch[2] = { 16.0f, 16.0f };
		if (useHomography)
		{
			camH0[0] = homography[0]; camH0[1] = homography[1]; camH0[2] = homography[2];
			camH1[0] = homography[3]; camH1[1] = homography[4]; camH1[2] = homography[5];
			camH2[0] = homography[6]; camH2[1] = homography[7]; camH2[2] = homography[8];
			used[n++] = { pl_var_vec3("cam_h0"), camH0, true };
			used[n++] = { pl_var_vec3("cam_h1"), camH1, true };
			used[n++] = { pl_var_vec3("cam_h2"), camH2, true };
			used[n++] = { pl_var_float("cam_weight"), &camWeight, true };
			if (hasLabels)
			{
				LabelGridPitch(g, field, cameraLabels, labelPitch);
				used[n++] = { pl_var_vec2("label_pitch"), labelPitch, true };
				descriptors[numDesc++] = Sampled("cam_labels", cameraLabels);
			}
		}
		const int rawFoCount = (!toNext && g.numFastObjects > 0)
			? (std::min)(g.numFastObjects, Geometry::kMaxFastObjects) : 0;   // VPV-FALLBACK none: fixed uniform array bound
		float foPos[8][4] = {};
		float foAxis[8][4] = {};
		float foRad[2][4] = {};
		float activeSrcRect[4] = {};
		int foCount = 0;
		for (int i = 0; i < rawFoCount; ++i)
		{
			const Geometry::FastObjectWarpCapsule& c = g.fastObjects[static_cast<size_t>(i)];
			if (!std::isfinite(c.p0X) || !std::isfinite(c.p0Y) ||
				!std::isfinite(c.pShiftX) || !std::isfinite(c.pShiftY) ||
				!std::isfinite(c.radiusPx) || !(c.radiusPx > 0.0f))
				continue;
			foPos[foCount][0] = c.p0X; foPos[foCount][1] = c.p0Y;
			foPos[foCount][2] = c.pShiftX; foPos[foCount][3] = c.pShiftY;
			foAxis[foCount][0] = std::isfinite(c.h0X) ? c.h0X : 0.0f;
			foAxis[foCount][1] = std::isfinite(c.h0Y) ? c.h0Y : 0.0f;
			foAxis[foCount][2] = std::isfinite(c.hShiftX) ? c.hShiftX : foAxis[foCount][0];
			foAxis[foCount][3] = std::isfinite(c.hShiftY) ? c.hShiftY : foAxis[foCount][1];
			foRad[foCount / 4][foCount % 4] = c.radiusPx;
			++foCount;
		}
		const float foCountF = static_cast<float>(foCount);
		if (foCount > 0)
		{
			ActiveSourceRectInset(g, activeSrcRect);
			static const char* const kRwFoPosNames[8] = { "rw_fo_pos0", "rw_fo_pos1", "rw_fo_pos2", "rw_fo_pos3", "rw_fo_pos4", "rw_fo_pos5", "rw_fo_pos6", "rw_fo_pos7" };
			static const char* const kRwFoAxisNames[8] = { "rw_fo_axis0", "rw_fo_axis1", "rw_fo_axis2", "rw_fo_axis3", "rw_fo_axis4", "rw_fo_axis5", "rw_fo_axis6", "rw_fo_axis7" };
			used[n++] = { pl_var_vec4("active_src_rect"), activeSrcRect, true };
			used[n++] = { pl_var_float("rw_fo_count"), &foCountF, true };
			for (int i = 0; i < 8; ++i) used[n++] = { pl_var_vec4(kRwFoPosNames[i]), foPos[i], true };
			for (int i = 0; i < 8; ++i) used[n++] = { pl_var_vec4(kRwFoAxisNames[i]), foAxis[i], true };
			used[n++] = { pl_var_vec4("rw_fo_rad0"), foRad[0], true };
			used[n++] = { pl_var_vec4("rw_fo_rad1"), foRad[1], true };
		}
		const uint32_t headerKey =
			(toNext ? 1u : 0u) |
			(object ? 2u : 0u) |
			(object && camera ? 4u : 0u) |
			(subField != nullptr ? 8u : 0u) |
			(fieldSettings.blockTaper ? 16u : 0u) |
			(g.numHolds > 0 ? 32u : 0u) |
			(useHomography ? 64u : 0u) |
			(hasLabels ? 128u : 0u) |
			(labelsRgba ? 256u : 0u) |
			(foCount > 0 ? 512u : 0u);
		static Vpv::ShaderHeaderCache fieldHeaderCache;
		const char* header = fieldHeaderCache.Get(headerKey, [&]() {
			return std::string(toNext ? "#define TO_NEXT 1\n" : "") +
				(useHomography ? "#define CAMERA_HOMOGRAPHY 1\n" : "") +
				(hasLabels ? "#define CAMERA_LABELS 1\n" : "") +
				(labelsRgba ? "#define CAMERA_LABELS_RGBA 1\n" : "") +
				OcclusionMask::NlsMapGlsl() +
				Dejudder::WarpHeader(fieldSettings, subField != nullptr, object && camera) + (g.numHolds > 0 ? HOLDS_GLSL : "") +
				(foCount > 0 ? FAST_OBJECTS_RW_GLSL : "") +
				(useHomography ? CAMERA_HOMOGRAPHY_GLSL : "") +
				WARP_FUNCTIONS_SOURCE_ONLY;
		});
		if (!Compute(dispatch, toNext ? "VideoProcessor sigma-delta vectors to the next frame (de-judder field)" :
			"VideoProcessor sigma-delta vectors from the de-judder field (delta 8 R1)", header,
			FIELD_BODY, descriptors, numDesc, used, n, bw, bh))
		{
			error = "vector field rejected or failed";
			return false;
		}
		out = vectors;
		return true;
	}

	void PopulateFastObjects(const FastObjects::FastObjectTrackSet* tracks, uint64_t expectedFrameIndex, float shift, Geometry& geo)
	{
		geo.numFastObjects = 0;
		if (tracks == nullptr || !tracks->hasFrame || tracks->count == 0u)
			return;
		if (expectedFrameIndex != 0u && tracks->frameIndex != expectedFrameIndex)
			return;
		const uint32_t tn = (std::min)(tracks->count, FastObjects::kMaxTracksHardCap);   // VPV-FALLBACK none: array bound (count never exceeds fixed capacity)
		int picked[Geometry::kMaxFastObjects];
		int pickedCount = 0;
		for (uint32_t ti = 0; ti < tn; ++ti)
		{
			const FastObjects::FastObjectTrack& trk = tracks->tracks[ti];
			if (!FastObjects::IsMeasuredValid(trk))
				continue;
			if (!std::isfinite(trk.confidence) || !std::isfinite(trk.radiusPx) || !(trk.radiusPx >= 0.0f) ||
				!std::isfinite(trk.cx) || !std::isfinite(trk.cy) || !std::isfinite(trk.vx) || !std::isfinite(trk.vy))
				continue;
			if (pickedCount < Geometry::kMaxFastObjects)
			{
				picked[pickedCount++] = static_cast<int>(ti);
			}
			else
			{
				int worst = 0;
				for (int k = 1; k < Geometry::kMaxFastObjects; ++k)
				{
					if (tracks->tracks[picked[k]].confidence < tracks->tracks[picked[worst]].confidence)
						worst = k;
				}
				if (trk.confidence > tracks->tracks[picked[worst]].confidence)
					picked[worst] = static_cast<int>(ti);
			}
		}
		std::sort(picked, picked + pickedCount, [&](int a, int b) {
			return tracks->tracks[a].confidence != tracks->tracks[b].confidence
				? tracks->tracks[a].confidence > tracks->tracks[b].confidence : a < b;
		});
		for (int k = 0; k < pickedCount; ++k)
		{
			const FastObjects::FastObjectTrack& trk = tracks->tracks[picked[k]];
			float px = 0.0f, py = 0.0f;
			FastObjects::EvaluateTrackPosition(trk, shift, px, py);
			if (!std::isfinite(px) || !std::isfinite(py))
				continue;
			Geometry::FastObjectWarpCapsule cap{};
			cap.p0X = trk.cx;
			cap.p0Y = trk.cy;
			cap.pShiftX = px;
			cap.pShiftY = py;
			cap.radiusPx = (std::max)(trk.radiusPx, 1.0f);
			const bool twoLeg = (trk.type == FastObjects::TrajectoryType::Impulse && trk.hasImpulse &&
				trk.impulseTau > 1e-4f && trk.impulseTau < 1.0f - 1e-4f &&
				std::isfinite(trk.impulseX) && std::isfinite(trk.impulseY));
			const bool hasValidNextStreak = trk.hasNextStreak &&
				std::isfinite(trk.nextStreakLenPx) && trk.nextStreakLenPx > cap.radiusPx &&
				std::isfinite(trk.nextStreakAngleRad);
			if (std::isfinite(trk.streakLenPx) && trk.streakLenPx > cap.radiusPx && std::isfinite(trk.streakAngleRad))
			{
				const float halfChord = 0.5f * trk.streakLenPx;
				cap.h0X = halfChord * std::cos(trk.streakAngleRad);
				cap.h0Y = halfChord * std::sin(trk.streakAngleRad);
				const bool curvedOrBounce = twoLeg ||
					trk.type == FastObjects::TrajectoryType::Ballistic ||
					(std::isfinite(trk.ax) && std::fabs(trk.ax) > 1e-6f) ||
					(std::isfinite(trk.ay) && std::fabs(trk.ay) > 1e-6f);
				if (twoLeg && shift > trk.impulseTau && hasValidNextStreak)
				{
					const float halfChord1 = 0.5f * trk.nextStreakLenPx;
					cap.hShiftX = halfChord1 * std::cos(trk.nextStreakAngleRad);
					cap.hShiftY = halfChord1 * std::sin(trk.nextStreakAngleRad);
				}
				else if (curvedOrBounce)
				{
					const float eps = 1e-2f;
					const float clampedT = (std::max)(0.0f, (std::min)(1.0f, shift));
					float tMinus = (std::max)(0.0f, clampedT - eps);
					float tPlus = (std::min)(1.0f, clampedT + eps);
					if (twoLeg)
					{
						if (clampedT <= trk.impulseTau)
						{
							tPlus = (std::min)(trk.impulseTau, clampedT + eps);
							tMinus = (std::max)(0.0f, tPlus - eps);
						}
						else
						{
							tMinus = (std::max)(trk.impulseTau, clampedT - eps);
							tPlus = (std::min)(1.0f, tMinus + eps);
						}
					}
					float xm = 0.0f, ym = 0.0f, xp = 0.0f, yp = 0.0f;
					FastObjects::EvaluateTrackPosition(trk, tMinus, xm, ym);
					FastObjects::EvaluateTrackPosition(trk, tPlus, xp, yp);
					const float tLen = std::hypot(xp - xm, yp - ym);
					if (tLen > 1e-4f)
					{
						cap.hShiftX = halfChord * ((xp - xm) / tLen);
						cap.hShiftY = halfChord * ((yp - ym) / tLen);
					}
					else
					{
						cap.hShiftX = cap.h0X;
						cap.hShiftY = cap.h0Y;
					}
				}
				else
				{
					cap.hShiftX = cap.h0X;
					cap.hShiftY = cap.h0Y;
				}
			}
			else if (twoLeg && shift > trk.impulseTau && hasValidNextStreak)
			{
				const float halfChord1 = 0.5f * trk.nextStreakLenPx;
				cap.hShiftX = halfChord1 * std::cos(trk.nextStreakAngleRad);
				cap.hShiftY = halfChord1 * std::sin(trk.nextStreakAngleRad);
			}
			geo.fastObjects[static_cast<size_t>(geo.numFastObjects++)] = cap;
		}
	}

	pl_frame Frame(pl_tex tex, const pl_color_repr& repr, const pl_color_space& color)
	{
		pl_frame frame{};
		frame.num_planes = 1;
		frame.planes[0].texture = tex;
		frame.planes[0].components = 3;
		for (int i = 0; i < 3; ++i)
			frame.planes[0].component_mapping[i] = i;
		frame.repr = repr;
		frame.repr.alpha = PL_ALPHA_NONE;
		frame.repr.bits = pl_bit_encoding{};
		frame.color = color;
		frame.crop.x1 = static_cast<float>(tex ? tex->params.w : 0);
		frame.crop.y1 = static_cast<float>(tex ? tex->params.h : 0);
		return frame;
	}

	pl_render_params OutputOnly(const pl_render_params& a, const std::vector<const pl_hook*>& hooks,
		std::vector<const pl_hook*>& kept)
	{
		kept.clear();
		for (const pl_hook* hook : hooks)
			if (hook && hook->stages != 0 && (hook->stages & ~static_cast<unsigned>(PL_HOOK_OUTPUT)) == 0)
				kept.push_back(hook);
		pl_render_params p = a;
		p.hooks = kept.empty() ? nullptr : kept.data();
		p.num_hooks = static_cast<int>(kept.size());
		p.deband_params = nullptr;
		p.color_adjustment = nullptr;
		p.peak_detect_params = nullptr;
		p.cone_params = nullptr;
		p.distort_params = nullptr;
		p.lut = nullptr;
		p.lut_type = PL_LUT_UNKNOWN;
		return p;
	}
}
