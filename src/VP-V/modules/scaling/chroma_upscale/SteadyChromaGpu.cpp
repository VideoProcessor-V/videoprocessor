// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// scaling.chroma_upscale (slot 120) GPU implementation: STEADY (ENLARGE-02 section 7 / ref_enlarge2.py).
// Five compute passes with 16-bit integer UNORM storage for (Cb, Cr, y_low), (lo, hi), and horizontal K4 intermediate
// on all UNORM sources (float32 only when the input texture itself is PL_FMT_FLOAT).
// NOTE: Uses VpvGpu::Ensure (matching BasicChromaGpu.cpp / ChromaCflGpu.cpp). The host/wiring worker should add
//       "src/VP-V/modules/scaling/chroma_upscale/SteadyChromaGpu.cpp" to PrivateTextureScanTests.cpp kAllowList.
#include <pch.h>

#include <VP-V/core/ChromaSiting.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/scaling/chroma_upscale/ChromaCfl.h>
#include <VP-V/modules/scaling/chroma_upscale/SteadyChromaGpu.h>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <vector>

namespace SteadyChroma
{
	namespace Gpu
	{
		namespace
		{
			constexpr int kWg = 16;
			constexpr int kTile = Spec::kTile;
			constexpr double kPi = 3.14159265358979323846;

			// 16-bit UNORM code scaling: 10-bit code [0, 1023.984375] <-> [0, 1] at exact 1/64-code LSB resolution (P010 native).
			constexpr double kCode10ToCylUnorm = 64.0 / 65535.0;
			constexpr double kCylUnormToCode10 = 65535.0 / 64.0;

			// Horizontal K4 intermediate packing into 16-bit UNORM (derived from exact K4 Lebesgue bounds in SteadyChroma.h).
			constexpr double kHorizLo10 = Spec::kHorizLo10;
			constexpr double kHorizSpan10 = Spec::kHorizSpan10;

                        // Shared GLSL helpers: kernels (K4, HERM, CUB, LIN), finite guards, and B3/B5/B7 constants.
                        // F4-08: Spec constants injected directly from SteadyChroma::Spec (single source of truth).
                        const std::string& CommonGlsl()
                        {
                                static const std::string kCommon = []() {
                                        std::ostringstream os;
                                        os.imbue(std::locale::classic());
                                        os << std::defaultfloat << std::setprecision(9);
                                        os << "const float SC_PI = 3.14159265358979323846;\n";
                                        os << "const float SC_MID = " << Spec::kMidCode10 << ";\n";
                                        os << "const float SC_K4_BETA = " << Spec::kK4Beta << ";\n";
                                        os << "const float SC_K4_RAD = " << static_cast<double>(Spec::kK4Radius) << ";\n";
                                        os << "const float SC_EPS = " << Spec::kEps << ";\n";
                                        os << "const float SC_REG = " << Spec::kReg << ";\n";
                                        os << "const float SC_SOFT = " << Spec::kSoft << ";\n";
                                        os << "const float SC_ROOM = " << Spec::kRoom << ";\n";
                                        os << "const float SC_FLOOR = " << Spec::kFloor << ";\n";
                                        os << R"GLSL(
bool sc_bad(float x) {
    return (floatBitsToUint(x) & 0x7fffffffu) >= 0x7f800000u;
}
float sc_fin(float x) {
    return sc_bad(x) ? 0.0 : x;
}
float sc_fin_c(float x) {
    return sc_bad(x) ? SC_MID : x;
}
float sc_i0(float x) {
    float t = 0.25 * x * x;
    float s = 1.0;
    float term = 1.0;
    for (int k = 1; k <= 14; k++) {
        float fk = float(k);
        term *= t / (fk * fk);
        s += term;
    }
    return s;
}
float sc_k4(float d) {
    float ad = abs(d);
    if (ad >= SC_K4_RAD) return 0.0;
    float sinc = (ad < 1e-6) ? 1.0 : (sin(SC_PI * ad) / (SC_PI * ad));
    float u = ad / SC_K4_RAD;
    float rt = sqrt(max(0.0, 1.0 - u * u));
    return sinc * (sc_i0(SC_K4_BETA * rt) / sc_i0(SC_K4_BETA));
}
float sc_herm(float d) {
    float ad = min(abs(d), 1.0);
    return (1.0 - ad) * (1.0 - ad) * (1.0 + 2.0 * ad);
}
float sc_cub(float d) {
    float ad = abs(d);
    if (ad < 1.0) return 1.5 * ad * ad * ad - 2.5 * ad * ad + 1.0;
    if (ad < 2.0) return -0.5 * ad * ad * ad + 2.5 * ad * ad - 4.0 * ad + 2.0;
    return 0.0;
}
float sc_b3w(int j) {
    if (j == 0 || j == 2) return 0.25;
    return 0.5;
}
float sc_b5w(int j) {
    if (j == 0 || j == 4) return 0.0625;
    if (j == 1 || j == 3) return 0.25;
    return 0.375;
}
float sc_b7w(int j) {
    if (j == 0 || j == 6) return 1.0 / 64.0;
    if (j == 1 || j == 5) return 6.0 / 64.0;
    if (j == 2 || j == 4) return 15.0 / 64.0;
    return 20.0 / 64.0;
}
)GLSL";
                                        return os.str();
                                }();
                                return kCommon;
                        }

			// Raw chroma reader matching ChromaCflGpu.cpp (supports 2-plane semi-planar or 3-plane planar with any CB/CR order).
			std::string RawChromaReader(bool sameTex, int cbComp, int crComp)
			{
				static const char* const kComp = "xyzw";
				return std::string("vec2 sc_craw(ivec2 p) {\n    return vec2(texelFetch(csrc0, p, 0).") +
					kComp[cbComp] + ", texelFetch(" + (sameTex ? "csrc0" : "csrc1") + ", p, 0)." +
					kComp[crComp] + ") * sc_to10_c;\n}\n";
			}

			// Pass 1: pack (Cb, Cr, y_low, 0) in 16-bit integer UNORM texture (or float32 for float sources).
			const char* const kCylBody = R"GLSL(
ivec2 j = ivec2(gl_GlobalInvocationID.xy);
if (j.x < sc_csize.x && j.y < sc_csize.y) {
    float cx = float(j.x) * 2.0 + sc_s.x;
    int ix0 = int(floor(cx));
    float wx[7];
    float wsx = 0.0;
    for (int k = -3; k <= 3; k++) {
        float w = sc_herm((float(ix0 + k) - cx) * 0.5);
        wx[k + 3] = w;
        wsx += w;
    }
    float yl = 0.0;
    if (sc_fy == 1) {
        int ly = clamp(j.y, 0, sc_lsize.y - 1);
        float acc = 0.0;
        for (int k = -3; k <= 3; k++) {
            if (wx[k + 3] != 0.0) {
                int lx = clamp(ix0 + k, 0, sc_lsize.x - 1);
                acc += wx[k + 3] * texelFetch(ysrc, ivec2(lx, ly) + sc_lorg, 0).x * sc_to10_l;
            }
        }
        yl = (wsx != 0.0) ? (acc / wsx) : 0.0;
    } else {
        float cy = float(j.y) * 2.0 + sc_s.y;
        int iy0 = int(floor(cy));
        float wy[7];
        float wsy = 0.0;
        for (int k = -3; k <= 3; k++) {
            float w = sc_herm((float(iy0 + k) - cy) * 0.5);
            wy[k + 3] = w;
            wsy += w;
        }
        float acc = 0.0;
        for (int ky = -3; ky <= 3; ky++) {
            if (wy[ky + 3] == 0.0) continue;
            int ly = clamp(iy0 + ky, 0, sc_lsize.y - 1);
            float row = 0.0;
            for (int kx = -3; kx <= 3; kx++) {
                if (wx[kx + 3] != 0.0) {
                    int lx = clamp(ix0 + kx, 0, sc_lsize.x - 1);
                    row += wx[kx + 3] * texelFetch(ysrc, ivec2(lx, ly) + sc_lorg, 0).x * sc_to10_l;
                }
            }
            acc += wy[ky + 3] * row;
        }
        float denom = wsx * wsy;
        yl = (denom != 0.0) ? (acc / denom) : 0.0;
    }
    vec2 cc = sc_craw(j + sc_corg);
    vec3 outv = vec3(sc_fin_c(cc.x), sc_fin_c(cc.y), sc_fin(yl));
    imageStore(o_cyl, j, vec4(outv * sc_cyl_pack, 0.0));
}
)GLSL";

			// Pass 2: strength tiles (N_cb, D_cb, N_cr, D_cr) at 1/8 chroma resolution.
			// One 16x16 workgroup computes 2x2 output tiles (16x16 chroma pixels).
			// Half-chroma grid covers [ox2..ox2+7] x [oy2..oy2+7]; halo [-6..+13] (20x20) covers BOTH slope(y2,C2) and K4(y2,C2).
			// Total LDS: (400*12 + 324*12 + 144*8 + 100*8 + 256*16) = 14,736 B (< 32,768 B D3D11 CS 5.0 limit).
			const char* const kNdHeader = R"GLSL(
shared vec3 sh_cy2[20][20];
shared vec3 sh_hi2[18][18];
shared vec2 sh_ra2[12][12];
shared vec2 sh_a2[10][10];
shared vec4 sh_red[4][64];

vec3 sc_fetch_cyl(ivec2 p) {
    ivec2 q = clamp(p, ivec2(0), sc_csize - ivec2(1));
    return texelFetch(t_cyl, q, 0).xyz * sc_cyl_unpack;
}
vec3 sc_shrink2(ivec2 g2) {
    // g2 in [0, sc_c2size - 1]
    float cx = float(g2.x) * 2.0 + sc_s.x;
    float cy = float(g2.y) * 2.0 + sc_s.y;
    int ix0 = int(floor(cx));
    int iy0 = int(floor(cy));
    float wxC[11], wxH[11], wyC[11], wyH[11];
    float wsxC = 0.0, wsxH = 0.0, wsyC = 0.0, wsyH = 0.0;
    for (int k = -5; k <= 5; k++) {
        float dx = (float(ix0 + k) - cx) * 0.5;
        float dy = (float(iy0 + k) - cy) * 0.5;
        float wcX = sc_cub(dx);  float whX = sc_herm(dx);
        float wcY = sc_cub(dy);  float whY = sc_herm(dy);
        wxC[k + 5] = wcX; wsxC += wcX;
        wxH[k + 5] = whX; wsxH += whX;
        wyC[k + 5] = wcY; wsyC += wcY;
        wyH[k + 5] = whY; wsyH += whY;
    }
    vec2 accC = vec2(0.0);
    float accY = 0.0;
    for (int ky = -5; ky <= 5; ky++) {
        float wcY = wyC[ky + 5];
        float whY = wyH[ky + 5];
        if (wcY == 0.0 && whY == 0.0) continue;
        int yy = clamp(iy0 + ky, 0, sc_csize.y - 1);
        vec2 rowC = vec2(0.0);
        float rowY = 0.0;
        for (int kx = -5; kx <= 5; kx++) {
            float wcX = wxC[kx + 5];
            float whX = wxH[kx + 5];
            if (wcX == 0.0 && whX == 0.0) continue;
            vec3 v = texelFetch(t_cyl, ivec2(clamp(ix0 + kx, 0, sc_csize.x - 1), yy), 0).xyz * sc_cyl_unpack;
            rowC += wcX * v.xy;
            rowY += whX * v.z;
        }
        accC += wcY * rowC;
        accY += whY * rowY;
    }
    float dC = wsxC * wsyC;
    float dY = wsxH * wsyH;
    vec2 c2 = (dC != 0.0) ? (accC / dC) : vec2(0.0);
    float y2 = (dY != 0.0) ? (accY / dY) : 0.0;
    return vec3(c2.x - SC_MID, c2.y - SC_MID, y2 - SC_MID);
}
)GLSL";

			const char* const kNdBody = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 wg = ivec2(gl_WorkGroupID.xy);
ivec2 org = wg * 16;
ivec2 ox2 = wg * 8;
int maxX2 = sc_c2size.x - 1;
int maxY2 = sc_c2size.y - 1;

// Stage A: load 20x20 of (Cb2-512, Cr2-512, y2-512) covering [ox2-6 .. ox2+13]
for (uint idx = li; idx < 400u; idx += 256u) {
    int ty = int(idx / 20u);
    int tx = int(idx % 20u);
    ivec2 g2 = clamp(ox2 + ivec2(tx - 6, ty - 6), ivec2(0), ivec2(maxX2, maxY2));
    sh_cy2[ty][tx] = sc_shrink2(g2);
}
barrier();

// Stage B: compute 18x18 finest band (y', c') covering [ox2-5 .. ox2+12] with exact per-stage edge clamping.
for (uint idx = li; idx < 324u; idx += 256u) {
    int ty = int(idx / 18u);
    int tx = int(idx % 18u);
    ivec2 g2 = clamp(ox2 + ivec2(tx - 5, ty - 5), ivec2(0), ivec2(maxX2, maxY2));
    int bx = g2.x - (ox2.x - 6);
    int by = g2.y - (ox2.y - 6);
    vec3 blur = vec3(0.0);
    for (int jj = -1; jj <= 1; jj++) {
        float wy = sc_b3w(jj + 1);
        int yy = clamp(g2.y + jj, 0, maxY2) - (ox2.y - 6);
        vec3 row = vec3(0.0);
        for (int ii = -1; ii <= 1; ii++) {
            int xx = clamp(g2.x + ii, 0, maxX2) - (ox2.x - 6);
            row += sc_b3w(ii + 1) * sh_cy2[yy][xx];
        }
        blur += wy * row;
    }
    sh_hi2[ty][tx] = sh_cy2[by][bx] - blur;
}
barrier();

// Stage C: compute 12x12 raw slope covering [ox2-2 .. ox2+9]
for (uint idx = li; idx < 144u; idx += 256u) {
    int ty = int(idx / 12u);
    int tx = int(idx % 12u);
    ivec2 g2 = clamp(ox2 + ivec2(tx - 2, ty - 2), ivec2(0), ivec2(maxX2, maxY2));
    // B3 stats
    float my3 = 0.0, myy3 = 0.0;
    vec2 mc3 = vec2(0.0), myc3 = vec2(0.0);
    for (int jj = -1; jj <= 1; jj++) {
        float wy = sc_b3w(jj + 1);
        int yy = clamp(g2.y + jj, 0, maxY2) - (ox2.y - 5);
        float ry = 0.0, ryy = 0.0;
        vec2 rc = vec2(0.0), ryc = vec2(0.0);
        for (int ii = -1; ii <= 1; ii++) {
            float wx = sc_b3w(ii + 1);
            int xx = clamp(g2.x + ii, 0, maxX2) - (ox2.x - 5);
            vec3 v = sh_hi2[yy][xx];
            ry += wx * v.z;
            rc += wx * v.xy;
            ryc += wx * (v.z * v.xy);
            ryy += wx * (v.z * v.z);
        }
        my3 += wy * ry; mc3 += wy * rc; myc3 += wy * ryc; myy3 += wy * ryy;
    }
    vec2 cn = myc3 - my3 * mc3;
    float vn = max(0.0, myy3 - my3 * my3);
    // B7 stats
    float my7 = 0.0, myy7 = 0.0;
    vec2 mc7 = vec2(0.0), myc7 = vec2(0.0);
    for (int jj = -3; jj <= 3; jj++) {
        float wy = sc_b7w(jj + 3);
        int yy = clamp(g2.y + jj, 0, maxY2) - (ox2.y - 5);
        float ry = 0.0, ryy = 0.0;
        vec2 rc = vec2(0.0), ryc = vec2(0.0);
        for (int ii = -3; ii <= 3; ii++) {
            float wx = sc_b7w(ii + 3);
            int xx = clamp(g2.x + ii, 0, maxX2) - (ox2.x - 5);
            vec3 v = sh_hi2[yy][xx];
            ry += wx * v.z;
            rc += wx * v.xy;
            ryc += wx * (v.z * v.xy);
            ryy += wx * (v.z * v.z);
        }
        my7 += wy * ry; mc7 += wy * rc; myc7 += wy * ryc; myy7 += wy * ryy;
    }
    vec2 cw = myc7 - my7 * mc7;
    float vw = max(0.0, myy7 - my7 * my7);
    vec2 w = cw / max(vw + SC_EPS, 1e-12);
    float dn = vn + sc_pull;
    vec2 ra = (dn > 0.0) ? ((cn + sc_pull * w) / dn) : vec2(0.0);
    sh_ra2[ty][tx] = vec2(sc_fin(ra.x), sc_fin(ra.y));
}
barrier();

// Stage D: B3 blur of raw slope -> 10x10 a2 covering [ox2-1 .. ox2+8]
for (uint idx = li; idx < 100u; idx += 256u) {
    int ty = int(idx / 10u);
    int tx = int(idx % 10u);
    ivec2 g2 = clamp(ox2 + ivec2(tx - 1, ty - 1), ivec2(0), ivec2(maxX2, maxY2));
    vec2 acc = vec2(0.0);
    for (int jj = -1; jj <= 1; jj++) {
        float wy = sc_b3w(jj + 1);
        int yy = clamp(g2.y + jj, 0, maxY2) - (ox2.y - 2);
        vec2 row = vec2(0.0);
        for (int ii = -1; ii <= 1; ii++) {
            int xx = clamp(g2.x + ii, 0, maxX2) - (ox2.x - 2);
            row += sc_b3w(ii + 1) * sh_ra2[yy][xx];
        }
        acc += wy * row;
    }
    sh_a2[ty][tx] = acc;
}
barrier();

// Stage E: evaluate p*d and p*p at clamped chroma sample p, reduce per 8x8 tile.
ivec2 p = clamp(org + lid, ivec2(0), sc_csize - ivec2(1));
vec3 cur = texelFetch(t_cyl, p, 0).xyz * sc_cyl_unpack - vec3(SC_MID);
float ux = (float(p.x) - sc_s.x) * 0.5;
float uy = (float(p.y) - sc_s.y) * 0.5;
int ix = int(floor(ux));
int iy = int(floor(uy));
float fx = ux - float(ix);
float fy = uy - float(iy);

// Bilinear a2
int ax0 = clamp(ix, 0, maxX2) - (ox2.x - 1);
int ax1 = clamp(ix + 1, 0, maxX2) - (ox2.x - 1);
int ay0 = clamp(iy, 0, maxY2) - (ox2.y - 1);
int ay1 = clamp(iy + 1, 0, maxY2) - (ox2.y - 1);
vec2 a_t = mix(mix(sh_a2[ay0][ax0], sh_a2[ay0][ax1], fx), mix(sh_a2[ay1][ax0], sh_a2[ay1][ax1], fx), fy);

// 8-tap normalized K4 of (Cb2-512, Cr2-512, y2-512)
float wxK[8], wyK[8];
float wsxK = 0.0, wsyK = 0.0;
for (int k = 0; k < 8; k++) {
    int off = k - 3;
    float w1 = sc_k4(float(ix + off) - ux);
    float w2 = sc_k4(float(iy + off) - uy);
    wxK[k] = w1; wsxK += w1;
    wyK[k] = w2; wsyK += w2;
}
vec3 up2 = vec3(0.0);
for (int ky = 0; ky < 8; ky++) {
    if (wyK[ky] == 0.0) continue;
    int yy = clamp(iy + ky - 3, 0, maxY2) - (ox2.y - 6);
    vec3 row = vec3(0.0);
    for (int kx = 0; kx < 8; kx++) {
        if (wxK[kx] == 0.0) continue;
        int xx = clamp(ix + kx - 3, 0, maxX2) - (ox2.x - 6);
        row += wxK[kx] * sh_cy2[yy][xx];
    }
    up2 += wyK[ky] * row;
}
float denomK = wsxK * wsyK;
if (denomK != 0.0) up2 /= denomK;

vec2 pred = a_t * (cur.z - up2.z);
vec2 diff = cur.xy - up2.xy;
vec4 prod = vec4(pred.x * diff.x, pred.x * pred.x, pred.y * diff.y, pred.y * pred.y);

int tl = (lid.x >> 3) + (lid.y >> 3) * 2;
int ti = (lid.x & 7) + (lid.y & 7) * 8;
sh_red[tl][ti] = prod;
barrier();
for (int s = 32; s > 0; s >>= 1) {
    if (ti < s) sh_red[tl][ti] += sh_red[tl][ti + s];
    barrier();
}
if (ti == 0) {
    ivec2 txy = wg * 2 + ivec2(lid.x >> 3, lid.y >> 3);
    if (txy.x < sc_tsize.x && txy.y < sc_tsize.y) {
        imageStore(o_nd, txy, sh_red[tl][0] * (1.0 / 64.0));
    }
}
)GLSL";

			// Pass 3: B5 blur of ND -> bilinear M (per 8x8 tile), slope(y_low, C), and 5-tap cross (lo, hi).
			// Total LDS: 26*26*12 (8,112) + 24*24*12 (6,912) + 18*18*8 (2,592) + 8*8*16 (1,024) + 4*4*8 (128) = 18,768 B (< 32 KB).
			const char* const kMaLhCleanHeader = R"GLSL(
shared vec3 sh_raw[26][26];
shared vec3 sh_hi[24][24];
shared vec2 sh_a[18][18];
shared vec4 sh_nd[8][8];
shared vec2 sh_m[4][4];
)GLSL";

			const char* const kMaLhCleanBody = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 wg = ivec2(gl_WorkGroupID.xy);
ivec2 org = wg * 16;
int maxX = sc_csize.x - 1;
int maxY = sc_csize.y - 1;
int maxTx = sc_tsize.x - 1;
int maxTy = sc_tsize.y - 1;
ivec2 t0 = org / 8;

for (uint idx = li; idx < 676u; idx += 256u) {
    int ty = int(idx / 26u);
    int tx = int(idx % 26u);
    ivec2 q = clamp(org + ivec2(tx - 5, ty - 5), ivec2(0), ivec2(maxX, maxY));
    sh_raw[ty][tx] = texelFetch(t_cyl, q, 0).xyz * sc_cyl_unpack;
}
for (uint idx = li; idx < 64u; idx += 256u) {
    int ty = int(idx / 8u);
    int tx = int(idx % 8u);
    ivec2 q = clamp(t0 + ivec2(tx - 3, ty - 3), ivec2(0), ivec2(maxTx, maxTy));
    sh_nd[ty][tx] = texelFetch(t_nd, q, 0);
}
barrier();

if (li < 16u) {
    int my = int(li / 4u);
    int mx = int(li % 4u);
    int gxT = clamp(t0.x + mx - 1, 0, maxTx);
    int gyT = clamp(t0.y + my - 1, 0, maxTy);
    vec4 acc = vec4(0.0);
    for (int jj = -2; jj <= 2; jj++) {
        float wy = sc_b5w(jj + 2);
        int yy = clamp(gyT + jj, 0, maxTy) - (t0.y - 3);
        vec4 row = vec4(0.0);
        for (int ii = -2; ii <= 2; ii++) {
            int xx = clamp(gxT + ii, 0, maxTx) - (t0.x - 3);
            row += sc_b5w(ii + 2) * sh_nd[yy][xx];
        }
        acc += wy * row;
    }
    vec2 mv;
    if (sc_m_mode == 1) {
        mv = vec2(0.0);
    } else if (sc_m_mode == 2) {
        mv = vec2(1.0);
    } else {
        float rB = sc_fin(acc.x / max(acc.y + SC_REG, 1e-12));
        float rR = sc_fin(acc.z / max(acc.w + SC_REG, 1e-12));
        vec2 rc = clamp(vec2(rB, rR), vec2(0.0), vec2(1.0));
        mv = rc * sqrt(rc);
    }
    sh_m[my][mx] = mv;
}

for (uint idx = li; idx < 576u; idx += 256u) {
    int ty = int(idx / 24u);
    int tx = int(idx % 24u);
    ivec2 g = clamp(org + ivec2(tx - 4, ty - 4), ivec2(0), ivec2(maxX, maxY));
    int bx = g.x - (org.x - 5);
    int by = g.y - (org.y - 5);
    vec3 blur = vec3(0.0);
    for (int jj = -1; jj <= 1; jj++) {
        float wy = sc_b3w(jj + 1);
        int yy = clamp(g.y + jj, 0, maxY) - (org.y - 5);
        vec3 row = vec3(0.0);
        for (int ii = -1; ii <= 1; ii++) {
            int xx = clamp(g.x + ii, 0, maxX) - (org.x - 5);
            row += sc_b3w(ii + 1) * (sh_raw[yy][xx] - vec3(SC_MID));
        }
        blur += wy * row;
    }
    sh_hi[ty][tx] = (sh_raw[by][bx] - vec3(SC_MID)) - blur;
}
barrier();

for (uint idx = li; idx < 324u; idx += 256u) {
    int ty = int(idx / 18u);
    int tx = int(idx % 18u);
    ivec2 g = clamp(org + ivec2(tx - 1, ty - 1), ivec2(0), ivec2(maxX, maxY));
    float my3 = 0.0, myy3 = 0.0;
    vec2 mc3 = vec2(0.0), myc3 = vec2(0.0);
    for (int jj = -1; jj <= 1; jj++) {
        float wy = sc_b3w(jj + 1);
        int yy = clamp(g.y + jj, 0, maxY) - (org.y - 4);
        float ry = 0.0, ryy = 0.0;
        vec2 rc = vec2(0.0), ryc = vec2(0.0);
        for (int ii = -1; ii <= 1; ii++) {
            float wx = sc_b3w(ii + 1);
            int xx = clamp(g.x + ii, 0, maxX) - (org.x - 4);
            vec3 v = sh_hi[yy][xx];
            ry += wx * v.z; rc += wx * v.xy; ryc += wx * (v.z * v.xy); ryy += wx * (v.z * v.z);
        }
        my3 += wy * ry; mc3 += wy * rc; myc3 += wy * ryc; myy3 += wy * ryy;
    }
    vec2 cn = myc3 - my3 * mc3;
    float vn = max(0.0, myy3 - my3 * my3);
    float my7 = 0.0, myy7 = 0.0;
    vec2 mc7 = vec2(0.0), myc7 = vec2(0.0);
    for (int jj = -3; jj <= 3; jj++) {
        float wy = sc_b7w(jj + 3);
        int yy = clamp(g.y + jj, 0, maxY) - (org.y - 4);
        float ry = 0.0, ryy = 0.0;
        vec2 rc = vec2(0.0), ryc = vec2(0.0);
        for (int ii = -3; ii <= 3; ii++) {
            float wx = sc_b7w(ii + 3);
            int xx = clamp(g.x + ii, 0, maxX) - (org.x - 4);
            vec3 v = sh_hi[yy][xx];
            ry += wx * v.z; rc += wx * v.xy; ryc += wx * (v.z * v.xy); ryy += wx * (v.z * v.z);
        }
        my7 += wy * ry; mc7 += wy * rc; myc7 += wy * ryc; myy7 += wy * ryy;
    }
    vec2 cw = myc7 - my7 * mc7;
    float vw = max(0.0, myy7 - my7 * my7);
    vec2 w = cw / max(vw + SC_EPS, 1e-12);
    float dn = vn + sc_pull;
    vec2 ra = (dn > 0.0) ? ((cn + sc_pull * w) / dn) : vec2(0.0);
    sh_a[ty][tx] = vec2(sc_fin(ra.x), sc_fin(ra.y));
}
barrier();

ivec2 p = org + lid;
if (p.x < sc_csize.x && p.y < sc_csize.y) {
    vec2 slope = vec2(0.0);
    for (int jj = -1; jj <= 1; jj++) {
        float wy = sc_b3w(jj + 1);
        int yy = clamp(p.y + jj, 0, maxY) - (org.y - 1);
        vec2 row = vec2(0.0);
        for (int ii = -1; ii <= 1; ii++) {
            int xx = clamp(p.x + ii, 0, maxX) - (org.x - 1);
            row += sc_b3w(ii + 1) * sh_a[yy][xx];
        }
        slope += wy * row;
    }
    // Bilinear M from sh_m[4][4] covering [t0-1 .. t0+2]
    float tx = (float(p.x) + 0.5) * 0.125 - 0.5;
    float ty = (float(p.y) + 0.5) * 0.125 - 0.5;
    int ix = int(floor(tx));
    int iy = int(floor(ty));
    float fx = tx - float(ix);
    float fy = ty - float(iy);
    int mx0 = clamp(ix, 0, maxTx) - (t0.x - 1);
    int mx1 = clamp(ix + 1, 0, maxTx) - (t0.x - 1);
    int my0 = clamp(iy, 0, maxTy) - (t0.y - 1);
    int my1 = clamp(iy + 1, 0, maxTy) - (t0.y - 1);
    vec2 mv = mix(mix(sh_m[my0][mx0], sh_m[my0][mx1], fx), mix(sh_m[my1][mx0], sh_m[my1][mx1], fx), fy);
    vec2 ma = mv * slope;
    imageStore(o_ma, p, vec4(sc_fin(ma.x), sc_fin(ma.y), 0.0, 0.0));

    // 5-tap cross min/max (self + 4 direct neighbours) from sh_raw
    int rx0 = lid.x + 5;
    int ry0 = lid.y + 5;
    int rxL = clamp(p.x - 1, 0, maxX) - (org.x - 5);
    int rxR = clamp(p.x + 1, 0, maxX) - (org.x - 5);
    int ryU = clamp(p.y - 1, 0, maxY) - (org.y - 5);
    int ryD = clamp(p.y + 1, 0, maxY) - (org.y - 5);
    vec2 c0 = sh_raw[ry0][rx0].xy;
    vec2 cU = sh_raw[ryU][rx0].xy;
    vec2 cD = sh_raw[ryD][rx0].xy;
    vec2 cL = sh_raw[ry0][rxL].xy;
    vec2 cR = sh_raw[ry0][rxR].xy;
    vec2 lo = min(c0, min(min(cU, cD), min(cL, cR)));
    vec2 hi = max(c0, max(max(cU, cD), max(cL, cR)));
    imageStore(o_lohi, p, vec4(lo.x, hi.x, lo.y, hi.y) * sc_cyl_pack);
}
)GLSL";

			// Pass 4: separable horizontal 8-tap normalized K4 on (Cb, Cr, y_low) from cyl -> horiz (rw x pch).
			// Uses 16x16 workgroup with shared horizontal strip covering [ix0(org.x)-3 .. ix0(org.x+15)+4] = at most 16 cols.
			const char* const kHorizHeader = R"GLSL(
shared vec3 sh_row[16][16];
)GLSL";

			const char* const kHorizBody = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * 16;
int baseC = int(floor((float(org.x) - sc_s.x) * 0.5)) - 3;
int maxX = sc_csize.x - 1;
int maxY = sc_csize.y - 1;
for (uint idx = li; idx < 256u; idx += 256u) {
    int ty = int(idx / 16u);
    int tx = int(idx % 16u);
    ivec2 q = clamp(ivec2(baseC + tx, org.y + ty), ivec2(0), ivec2(maxX, maxY));
    sh_row[ty][tx] = texelFetch(t_cyl, q, 0).xyz * sc_cyl_unpack;
}
barrier();
ivec2 p = org + lid;
if (p.x < sc_lsize.x && p.y < sc_csize.y) {
    float cx = (float(p.x) - sc_s.x) * 0.5;
    int ix = int(floor(cx));
    int start = ix - 3 - baseC;
    vec3 acc = vec3(0.0);
    float ws = 0.0;
    for (int k = 0; k < 8; k++) {
        float w = sc_k4(float(ix + k - 3) - cx);
        if (w != 0.0) {
            int tx = clamp(start + k, 0, 15);
            acc += w * sh_row[lid.y][tx];
            ws += w;
        }
    }
    vec3 v = (ws != 0.0) ? (acc / ws) : vec3(0.0);
    vec3 enc = (v - vec3(sc_h_lo)) * sc_h_inv_span;
    imageStore(o_h, p, vec4(enc, 0.0));
}
)GLSL";

			// Pass 5: vertical 8-tap normalized K4 (from horiz via shared 16x16 tile for 4:2:0, direct read for 4:2:2),
			// bilinear (ma, lo, hi), full-res Y, soft clamp + residual + Z clamp inside active rect; bar-side K4 outside.
			const char* const kUpHeader = R"GLSL(
shared vec3 sh_col[16][16];
)GLSL";

			const char* const kUpBody = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * 16;
ivec2 p = org + lid;
int actW = sc_active.z - sc_active.x;
int actH = sc_active.w - sc_active.y;
int baseR = int(floor((float(max(org.y - sc_active.y, 0)) - sc_s.y) * 0.5)) - 3;
int maxHX = actW - 1;
int maxHY = sc_csize.y - 1;
bool wgInside = org.x < sc_active.z && (org.x + 16) > sc_active.x && org.y < sc_active.w && (org.y + 16) > sc_active.y;

if (sc_fy == 2 && wgInside) {
    int lx = clamp(org.x + lid.x - sc_active.x, 0, maxHX);
    int ly = clamp(baseR + lid.y, 0, maxHY);
    vec3 raw = texelFetch(t_h, ivec2(lx, ly), 0).xyz;
    sh_col[lid.y][lid.x] = raw * sc_h_span + vec3(sc_h_lo);
}
barrier();

if (p.x < sc_size.x && p.y < sc_size.y) {
    bool inside = p.x >= sc_active.x && p.x < sc_active.z && p.y >= sc_active.y && p.y < sc_active.w;
    vec2 out10 = vec2(0.0);
    if (inside) {
        ivec2 ap = p - sc_active.xy;
        vec3 bk;
        if (sc_fy == 1) {
            int ly = clamp(ap.y, 0, maxHY);
            vec3 raw = texelFetch(t_h, ivec2(ap.x, ly), 0).xyz;
            bk = raw * sc_h_span + vec3(sc_h_lo);
        } else {
            float cy = (float(ap.y) - sc_s.y) * 0.5;
            int iy = int(floor(cy));
            int start = iy - 3 - baseR;
            vec3 acc = vec3(0.0);
            float ws = 0.0;
            for (int k = 0; k < 8; k++) {
                float w = sc_k4(float(iy + k - 3) - cy);
                if (w != 0.0) {
                    int ty = clamp(start + k, 0, 15);
                    acc += w * sh_col[ty][lid.x];
                    ws += w;
                }
            }
            bk = (ws != 0.0) ? (acc / ws) : vec3(0.0);
        }

        // Bilinear (M * a) and (lo, hi) on active chroma grid.
        float ux = (float(ap.x) - sc_s.x) * 0.5;
        float uy = (sc_fy == 1) ? float(ap.y) : (float(ap.y) - sc_s.y) * 0.5;
        int ix = int(floor(ux));
        int iy = int(floor(uy));
        float fx = ux - float(ix);
        float fy = uy - float(iy);
        int maxCX = sc_csize.x - 1;
        int maxCY = sc_csize.y - 1;
        int x0 = clamp(ix, 0, maxCX);
        int x1 = clamp(ix + 1, 0, maxCX);
        int y0 = clamp(iy, 0, maxCY);
        int y1 = clamp(iy + 1, 0, maxCY);

        vec2 ma00 = texelFetch(t_ma, ivec2(x0, y0), 0).xy;
        vec2 ma10 = texelFetch(t_ma, ivec2(x1, y0), 0).xy;
        vec2 ma01 = texelFetch(t_ma, ivec2(x0, y1), 0).xy;
        vec2 ma11 = texelFetch(t_ma, ivec2(x1, y1), 0).xy;
        vec2 ma = mix(mix(ma00, ma10, fx), mix(ma01, ma11, fx), fy);

        vec4 lh00 = texelFetch(t_lohi, ivec2(x0, y0), 0) * sc_cyl_unpack;
        vec4 lh10 = texelFetch(t_lohi, ivec2(x1, y0), 0) * sc_cyl_unpack;
        vec4 lh01 = texelFetch(t_lohi, ivec2(x0, y1), 0) * sc_cyl_unpack;
        vec4 lh11 = texelFetch(t_lohi, ivec2(x1, y1), 0) * sc_cyl_unpack;
        vec4 lh = mix(mix(lh00, lh10, fx), mix(lh01, lh11, fx), fy);
        vec2 lo = vec2(lh.x, lh.z);
        vec2 hi = vec2(lh.y, lh.w);

        float Y = texelFetch(ysrc, p, 0).x * sc_to10_l;
        vec2 b = bk.xy;
        vec2 q = clamp(b, lo, hi);
        b = q + SC_SOFT * (b - q);
        vec2 z = SC_ROOM * (hi - lo) + vec2(SC_FLOOR);
        vec2 pred = b + ma * (Y - bk.z);
        out10 = clamp(pred, lo - z, hi + z);
        out10 = vec2(sc_fin_c(out10.x), sc_fin_c(out10.y));
    } else {
        // Bar pixel: clamp K4 taps strictly to the bar's own side (never pull from active picture).
        int xlo = 0, xhi = sc_psize.x - 1, ylo = 0, yhi = sc_psize.y - 1;
        if (p.x < sc_active.x) xhi = max(sc_crect.x - 1, 0);
        else if (p.x >= sc_active.z) xlo = min(sc_crect.z, sc_psize.x - 1);
        if (p.y < sc_active.y) yhi = max(sc_crect.y - 1, 0);
        else if (p.y >= sc_active.w) ylo = min(sc_crect.w, sc_psize.y - 1);
        float pu = (float(p.x) + 0.5 - sc_shift.x) / sc_scale.x - 0.5;
        float pv = (float(p.y) + 0.5 - sc_shift.y) / sc_scale.y - 0.5;
        int iu = int(floor(pu));
        int iv = int(floor(pv));
        float wx[8], wy[8];
        float wsx = 0.0, wsy = 0.0;
        for (int k = 0; k < 8; k++) {
            float w1 = sc_k4(float(iu + k - 3) - pu);
            float w2 = sc_k4(float(iv + k - 3) - pv);
            wx[k] = w1; wsx += w1;
            wy[k] = w2; wsy += w2;
        }
        vec2 acc = vec2(0.0);
        for (int ky = 0; ky < 8; ky++) {
            if (wy[ky] == 0.0) continue;
            int yy = clamp(iv + ky - 3, ylo, yhi);
            vec2 row = vec2(0.0);
            for (int kx = 0; kx < 8; kx++) {
                if (wx[kx] == 0.0) continue;
                row += wx[kx] * sc_craw(ivec2(clamp(iu + kx - 3, xlo, xhi), yy));
            }
            acc += wy[ky] * row;
        }
        float d = wsx * wsy;
        out10 = (d != 0.0) ? (acc / d) : vec2(SC_MID);
        out10 = vec2(sc_fin_c(out10.x), sc_fin_c(out10.y));
    }
    imageStore(o_up, p, vec4(out10 * sc_out_pack, 0.0, 0.0));
}
)GLSL";

			int Groups(int n) { return (n + kWg - 1) / kWg; }

			struct ArenaScopeGuard
			{
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena;
				bool opened = false;
				ArenaScopeGuard(VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* a, uint16_t scope) : arena(a)
				{
					if (arena) opened = arena->BeginScope(scope);
				}
				~ArenaScopeGuard()
				{
					if (arena && opened) arena->EndScope();
				}
				ArenaScopeGuard(const ArenaScopeGuard&) = delete;
				ArenaScopeGuard& operator=(const ArenaScopeGuard&) = delete;
			};

			pl_fmt PickCylFormat(pl_gpu gpu, bool useFloat)
			{
				return useFloat ? VpvGpu::FloatFormat(gpu, 4) : VpvGpu::Unorm16(gpu, 4);
			}
		}

		struct Module::Impl
		{
			pl_gpu ownerGpu = nullptr;
			pl_tex cyl = nullptr;    // pcw x pch, rgba16 UNORM (or rgba32f for float input)
			pl_tex nd = nullptr;     // tw  x th,  rgba32f
			pl_tex ma = nullptr;     // pcw x pch, rg32f
			pl_tex lohi = nullptr;   // pcw x pch, rgba16 UNORM (or rgba32f for float input)
			pl_tex horiz = nullptr;  // rw  x pch, rgba16 UNORM mapped (or rgba32f for float input)
			pl_tex out = nullptr;    // W   x H,   rg16 UNORM (or float for float input)
			uint16_t declaredUserId = 0;
			uint64_t declaredBytes = ~uint64_t(0);
		};

		Module::~Module()
		{
			Release(nullptr);
		}

		void Module::Release(pl_gpu gpu)
		{
			if (m_impl)
			{
				Impl& m = *m_impl;
				if (m.declaredUserId != 0)
				{
					VpSkeleton::VramUsers::Instance().Withdraw(this, m.declaredUserId);
					VpSkeleton::VramUsers::Instance().MarkActive(this, m.declaredUserId, false);
				}
				if (gpu && (!m.ownerGpu || m.ownerGpu == gpu))
				{
					for (pl_tex* t : { &m.cyl, &m.nd, &m.ma, &m.lohi, &m.horiz, &m.out })
						if (*t) pl_tex_destroy(gpu, t);
				}
			}
			delete m_impl;
			m_impl = nullptr;
		}

                uint64_t Module::TextureBytes(int W, int H, int cw, int ch, bool tempsInArena, bool floatIntermediates, int rw)
		{
			if (W <= 0 || H <= 0 || cw <= 0 || ch <= 0)
				return 0;
                        const uint64_t horizW = static_cast<uint64_t>(rw > 0 ? rw : W);
			const uint64_t outBpp = floatIntermediates ? 8u : 4u; // rg16 = 4 B, rg32f = 8 B
			uint64_t bytes = static_cast<uint64_t>(W) * static_cast<uint64_t>(H) * outBpp;
			if (!tempsInArena)
			{
				const uint64_t cpx = static_cast<uint64_t>(cw) * static_cast<uint64_t>(ch);
				const uint64_t tw = static_cast<uint64_t>((cw + kTile - 1) / kTile);
				const uint64_t th = static_cast<uint64_t>((ch + kTile - 1) / kTile);
				const uint64_t rgbaBpp = floatIntermediates ? 16u : 8u;
				bytes += cpx * rgbaBpp;                                              // cyl
				bytes += tw * th * 16u;                                              // nd (rgba32f)
				bytes += cpx * 8u;                                                   // ma (rg32f)
				bytes += cpx * rgbaBpp;                                              // lohi
                                bytes += horizW * static_cast<uint64_t>(ch) * rgbaBpp;               // horiz
			}
			return bytes;
		}

		std::vector<VpSkeleton::ArenaRequest> Module::ArenaRequests(pl_gpu gpu, int W, int H, int cw, int ch, bool floatIntermediates)
		{
			std::vector<VpSkeleton::ArenaRequest> r;
			if (!gpu || W < 1 || H < 1 || cw < 1 || ch < 1)
				return r;
			VpSkeleton::TexFormat tCyl{}, tNd{}, tMa{};
			if (!VpSkeleton::PlTexBackend::FormatOf(PickCylFormat(gpu, floatIntermediates), &tCyl) ||
				!VpSkeleton::PlTexBackend::FormatOf(VpvGpu::FloatFormat(gpu, 4), &tNd) ||
				!VpSkeleton::PlTexBackend::FormatOf(VpvGpu::FloatFormat(gpu, 2), &tMa))
				return r;

			auto add = [&](int w, int h, VpSkeleton::TexFormat fmt, uint8_t count) {
				VpSkeleton::ArenaRequest q;
				q.scope = kArenaScope;
				q.owner = kArenaOwner;
				q.tier = VpSkeleton::Tier::T1;
				q.shape.w = static_cast<uint32_t>(w);
				q.shape.h = static_cast<uint32_t>(h);
				q.shape.fmt = fmt;
				q.count = count;
				for (VpSkeleton::ArenaRequest& have : r)
				{
					if (have.shape == q.shape)
					{
						have.count = static_cast<uint8_t>(have.count + count);
						return;
					}
				}
				r.push_back(q);
			};

			const int tw = (cw + kTile - 1) / kTile;
			const int th = (ch + kTile - 1) / kTile;
			add(cw, ch, tCyl, 2); // cyl, lohi
			add(tw, th, tNd, 1);  // nd
			add(cw, ch, tMa, 1);  // ma
			add(W, ch, tCyl, 1);  // horiz
			return r;
		}

		VpSkeleton::VramUser Module::DeclaredUser(uint16_t userId, int W, int H, int cw, int ch,
                        bool tempsInArena, bool floatIntermediates, int rw)
		{
			VpSkeleton::VramUser u;
			u.id = userId;
			u.name = VpSkeleton::VramUserName(userId);
			if (!u.name || !u.name[0])
				u.name = "steady chroma upscale";
			u.tier = VpSkeleton::Tier::T1;
			u.shedOrder = 0;
			u.lossless = false;
                        u.levels.push_back(TextureBytes(W, H, cw, ch, tempsInArena, floatIntermediates, rw));
			u.levelText.push_back(nullptr);
			u.levels.push_back(0);
			u.levelText.push_back("off: BasicChroma (Lanczos 3) or libplacebo chroma upscale runs");
			return u;
		}

		bool Module::Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& params, pl_frame& result)
		{
			using namespace VpvGpu;
			m_error.clear();
			m_scratchShort = false;
			m_stats = Stats{};

			auto fail = [&](const std::string& why) {
				m_error = "steady chroma: " + why;
				m_status = m_error;
				++m_failures;
				return false;
			};

			if (!gpu || !dispatch || source.num_planes < 2 || source.num_planes > PL_MAX_PLANES)
				return fail("a luma plane and chroma plane(s) are needed");
			if (source.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION)
				return fail("Dolby Vision IPT planes cannot use YCbCr STEADY");
			if (!pl_color_system_is_ycbcr_like(source.repr.sys))
				return fail("the frame is not YCbCr");

			const pl_plane& lp = source.planes[0];
			const pl_tex luma = lp.texture;
			if (!luma || !luma->params.sampleable || lp.components != 1 || lp.component_mapping[0] != PL_CHANNEL_Y)
				return fail("plane 0 is not a sampleable luma plane");

			pl_tex cbTex = nullptr, crTex = nullptr;
			int cbComp = 0, crComp = 0;
			const pl_plane* cbPlane = nullptr;
			const pl_plane* crPlane = nullptr;
			for (int i = 1; i < source.num_planes; ++i)
			{
				const pl_plane& pp = source.planes[i];
				if (!pp.texture) continue;
				for (int c = 0; c < pp.components && c < 4; ++c)
				{
					if (pp.component_mapping[c] == PL_CHANNEL_CB && !cbTex) { cbTex = pp.texture; cbComp = c; cbPlane = &pp; }
					else if (pp.component_mapping[c] == PL_CHANNEL_CR && !crTex) { crTex = pp.texture; crComp = c; crPlane = &pp; }
				}
			}
			if (!cbTex || !crTex) return fail("the chroma planes (CB, CR) were not found");
			if (!cbTex->params.sampleable || !crTex->params.sampleable) return fail("a chroma plane is not sampleable");
			if (cbTex->params.w != crTex->params.w || cbTex->params.h != crTex->params.h || cbTex->params.format != crTex->params.format)
				return fail("the Cb and Cr planes differ in size or format");
			if (params.hasExplicitSiting &&
				(std::fabs(cbPlane->shift_x - crPlane->shift_x) > 1e-6 || std::fabs(cbPlane->shift_y - crPlane->shift_y) > 1e-6))
				return fail("the Cb and Cr planes have different siting");

			const int W = luma->params.w, H = luma->params.h;
			const int cw = cbTex->params.w, ch = cbTex->params.h;
			if (cw == W && ch == H)
			{
				m_status = "4:4:4: nothing to upsample";
				m_stats.passCount = 0;
				result = source;
				return true;
			}
			if (cw > W || ch > H || cw < 1 || ch < 1)
				return fail("the chroma plane is larger than the luma plane");
                        if (!IsValidColorDepth(params.colorDepth))
                                return fail("unsupported color depth");
                        if (params.isInterlaced)
                                return fail("interlaced input is not supported (progressive only)");

			// Stated siting when present; release fallback otherwise (left for SDR, top-left for BT.2020 PQ).
			double shiftX = cbPlane->shift_x;
			double shiftY = cbPlane->shift_y;
			if (!params.hasExplicitSiting)
			{
				const bool isBt2020Pq = source.color.primaries == PL_COLOR_PRIM_BT_2020 && source.color.transfer == PL_COLOR_TRC_PQ;
				shiftX = -0.5;
				shiftY = isBt2020Pq ? -0.5 : 0.0;
			}
			m_stats.effectiveShiftX = shiftX;
			m_stats.effectiveShiftY = shiftY;

                        const bool okFx2 = (W >= 2) && ((cw == (W + 1) / 2) || (cw == W / 2));
                        const bool okFy1or2 = (ch == H) || ((H >= 2) && ((ch == (H + 1) / 2) || (ch == H / 2)));
                        if (!okFx2 || !okFy1or2)
                                return fail("unsupported subsampling factor (only 4:2:0 and 4:2:2 supported)");
                        const double fx = 2.0;
                        const double fyRaw = (ch == H) ? 1.0 : 2.0;
                        const int fy = (ch == H) ? 1 : 2;
			const ActiveRect r = params.active.Resolve(W, H);
			const ChromaUpscale::Rect cRect = ChromaUpscale::ChromaRect(r, fx, fyRaw, cw, ch, shiftX, shiftY, W, H);
			const int rw = r.Width(), rh = r.Height();
			const int pcw = cRect.W(), pch = cRect.H();
			if (rw < 1 || rh < 1 || pcw < 1 || pch < 1)
				return fail("empty active picture rect");
			const int tw = (pcw + kTile - 1) / kTile;
			const int th = (pch + kTile - 1) / kTile;
			const int w2 = (pcw + 1) / 2;
			const int h2 = (pch + 1) / 2;

			const bool sameTex = (crTex == cbTex);
			const bool useFloat = (luma->params.format && luma->params.format->type == PL_FMT_FLOAT) ||
				(cbTex->params.format && cbTex->params.format->type == PL_FMT_FLOAT);
			m_stats.usedFloatIntermediates = useFloat;

			if (!m_impl) m_impl = new Impl();
			Impl& m = *m_impl;
			if (m.ownerGpu && m.ownerGpu != gpu)
			{
				if (m.declaredUserId != 0)
					VpSkeleton::VramUsers::Instance().Release(this, m.declaredUserId);
				m.cyl = m.nd = m.ma = m.lohi = m.horiz = m.out = nullptr;
				m.ownerGpu = nullptr;
				m.declaredBytes = ~uint64_t(0);
			}
			m.ownerGpu = gpu;

			const pl_fmt cylFmt = PickCylFormat(gpu, useFloat);
			const pl_fmt ndFmt = FloatFormat(gpu, 4);
			const pl_fmt maFmt = FloatFormat(gpu, 2);
			const pl_fmt outFmt = StorableLike(gpu, cbTex->params.format, 2);
			if (!cylFmt || !ndFmt || !maFmt)
				return fail("required storage texture format unavailable");
			if (!outFmt)
				return fail("no 16-bit two-component output format");

			const bool useArena = params.arena != nullptr;
			m_stats.tempsInArena = useArena;
			if (!(useArena || (Ensure(gpu, m.cyl, pcw, pch, cylFmt) &&
				Ensure(gpu, m.nd, tw, th, ndFmt) &&
				Ensure(gpu, m.ma, pcw, pch, maFmt) &&
				Ensure(gpu, m.lohi, pcw, pch, cylFmt) &&
				Ensure(gpu, m.horiz, rw, pch, cylFmt))) ||
				!Ensure(gpu, m.out, W, H, outFmt, true))
				return fail("no storage texture for STEADY");
			if (useArena)
			{
				for (pl_tex* t : { &m.cyl, &m.nd, &m.ma, &m.lohi, &m.horiz })
					if (*t) pl_tex_destroy(gpu, t);
			}

			// Optional VramUsers declaration (only when host supplied a registered governor ID).
			if (params.vramUserId != 0)
			{
                                const uint64_t held = TextureBytes(W, H, pcw, pch, useArena, useFloat, rw);
				if (held != m.declaredBytes || m.declaredUserId != params.vramUserId)
				{
					if (m.declaredUserId != 0 && m.declaredUserId != params.vramUserId)
						VpSkeleton::VramUsers::Instance().Withdraw(this, m.declaredUserId);
					VpSkeleton::VramUsers::Instance().MarkActive(this, params.vramUserId, true);
					VpSkeleton::VramUsers::Instance().Declare(this,
                                                DeclaredUser(params.vramUserId, W, H, pcw, pch, useArena, useFloat, rw), held);
					m.declaredUserId = params.vramUserId;
					m.declaredBytes = held;
				}
			}

			ArenaScopeGuard arenaScope(params.arena, kArenaScope);
			pl_tex cylTex = m.cyl, ndTex = m.nd, maTex = m.ma, lohiTex = m.lohi, horizTex = m.horiz;
			if (useArena)
			{
				cylTex = ndTex = maTex = lohiTex = horizTex = nullptr;
				VpSkeleton::TexFormat tCyl{}, tNd{}, tMa{};
				if (VpSkeleton::PlTexBackend::FormatOf(cylFmt, &tCyl) &&
					VpSkeleton::PlTexBackend::FormatOf(ndFmt, &tNd) &&
					VpSkeleton::PlTexBackend::FormatOf(maFmt, &tMa))
				{
					const VpSkeleton::TexShape sCyl{ static_cast<uint32_t>(pcw), static_cast<uint32_t>(pch), tCyl };
					const VpSkeleton::TexShape sNd{ static_cast<uint32_t>(tw), static_cast<uint32_t>(th), tNd };
					const VpSkeleton::TexShape sMa{ static_cast<uint32_t>(pcw), static_cast<uint32_t>(pch), tMa };
					const VpSkeleton::TexShape sH{ static_cast<uint32_t>(rw), static_cast<uint32_t>(pch), tCyl };
					cylTex = params.arena->Acquire(kArenaOwner, sCyl);
					lohiTex = params.arena->Acquire(kArenaOwner, sCyl);
					ndTex = params.arena->Acquire(kArenaOwner, sNd);
					maTex = params.arena->Acquire(kArenaOwner, sMa);
					horizTex = params.arena->Acquire(kArenaOwner, sH);
				}
				if (!cylTex || !ndTex || !maTex || !lohiTex || !horizTex)
				{
					m_scratchShort = true;
					return fail("scratch memory short (STEADY temporaries)");
				}
			}

			// Exact code-unit mapping: input texel -> 10-bit code scale -> output texel.
			pl_bit_encoding outBits = source.repr.bits;
			AnchorOutputFrameBitEncoding(luma, outBits);
			const double cuL = CodeUnit(luma, outBits, params.colorDepth);
			const double cuC = CodeUnit(cbTex, outBits, params.colorDepth);
			if (!(cuL > 0.0) || !(cuC > 0.0))
				return fail("invalid plane code unit");
			const double depthScale = DepthTo10BitScale(params.colorDepth);
			const float uTo10L = static_cast<float>(depthScale / cuL);
			const float uTo10C = static_cast<float>(depthScale / cuC);
                        const float uOutPack = static_cast<float>(cuC / depthScale);

			// 16-bit UNORM packing for cyl/lohi and horiz (identity for float32 sources).
			const float uCylPack = useFloat ? 1.0f : static_cast<float>(kCode10ToCylUnorm);
			const float uCylUnpack = useFloat ? 1.0f : static_cast<float>(kCylUnormToCode10);
			const float uHLo = useFloat ? 0.0f : static_cast<float>(kHorizLo10);
			const float uHSpan = useFloat ? 1.0f : static_cast<float>(kHorizSpan10);
			const float uHInvSpan = useFloat ? 1.0f : static_cast<float>(1.0 / kHorizSpan10);

			// Local siting relative to the active picture rect.
			const float sxLocal = static_cast<float>((static_cast<double>(cRect.x0) + 0.5) * fx + shiftX - 0.5 - static_cast<double>(r.left));
			const float syLocal = (fy == 2)
				? static_cast<float>((static_cast<double>(cRect.y0) + 0.5) * fyRaw + shiftY - 0.5 - static_cast<double>(r.top))
				: 0.0f;

			const int uSize[2] = { W, H };
			const int uPsize[2] = { cw, ch };
			const int uLsize[2] = { rw, rh };
			const int uCsize[2] = { pcw, pch };
			const int uC2size[2] = { w2, h2 };
			const int uTsize[2] = { tw, th };
			const int uLorg[2] = { r.left, r.top };
			const int uCorg[2] = { cRect.x0, cRect.y0 };
			const int uActive[4] = { r.left, r.top, r.right, r.bottom };
			const int uCrect[4] = { cRect.x0, cRect.y0, cRect.x1, cRect.y1 };
			const float uS[2] = { sxLocal, syLocal };
			const float uScale[2] = { static_cast<float>(fx), static_cast<float>(fyRaw) };
			const float uShift[2] = { static_cast<float>(shiftX), static_cast<float>(shiftY) };
			const float uPull = static_cast<float>(params.overrides.pull);
			const int uMMode = params.overrides.forceMZero ? 1 : (params.overrides.forceMOne ? 2 : 0);
			const int uFy = fy;

			const std::string rawChroma = RawChromaReader(sameTex, cbComp, crComp);

			// --- Pass 1: CYL (pcw x pch) ---
			{
                                const std::string hdr = CommonGlsl() + rawChroma;
				std::vector<pl_shader_desc> d;
				d.push_back(Sampled("ysrc", luma));
				d.push_back(Sampled("csrc0", cbTex));
				if (!sameTex) d.push_back(Sampled("csrc1", crTex));
				d.push_back(Storage("o_cyl", cylTex));
				const pl_shader_var v[] = {
					{ pl_var_ivec2("sc_csize"), uCsize, true },
					{ pl_var_ivec2("sc_lsize"), uLsize, true },
					{ pl_var_ivec2("sc_lorg"), uLorg, true },
					{ pl_var_ivec2("sc_corg"), uCorg, true },
					{ pl_var_vec2("sc_s"), uS, true },
					{ pl_var_int("sc_fy"), &uFy, true },
					{ pl_var_float("sc_to10_l"), &uTo10L, true },
					{ pl_var_float("sc_to10_c"), &uTo10C, true },
					{ pl_var_float("sc_cyl_pack"), &uCylPack, true } };
				if (!Pass(dispatch, "VideoProcessor STEADY: y_low pack", hdr, kCylBody,
					d.data(), static_cast<int>(d.size()), v, static_cast<int>(sizeof(v) / sizeof(v[0])),
					Groups(pcw), Groups(pch), 0, kWg, kWg))
					return fail("y_low pack pass failed");
			}

			// --- Pass 2: ND (tw x th, dispatched as 16x16 chroma workgroups = 2x2 tiles each) ---
			{
                                const std::string hdr = CommonGlsl() + kNdHeader;
				const pl_shader_desc d[2] = { Sampled("t_cyl", cylTex), Storage("o_nd", ndTex) };
				const pl_shader_var v[] = {
					{ pl_var_ivec2("sc_csize"), uCsize, true },
					{ pl_var_ivec2("sc_c2size"), uC2size, true },
					{ pl_var_ivec2("sc_tsize"), uTsize, true },
					{ pl_var_vec2("sc_s"), uS, true },
					{ pl_var_float("sc_cyl_unpack"), &uCylUnpack, true },
					{ pl_var_float("sc_pull"), &uPull, true } };
				constexpr size_t kNdShmem = 400u * 12u + 324u * 12u + 144u * 8u + 100u * 8u + 256u * 16u;
				if (!Pass(dispatch, "VideoProcessor STEADY: strength tiles", hdr, kNdBody,
					d, 2, v, static_cast<int>(sizeof(v) / sizeof(v[0])),
					(tw + 1) / 2, (th + 1) / 2, kNdShmem, kWg, kWg))
					return fail("strength pass failed");
			}

			// --- Pass 3: MA + LOHI (pcw x pch) ---
			{
                                const std::string hdr = CommonGlsl() + kMaLhCleanHeader;
				const pl_shader_desc d[4] = {
					Sampled("t_cyl", cylTex),
					Sampled("t_nd", ndTex),
					Storage("o_ma", maTex),
					Storage("o_lohi", lohiTex) };
				const pl_shader_var v[] = {
					{ pl_var_ivec2("sc_csize"), uCsize, true },
					{ pl_var_ivec2("sc_tsize"), uTsize, true },
					{ pl_var_float("sc_cyl_unpack"), &uCylUnpack, true },
					{ pl_var_float("sc_cyl_pack"), &uCylPack, true },
					{ pl_var_float("sc_pull"), &uPull, true },
					{ pl_var_int("sc_m_mode"), &uMMode, true } };
				constexpr size_t kMaShmem = 676u * 12u + 576u * 12u + 324u * 8u + 64u * 16u + 16u * 8u;
				if (!Pass(dispatch, "VideoProcessor STEADY: slope*M and limits", hdr, kMaLhCleanBody,
					d, 4, v, static_cast<int>(sizeof(v) / sizeof(v[0])),
					Groups(pcw), Groups(pch), kMaShmem, kWg, kWg))
					return fail("slope/limits pass failed");
			}

			// --- Pass 4: HORIZ (rw x pch) ---
			{
                                const std::string hdr = CommonGlsl() + kHorizHeader;
				const pl_shader_desc d[2] = { Sampled("t_cyl", cylTex), Storage("o_h", horizTex) };
				const pl_shader_var v[] = {
					{ pl_var_ivec2("sc_csize"), uCsize, true },
					{ pl_var_ivec2("sc_lsize"), uLsize, true },
					{ pl_var_vec2("sc_s"), uS, true },
					{ pl_var_float("sc_cyl_unpack"), &uCylUnpack, true },
					{ pl_var_float("sc_h_lo"), &uHLo, true },
					{ pl_var_float("sc_h_inv_span"), &uHInvSpan, true } };
				constexpr size_t kHorizShmem = 256u * 12u;
				if (!Pass(dispatch, "VideoProcessor STEADY: horizontal K4", hdr, kHorizBody,
					d, 2, v, static_cast<int>(sizeof(v) / sizeof(v[0])),
					Groups(rw), Groups(pch), kHorizShmem, kWg, kWg))
					return fail("horizontal K4 pass failed");
			}

			// --- Pass 5: UP (W x H) ---
			{
                                const std::string hdr = CommonGlsl() + rawChroma + kUpHeader;
				std::vector<pl_shader_desc> d;
				d.push_back(Sampled("ysrc", luma));
				d.push_back(Sampled("t_h", horizTex));
				d.push_back(Sampled("t_ma", maTex));
				d.push_back(Sampled("t_lohi", lohiTex));
				d.push_back(Sampled("csrc0", cbTex));
				if (!sameTex) d.push_back(Sampled("csrc1", crTex));
				d.push_back(Storage("o_up", m.out));
				const pl_shader_var v[] = {
					{ pl_var_ivec2("sc_size"), uSize, true },
					{ pl_var_ivec2("sc_psize"), uPsize, true },
					{ pl_var_ivec2("sc_csize"), uCsize, true },
					{ pl_var_ivec4("sc_active"), uActive, true },
					{ pl_var_ivec4("sc_crect"), uCrect, true },
					{ pl_var_vec2("sc_s"), uS, true },
					{ pl_var_vec2("sc_scale"), uScale, true },
					{ pl_var_vec2("sc_shift"), uShift, true },
					{ pl_var_int("sc_fy"), &uFy, true },
					{ pl_var_float("sc_to10_l"), &uTo10L, true },
					{ pl_var_float("sc_to10_c"), &uTo10C, true },
					{ pl_var_float("sc_cyl_unpack"), &uCylUnpack, true },
					{ pl_var_float("sc_h_lo"), &uHLo, true },
					{ pl_var_float("sc_h_span"), &uHSpan, true },
					{ pl_var_float("sc_out_pack"), &uOutPack, true } };
				constexpr size_t kUpShmem = 256u * 12u;
				if (!Pass(dispatch, "VideoProcessor STEADY: vertical K4 and output", hdr, kUpBody,
					d.data(), static_cast<int>(d.size()), v, static_cast<int>(sizeof(v) / sizeof(v[0])),
					Groups(W), Groups(H), kUpShmem, kWg, kWg))
					return fail("upsample pass failed");
			}

			// Output frame: luma unchanged, full-size CbCr with zero shifts (libplacebo will NOT enlarge chroma again).
			pl_frame frame = source;
			frame.repr.bits = outBits;
			for (int i = 1; i < PL_MAX_PLANES; ++i)
				frame.planes[i] = pl_plane{};
			pl_plane up{};
			up.texture = m.out;
			up.components = 2;
			up.component_mapping[0] = PL_CHANNEL_CB;
			up.component_mapping[1] = PL_CHANNEL_CR;
			up.component_mapping[2] = PL_CHANNEL_NONE;
			up.component_mapping[3] = PL_CHANNEL_NONE;
			up.shift_x = 0.0f;
			up.shift_y = 0.0f;
			frame.planes[1] = up;
			int outIdx = 2;
			for (int i = 1; i < source.num_planes; ++i)
			{
				const pl_plane& sp = source.planes[i];
				bool hasExtra = false;
				bool hasChromaOrLuma = false;
				for (int c = 0; c < sp.components && c < 4; ++c)
				{
					const int cm = sp.component_mapping[c];
					if (cm == PL_CHANNEL_CB || cm == PL_CHANNEL_CR || cm == PL_CHANNEL_Y) hasChromaOrLuma = true;
					else if (cm != PL_CHANNEL_NONE) hasExtra = true;
				}
				if (!hasExtra) continue;
				if (outIdx >= PL_MAX_PLANES) return fail("too many planes to preserve extra channels");
				pl_plane extra = sp;
				if (hasChromaOrLuma)
				{
					for (int c = 0; c < extra.components && c < 4; ++c)
					{
						const int cm = extra.component_mapping[c];
						if (cm == PL_CHANNEL_CB || cm == PL_CHANNEL_CR || cm == PL_CHANNEL_Y)
							extra.component_mapping[c] = PL_CHANNEL_NONE;
					}
				}
				frame.planes[outIdx++] = extra;
			}
			frame.num_planes = outIdx;
			result = frame;

			m_stats.passCount = 5;
			m_stats.outputBytes = VpSkeleton::TexBytesOf(m.out);
			m_stats.tempBytes = VpSkeleton::TexBytesOf(cylTex) + VpSkeleton::TexBytesOf(ndTex) +
				VpSkeleton::TexBytesOf(maTex) + VpSkeleton::TexBytesOf(lohiTex) + VpSkeleton::TexBytesOf(horizTex);
			m_status = "ok";
			return true;
		}
	}
}
