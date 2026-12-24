// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/motion/consumers/FrameInterpolator.h>
#include <VP-V/modules/motion/consumers/RenderedWarp.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>
#include <VP-V/modules/repair/grain_split/BandMemo.h>
#include <VP-V/modules/repair/grain_split/BandMemoFill.h>
#include <VP-V/core/GpuAttributionPl.h>
#include <VP-V/core/ShaderHeaderCache.h>

#include <VP-V/core/vprenderer/GrainPreserve.h>

#include <libplacebo/shaders/custom.h>

#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace Interpolator
{
	namespace
	{
		// One plane at phase t (see FrameInterpolator.h). Positions in this plane's
		// pixels; plane_scale converts them to source-luma pixels (the field's
		// space): (1, 1) for luma, the chroma subsampling for CbCr.
		const char* const INTERPOLATE_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    vec4 a0 = texelFetch(src_a, q, 0);
    vec4 b0 = texelFetch(src_b, q, 0);
    vec4 outv;
    bool stillHere = false;   // unchanged content, no motion: the pixel itself (near-black fix)
    if (phase <= 0.0) {
        outv = a0;
    } else if (phase >= 1.0) {
        outv = b0;
    } else if (texelFetch(frame_trust, ivec2(0), 0).r < min_trusted_share) {
        // A cut between A and B: the nearest frame whole (never a blend of two scenes).
        outv = phase < 0.5 ? a0 : b0;
    } else if (!in_pic((vec2(q) + vec2(0.5)) * plane_scale)) {
        outv = a0;
    } else {
        vec2 lp = (vec2(q) + vec2(0.5)) * plane_scale;   // source-luma pixels
        bool foHandled = false;
#ifdef HAS_FAST_OBJECTS
        {
            vec2 foToPrev, foToNext;
            int foHit = fo_sample(lp, foToPrev, foToNext);
            if (foHit == 1) {
                vec4 sa = bilerp_a((lp + foToPrev) / plane_scale);
                vec4 sb = bilerp_b((lp + foToNext) / plane_scale);
                outv = mix(sa, sb, phase);
#ifdef EXACT_EQUAL
                if (all(equal(sa, sb))) outv = sa;
#endif
                foHandled = true;
            } else if (foHit == 2) {
                vec2 fv;
                bool hasFv = field_vector(lp, fv) && dot(fv, fv) >= 0.00390625;
                vec2 fbB_lp = fo_avoid_endpoint(hasFv ? (lp + (1.0 - phase) * fv) : lp, true);
                vec4 bgB = (hasFv || any(notEqual(fbB_lp, lp))) ? bilerp_b(fbB_lp / plane_scale) : b0;
#ifdef HAS_HOMOGRAPHY
                vec2 vh;
                if (cam_flow(lp, vh) && dot(vh, vh) >= 0.00390625) {
                    vec2 camB_lp = fo_avoid_endpoint(lp + (1.0 - phase) * vh, true);
                    vec4 camB = bilerp_b(camB_lp / plane_scale);
                    bgB = (cam_weight < 1.0) ? mix(bgB, camB, cam_weight) : camB;
                }
#endif
                outv = bgB;
                foHandled = true;
            } else if (foHit == 3) {
                vec2 fv;
                bool hasFv = field_vector(lp, fv) && dot(fv, fv) >= 0.00390625;
                vec2 fbA_lp = fo_avoid_endpoint(hasFv ? (lp - phase * fv) : lp, false);
                vec4 bgA = (hasFv || any(notEqual(fbA_lp, lp))) ? bilerp_a(fbA_lp / plane_scale) : a0;
#ifdef HAS_HOMOGRAPHY
                vec2 vh;
                if (cam_flow(lp, vh) && dot(vh, vh) >= 0.00390625) {
                    vec2 camA_lp = fo_avoid_endpoint(lp - phase * vh, false);
                    vec4 camA = bilerp_a(camA_lp / plane_scale);
                    bgA = (cam_weight < 1.0) ? mix(bgA, camA, cam_weight) : camA;
                }
#endif
                outv = bgA;
                foHandled = true;
            }
        }
#endif
        if (!foHandled) {
        vec2 v = vec2(0.0);
        bool haveV = resolve_phase_vector(lp, v);
        bool fromCam = false;
        bool uncovered = false;
        vec2 v_bg = vec2(0.0);
        bool haveBg = false;
        if (!haveV) {
#ifdef OCCLUSION
            // Disocclusion: no trusted A vector here, B's own block is content A did not have,
            // and the uncover test passes - a trusted neighbouring block moves away from this
            // position, by at least 2 source pixels at this phase (its content has left: the
            // background behind it is showing). Checked before camera-homography fallback so
            // newly revealed panning background warps B by v_bg instead of blending foreground A.
            {
                ivec2 osize = textureSize(occ_b, 0);
                if (texelFetch(occ_b, clamp(ivec2(floor(lp / occ_pitch)), ivec2(0), osize - ivec2(1)), 0).r < 0.5) {
                    ivec2 fsize = textureSize(field, 0);
                    ivec2 own = clamp(ivec2(floor(lp / field_pitch)), ivec2(0), fsize - ivec2(1));
                    float bestBgSpeed2 = 1e30;
                    for (int dy = -1; dy <= 1; dy++)
                        for (int dx = -1; dx <= 1; dx++) {
                            ivec2 c = own + ivec2(dx, dy);
                            if ((dx == 0 && dy == 0) || c.x < 0 || c.y < 0 || c.x >= fsize.x || c.y >= fsize.y)
                                continue;
                            vec4 f = texelFetch(field, c, 0);
                            vec2 centre = (vec2(c) + vec2(0.5)) * field_pitch;
                            if (f.z > 0.5) {
                                float proj = dot(f.xy, centre - lp);
                                if (proj > 0.0 && phase * length(f.xy) >= 2.0)
                                    uncovered = true;
                                if (proj <= 0.0) {
                                    float sp2 = dot(f.xy, f.xy);
                                    if (!haveBg || sp2 < bestBgSpeed2) {
                                        bestBgSpeed2 = sp2;
                                        v_bg = f.xy;
                                        haveBg = true;
                                    }
                                }
                            }
                        }
                }
            }
#endif
#ifdef HAS_HOMOGRAPHY
            // W4-6.2 (T1#2): projective P7/P9 homography fallback on untrusted camera blocks.
            if (!uncovered) {
                bool camOk = true;
#ifdef HAS_CAMERA_LABELS
                camOk = is_camera_block(lp);
#endif
                if (camOk && cam_flow(lp, v)) {
                    vec2 v1;
                    if (cam_flow(lp - phase * v, v1))
                        v = v1;
                    fromCam = true;
                    haveV = true;
                }
            }
#endif
        }
        if (haveV) {
            // Near-black investigation 2026-10-24: a still picture's estimate leaves sub-pixel noise
            // vectors; resampled at every refresh's phase they moved dark flat areas by a code. Below
            // 1/16 source pixel the motion is no motion, and a pixel A and B hold identically with
            // under half a pixel of motion is unchanged content: drawn exactly as itself.
            if (dot(v, v) < 0.00390625 || (dot(v, v) < 0.25 && all(equal(a0, b0))))
                v = vec2(0.0);
            stillHere = dot(v, v) == 0.0 && all(equal(a0, b0));
            if (stillHere) {
                outv = a0;
            } else {
                vec2 la = lp - phase * v, lb = lp + (1.0 - phase) * v;
                bool aIn, bIn; clip_pic_ab(la, lb, aIn, bIn);
                vec4 sa = bilerp_a(la / plane_scale);
                vec4 sb = bilerp_b(lb / plane_scale);
                float wb = phase;
#ifdef SOFT_OCCLUSION
                float occ_soft = 1.0;
#ifdef OCCLUSION
                occ_soft = bilerp_occ(lb);
#endif
                // M2: photometric confidence scaled by symmetric local reference contrast above 1/16 floor (2^-4; BTB/WTW unclamped),
                // matching PRESERVE_BODY's local HF energy scaling so sharp unoccluded edges stay smooth while flat occluders reject ghosting.
                float d_photo = length(sa.rgb - sb.rgb);
                float local_c = max(local_contrast_a(la / plane_scale), local_contrast_b(lb / plane_scale));
                float sigma_p = max(0.0625, local_c);
                float c_photo = exp(-(d_photo * d_photo) / (2.0 * sigma_p * sigma_p));
                float wb_occ = phase * occ_soft;
                float wb_fallback = (occ_soft < 0.5 || phase < 0.5) ? 0.0 : 1.0;
                wb = mix(wb_fallback, wb_occ, c_photo);
#elif defined(OCCLUSION)
                // B's content where the B sample lands is new (not seen in A): not the
                // same content as the A sample - the A sample alone.
                ivec2 osize = textureSize(occ_b, 0);
                if (texelFetch(occ_b, clamp(ivec2(floor(lb / occ_pitch)), ivec2(0), osize - ivec2(1)), 0).r < 0.5)
                    wb = 0.0;
#endif
                if (!aIn && bIn) wb = 1.0; else if (aIn && !bIn) wb = 0.0;
#ifdef HAS_FAST_OBJECTS
                int eMask = fo_endpoint_mask(la, lb);
                if (eMask == 1) wb = 1.0; else if (eMask == 2) wb = 0.0;
#endif
                outv = mix(sa, sb, wb);
#ifdef EXACT_EQUAL
                // B3 (ADR-0024 criterion 1): equal samples of A and B are that sample exactly - a still
                // or locked picture is byte-identical to the plain processed frame (mix() of two equal
                // fp16 values can round one code away).
                if (all(equal(sa, sb))) outv = sa;
#endif
#ifdef HAS_HOMOGRAPHY
                if (fromCam && cam_weight < 1.0) {
#ifdef FALLBACK_BLEND
                    vec4 fb = mix(a0, b0, phase);
#else
                    vec4 fb = phase < 0.5 ? a0 : b0;
#endif
                    outv = mix(fb, outv, cam_weight);
                }
#endif
            }
        } else if (uncovered) {
            vec4 bgOut = b0;
            if (haveBg && dot(v_bg, v_bg) >= 0.00390625) {
                vec2 pb = (lp + (1.0 - phase) * v_bg) / plane_scale;
                bgOut = bilerp_b(pb);
            }
            outv = bgOut;
#ifdef HAS_HOMOGRAPHY
            vec2 vh;
            if (cam_flow(lp, vh)) {
                vec4 camOut = b0;
                if (dot(vh, vh) >= 0.00390625) {
                    vec2 pbc = (lp + (1.0 - phase) * vh) / plane_scale;
                    camOut = bilerp_b(pbc);
                }
                outv = (cam_weight < 1.0) ? mix(bgOut, camOut, cam_weight) : camOut;
            }
#endif
        } else {
#ifdef FALLBACK_BLEND
            outv = mix(a0, b0, phase);
#else
            outv = phase < 0.5 ? a0 : b0;   // hold the nearest frame's own pixel
#endif
        }
        }
    }
    imageStore(dst, q, outv);
}
)GLSL";

		// Bilinear sampling done in the shader from texelFetch (fp32 weights, edge clamped):
		// exact at a texel centre (a whole-pixel move or no motion gives the source codes
		// back) and full precision for 16-bit planes, which the hardware's filtering of
		// UNORM16 does not guarantee. Positions in this plane's pixels.
		const char* const BILERP_HEADER = R"GLSL(
bool sample_trusted_motion(vec2 lp, vec2 v_ref, out vec2 v)
{
    ivec2 fsize = textureSize(field, 0);
    ivec2 own = clamp(ivec2(floor(lp / FIELD_PITCH)), ivec2(0), fsize - ivec2(1));
    v = vec2(0.0);
    if (texelFetch(frame_trust, ivec2(0), 0).r < min_trusted_share)
        return false;
#ifdef SPLIT
    {
        ivec2 ssize = textureSize(sub_field, 0);
        vec4 sown = texelFetch(sub_field, clamp(ivec2(floor(lp / SUB_PITCH)), ivec2(0), ssize - ivec2(1)), 0);
        if (sown.w > 0.5)
            return field_vector(lp, v);
    }
#endif
    vec4 fOwn = texelFetch(field, own, 0);
    if (fOwn.z < 0.5)
        return false;
    bool ownStill = dot(fOwn.xy, fOwn.xy) < 0.00390625;
    bool refMoving = dot(v_ref, v_ref) >= 4.0;
    if (ownStill && refMoving)
        return false;
    vec2 g = lp / FIELD_PITCH - vec2(0.5);
    ivec2 g0 = ivec2(floor(g));
    vec2 t = g - vec2(g0);
    float wsum = 0.0;
    for (int y = 0; y <= 1; y++)
        for (int x = 0; x <= 1; x++) {
            ivec2 c = clamp(g0 + ivec2(x, y), ivec2(0), fsize - ivec2(1));
            vec4 f = texelFetch(field, c, 0);
            if (f.z > 0.5) {
                float fl2 = dot(f.xy, f.xy);
                if (refMoving && fl2 < 0.00390625)
                    continue;
                if (!refMoving && ownStill && fl2 >= 4.0)
                    continue;
                float w = (x == 1 ? t.x : 1.0 - t.x) * (y == 1 ? t.y : 1.0 - t.y);
                v += w * f.xy;
                wsum += w;
            }
        }
    if (wsum <= 0.0) {
        v = fOwn.xy;
        return true;
    }
    v /= wsum;
    return true;
}
bool resolve_phase_vector(vec2 lp, out vec2 v)
{
    v = vec2(0.0);
    if (texelFetch(frame_trust, ivec2(0), 0).r < min_trusted_share)
        return false;
#ifdef SPLIT
    {
        ivec2 ssize = textureSize(sub_field, 0);
        vec4 sown = texelFetch(sub_field, clamp(ivec2(floor(lp / SUB_PITCH)), ivec2(0), ssize - ivec2(1)), 0);
        if (sown.w > 0.5) {
            if (!field_vector(lp, v))
                return false;
            vec2 v1;
            if (field_vector(lp - phase * v, v1)) {
                float vl2 = dot(v, v);
                if (!(vl2 >= 4.0 && (dot(v1, v1) < 0.00390625 || (dot(v1, v1) < 0.5 * vl2 && phase * length(v - v1) > 2.0))))
                    v = v1;
            }
            return true;
        }
    }
#endif
    ivec2 fsize = textureSize(field, 0);
    ivec2 own = clamp(ivec2(floor(lp / FIELD_PITCH)), ivec2(0), fsize - ivec2(1));
    vec4 fOwn = texelFetch(field, own, 0);
    bool ownStillZero = (fOwn.z > 0.5) && (dot(fOwn.xy, fOwn.xy) < 0.00390625);
    if (fOwn.z > 0.5 && !ownStillZero) {
        if (!sample_trusted_motion(lp, fOwn.xy, v))
            return false;
        vec2 v1;
        if (sample_trusted_motion(lp - phase * v, v, v1)) {
            float vl2 = dot(v, v);
            if (!(vl2 >= 4.0 && (dot(v1, v1) < 0.00390625 || (dot(v1, v1) < 0.5 * vl2 && phase * length(v - v1) > 2.0))))
                v = v1;
        }
        return true;
    }
    // Swept aperture-ambiguous path (handles both untrusted blocks and StillZero flat-interior blocks
    // swept by a moving edge): first try own raw vector if non-trivial and landing on StillZero,
    // then fall back to pulling back along the strongest consistent trusted moving neighbour.
    vec2 vRaw = fOwn.xy;
    float rawLen2 = dot(vRaw, vRaw);
    if (!ownStillZero &&
        ((floatBitsToUint(vRaw.x) & 0x7f800000u) != 0x7f800000u) &&
        ((floatBitsToUint(vRaw.y) & 0x7f800000u) != 0x7f800000u) &&
        ((floatBitsToUint(rawLen2) & 0x7f800000u) != 0x7f800000u) &&
        rawLen2 >= 4.0) {
        ivec2 bt = clamp(own + ivec2(floor(vRaw / FIELD_PITCH + vec2(0.5))), ivec2(0), fsize - ivec2(1));
        vec4 fBt = texelFetch(field, bt, 0);
        float rawLen = sqrt(rawLen2);
        float tol = max(2.0, 0.25 * rawLen);
        bool btStill = fBt.z > 0.5 && dot(fBt.xy, fBt.xy) < 0.00390625;
        vec2 vRawAbs = abs(vRaw);
        ivec2 rawStepDir = ivec2(sign(vRaw) * floor(vRawAbs / max(vRawAbs.x, vRawAbs.y) + vec2(0.5)));
        ivec2 btStep = bt + rawStepDir;
        bool btStepStill = false;
        if (all(greaterThanEqual(btStep, ivec2(0))) && all(lessThan(btStep, fsize))) {
            vec4 fBtStep = texelFetch(field, btStep, 0);
            btStepStill = fBtStep.z > 0.5 && dot(fBtStep.xy, fBtStep.xy) < 0.00390625;
        }
        if (btStill || btStepStill) {
            for (int stepIdx = 0; stepIdx < 3; ++stepIdx) {
                float backScale = (stepIdx == 0) ? phase : ((stepIdx == 1) ? (0.5 * (phase + 1.0)) : 1.0);
                vec2 v1;
                if (sample_trusted_motion(lp - backScale * vRaw, vRaw, v1) &&
                    dot(v1, v1) >= 4.0 && length(v1 - vRaw) <= tol) {
                    v = v1;
                    return true;
                }
            }
        }
    }
    // Pullback check: always allowed for StillZero flat-interior blocks swept by a moving edge;
    // for untrusted blocks (!ownStillZero), require a StillZero block along the pullback ray so true
    // occlusion holes (surrounded only by moving blocks) keep holding.
    {
        vec2 bestV = vec2(0.0);
        float bestErr = 1e30;
        // Pitch-normalized 3/4 cell radius: just above exact square half-diagonal sqrt(2)/2 (~0.7071),
        // invariant to anisotropic field pitch (e.g. 32x16).
        float halfDiagNorm = 0.75;
        for (int dy = -3; dy <= 3; ++dy) {
            for (int dx = -3; dx <= 3; ++dx) {
                if (dx == 0 && dy == 0)
                    continue;
                ivec2 nc = clamp(own + ivec2(dx, dy), ivec2(0), fsize - ivec2(1));
                vec4 fn = texelFetch(field, nc, 0);
                if (fn.z < 0.5)
                    continue;
                float nLen2 = dot(fn.xy, fn.xy);
                if (!(((floatBitsToUint(fn.x) & 0x7f800000u) != 0x7f800000u) &&
                      ((floatBitsToUint(fn.y) & 0x7f800000u) != 0x7f800000u) &&
                      ((floatBitsToUint(nLen2) & 0x7f800000u) != 0x7f800000u) &&
                      nLen2 >= 4.0))
                    continue;
                if (!ownStillZero) {
                    ivec2 btUnclamped = own + ivec2(floor(fn.xy / FIELD_PITCH + vec2(0.5)));
                    if (any(lessThan(btUnclamped, ivec2(0))) || any(greaterThanEqual(btUnclamped, fsize)))
                        continue;
                    vec4 fBt = texelFetch(field, btUnclamped, 0);
                    bool btStill = fBt.z > 0.5 && dot(fBt.xy, fBt.xy) < 0.00390625;
                    vec2 fnAbs = abs(fn.xy);
                    ivec2 fnStepDir = ivec2(sign(fn.xy) * floor(fnAbs / max(fnAbs.x, fnAbs.y) + vec2(0.5)));
                    ivec2 btStep = btUnclamped + fnStepDir;
                    bool btStepStill = false;
                    if (all(greaterThanEqual(btStep, ivec2(0))) && all(lessThan(btStep, fsize))) {
                        vec4 fBtStep = texelFetch(field, btStep, 0);
                        btStepStill = fBtStep.z > 0.5 && dot(fBtStep.xy, fBtStep.xy) < 0.00390625;
                    }
                    if (!(btStill || btStepStill))
                        continue;
                }
                vec2 srcCenter = (vec2(nc) + vec2(0.5)) * FIELD_PITCH;
                if (dot(lp - srcCenter, fn.xy) <= 0.0)
                    continue;
                vec2 sweptCenter = srcCenter + phase * fn.xy;
                float err = length((sweptCenter - lp) / FIELD_PITCH);
                if (err <= halfDiagNorm && err < bestErr) {
                    vec2 vCheck;
                    bool hasCheck = sample_trusted_motion(lp - phase * fn.xy, fn.xy, vCheck);
                    if (hasCheck && dot(vCheck, vCheck) >= 4.0) {
                        if (length(vCheck - fn.xy) <= max(2.0, 0.25 * sqrt(nLen2))) {
                            bool dstOk = true;
                            if (ownStillZero) {
                                // A moving background traveling behind a static overlay arrives at a still/occluded
                                // destination at t = 1; require a consistent moving destination before overwriting
                                // an ownStillZero cell so static overlays never smear when motion travels toward them.
                                vec2 vDst;
                                bool hasDst = sample_trusted_motion(lp + (1.0 - phase) * fn.xy, fn.xy, vDst);
                                dstOk = hasDst && dot(vDst, vDst) >= 4.0 &&
                                        length(vDst - fn.xy) <= max(2.0, 0.25 * sqrt(nLen2));
                            }
                            if (dstOk) {
                                bestErr = err;
                                bestV = vCheck;
                            }
                        }
                    } else if (!ownStillZero && !hasCheck) {
                        // Untrusted cell whose pullback returned false: check whether the pullback cell is a
                        // trusted StillZero cell (sample_trusted_motion returns false for both untrusted and
                        // StillZero cells when refMoving is true) so we never overwrite a trusted still pullback.
                        ivec2 backCell = clamp(ivec2(floor((lp - phase * fn.xy) / FIELD_PITCH)), ivec2(0), fsize - ivec2(1));
                        vec4 fBack = texelFetch(field, backCell, 0);
                        bool backTrustedStill = fBack.z >= 0.5 && dot(fBack.xy, fBack.xy) < 0.00390625;
                        if (!backTrustedStill) {
                            bestErr = err;
                            bestV = fn.xy;
                        }
                    }
                }
            }
        }
        if (bestErr < 1e29) {
            v = bestV;
            return true;
        }
    }
    if (ownStillZero) {
        v = vec2(0.0);
        return true;
    }
    return false;
}
)GLSL" R"GLSL(
bool in_pic(vec2 lp) { return all(greaterThanEqual(lp, pic_min)) && all(lessThan(lp, pic_max)); }
void clip_pic_ab(inout vec2 la, inout vec2 lb, out bool aIn, out bool bIn) {
    aIn = in_pic(la); bIn = in_pic(lb);
    if (!aIn && !bIn) { vec2 lo = pic_min + 0.5 * plane_scale, hi = max(lo, pic_max - 0.5 * plane_scale); la = clamp(la, lo, hi); lb = clamp(lb, lo, hi); }
}
void gp_bounds(ivec2 hi, vec2 sc, out ivec2 lo, out ivec2 phi)
{
    lo = clamp(ivec2(floor(pic_min / sc + vec2(1e-4))), ivec2(0), hi);
    phi = clamp(ivec2(ceil(pic_max / sc - vec2(1e-4))) - ivec2(1), lo, hi);
}
#define DEFINE_BILERP(NAME, TEX) \
vec4 NAME(vec2 p) \
{ \
    ivec2 hi = textureSize(TEX, 0) - ivec2(1), lo, phi; \
    gp_bounds(hi, plane_scale, lo, phi); \
    p = clamp(p, vec2(lo) + vec2(0.5), vec2(phi) + vec2(0.5)); \
    vec2 g = p - vec2(0.5); \
    ivec2 i0 = ivec2(floor(g)); \
    vec2 f = g - vec2(i0); \
    vec4 c00 = texelFetch(TEX, clamp(i0, lo, phi), 0); \
    vec4 c10 = texelFetch(TEX, clamp(i0 + ivec2(1, 0), lo, phi), 0); \
    vec4 c01 = texelFetch(TEX, clamp(i0 + ivec2(0, 1), lo, phi), 0); \
    vec4 c11 = texelFetch(TEX, clamp(i0 + ivec2(1, 1), lo, phi), 0); \
    return mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y); \
}
DEFINE_BILERP(bilerp_a, src_a)
DEFINE_BILERP(bilerp_b, src_b)
#ifdef HAS_HOMOGRAPHY
bool cam_flow(vec2 lp, out vec2 v)
{
    vec3 p = vec3(lp, 1.0);
    float denom = dot(cam_h2, p);
    if (!(denom > 1e-6))
        return false;
    vec2 dst_p = vec2(dot(cam_h0, p), dot(cam_h1, p)) / denom;
    vec2 d = dst_p - lp;
    if (((floatBitsToUint(d.x) & 0x7f800000u) == 0x7f800000u) || ((floatBitsToUint(d.y) & 0x7f800000u) == 0x7f800000u))
        return false;
    v = d;
    return true;
}
#endif
#ifdef HAS_CAMERA_LABELS
bool is_camera_block(vec2 lp)
{
    ivec2 lsize = textureSize(camera_labels, 0);
    ivec2 lc = clamp(ivec2(floor(lp / label_pitch)), ivec2(0), lsize - ivec2(1));
    float code = texelFetch(camera_labels, lc, 0).P8_LABEL_CHANNEL;
    return (int(floor(code + 0.5)) & 3) == 1;
}
#endif
#ifdef HAS_FAST_OBJECTS
float fo_dist2_seg(vec2 p, vec2 a, vec2 b)
{
    vec2 ab = b - a;
    float l2 = dot(ab, ab);
    float u = (l2 > 1e-12) ? clamp(dot(p - a, ab) / l2, 0.0, 1.0) : 0.0;
    vec2 d = p - (a + u * ab);
    return dot(d, d);
}
float fo_dist2_pill(vec2 p, vec2 c, vec2 halfAxis)
{
    return (dot(halfAxis, halfAxis) > 1e-12)
        ? fo_dist2_seg(p, c - halfAxis, c + halfAxis)
        : dot(p - c, p - c);
}
vec2 fo_rotate_offset(vec2 dp, vec2 hFrom, vec2 hTo)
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
vec4 fo_get_pos_rad(int i) { return (i == 0) ? fo_pos_rad0 : ((i == 1) ? fo_pos_rad1 : ((i == 2) ? fo_pos_rad2 : fo_pos_rad3)); }
vec4 fo_get_warp(int i)    { return (i == 0) ? fo_warp0    : ((i == 1) ? fo_warp1    : ((i == 2) ? fo_warp2    : fo_warp3)); }
vec4 fo_get_trail(int i)   { return (i == 0) ? fo_trail0   : ((i == 1) ? fo_trail1   : ((i == 2) ? fo_trail2   : fo_trail3)); }
vec4 fo_get_axis(int i)    { return (i == 0) ? fo_axis0    : ((i == 1) ? fo_axis1    : ((i == 2) ? fo_axis2    : fo_axis3)); }
vec4 fo_get_imp(int i)     { return (i == 0) ? fo_imp0     : ((i == 1) ? fo_imp1     : ((i == 2) ? fo_imp2     : fo_imp3)); }
vec4 fo_get_end1(int i)    { return (i == 0) ? fo_end1_0   : ((i == 1) ? fo_end1_1   : ((i == 2) ? fo_end1_2   : fo_end1_3)); }
int fo_sample(vec2 lp, out vec2 outToPrev, out vec2 outToNext)
{
    outToPrev = vec2(0.0);
    outToNext = vec2(0.0);
    int n = int(fo_count + 0.5);
    bool anyPrev = false;
    bool anyNext = false;
    bool anyNeither = false;
    bool anyEither = false;
    for (int i = 0; i < 4; i++) {
        if (i >= n) break;
        vec4 pr = fo_get_pos_rad(i);
        vec4 ax = fo_get_axis(i);
        vec4 im = fo_get_imp(i);
        vec4 e1 = fo_get_end1(i);
        float r = pr.z;
        vec2 cAlpha = pr.xy;
        vec2 hAlpha = ax.xy;
        vec2 hEnd0 = ax.zw;
        vec2 hEnd1 = e1.xy;
        if (r > 0.0 && fo_dist2_pill(lp, cAlpha, hAlpha) <= r * r) {
            vec2 dp = lp - cAlpha;
            bool doRot = (im.w > 0.5 || e1.z > 0.5 || dot(hAlpha - hEnd0, hAlpha - hEnd0) > 1e-6);
            vec2 dpPrev = doRot ? fo_rotate_offset(dp, hAlpha, hEnd0) : dp;
            vec2 dpNext = doRot ? fo_rotate_offset(dp, hAlpha, hEnd1) : dp;
            vec4 wp = fo_get_warp(i);
            outToPrev = (cAlpha + wp.xy + dpPrev) - lp;
            outToNext = (cAlpha + wp.zw + dpNext) - lp;
            return 1;
        }
        float cr = im.z;
        if (cr > 0.0) {
            vec4 tr = fo_get_trail(i);
            float rEnd = max(cr, max(r, 0.0));
            float rEnd2 = rEnd * rEnd;
            bool u0 = fo_dist2_pill(lp, tr.xy, hEnd0) <= rEnd2;
            bool u1 = fo_dist2_pill(lp, tr.zw, hEnd1) <= rEnd2;
            bool inHull = u0 || u1;
            if (!inHull) {
                float dHull2 = (im.w > 0.5)
                    ? min(fo_dist2_seg(lp, tr.xy, im.xy), fo_dist2_seg(lp, im.xy, tr.zw))
                    : fo_dist2_seg(lp, tr.xy, tr.zw);
                inHull = (dHull2 <= cr * cr);
            }
            if (inHull) {
                if (u0 && !u1) anyNext = true;
                else if (u1 && !u0) anyPrev = true;
                else if (u0 && u1) anyNeither = true;
                else anyEither = true;
            }
        }
    }
    if (!anyNeither) {
        if (anyNext && !anyPrev) return 2;
        if (anyPrev && !anyNext) return 3;
        if (anyEither && !anyNext && !anyPrev) return (phase < 0.5) ? 3 : 2;
    }
    return 0;
}
int fo_endpoint_mask(vec2 pa_lp, vec2 pb_lp)
{
    int n = int(fo_count + 0.5);
    int mask = 0;
    for (int i = 0; i < 4; i++) {
        if (i >= n) break;
        vec4 pr = fo_get_pos_rad(i);
        vec4 im = fo_get_imp(i);
        float rEnd = max(im.z, max(pr.z, 0.0));
        if (!(rEnd > 0.0)) continue;
        vec4 tr = fo_get_trail(i);
        vec4 ax = fo_get_axis(i);
        vec4 e1 = fo_get_end1(i);
        float rEnd2 = rEnd * rEnd;
        if (fo_dist2_pill(pa_lp, tr.xy, ax.zw) <= rEnd2) mask |= 1;
        if (fo_dist2_pill(pb_lp, tr.zw, e1.xy) <= rEnd2) mask |= 2;
    }
    return mask;
}
vec2 fo_avoid_endpoint(vec2 pos_lp, bool checkB)
{
    int n = int(fo_count + 0.5);
    vec2 pLo = pic_min + 0.5 * plane_scale;
    vec2 pHi = max(pLo, pic_max - 0.5 * plane_scale);
    for (int i = 0; i < 4; i++) {
        if (i >= n) break;
        vec4 pr = fo_get_pos_rad(i);
        vec4 im = fo_get_imp(i);
        float rEnd = max(im.z, max(pr.z, 0.0));
        if (!(rEnd > 0.0)) continue;
        vec4 tr = fo_get_trail(i);
        vec4 ax = fo_get_axis(i);
        vec4 e1 = fo_get_end1(i);
        vec2 c = checkB ? tr.zw : tr.xy;
        vec2 h = checkB ? e1.xy : ax.zw;
        if (fo_dist2_pill(pos_lp, c, h) <= rEnd * rEnd) {
            vec2 moveDir = tr.zw - tr.xy;
            float moveLen = length(moveDir);
            vec2 e = (length(h) > 1e-4) ? normalize(h) : ((moveLen > 1e-3) ? (moveDir / moveLen) : vec2(1.0, 0.0));
            vec2 perp = vec2(-e.y, e.x);
            float shiftDist = 2.0 * rEnd + 2.0;
            vec2 p1 = c + perp * shiftDist;
            vec2 p2 = c - perp * shiftDist;
            bool in1 = all(greaterThanEqual(p1, pLo)) && all(lessThanEqual(p1, pHi));
            bool in2 = all(greaterThanEqual(p2, pLo)) && all(lessThanEqual(p2, pHi));
            float sgn = (in1 || !in2) ? 1.0 : -1.0;
            return clamp(pos_lp + sgn * perp * shiftDist, pLo, pHi);
        }
    }
    return pos_lp;
}
#endif
#ifdef SOFT_OCCLUSION
#define DEFINE_LOCAL_CONTRAST(NAME, TEX) \
float NAME(vec2 p) \
{ \
    ivec2 hi = textureSize(TEX, 0) - ivec2(1), lo, phi; \
    gp_bounds(hi, plane_scale, lo, phi); \
    ivec2 rc = clamp(ivec2(floor(p)), lo, phi); \
    vec3 c  = texelFetch(TEX, rc, 0).rgb; \
    vec3 n0 = texelFetch(TEX, clamp(rc + ivec2(-1, 0), lo, phi), 0).rgb; \
    vec3 n1 = texelFetch(TEX, clamp(rc + ivec2( 1, 0), lo, phi), 0).rgb; \
    vec3 n2 = texelFetch(TEX, clamp(rc + ivec2( 0,-1), lo, phi), 0).rgb; \
    vec3 n3 = texelFetch(TEX, clamp(rc + ivec2( 0, 1), lo, phi), 0).rgb; \
    vec3 lap = c - 0.25 * (n0 + n1 + n2 + n3); \
    return max(length(lap), 0.25 * max(length(n1 - n0), length(n3 - n2))); \
}
DEFINE_LOCAL_CONTRAST(local_contrast_a, src_a)
DEFINE_LOCAL_CONTRAST(local_contrast_b, src_b)
#endif
#if defined(SOFT_OCCLUSION) && defined(OCCLUSION)
float bilerp_occ(vec2 lp)
{
    ivec2 osize = textureSize(occ_b, 0);
    ivec2 hi = osize - ivec2(1);
    vec2 g = lp / occ_pitch - vec2(0.5);
    ivec2 i0 = ivec2(floor(g));
    vec2 f = clamp(g - vec2(i0), vec2(0.0), vec2(1.0));
    float c00 = texelFetch(occ_b, clamp(i0, ivec2(0), hi), 0).r;
    float c10 = texelFetch(occ_b, clamp(i0 + ivec2(1, 0), ivec2(0), hi), 0).r;
    float c01 = texelFetch(occ_b, clamp(i0 + ivec2(0, 1), ivec2(0), hi), 0).r;
    float c11 = texelFetch(occ_b, clamp(i0 + ivec2(1, 1), ivec2(0), hi), 0).r;
    return clamp(mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y), 0.0, 1.0);
}
#endif
)GLSL";

		// interpolation_grain preserve (owner 2026-10-17; docs/audit/grain-audit-2026-10-17.md).
		// The same decisions as INTERPOLATE_BODY (cut, trusted warp, occlusion, fallback,
		// disocclusion), but a synthesised pixel is
		//     low band:  the warped A / B low bands (low_a / low_b, bilinear) mixed by phase
		//                (wb; 0 where B's landing is occluded, as today);
		//     high band: the frame the low band leans on (the nearer frame; A where wb is
		//                forced to 0) sampled with Catmull-Rom, minus its low band there,
		//                times one gain per 16x16 output block (this workgroup) and channel
		//                that matches the block's high-band energy to the source frame's own
		//                for the same pixels (src - low squared at the texel nearest each
		//                sample: at a whole-pixel position the two sums are the same numbers
		//                and the gain is exactly 1) plus the grain the low-band blend loses
		//                (wb (1 - wb) (la - lb)^2, at most 4x the pixel's own), clamped to [1, 2].
		// The grain is thus one frame's at full strength at every phase and everywhere in the
		// picture (an occluded pixel's A band is energy-matched like the rest), and two
		// consecutive outputs share grain only where a hold would. The fallback blend
		// (untrusted, interpolation_fallback blend) splits the same way at the pixel itself.
		// Pixels that are a source pixel (the ends, a cut, the hold fallback, a disocclusion)
		// stay exact and take no part in the block's gain.
		const char* const PRESERVE_HEADER = R"GLSL(
shared vec4 gp_hf[256];
shared vec4 gp_tg[256];
shared float gp_n[256];
vec2 gp_clamp_p(vec2 p, ivec2 hi) { ivec2 lo, phi; gp_bounds(hi, plane_scale, lo, phi); return clamp(p, vec2(lo) + vec2(0.5), vec2(phi) + vec2(0.5)); }
ivec2 gp_clamp_tc(vec2 p, ivec2 hi) { ivec2 lo, phi; gp_bounds(hi, plane_scale, lo, phi); return clamp(ivec2(floor(gp_clamp_p(p, hi))), lo, phi); }
#define DEFINE_LOWBI(NAME, TEX) \
vec4 NAME(vec2 p) \
{ \
    ivec2 hi = textureSize(TEX, 0) - ivec2(1), lo, phi; \
    gp_bounds(hi, plane_scale * 2.0, lo, phi); \
    vec2 g = clamp(p, vec2(lo) + vec2(0.5), vec2(phi) + vec2(0.5)) - vec2(0.5); \
    ivec2 i0 = ivec2(floor(g)); \
    vec2 f = g - vec2(i0); \
    vec4 c00 = texelFetch(TEX, clamp(i0, lo, phi), 0); \
    vec4 c10 = texelFetch(TEX, clamp(i0 + ivec2(1, 0), lo, phi), 0); \
    vec4 c01 = texelFetch(TEX, clamp(i0 + ivec2(0, 1), lo, phi), 0); \
    vec4 c11 = texelFetch(TEX, clamp(i0 + ivec2(1, 1), lo, phi), 0); \
    return mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y); \
}
DEFINE_LOWBI(low_half_a, low_a)
DEFINE_LOWBI(low_half_b, low_b)
#define LOW_A(P) low_half_a((P) * 0.5)
#define LOW_B(P) low_half_b((P) * 0.5)
#define DEFINE_PIC_CATMULL(NAME, TEX) \
vec4 NAME(vec2 p) \
{ \
    ivec2 hi = textureSize(TEX, 0) - ivec2(1), lo, phi; \
    gp_bounds(hi, plane_scale, lo, phi); \
    vec2 g = gp_clamp_p(p, hi) - vec2(0.5); \
    ivec2 i0 = ivec2(floor(g)); \
    vec2 f = g - vec2(i0); \
    vec4 wx = gp_catmull_w(f.x), wy = gp_catmull_w(f.y), acc = vec4(0.0); \
    for (int j = 0; j < 4; j++) { \
        int yy = clamp(i0.y + j - 1, lo.y, phi.y); \
        vec4 row = vec4(0.0); \
        for (int i = 0; i < 4; i++) \
            row += wx[i] * texelFetch(TEX, ivec2(clamp(i0.x + i - 1, lo.x, phi.x), yy), 0); \
        acc += wy[j] * row; \
    } \
    return acc; \
}
DEFINE_PIC_CATMULL(cat_a, src_a)
DEFINE_PIC_CATMULL(cat_b, src_b)
vec4 gp_sq(vec4 x) { return x * x; }
#define HF2_AT(SRC, LOWF, P) gp_sq(texelFetch(SRC, gp_clamp_tc((P), textureSize(SRC, 0) - ivec2(1)), 0) - \
                               LOWF(vec2(gp_clamp_tc((P), textureSize(SRC, 0) - ivec2(1))) + vec2(0.5)))
)GLSL";

		const char* const PRESERVE_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
uint li = gl_LocalInvocationIndex;
ivec2 size = imageSize(dst);
bool inside = q.x < size.x && q.y < size.y;
vec4 outv = vec4(0.0);
vec4 lo = vec4(0.0);
vec4 hf = vec4(0.0);
vec4 tg = vec4(0.0);
bool synth = false;
bool stillHere = false;   // unchanged content, no motion: the pixel itself (near-black fix)
bool fromCam = false;
bool uncoveredCamBlend = false;
vec4 bgFallback = vec4(0.0);
vec4 bgFallbackLo = vec4(0.0);
#ifdef EXACT_EQUAL
bool exactSame = false;   // B3: A's and B's samples equal - the sample itself (criterion 1)
vec4 exactValue = vec4(0.0);
#endif
if (inside) {
    vec4 a0 = texelFetch(src_a, q, 0);
    vec4 b0 = texelFetch(src_b, q, 0);
    if (phase <= 0.0) {
        outv = a0;
    } else if (phase >= 1.0) {
        outv = b0;
    } else if (texelFetch(frame_trust, ivec2(0), 0).r < min_trusted_share) {
        outv = phase < 0.5 ? a0 : b0;
    } else if (!in_pic((vec2(q) + vec2(0.5)) * plane_scale)) {
        outv = a0;
    } else {
        vec2 lp = (vec2(q) + vec2(0.5)) * plane_scale;
        bool foHandled = false;
#ifdef HAS_FAST_OBJECTS
        {
            vec2 foToPrev, foToNext;
            int foHit = fo_sample(lp, foToPrev, foToNext);
            if (foHit == 1) {
                vec2 pa = (lp + foToPrev) / plane_scale;
                vec2 pb = (lp + foToNext) / plane_scale;
                vec4 la = LOW_A(pa);
                vec4 lbv = LOW_B(pb);
                lo = mix(la, lbv, phase);
#ifdef EXACT_EQUAL
                vec4 ca = cat_a(pa);
                vec4 cb = cat_b(pb);
                if (all(equal(ca, cb))) { exactSame = true; exactValue = ca; }
                if (phase >= 0.5) {
                    hf = cb - lbv;
                    tg = HF2_AT(src_b, LOW_B, pb);
                } else {
                    hf = ca - la;
                    tg = HF2_AT(src_a, LOW_A, pa);
                }
#else
                if (phase >= 0.5) {
                    hf = cat_b(pb) - lbv;
                    tg = HF2_AT(src_b, LOW_B, pb);
                } else {
                    hf = cat_a(pa) - la;
                    tg = HF2_AT(src_a, LOW_A, pa);
                }
#endif
                vec4 dl = la - lbv;
                tg += phase * (1.0 - phase) * min(dl * dl, 4.0 * tg);
                synth = true;
                foHandled = true;
            } else if (foHit == 2) {
                vec2 fv;
                bool hasFv = field_vector(lp, fv) && dot(fv, fv) >= 0.00390625;
                vec2 fbB_lp = fo_avoid_endpoint(hasFv ? (lp + (1.0 - phase) * fv) : lp, true);
                bool hasFbB = hasFv || any(notEqual(fbB_lp, lp));
                vec2 pb = hasFbB ? (fbB_lp / plane_scale) : (vec2(q) + vec2(0.5));
                bool movedB = hasFbB;
#ifdef HAS_HOMOGRAPHY
                vec2 vh;
                if (cam_flow(lp, vh) && dot(vh, vh) >= 0.00390625) {
                    vec2 camB_lp = fo_avoid_endpoint(lp + (1.0 - phase) * vh, true);
                    pb = camB_lp / plane_scale;
                    movedB = true;
                    if (cam_weight < 1.0) {
                        vec2 fbP = hasFbB ? (fbB_lp / plane_scale) : (vec2(q) + vec2(0.5));
                        bgFallback = hasFbB ? cat_b(fbP) : b0;
                        bgFallbackLo = LOW_B(fbP);
                        uncoveredCamBlend = true;
                    }
                }
#endif
                if (movedB) {
                    lo = LOW_B(pb);
                    hf = cat_b(pb) - lo;
                    tg = HF2_AT(src_b, LOW_B, pb);
                    synth = true;
                } else {
                    outv = b0;
                    synth = false;
                }
                foHandled = true;
            } else if (foHit == 3) {
                vec2 fv;
                bool hasFv = field_vector(lp, fv) && dot(fv, fv) >= 0.00390625;
                vec2 fbA_lp = fo_avoid_endpoint(hasFv ? (lp - phase * fv) : lp, false);
                bool hasFbA = hasFv || any(notEqual(fbA_lp, lp));
                vec2 pa = hasFbA ? (fbA_lp / plane_scale) : (vec2(q) + vec2(0.5));
                bool movedA = hasFbA;
#ifdef HAS_HOMOGRAPHY
                vec2 vh;
                if (cam_flow(lp, vh) && dot(vh, vh) >= 0.00390625) {
                    vec2 camA_lp = fo_avoid_endpoint(lp - phase * vh, false);
                    pa = camA_lp / plane_scale;
                    movedA = true;
                    if (cam_weight < 1.0) {
                        vec2 fbP = hasFbA ? (fbA_lp / plane_scale) : (vec2(q) + vec2(0.5));
                        bgFallback = hasFbA ? cat_a(fbP) : a0;
                        bgFallbackLo = LOW_A(fbP);
                        uncoveredCamBlend = true;
                    }
                }
#endif
                if (movedA) {
                    lo = LOW_A(pa);
                    hf = cat_a(pa) - lo;
                    tg = HF2_AT(src_a, LOW_A, pa);
                    synth = true;
                } else {
                    outv = a0;
                    synth = false;
                }
                foHandled = true;
            }
        }
#endif
        if (!foHandled) {
        vec2 v = vec2(0.0);
        bool haveV = resolve_phase_vector(lp, v);
        bool uncovered = false;
        vec2 v_bg = vec2(0.0);
        bool haveBg = false;
        if (!haveV) {
#ifdef OCCLUSION
            {
                ivec2 osize = textureSize(occ_b, 0);
                if (texelFetch(occ_b, clamp(ivec2(floor(lp / occ_pitch)), ivec2(0), osize - ivec2(1)), 0).r < 0.5) {
                    ivec2 fsize = textureSize(field, 0);
                    ivec2 own = clamp(ivec2(floor(lp / field_pitch)), ivec2(0), fsize - ivec2(1));
                    float bestBgSpeed2 = 1e30;
                    for (int dy = -1; dy <= 1; dy++)
                        for (int dx = -1; dx <= 1; dx++) {
                            ivec2 c = own + ivec2(dx, dy);
                            if ((dx == 0 && dy == 0) || c.x < 0 || c.y < 0 || c.x >= fsize.x || c.y >= fsize.y)
                                continue;
                            vec4 f = texelFetch(field, c, 0);
                            vec2 centre = (vec2(c) + vec2(0.5)) * field_pitch;
                            if (f.z > 0.5) {
                                float proj = dot(f.xy, centre - lp);
                                if (proj > 0.0 && phase * length(f.xy) >= 2.0)
                                    uncovered = true;
                                if (proj <= 0.0) {
                                    float sp2 = dot(f.xy, f.xy);
                                    if (!haveBg || sp2 < bestBgSpeed2) {
                                        bestBgSpeed2 = sp2;
                                        v_bg = f.xy;
                                        haveBg = true;
                                    }
                                }
                            }
                        }
                }
            }
#endif
#ifdef HAS_HOMOGRAPHY
            if (!uncovered) {
                bool camOk = true;
#ifdef HAS_CAMERA_LABELS
                camOk = is_camera_block(lp);
#endif
                if (camOk && cam_flow(lp, v)) {
                    vec2 v1;
                    if (cam_flow(lp - phase * v, v1))
                        v = v1;
                    fromCam = true;
                    haveV = true;
                }
            }
#endif
        }
)GLSL" R"GLSL(
        if (haveV) {
            // Near-black investigation 2026-10-24: a still picture's estimate leaves sub-pixel noise
            // vectors; resampled at every refresh's phase they moved dark flat areas by a code. Below
            // 1/16 source pixel the motion is no motion, and a pixel A and B hold identically with
            // under half a pixel of motion is unchanged content: drawn exactly as itself.
            if (dot(v, v) < 0.00390625 || (dot(v, v) < 0.25 && all(equal(a0, b0))))
                v = vec2(0.0);
            stillHere = dot(v, v) == 0.0 && all(equal(a0, b0));
            if (stillHere) {
                // A still pixel is written as itself and stays out of the group's grain gain (re-audit).
                outv = a0;
                synth = false;
            } else {
                vec2 la_lp = lp - phase * v, lb = lp + (1.0 - phase) * v;
                bool aIn, bIn; clip_pic_ab(la_lp, lb, aIn, bIn);
                vec2 pa = la_lp / plane_scale, pb = lb / plane_scale;
                vec4 la = LOW_A(pa);
                vec4 lbv = LOW_B(pb);
                float wb = phase;
#ifdef SOFT_OCCLUSION
                float occ_soft = 1.0;
#ifdef OCCLUSION
                occ_soft = bilerp_occ(lb);
#endif
                // Grain-invariant photometric soft occlusion on low bands (la vs lbv), scaled symmetrically by local HF energy.
                float d_photo = length(la.rgb - lbv.rgb);
                vec4 tg_ref = max(HF2_AT(src_a, LOW_A, pa), HF2_AT(src_b, LOW_B, pb));
                float sigma_p = max(0.0625, sqrt(max(dot(tg_ref.rgb, vec3(1.0)), 0.0)));
                float c_photo = exp(-(d_photo * d_photo) / (2.0 * sigma_p * sigma_p));
                float wb_occ = phase * occ_soft;
                float wb_fallback = (occ_soft < 0.5 || phase < 0.5) ? 0.0 : 1.0;
                wb = mix(wb_fallback, wb_occ, c_photo);
#elif defined(OCCLUSION)
                ivec2 osize = textureSize(occ_b, 0);
                if (texelFetch(occ_b, clamp(ivec2(floor(lb / occ_pitch)), ivec2(0), osize - ivec2(1)), 0).r < 0.5)
                    wb = 0.0;
#endif
                if (!aIn && bIn) wb = 1.0; else if (aIn && !bIn) wb = 0.0;
#ifdef HAS_FAST_OBJECTS
                int eMask = fo_endpoint_mask(la_lp, lb);
                if (eMask == 1) wb = 1.0; else if (eMask == 2) wb = 0.0;
#endif
                lo = mix(la, lbv, wb);
#ifdef EXACT_EQUAL
                vec4 ca = cat_a(pa);
                vec4 cb = cat_b(pb);
                if (all(equal(ca, cb))) { exactSame = true; exactValue = ca; }
                if (wb >= 0.5) {
                    hf = cb - lbv;
                    tg = HF2_AT(src_b, LOW_B, pb);
                } else {
                    hf = ca - la;
                    tg = HF2_AT(src_a, LOW_A, pa);
                }
#else
                if (wb >= 0.5) {
                    hf = cat_b(pb) - lbv;
                    tg = HF2_AT(src_b, LOW_B, pb);
                } else {
                    hf = cat_a(pa) - la;
                    tg = HF2_AT(src_a, LOW_A, pa);
                }
#endif
                // The grain the low-band blend loses (A's and B's are independent: the
                // difference of the warped low bands is theirs; at most 4x the pixel's own
                // high-band energy, so a vector error is not read as grain) is made up in
                // the high band's target.
                vec4 dl = la - lbv;
                tg += wb * (1.0 - wb) * min(dl * dl, 4.0 * tg);
                synth = true;
            }
        } else if (uncovered) {
#ifdef HAS_HOMOGRAPHY
            vec2 vh;
            if (cam_flow(lp, vh)) {
                if (cam_weight < 1.0) {
                    if (haveBg && dot(v_bg, v_bg) >= 0.00390625) {
                        vec2 pbb = (lp + (1.0 - phase) * v_bg) / plane_scale;
                        bgFallback = cat_b(pbb);
                        bgFallbackLo = LOW_B(pbb);
                    } else {
                        bgFallback = b0;
                        bgFallbackLo = LOW_B(vec2(q) + vec2(0.5));
                    }
                    uncoveredCamBlend = true;
                }
                if (dot(vh, vh) < 0.00390625) {
                    outv = uncoveredCamBlend ? mix(bgFallback, b0, cam_weight) : b0;
                    synth = false;
                } else {
                    vec2 pb = (lp + (1.0 - phase) * vh) / plane_scale;
                    lo = LOW_B(pb);
                    hf = cat_b(pb) - lo;
                    tg = HF2_AT(src_b, LOW_B, pb);
                    synth = true;
                }
            } else
#endif
            if (!haveBg || dot(v_bg, v_bg) < 0.00390625) {
                outv = b0;
                synth = false;
            } else {
                vec2 pb = (lp + (1.0 - phase) * v_bg) / plane_scale;
                lo = LOW_B(pb);
                hf = cat_b(pb) - lo;
                tg = HF2_AT(src_b, LOW_B, pb);
                synth = true;
            }
        } else {
#ifdef FALLBACK_BLEND
            vec4 la = LOW_A(vec2(q) + vec2(0.5));
            vec4 lbv = LOW_B(vec2(q) + vec2(0.5));
            lo = mix(la, lbv, phase);
            hf = phase < 0.5 ? a0 - la : b0 - lbv;
            tg = hf * hf;
            synth = true;
#else
            outv = phase < 0.5 ? a0 : b0;
#endif
        }
        }
    }
}
bool hfNonFinite = ((floatBitsToUint(hf.x) & 0x7f800000u) == 0x7f800000u) ||
    ((floatBitsToUint(hf.y) & 0x7f800000u) == 0x7f800000u) ||
    ((floatBitsToUint(hf.z) & 0x7f800000u) == 0x7f800000u) ||
    ((floatBitsToUint(hf.w) & 0x7f800000u) == 0x7f800000u);
bool tgNonFinite = ((floatBitsToUint(tg.x) & 0x7f800000u) == 0x7f800000u) ||
    ((floatBitsToUint(tg.y) & 0x7f800000u) == 0x7f800000u) ||
    ((floatBitsToUint(tg.z) & 0x7f800000u) == 0x7f800000u) ||
    ((floatBitsToUint(tg.w) & 0x7f800000u) == 0x7f800000u);
bool finiteSynth = synth && !hfNonFinite && !tgNonFinite &&
    all(lessThan(abs(hf), vec4(1e18))) && all(lessThan(tg, vec4(1e36)));
gp_hf[li] = finiteSynth ? hf * hf : vec4(0.0);
gp_tg[li] = finiteSynth ? tg : vec4(0.0);
gp_n[li] = finiteSynth ? 1.0 : 0.0;
barrier();
for (uint s = 128u; s > 0u; s >>= 1u) {
    if (li < s) {
        gp_hf[li] += gp_hf[li + s];
        gp_tg[li] += gp_tg[li + s];
        gp_n[li] += gp_n[li + s];
    }
    barrier();
}
if (inside) {
    if (synth) {
        vec4 g = vec4(1.0);
        if (gp_n[0] >= gain_min_pixels) {
            vec4 sh = gp_hf[0];
            vec4 st = gp_tg[0];
            for (int c = 0; c < 4; c++) {
                if (sh[c] > 1e-12) {
                    float ratio = st[c] / sh[c];
                    if (((floatBitsToUint(ratio) & 0x7f800000u) != 0x7f800000u) && ratio >= 0.0)
                        g[c] = clamp(sqrt(ratio), gain_lo, gain_hi);
                }
            }
        }
        outv = lo + g * hf;
#ifdef EXACT_EQUAL
        if (exactSame) outv = exactValue;
#endif
        if (stillHere) outv = texelFetch(src_a, q, 0);
#ifdef HAS_HOMOGRAPHY
        if (fromCam && cam_weight < 1.0 && !stillHere) {
            vec2 qCenter = vec2(q) + vec2(0.5);
#ifdef FALLBACK_BLEND
            vec4 a0f = texelFetch(src_a, q, 0);
            vec4 b0f = texelFetch(src_b, q, 0);
            vec4 laf = LOW_A(qCenter);
            vec4 lbf = LOW_B(qCenter);
            vec4 fbLo = mix(laf, lbf, phase);
            vec4 fbHf = phase < 0.5 ? (a0f - laf) : (b0f - lbf);
#else
            vec4 fbLo = phase < 0.5 ? LOW_A(qCenter) : LOW_B(qCenter);
            vec4 fbHf = (phase < 0.5 ? texelFetch(src_a, q, 0) : texelFetch(src_b, q, 0)) - fbLo;
#endif
            vec4 camHf = outv - lo;
            float hfGain = inversesqrt(max(cam_weight * cam_weight + (1.0 - cam_weight) * (1.0 - cam_weight), 0.5));
            outv = mix(fbLo, lo, cam_weight) + mix(fbHf, camHf, cam_weight) * hfGain;
        } else if (uncoveredCamBlend && cam_weight < 1.0) {
            vec4 fbHf = bgFallback - bgFallbackLo;
            vec4 camHf = outv - lo;
            float hfGain = inversesqrt(max(cam_weight * cam_weight + (1.0 - cam_weight) * (1.0 - cam_weight), 0.5));
            outv = mix(bgFallbackLo, lo, cam_weight) + mix(fbHf, camHf, cam_weight) * hfGain;
        }
#endif
    }
    imageStore(dst, q, outv);
}
)GLSL";

		// The low band at half resolution (GrainPreserve): the shared unit U3's 2x2 mean
		// (vpu_half_luma_rgba_at, origin 0: the same clamped taps, order and * 0.25 as the
		// former private body), then the Gaussian one axis per pass.
		const char* const LOW_HALF_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y)
    imageStore(dst, q, vpu_half_luma_rgba_at(src, ivec2(0), q));
)GLSL";

		const char* const LOW_HALF_CROP_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y) {
    ivec2 p0 = clamp(q * 2, pic_px_lo, pic_px_hi);
    ivec2 p1 = clamp(q * 2 + ivec2(1), pic_px_lo, pic_px_hi);
    vec4 a = texelFetch(src, p0, 0);
    vec4 b = texelFetch(src, ivec2(p1.x, p0.y), 0);
    vec4 c = texelFetch(src, ivec2(p0.x, p1.y), 0);
    vec4 d = texelFetch(src, p1, 0);
    imageStore(dst, q, vec4(
        vpu_half_luma_mean4(a.r, b.r, c.r, d.r),
        vpu_half_luma_mean4(a.g, b.g, c.g, d.g),
        vpu_half_luma_mean4(a.b, b.b, c.b, d.b),
        vpu_half_luma_mean4(a.a, b.a, c.a, d.a)));
}
)GLSL";

		const char* const LOW_H_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y)
    imageStore(dst, q, vpu_band_from_base_across(src, q));
)GLSL";

		const char* const LOW_V_BODY = R"GLSL(
ivec2 q = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (q.x < size.x && q.y < size.y)
    imageStore(dst, q, vpu_band_from_base_down(tmp, q));
)GLSL";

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

		pl_shader_desc Storage(const char* name, pl_tex tex)
		{
			pl_shader_desc desc{};
			desc.desc.name = name;
			desc.desc.type = PL_DESC_STORAGE_IMG;
			desc.desc.access = PL_DESC_ACCESS_WRITEONLY;
			desc.binding.object = tex;
			return desc;
		}

		bool SameLayout(pl_tex a, pl_tex b)
		{
			return a && b && a->params.w == b->params.w && a->params.h == b->params.h &&
				a->params.format == b->params.format;
		}

		VpUnit::BandMemo::BandKey LowBandKey(int planeLines, int halfW, int halfH)
		{
			VpUnit::BandMemo::BandKey k;
			k.resolution = VpUnit::BandMemo::Stage::Half;
			k.pipelineStage = 0;
			k.plane = 0;
			k.width = halfW > 0 ? static_cast<uint32_t>(halfW) : 0u;
			k.height = halfH > 0 ? static_cast<uint32_t>(halfH) : 0u;
			k.sigmaPx = GrainPreserve::LowSigmaFor(planeLines);
			k.law = VpUnit::BandMemo::Law::Low;
			k.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
			return k;
		}

		// Content-based lookup key for Plane() shader headers (replaces raw &header pointer keying).
		struct PlaneHeaderKeyRef
		{
			uint32_t mask;
			const std::string* base;
		};

		struct PlaneHeaderKey
		{
			uint32_t mask = 0u;
			std::string base;
			PlaneHeaderKey() = default;
			explicit PlaneHeaderKey(const PlaneHeaderKeyRef& r) : mask(r.mask), base(*r.base) {}
		};

		struct PlaneHeaderKeyLess
		{
			using is_transparent = void;
			bool operator()(const PlaneHeaderKey& a, const PlaneHeaderKey& b) const
			{
				return a.mask != b.mask ? a.mask < b.mask : a.base < b.base;
			}
			bool operator()(const PlaneHeaderKey& a, const PlaneHeaderKeyRef& b) const
			{
				return a.mask != b.mask ? a.mask < b.mask : a.base < *b.base;
			}
			bool operator()(const PlaneHeaderKeyRef& a, const PlaneHeaderKey& b) const
			{
				return a.mask != b.mask ? a.mask < b.mask : *a.base < b.base;
			}
		};

		// Shared U2 emitter text for the fallback path when kBandMemo is unavailable/chroma.
		const std::string& BandLowGlsl(int planeLines)
		{
			static Vpv::BasicShaderHeaderCache<int> cache;
			const int key = planeLines > 2160 ? planeLines : 0;
			return cache.GetString(key, [&]() {
				return VpUnit::BandMemo::GlslOf(LowBandKey(planeLines, 0, 0));
			});
		}

		const std::string& BandLowCropGlsl(int planeLines)
		{
			static Vpv::BasicShaderHeaderCache<int> cache;
			const int key = planeLines > 2160 ? planeLines : 0;
			return cache.GetString(key, [&]() {
				return Vpv::GrainBand::Detail::CropText(BandLowGlsl(planeLines));
			});
		}

		// Acquire shared kBandMemo GPU product for single-component luma plane; false = visible fallback reason in `why`.
		bool TryAcquireBandMemo(VpSkeleton::SkeletonMemo* memo, uint64_t seq, int planeIndex, bool processed, pl_tex src,
			const int* pxLo, const int* pxHi, const GrainSplit::Gpu::ActiveRect* halfRect,
			VpSkeleton::AcquireResult& pin, pl_tex& texOut, std::string& why)
		{
			texOut = nullptr;
			if (processed)
			{
				why = "processed plane (stage > 0)";
				return false;
			}
			if (planeIndex != 0 || src->params.format->num_components != 1)
			{
				why = "chroma/multi-component plane (band_memo serves single-component luma only)";
				return false;
			}
			if (memo == nullptr || seq == 0u)
			{
				why = memo == nullptr ? "no skeleton memo bound" : "frame sequence 0 (unkeyed)";
				return false;
			}
			const int hw = (src->params.w + 1) / 2, hh = (src->params.h + 1) / 2;
			if (pxLo != nullptr && pxHi != nullptr)
			{
				if ((pxLo[0] & 1) != 0 || (pxLo[1] & 1) != 0 ||
					(pxHi[0] + 1 < src->params.w && ((pxHi[0] + 1) & 1) != 0) ||
					(pxHi[1] + 1 < src->params.h && ((pxHi[1] + 1) & 1) != 0))
				{
					why = "odd-aligned active-picture crop border straddles half-resolution band_memo grid";
					return false;
				}
				if (halfRect == nullptr || halfRect->x1 <= halfRect->x0 || halfRect->y1 <= halfRect->y0)
				{
					why = "active-picture crop leaves no half-resolution samples for band_memo";
					return false;
				}
			}
			const VpUnit::BandMemo::BandKey key = LowBandKey(src->params.h, hw, hh);
			const VpSkeleton::VariantKey variant = (halfRect != nullptr)
				? Vpv::GrainBand::BandMemoVariantFor(key, *halfRect)
				: VpUnit::BandMemo::ToVariant(key);
			pin = memo->Acquire(VpSkeleton::kBandMemo, seq, VpSkeleton::AcquireForm::Gpu, variant);
			if (!pin.Ok() || !pin.gpu.Valid() || pin.gpu.resource == nullptr)
			{
				const std::string detail = memo->LastFallbackCause(VpSkeleton::kBandMemo);
				why = std::string("kBandMemo unavailable (") + VpSkeleton::Token(pin.cause)
					+ (detail.empty() ? ")" : ": " + detail + ")");
				return false;
			}
			pl_tex t = static_cast<pl_tex>(pin.gpu.resource);
			if (t->params.w != hw || t->params.h != hh || !t->params.sampleable)
			{
				why = "kBandMemo texture layout mismatch";
				pin = VpSkeleton::AcquireResult();
				return false;
			}
			texOut = t;
			return true;
		}

		// POD1-M6: derive exact grid cell pitch in estimate pixels from estimate & grid texture dimensions (zero hardcoded 16.0).
		// LS-MO-CONS item 1: one shared implementation with the rendered warp (RenderedWarp.h).
		void DeriveGridPitch(int estW, int estH, int gridW, int gridH, float pitchOut[2])
		{
			DejudderRendered::DeriveGridPitch(estW, estH, gridW, gridH, pitchOut);
		}

		bool Compute(pl_dispatch dispatch, const char* description, const char* header, const char* body,
			const pl_shader_desc* desc, int numDesc, const pl_shader_var* vars, int numVars, int groupsX, int groupsY)
		{
			pl_custom_shader custom{};
			custom.description = description;
			custom.header = header;
			custom.body = body;
			custom.input = PL_SHADER_SIG_NONE;
			custom.output = PL_SHADER_SIG_NONE;
			custom.descriptors = desc;
			custom.num_descriptors = numDesc;
			custom.variables = vars;
			custom.num_variables = numVars;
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
	}

	Motion::Motion()
	{
		homography[0] = 1.0f; homography[1] = 0.0f; homography[2] = 0.0f;
		homography[3] = 0.0f; homography[4] = 1.0f; homography[5] = 0.0f;
		homography[6] = 0.0f; homography[7] = 0.0f; homography[8] = 1.0f;
	}

	FrameInterpolator::FrameInterpolator(pl_log logIn, pl_gpu gpuIn, bool hostReadableIn)
		: log(logIn), gpu(gpuIn), hostReadable(hostReadableIn)
	{
		dispatch = gpu ? pl_dispatch_create(log, gpu) : nullptr;
		GpuAttribution::Watch(dispatch, "frame_interpolator");
	}

	FrameInterpolator::~FrameInterpolator()
	{
		Release();
		if (dispatch)
			pl_dispatch_destroy(&dispatch);
	}

	unsigned long long FrameInterpolator::BandMemoHits() const { return bandMemoHits; }
	unsigned long long FrameInterpolator::BandMemoFallbacks() const { return bandMemoFallbacks; }
	const std::string& FrameInterpolator::LastBandMemoFallback() const { return lastBandMemoFallback; }
	unsigned long long FrameInterpolator::HomographyHits() const { return homographyHits; }
	unsigned long long FrameInterpolator::HomographyFallbacks() const { return homographyFallbacks; }
	unsigned long long FrameInterpolator::CameraLabelHits() const { return cameraLabelHits; }
	unsigned long long FrameInterpolator::CameraLabelFallbacks() const { return cameraLabelFallbacks; }

	void FrameInterpolator::Release()
	{
		if (gpu)
		{
			VpSkeleton::VramUsers::Instance().Withdraw(this, VpSkeleton::kUserInterpolator);   // MV7
			VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserInterpolator, false);
			vramDeclared = ~uint64_t(0);
			pl_tex_destroy(gpu, &outLuma);
			pl_tex_destroy(gpu, &outChroma);
			pl_tex_destroy(gpu, &noField);
			pl_tex_destroy(gpu, &noTrust);
			for (GrainBands& bands : grainBands)
				for (pl_tex* tex : { &bands.half, &bands.tmp, &bands.lowA, &bands.lowB })
					pl_tex_destroy(gpu, tex);
		}
		outLuma = outChroma = noField = noTrust = nullptr;
		for (GrainBands& bands : grainBands)
			bands = GrainBands();
	}

	bool FrameInterpolator::EnsureFloat(pl_tex& tex, int w, int h, int components)
	{
		// W23-NEON-M3: accept widened 4-component RGBA32F fallback for 3-component planes so textures are reused every frame.
		if (tex && tex->params.w == w && tex->params.h == h &&
			(tex->params.format->num_components == components || (components == 3 && tex->params.format->num_components == 4)))
			return true;
		pl_tex_destroy(gpu, &tex);
		const enum pl_fmt_caps caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE);
		pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, components, 32, 32, caps);
		if (!fmt)
			fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, caps);   // wider is fine (unused channels)
		if (!fmt)
		{
			error = "no storable 32-bit float format for the grain bands";
			return false;
		}
		pl_tex_params params{};
		params.w = w;
		params.h = h;
		params.format = fmt;
		params.sampleable = true;
		params.storable = true;
		params.host_readable = hostReadable && (fmt->caps & PL_FMT_CAP_HOST_READABLE);
		tex = pl_tex_create(gpu, &params);
		if (!tex)
			error = "cannot create a grain band texture";
		return tex != nullptr;
	}

	bool FrameInterpolator::LowBand(const char* description, pl_tex src, pl_tex half, pl_tex tmp, pl_tex low,
		const int* pxLo, const int* pxHi)
	{
		const int w = half->params.w, h = half->params.h;
		const int gx = (w + 15) / 16, gy = (h + 15) / 16;
		const bool cropped = (pxLo != nullptr && pxHi != nullptr);
		const std::string& header = cropped ? BandLowCropGlsl(src->params.h) : BandLowGlsl(src->params.h);
		static const std::string halfHeaderStr = VpUnit::HalfLuma::GlslRgbaAt();
		static const std::string halfCropHeaderStr = VpUnit::HalfLuma::GlslMean4();
		const char* const halfHeader = cropped ? halfCropHeaderStr.c_str() : halfHeaderStr.c_str();
		const char* const halfBody = cropped ? LOW_HALF_CROP_BODY : LOW_HALF_BODY;
		const int loVal[2] = { cropped ? pxLo[0] : 0, cropped ? pxLo[1] : 0 };
		const int hiVal[2] = { cropped ? pxHi[0] : 0, cropped ? pxHi[1] : 0 };
		const pl_shader_var halfVars[2] = {
			{ pl_var_ivec2("pic_px_lo"), loVal, true },
			{ pl_var_ivec2("pic_px_hi"), hiVal, true }
		};
		const pl_shader_desc passHalf[2] = { Sampled("src", src, false), Storage("dst", half) };
		if (!Compute(dispatch, description, halfHeader, halfBody, passHalf, 2,
			cropped ? halfVars : nullptr, cropped ? 2 : 0, gx, gy))
		{
			error = std::string("grain low band (half) failed: ") + description;
			return false;
		}
		const int hx0 = (std::max)(0, (std::min)(w - 1, loVal[0] / 2));
		const int hy0 = (std::max)(0, (std::min)(h - 1, loVal[1] / 2));
		const int hx1 = (std::max)(hx0 + 1, (std::min)(w, (hiVal[0] + 2) / 2));
		const int hy1 = (std::max)(hy0 + 1, (std::min)(h, (hiVal[1] + 2) / 2));
		const int bmRect[4] = { hx0, hy0, hx1, hy1 };
		const pl_shader_var bandVars[1] = { { pl_var_ivec4("bm_rect"), bmRect, true } };
		const pl_shader_desc passH[2] = { Sampled("src", half, false), Storage("dst", tmp) };
		if (!Compute(dispatch, description, header.c_str(), LOW_H_BODY, passH, 2,
			cropped ? bandVars : nullptr, cropped ? 1 : 0, gx, gy))
		{
			error = std::string("grain low band (across) failed: ") + description;
			return false;
		}
		const pl_shader_desc passV[2] = { Sampled("tmp", tmp, false), Storage("dst", low) };
		if (!Compute(dispatch, description, header.c_str(), LOW_V_BODY, passV, 2,
			cropped ? bandVars : nullptr, cropped ? 1 : 0, gx, gy))
		{
			error = std::string("grain low band (down) failed: ") + description;
			return false;
		}
		return true;
	}

	bool FrameInterpolator::PrepareFallbackLow(int index, bool isB, pl_tex src, pl_tex& lowOut,
		const int* pxLo, const int* pxHi)
	{
		GrainBands& bands = grainBands[index];
		const int w = (src->params.w + 1) / 2, h = (src->params.h + 1) / 2, n = src->params.format->num_components;
		pl_tex& target = isB ? bands.lowB : bands.lowA;
		if (!EnsureFloat(bands.half, w, h, n) || !EnsureFloat(bands.tmp, w, h, n) || !EnsureFloat(target, w, h, n))
			return false;
		if (!LowBand(isB ? "VideoProcessor interpolator: low band B" : "VideoProcessor interpolator: low band A",
			src, bands.half, bands.tmp, target, pxLo, pxHi))
			return false;
		lowOut = target;
		return true;
	}

	bool FrameInterpolator::EnsureNoVectors()
	{
		if (noField && noTrust)
			return true;
		pl_fmt f32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
		if (!f32)
		{
			error = "no RGBA32F format for the no-vector fallback";
			return false;
		}
		const float untrusted[4] = { 0.0f, 0.0f, 0.0f, 0.0f };   // one block, not trusted
		const float notACut[4] = { 1.0f, 1.0f, 0.0f, 1.0f };     // the frame-trust test passes
		pl_tex_params params{};
		params.w = 1;
		params.h = 1;
		params.format = f32;
		params.sampleable = true;
		params.initial_data = untrusted;
		if (!noField) noField = pl_tex_create(gpu, &params);
		params.initial_data = notACut;
		if (!noTrust) noTrust = pl_tex_create(gpu, &params);
		if (!noField || !noTrust)
			error = "cannot create the no-vector fallback's textures";
		return noField && noTrust;
	}

	bool FrameInterpolator::Ensure(pl_tex& tex, pl_tex like)
	{
		if (tex && SameLayout(tex, like))
			return true;
		pl_tex_destroy(gpu, &tex);
		if (!(like->params.format->caps & PL_FMT_CAP_STORABLE))
		{
			error = std::string("plane format not storable: ") + like->params.format->name;
			return false;
		}
		pl_tex_params params{};
		params.w = like->params.w;
		params.h = like->params.h;
		params.format = like->params.format;
		params.sampleable = true;
		params.storable = true;
		params.blit_src = (like->params.format->caps & PL_FMT_CAP_BLITTABLE) != 0;
		params.host_readable = hostReadable && (like->params.format->caps & PL_FMT_CAP_HOST_READABLE);
		tex = pl_tex_create(gpu, &params);
		if (!tex)
			error = "cannot create the interpolated plane";
		return tex != nullptr;
	}

	bool FrameInterpolator::Plane(const char* description, pl_tex srcA, pl_tex srcB, pl_tex dst, const Motion& motion,
		float t, const float planeScale[2], const std::string& header, pl_tex lowA, pl_tex lowB)
	{
		// One texture bound twice in a pass is rejected by libplacebo, which reports it
		// only in its log (the pass then writes nothing): A and B the same texture (a
		// repeated frame, the identity test) bind it once, src_b an alias of src_a.
		const bool same = srcA == srcB;
		const bool hasBands = lowA != nullptr;
		const bool sameLow = hasBands && (same || lowA == lowB);
		const bool hasLabels = motion.cameraLabels != nullptr && motion.cameraLabels->params.format != nullptr;
		pl_shader_desc desc[10];
		int numDesc = 0;
		desc[numDesc++] = Sampled("src_a", srcA, false);
		if (!same)
			desc[numDesc++] = Sampled("src_b", srcB, false);
		desc[numDesc++] = Sampled("field", motion.field, false);
		desc[numDesc++] = Sampled("frame_trust", motion.frameTrust, false);
		desc[numDesc++] = Storage("dst", dst);
		if (motion.subField)
			desc[numDesc++] = Sampled("sub_field", motion.subField, false);
		if (motion.occlusionB)
			desc[numDesc++] = Sampled("occ_b", motion.occlusionB, false);
		if (hasLabels)
			desc[numDesc++] = Sampled("camera_labels", motion.cameraLabels, false);
		// interpolation_grain preserve: the bands of A and B (aliased when identical).
		if (hasBands)
		{
			desc[numDesc++] = Sampled("low_a", lowA, false);
			if (!sameLow)
				desc[numDesc++] = Sampled("low_b", lowB, false);
		}
		const float minShare = motion.minTrustedShare;
		const float gainLo = static_cast<float>(GrainPreserve::kGainMin);
		const float gainHi = static_cast<float>(GrainPreserve::kGainMax);
		const float gainMinPixels = static_cast<float>(GrainPreserve::kGainMinPixels);
		const int estW = static_cast<int>(std::lround(static_cast<double>(srcA->params.w) * planeScale[0]));
		const int estH = static_cast<int>(std::lround(static_cast<double>(srcA->params.h) * planeScale[1]));
		float fieldPitch[2] = { 1.0f, 1.0f };
		float occPitch[2] = { 1.0f, 1.0f };
		float labelPitch[2] = { 1.0f, 1.0f };
		DeriveGridPitch(estW, estH, motion.field->params.w, motion.field->params.h, fieldPitch);
		if (motion.occlusionB)
			DeriveGridPitch(estW, estH, motion.occlusionB->params.w, motion.occlusionB->params.h, occPitch);
		else
		{
			occPitch[0] = fieldPitch[0];
			occPitch[1] = fieldPitch[1];
		}
		if (hasLabels)
			DeriveGridPitch(estW, estH, motion.cameraLabels->params.w, motion.cameraLabels->params.h, labelPitch);
		else
		{
			labelPitch[0] = fieldPitch[0];
			labelPitch[1] = fieldPitch[1];
		}
		const float camH0[3] = { motion.homography[0], motion.homography[1], motion.homography[2] };
		const float camH1[3] = { motion.homography[3], motion.homography[4], motion.homography[5] };
		const float camH2[3] = { motion.homography[6], motion.homography[7], motion.homography[8] };
		const float camWeight = (std::isfinite(motion.cameraWeight) && motion.cameraWeight > 0.0f)
			? (std::min)(1.0f, motion.cameraWeight) : 0.0f;
		const int foCount = (motion.fastObjectCount > 0)
			? (std::min)(motion.fastObjectCount, Motion::kMaxFastObjects) : 0;   // VPV-FALLBACK none: fixed uniform array bound (at most kMaxFastObjects regions)
		const float foCountF = static_cast<float>(foCount);
		float foPosRad[4][4] = {};
		float foWarp[4][4] = {};
		float foTrail[4][4] = {};
		float foAxis[4][4] = {};
		float foImp[4][4] = {};
		float foEnd1[4][4] = {};
		float picMin[2] = { 0.0f, 0.0f }, picMax[2] = { static_cast<float>(estW), static_cast<float>(estH) };
		if (motion.hasActivePicture && std::isfinite(motion.picX0) && std::isfinite(motion.picY0) &&
			std::isfinite(motion.picX1) && std::isfinite(motion.picY1))
		{
			const float x0 = std::fmax(0.0f, std::fmin(picMax[0], motion.picX0));
			const float y0 = std::fmax(0.0f, std::fmin(picMax[1], motion.picY0));
			const float x1 = std::fmax(0.0f, std::fmin(picMax[0], motion.picX1));
			const float y1 = std::fmax(0.0f, std::fmin(picMax[1], motion.picY1));
			if (x1 > x0 && y1 > y0) { picMin[0] = x0; picMin[1] = y0; picMax[0] = x1; picMax[1] = y1; }
		}
		for (int i = 0; i < foCount; ++i)
		{
			const Motion::FastObjectRegion& r = motion.fastObjects[i];
			foPosRad[i][0] = r.posX;
			foPosRad[i][1] = r.posY;
			foPosRad[i][2] = r.radiusPx;
			foPosRad[i][3] = 0.0f;
			foWarp[i][0] = r.toPrevX;
			foWarp[i][1] = r.toPrevY;
			foWarp[i][2] = r.toNextX;
			foWarp[i][3] = r.toNextY;
			foTrail[i][0] = r.p0X;
			foTrail[i][1] = r.p0Y;
			foTrail[i][2] = r.p1X;
			foTrail[i][3] = r.p1Y;
			foAxis[i][0] = r.halfAxisAlphaX;
			foAxis[i][1] = r.halfAxisAlphaY;
			foAxis[i][2] = r.halfAxisEndX;
			foAxis[i][3] = r.halfAxisEndY;
			foImp[i][0] = r.impulseX;
			foImp[i][1] = r.impulseY;
			foImp[i][2] = r.capRadiusPx;
			foImp[i][3] = r.hasImpulse ? 1.0f : 0.0f;
			const bool useEnd1 = r.hasEnd1Axis && std::isfinite(r.halfAxisEnd1X) && std::isfinite(r.halfAxisEnd1Y);
			foEnd1[i][0] = useEnd1 ? r.halfAxisEnd1X : r.halfAxisEndX;
			foEnd1[i][1] = useEnd1 ? r.halfAxisEnd1Y : r.halfAxisEndY;
			foEnd1[i][2] = useEnd1 ? 1.0f : 0.0f;
			foEnd1[i][3] = 0.0f;
		}
		pl_shader_var vars[64];
		int numVars = 0;
		vars[numVars++] = { pl_var_float("phase"), &t, true };
		vars[numVars++] = { pl_var_float("min_trusted_share"), &minShare, true };
		vars[numVars++] = { pl_var_vec2("plane_scale"), planeScale, true };
		vars[numVars++] = { pl_var_vec2("field_pitch"), fieldPitch, true };
		vars[numVars++] = { pl_var_vec2("occ_pitch"), occPitch, true };
		vars[numVars++] = { pl_var_vec2("pic_min"), picMin, true };
		vars[numVars++] = { pl_var_vec2("pic_max"), picMax, true };
		if (hasBands)
		{
			vars[numVars++] = { pl_var_float("gain_lo"), &gainLo, true };
			vars[numVars++] = { pl_var_float("gain_hi"), &gainHi, true };
			vars[numVars++] = { pl_var_float("gain_min_pixels"), &gainMinPixels, true };
		}
		if (motion.hasHomography)
		{
			vars[numVars++] = { pl_var_vec3("cam_h0"), camH0, true };
			vars[numVars++] = { pl_var_vec3("cam_h1"), camH1, true };
			vars[numVars++] = { pl_var_vec3("cam_h2"), camH2, true };
			vars[numVars++] = { pl_var_float("cam_weight"), &camWeight, true };
		}
		if (hasLabels)
		{
			vars[numVars++] = { pl_var_vec2("label_pitch"), labelPitch, true };
		}
		if (foCount > 0)
		{
			static const char* const kPosNames[4] = { "fo_pos_rad0", "fo_pos_rad1", "fo_pos_rad2", "fo_pos_rad3" };
			static const char* const kWarpNames[4] = { "fo_warp0", "fo_warp1", "fo_warp2", "fo_warp3" };
			static const char* const kTrailNames[4] = { "fo_trail0", "fo_trail1", "fo_trail2", "fo_trail3" };
			static const char* const kAxisNames[4] = { "fo_axis0", "fo_axis1", "fo_axis2", "fo_axis3" };
			static const char* const kImpNames[4] = { "fo_imp0", "fo_imp1", "fo_imp2", "fo_imp3" };
			static const char* const kEnd1Names[4] = { "fo_end1_0", "fo_end1_1", "fo_end1_2", "fo_end1_3" };
			vars[numVars++] = { pl_var_float("fo_count"), &foCountF, true };
			for (int i = 0; i < 4; ++i) vars[numVars++] = { pl_var_vec4(kPosNames[i]), foPosRad[i], true };
			for (int i = 0; i < 4; ++i) vars[numVars++] = { pl_var_vec4(kWarpNames[i]), foWarp[i], true };
			for (int i = 0; i < 4; ++i) vars[numVars++] = { pl_var_vec4(kTrailNames[i]), foTrail[i], true };
			for (int i = 0; i < 4; ++i) vars[numVars++] = { pl_var_vec4(kAxisNames[i]), foAxis[i], true };
			for (int i = 0; i < 4; ++i) vars[numVars++] = { pl_var_vec4(kImpNames[i]), foImp[i], true };
			for (int i = 0; i < 4; ++i) vars[numVars++] = { pl_var_vec4(kEnd1Names[i]), foEnd1[i], true };
		}
		pl_custom_shader custom{};
		custom.description = description;
		static Vpv::BasicShaderHeaderCache<PlaneHeaderKey, PlaneHeaderKeyLess> planeHeaderCache;
		const uint32_t planeMask = (same ? 1u : 0u) | (sameLow ? 2u : 0u) | (hasBands ? 4u : 0u);
		const char* fullHeader = planeHeaderCache.Get(PlaneHeaderKeyRef{ planeMask, &header }, [&]() {
			return std::string(same ? "#define src_b src_a\n" : "") +
				(sameLow ? "#define low_b low_a\n" : "") + header +
				(hasBands ? std::string(GrainPreserve::CatmullGlsl()) + PRESERVE_HEADER : std::string());
		});
		custom.header = fullHeader;
		custom.body = hasBands ? PRESERVE_BODY : INTERPOLATE_BODY;
		custom.input = PL_SHADER_SIG_NONE;
		custom.output = PL_SHADER_SIG_NONE;
		custom.descriptors = desc;
		custom.num_descriptors = numDesc;
		custom.variables = vars;
		custom.num_variables = numVars;
		custom.compute = true;
		custom.compute_group_size[0] = 16;
		custom.compute_group_size[1] = 16;
		pl_shader sh = pl_dispatch_begin(dispatch);
		if (!pl_shader_custom(sh, &custom))
		{
			pl_dispatch_abort(dispatch, &sh);
			error = std::string("shader rejected: ") + description;
			return false;
		}
		pl_dispatch_compute_params compute{};
		compute.shader = &sh;
		compute.dispatch_size[0] = (dst->params.w + 15) / 16;
		compute.dispatch_size[1] = (dst->params.h + 15) / 16;
		compute.dispatch_size[2] = 1;
		if (!pl_dispatch_compute(dispatch, &compute))
		{
			error = std::string("dispatch failed: ") + description;
			return false;
		}
		return true;
	}

	bool FrameInterpolator::Run(const Dejudder::Planes& a, const Dejudder::Planes& b, const Motion& motion, float t,
		InterpolationPolicy::Fallback fallback, Dejudder::Planes& out, int estimateWidth, int estimateHeight,
		VpSkeleton::SkeletonMemo* memo, uint64_t seqA, uint64_t seqB)
	{
		error.clear();
		out = a;
		if (!(t > 0.0f))
		{
			++passthroughs;
			return true;   // A exactly
		}
		if (!(t < 1.0f))
		{
			out = b;
			++passthroughs;
			return true;   // B exactly
		}
		if (!gpu || !dispatch)
		{
			error = "no GPU";
			return false;
		}
		Motion use = motion;
		const float clampedCamWeight = (std::isfinite(use.cameraWeight) && use.cameraWeight > 0.0f)
			? (std::min)(1.0f, use.cameraWeight) : 0.0f;
		bool homographyFinite = use.hasHomography && clampedCamWeight > 0.0f;
		for (int i = 0; i < 9 && homographyFinite; ++i)
			if (!std::isfinite(use.homography[i]))
				homographyFinite = false;
		use.hasHomography = homographyFinite;
		use.cameraWeight = clampedCamWeight;
		// Sanitize caller-supplied fast-object regions against NaN/Inf/negative radii (direct callers & tests).
		{
			const int rawFo = (use.fastObjectCount > 0)
				? (std::min)(use.fastObjectCount, Motion::kMaxFastObjects) : 0;   // VPV-FALLBACK none: fixed uniform array bound
			int validFo = 0;
			for (int i = 0; i < rawFo; ++i)
			{
				Motion::FastObjectRegion r = use.fastObjects[i];
				if (!std::isfinite(r.posX) || !std::isfinite(r.posY) || !std::isfinite(r.radiusPx) ||
					!std::isfinite(r.toPrevX) || !std::isfinite(r.toPrevY) ||
					!std::isfinite(r.toNextX) || !std::isfinite(r.toNextY) ||
					!std::isfinite(r.p0X) || !std::isfinite(r.p0Y) ||
					!std::isfinite(r.p1X) || !std::isfinite(r.p1Y) ||
					!std::isfinite(r.capRadiusPx) || r.radiusPx < 0.0f || r.capRadiusPx < 0.0f ||
					!(r.radiusPx > 0.0f || r.capRadiusPx > 0.0f))
					continue;
				if (!std::isfinite(r.halfAxisAlphaX) || !std::isfinite(r.halfAxisAlphaY))
					r.halfAxisAlphaX = r.halfAxisAlphaY = 0.0f;
				if (!std::isfinite(r.halfAxisEndX) || !std::isfinite(r.halfAxisEndY))
					r.halfAxisEndX = r.halfAxisEndY = 0.0f;
				if (r.hasEnd1Axis && (!std::isfinite(r.halfAxisEnd1X) || !std::isfinite(r.halfAxisEnd1Y)))
				{
					r.hasEnd1Axis = false;
					r.halfAxisEnd1X = r.halfAxisEnd1Y = 0.0f;
				}
				if (r.hasImpulse && (!std::isfinite(r.impulseX) || !std::isfinite(r.impulseY)))
				{
					r.hasImpulse = false;
					r.impulseX = r.impulseY = 0.0f;
				}
				if (validFo != i)
					use.fastObjects[validFo] = r;
				else
					use.fastObjects[validFo] = r;
				++validFo;
			}
			use.fastObjectCount = validFo;
		}
		if (!use.field || !use.frameTrust)
		{
			// No valid vectors: every position untrusted (the fallback), not a cut.
			if (!EnsureNoVectors())
				return false;
			Motion fallbackMotion;
			fallbackMotion.field = noField;
			fallbackMotion.frameTrust = noTrust;
			fallbackMotion.minTrustedShare = motion.minTrustedShare;
			fallbackMotion.hasHomography = use.hasHomography;
			fallbackMotion.cameraWeight = use.cameraWeight;
			for (int i = 0; i < 9; ++i)
				fallbackMotion.homography[i] = use.homography[i];
			fallbackMotion.cameraLabels = use.cameraLabels;
			fallbackMotion.softOcclusion = use.softOcclusion;
			fallbackMotion.fastObjectCount = use.fastObjectCount;
			for (int i = 0; i < Motion::kMaxFastObjects; ++i)
				fallbackMotion.fastObjects[i] = use.fastObjects[i];
			fallbackMotion.hasActivePicture = use.hasActivePicture;
			fallbackMotion.picX0 = use.picX0; fallbackMotion.picY0 = use.picY0;
			fallbackMotion.picX1 = use.picX1; fallbackMotion.picY1 = use.picY1;
			use = fallbackMotion;
		}
		if (use.hasHomography)
			++homographyHits;
		else
			++homographyFallbacks;
		const bool hasLabels = use.cameraLabels != nullptr && use.cameraLabels->params.format != nullptr;
		if (hasLabels)
			++cameraLabelHits;
		else
			++cameraLabelFallbacks;
		const bool labelsRgba = hasLabels && use.cameraLabels->params.format->num_components >= 4;
		if (!SameLayout(a.luma, b.luma) || ((a.chroma || b.chroma) && !SameLayout(a.chroma, b.chroma)))
		{
			error = "A and B differ in size or format";
			return false;
		}
		if (!Ensure(outLuma, a.luma) || (a.chroma && !Ensure(outChroma, a.chroma)))
			return false;
		const bool processed = estimateWidth > 0 && estimateHeight > 0;
		const bool blendFallback = fallback == InterpolationPolicy::Fallback::Blend;
		const bool hasFastObjects = use.fastObjectCount > 0;
		const uint32_t runHeaderKey =
			(processed ? 1u : 0u) |
			(blendFallback ? 2u : 0u) |
			(use.occlusionB ? 4u : 0u) |
			(use.subField ? 8u : 0u) |
			(use.hasHomography ? 16u : 0u) |
			(hasLabels ? 32u : 0u) |
			(labelsRgba ? 64u : 0u) |
			(use.softOcclusion ? 128u : 0u) |
			(hasFastObjects ? 256u : 0u);
		static Vpv::ShaderHeaderCache runHeaderCache;
		const std::string& header = runHeaderCache.GetString(runHeaderKey, [&]() {
			return std::string(processed ? "#define EXACT_EQUAL 1\n" : "") +
				std::string(blendFallback ? "#define FALLBACK_BLEND 1\n" : "") +
				(use.occlusionB ? "#define OCCLUSION 1\n" : "") +
				(use.softOcclusion ? "#define SOFT_OCCLUSION 1\n" : "") +
				(use.hasHomography ? "#define HAS_HOMOGRAPHY 1\n" : "") +
				(hasLabels ? (labelsRgba ? "#define HAS_CAMERA_LABELS 1\n#define P8_LABEL_CHANNEL a\n"
					: "#define HAS_CAMERA_LABELS 1\n#define P8_LABEL_CHANNEL r\n") : "") +
				(hasFastObjects ? "#define HAS_FAST_OBJECTS 1\n" : "") +
				"#define FIELD_PITCH field_pitch\n" +
				(use.subField ? Dejudder::FieldVectorGlslSplit() : Dejudder::FieldVectorGlsl()) + BILERP_HEADER;
		});
		// interpolation_grain preserve: each plane's low band of A and B
		// first (blend: today's pass alone, byte for byte).
		const bool preserve = grain == InterpolationPolicy::Grain::Preserve;
		lastBandMemoFallback.clear();
		auto resolvePlaneBands = [&](int planeIndex, pl_tex srcA, pl_tex srcB, const float planeScale[2],
			VpSkeleton::AcquireResult& pinA, VpSkeleton::AcquireResult& pinB, pl_tex& lowA, pl_tex& lowB) -> bool {
			lowA = nullptr;
			lowB = nullptr;
			if (!preserve)
				return true;
			const int fullW = srcA->params.w, fullH = srcA->params.h;
			const int hw = (fullW + 1) / 2, hh = (fullH + 1) / 2;
			int pxLo[2] = { 0, 0 }, pxHi[2] = { fullW - 1, fullH - 1 };
			GrainSplit::Gpu::ActiveRect halfRect{ 0, 0, hw, hh };
			bool hasActiveCrop = false;
			if (use.hasActivePicture && fullW > 0 && fullH > 0 && planeScale[0] > 0.0f && planeScale[1] > 0.0f)
			{
				const int loX = static_cast<int>(std::floor(static_cast<double>(use.picX0) / static_cast<double>(planeScale[0]) + 1.0e-4));
				const int loY = static_cast<int>(std::floor(static_cast<double>(use.picY0) / static_cast<double>(planeScale[1]) + 1.0e-4));
				const int hiX = static_cast<int>(std::ceil(static_cast<double>(use.picX1) / static_cast<double>(planeScale[0]) - 1.0e-4)) - 1;
				const int hiY = static_cast<int>(std::ceil(static_cast<double>(use.picY1) / static_cast<double>(planeScale[1]) - 1.0e-4)) - 1;
				pxLo[0] = (std::max)(0, (std::min)(fullW - 1, loX));
				pxLo[1] = (std::max)(0, (std::min)(fullH - 1, loY));
				pxHi[0] = (std::max)(pxLo[0], (std::min)(fullW - 1, hiX));
				pxHi[1] = (std::max)(pxLo[1], (std::min)(fullH - 1, hiY));
				hasActiveCrop = (pxLo[0] > 0 || pxLo[1] > 0 || pxHi[0] < fullW - 1 || pxHi[1] < fullH - 1);
				if (hasActiveCrop)
				{
					halfRect.x0 = (std::max)(0, (std::min)(hw - 1, pxLo[0] / 2));
					halfRect.y0 = (std::max)(0, (std::min)(hh - 1, pxLo[1] / 2));
					halfRect.x1 = (std::max)(halfRect.x0 + 1, (std::min)(hw, (pxHi[0] + 2) / 2));
					halfRect.y1 = (std::max)(halfRect.y0 + 1, (std::min)(hh, (pxHi[1] + 2) / 2));
				}
			}
			const int* const loPtr = hasActiveCrop ? pxLo : nullptr;
			const int* const hiPtr = hasActiveCrop ? pxHi : nullptr;
			const GrainSplit::Gpu::ActiveRect* const rectPtr = hasActiveCrop ? &halfRect : nullptr;
			// kBandMemo serves single-component luma (plane 0); multi-component chroma (plane 1) uses PrepareFallbackLow
			// directly without clobbering luma's live BandMemo fallback status (POD1-H1).
			if (planeIndex != 0)
			{
				if (!PrepareFallbackLow(planeIndex, false, srcA, lowA, loPtr, hiPtr))
					return false;
				if (srcB == srcA)
				{
					lowB = lowA;
					return true;
				}
				return PrepareFallbackLow(planeIndex, true, srcB, lowB, loPtr, hiPtr);
			}
			std::string why;
			if (TryAcquireBandMemo(memo, seqA, planeIndex, processed, srcA, loPtr, hiPtr, rectPtr, pinA, lowA, why))
			{
				++bandMemoHits;
			}
			else
			{
				++bandMemoFallbacks;
				lastBandMemoFallback = why;
				if (!PrepareFallbackLow(planeIndex, false, srcA, lowA, loPtr, hiPtr))
					return false;
			}
			if (srcB == srcA)
			{
				lowB = lowA;
				return true;
			}
			why.clear();
			if (TryAcquireBandMemo(memo, seqB, planeIndex, processed, srcB, loPtr, hiPtr, rectPtr, pinB, lowB, why))
			{
				++bandMemoHits;
			}
			else
			{
				++bandMemoFallbacks;
				lastBandMemoFallback = why;
				if (!PrepareFallbackLow(planeIndex, true, srcB, lowB, loPtr, hiPtr))
					return false;
			}
			return true;
		};
		const float lumaScale[2] = {
			processed ? static_cast<float>(estimateWidth) / static_cast<float>(a.luma->params.w) : 1.0f,
			processed ? static_cast<float>(estimateHeight) / static_cast<float>(a.luma->params.h) : 1.0f };
		{
			VpSkeleton::AcquireResult pinA, pinB;
			pl_tex lowA = nullptr, lowB = nullptr;
			if (!resolvePlaneBands(0, a.luma, b.luma, lumaScale, pinA, pinB, lowA, lowB))
				return false;
			if (!Plane(preserve ? "VideoProcessor interpolator: luma (grain preserved)" : "VideoProcessor interpolator: luma",
				a.luma, b.luma, outLuma, use, t, lumaScale, header, lowA, lowB))
				return false;
		}
		out.luma = outLuma;
		if (a.chroma)
		{
			// Estimate px per chroma px: the subsampling, or on processed planes the real sizes
			// (never assume the (w+1)/2 rounding cancels).
			const float chromaScale[2] = {
				processed ? static_cast<float>(estimateWidth) / static_cast<float>(a.chroma->params.w) : static_cast<float>(1 << a.chromaShiftX),
				processed ? static_cast<float>(estimateHeight) / static_cast<float>(a.chroma->params.h) : static_cast<float>(1 << a.chromaShiftY) };
			VpSkeleton::AcquireResult pinA, pinB;
			pl_tex lowA = nullptr, lowB = nullptr;
			if (!resolvePlaneBands(1, a.chroma, b.chroma, chromaScale, pinA, pinB, lowA, lowB))
				return false;
			if (!Plane(preserve ? "VideoProcessor interpolator: chroma (grain preserved)" : "VideoProcessor interpolator: chroma",
				a.chroma, b.chroma, outChroma, use, t, chromaScale, header, lowA, lowB))
				return false;
			out.chroma = outChroma;
		}
		{
			// MV7: the interpolator's textures (outputs, the no-vector 1x1 pair, the grain bands) are its VRAM; the governor counts them.
			uint64_t held = VpSkeleton::TexBytesOf(outLuma) + VpSkeleton::TexBytesOf(outChroma) + VpSkeleton::TexBytesOf(noField) +
				VpSkeleton::TexBytesOf(noTrust);
			for (const GrainBands& bands : grainBands)
				held += VpSkeleton::TexBytesOf(bands.half) + VpSkeleton::TexBytesOf(bands.tmp) + VpSkeleton::TexBytesOf(bands.lowA) +
					VpSkeleton::TexBytesOf(bands.lowB);
			if (held != vramDeclared)   // Run is per frame: the registry is touched only when the textures changed size
			{
				VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserInterpolator, true);
				VpSkeleton::VramUsers::Instance().DeclareFixed(this, VpSkeleton::kUserInterpolator, held);
				vramDeclared = held;
			}
		}
		++runs;
		if (preserve) ++grainPreservedRuns;
		return true;
	}
}
