// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace VpComposed {

// The ONE shared image-plane warp sampler (owner S-T1 Q1 11-14: the warp is BICUBIC, Catmull-Rom; R14-95). Every reader that resamples an image plane
// at a landing from Plane::Warp (P10g grain level, TemporalDetail) calls this. `P` needs int w, h and double at(x, y).
// The Catmull-Rom (Keys a = -0.5) weight law is CubicWeights (rule 20): repair/temporal_detail/TemporalDetailModel.h (Detail::MakeTaps; its
// edge-clamped SampleTaps is its own footprint rule) takes its weights here, global_model/PhotometricRefine.cpp samples through SampleBicubic,
// scaling/chroma_upscale/ChromaCfl.h delegates CatmullRomWeights / CatmullRomClamped to CubicWeights / SampleBicubicClamped, and
// motion/consumers/RenderedWarp.cpp consumes CubicGlslClamped().
enum class Edge : uint8_t { Reject, Clamp };

inline void CubicWeights(double t, double* w)
{
    const double t2 = t * t, t3 = t2 * t;
    w[0] = -0.5 * t3 + t2 - 0.5 * t;
    w[1] = 1.5 * t3 - 2.5 * t2 + 1.0;
    w[2] = -1.5 * t3 + 2.0 * t2 + 0.5 * t;
    w[3] = 0.5 * t3 - 0.5 * t2;
}

// False when any of the 16 taps lies outside the frame or the position is not finite (the footprint rule: no clamped taps). CPU reference of the GPU neighbour-warp product.
template <class P>
inline bool SampleBicubic(const P& img, double sx, double sy, double& out)
{
    // Range test BEFORE the cast: a NaN / inf / out-of-int-range coordinate would make the cast undefined. For finite input this is exactly
    // the tap rule floor(sx) - 1 >= 0 and floor(sx) + 2 < w (sx >= 1 and sx < w - 2), and the same in y.
    if (!(sx >= 1.0 && sy >= 1.0 && sx < img.w - 2.0 && sy < img.h - 2.0))
        return false;
    const int x0 = static_cast<int>(std::floor(sx)), y0 = static_cast<int>(std::floor(sy));
    double wx[4], wy[4];
    CubicWeights(sx - x0, wx);
    CubicWeights(sy - y0, wy);
    double acc = 0.0;
    for (int j = 0; j < 4; ++j) {
        double row = 0.0;
        for (int i = 0; i < 4; ++i)
            row += wx[i] * img.at(x0 - 1 + i, y0 - 1 + j);
        acc += wy[j] * row;
    }
    out = acc;
    return true;
}

// 4 x 4 Catmull-Rom at (sx, sy) with tap indices clamped to [xlo, xhi] x [ylo, yhi]; row-inner sum (bit-identical to ChromaCfl).
template <class P>
inline double SampleBicubicClamped(const P& img, double sx, double sy, int xlo, int xhi, int ylo, int yhi)
{
    const int iu = static_cast<int>(std::floor(sx)), iv = static_cast<int>(std::floor(sy));
    double wu[4], wv[4];
    CubicWeights(sx - iu, wu);
    CubicWeights(sy - iv, wv);
    double s = 0.0;
    for (int m = 0; m < 4; ++m) {
        const int yy = (std::max)(ylo, (std::min)(yhi, iv - 1 + m));
        double rs = 0.0;
        for (int n = 0; n < 4; ++n)
            rs += wu[n] * img.at((std::max)(xlo, (std::min)(xhi, iu - 1 + n)), yy);
        s += wv[m] * rs;
    }
    return s;
}

template <class P>
inline bool SampleBicubic(const P& img, double sx, double sy, Edge edge, double& out)
{
    if (edge == Edge::Reject)
        return SampleBicubic(img, sx, sy, out);
    if (!std::isfinite(sx) || !std::isfinite(sy) || img.w <= 0 || img.h <= 0)
        return false;
    out = SampleBicubicClamped(img, sx, sy, 0, img.w - 1, 0, img.h - 1);
    return true;
}

// Edge-clamped Catmull-Rom GLSL body (Horner form bit-identical to RenderedWarp.cpp rw_cubic).
inline const char* CubicGlslClamped()
{
    return R"GLSL(
vec4 rw_cubic(vec2 pos)
{
    ivec2 size = textureSize(cached, 0);
    vec2 f = pos - vec2(0.5);
    vec2 i = floor(f);
    vec2 t = f - i;
    vec2 w0 = t * (-0.5 + t * (1.0 - 0.5 * t));
    vec2 w1 = 1.0 + t * t * (-2.5 + 1.5 * t);
    vec2 w2 = t * (0.5 + t * (2.0 - 1.5 * t));
    vec2 w3 = t * t * (-0.5 + 0.5 * t);
    vec2 wx[4] = vec2[4](vec2(w0.x, 0.0), vec2(w1.x, 0.0), vec2(w2.x, 0.0), vec2(w3.x, 0.0));
    float ky[4] = float[4](w0.y, w1.y, w2.y, w3.y);
    vec4 sum = vec4(0.0);
    for (int y = 0; y < 4; y++) {
        int yy = clamp(int(i.y) + y - 1, 0, size.y - 1);
        for (int x = 0; x < 4; x++) {
            int xx = clamp(int(i.x) + x - 1, 0, size.x - 1);
            sum += wx[x].x * ky[y] * texelFetch(cached, ivec2(xx, yy), 0);
        }
    }
    return sum;
}
)GLSL";
}

}   // namespace VpComposed
