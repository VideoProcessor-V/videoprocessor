// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/input/capture/SourceUnpackGpu.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelUnpackReference.h>
#include <VP-V/modules/input/signal/DvTunnelTapLaw.h>
#include <VP-V/modules/input/signal/DvTunnelGlsl.h>
#include <VP-V/modules/input/capture/CaptureUnpackGlsl.h>
#include <VP-V/core/GpuAttributionPl.h>
#include <VP-V/core/VpvGpuPassPl.h>

#include <libplacebo/shaders/custom.h>

#include <atomic>
#include <map>
#include <mutex>

namespace
{
	// Q20 studio-limited RGB -> YCbCr integer matrices (AnalysisLumaRowDecoder.cpp:80-113, GpuRgbUnpack.cpp:221-228):
	//   R10:  input span 64..940 (876) -> Y 64..940 (scale 1 * 2^20), Cb/Cr 64..960 (scale (896/876)/(2*(1-K)) * 2^20)
	//   R210: input span 64..960 (896) -> Y 64..940 (scale (876/896) * 2^20), Cb/Cr 64..960 (scale 1/(2*(1-K)) * 2^20)
	// Full-range Q16 coefficients reuse Vpv::AnalysisDomain::BT709_FULL / BT2020_FULL / BT601_FULL directly
	// (AnalysisLumaDomain.h:63-71; zero duplicated full-range constants).
	struct LimitedRgbMatrixQ20
	{
		int y[3];
		int cb[3];
		int cr[3];
	};

	constexpr LimitedRgbMatrixQ20 kBt709R10 = {
		{ 222927, 749942, 75707 }, { -122880, -413378, 536258 }, { 536258, -487086, -49172 }
	};
	constexpr LimitedRgbMatrixQ20 kBt2020R10 = {
		{ 275461, 710935, 62181 }, { -149755, -386503, 536258 }, { 536258, -493128, -43130 }
	};
	constexpr LimitedRgbMatrixQ20 kBt601R10 = {
		{ 313524, 615514, 119538 }, { -180972, -355286, 536258 }, { 536258, -449049, -87209 }
	};

	constexpr LimitedRgbMatrixQ20 kBt709R210 = {
		{ 217951, 733202, 74017 }, { -120138, -404150, 524288 }, { 524288, -476214, -48074 }
	};
	constexpr LimitedRgbMatrixQ20 kBt2020R210 = {
		{ 269312, 695065, 60793 }, { -146413, -377875, 524288 }, { 524288, -482120, -42168 }
	};
	constexpr LimitedRgbMatrixQ20 kBt601R210 = {
		{ 306526, 601775, 116869 }, { -176934, -347354, 524288 }, { 524288, -439026, -85262 }
	};

	void SelectRgbMatrices(const SourceUnpack::Request& req, int cy[3], int ccb[3], int ccr[3])
	{
		if (req.fullRange)
		{
			const Vpv::AnalysisDomain::FullRgbCoefficients& f =
				req.matrix == SourceUnpack::ColorMatrix::Bt2020 ? Vpv::AnalysisDomain::BT2020_FULL :
				(req.matrix == SourceUnpack::ColorMatrix::Bt601 ? Vpv::AnalysisDomain::BT601_FULL :
					Vpv::AnalysisDomain::BT709_FULL);
			cy[0] = f.yR;   cy[1] = f.yG;   cy[2] = f.yB;
			ccb[0] = f.cbR; ccb[1] = f.cbG; ccb[2] = f.cbB;
			ccr[0] = f.crR; ccr[1] = f.crG; ccr[2] = f.crB;
			return;
		}
		const bool r210Span = (req.packing == SourceUnpack::Packing::Rgb10R210);
		const LimitedRgbMatrixQ20& m =
			req.matrix == SourceUnpack::ColorMatrix::Bt2020 ? (r210Span ? kBt2020R210 : kBt2020R10) :
			(req.matrix == SourceUnpack::ColorMatrix::Bt601 ? (r210Span ? kBt601R210 : kBt601R10) :
				(r210Span ? kBt709R210 : kBt709R10));
		for (int i = 0; i < 3; ++i)
		{
			cy[i] = m.y[i];
			ccb[i] = m.cb[i];
			ccr[i] = m.cr[i];
		}
	}

	const char* const P13_RGB_CHROMA_HEADER = R"GLSL(
uint p13_byte(int byte_offset, int y)
{
    uvec4 t = cu_bytes(byte_offset >> 2, y);
    int c = byte_offset & 3;
    return c == 0 ? t.x : (c == 1 ? t.y : (c == 2 ? t.z : t.w));
}
uint p13_word32(int px, int y)
{
    uvec4 b = cu_bytes(px, y);
    return big_endian != 0
        ? ((b.x << 24) | (b.y << 16) | (b.z << 8) | b.w)
        : ((b.w << 24) | (b.z << 16) | (b.y << 8) | b.x);
}
// SMPTE 268M Annex C.4 36-bit/px (9 x 32-bit words = 36 bytes per 8 pixels; R12B reverses each 32-bit word via ^ 3).
ivec3 p13_unpack_r12(int x, int y)
{
    int blk_base = (x >> 3) * 36;
    int m = x & 7;
    int base = 9 * (m >> 1);
    if ((m & 1) == 0) {
        uint b0 = p13_byte(blk_base + (big_endian != 0 ? ((base + 0) ^ 3) : (base + 0)), y);
        uint b1 = p13_byte(blk_base + (big_endian != 0 ? ((base + 1) ^ 3) : (base + 1)), y);
        uint b2 = p13_byte(blk_base + (big_endian != 0 ? ((base + 2) ^ 3) : (base + 2)), y);
        uint b3 = p13_byte(blk_base + (big_endian != 0 ? ((base + 3) ^ 3) : (base + 3)), y);
        uint b4 = p13_byte(blk_base + (big_endian != 0 ? ((base + 4) ^ 3) : (base + 4)), y);
        return ivec3(int(b0 | ((b1 & 15u) << 8)), int((b1 >> 4) | (b2 << 4)), int(b3 | ((b4 & 15u) << 8)));
    }
    uint b4 = p13_byte(blk_base + (big_endian != 0 ? ((base + 4) ^ 3) : (base + 4)), y);
    uint b5 = p13_byte(blk_base + (big_endian != 0 ? ((base + 5) ^ 3) : (base + 5)), y);
    uint b6 = p13_byte(blk_base + (big_endian != 0 ? ((base + 6) ^ 3) : (base + 6)), y);
    uint b7 = p13_byte(blk_base + (big_endian != 0 ? ((base + 7) ^ 3) : (base + 7)), y);
    uint b8 = p13_byte(blk_base + (big_endian != 0 ? ((base + 8) ^ 3) : (base + 8)), y);
    return ivec3(int((b4 >> 4) | (b5 << 4)), int(b6 | ((b7 & 15u) << 8)), int((b7 >> 4) | (b8 << 4)));
}
int p13_round_q20(int v)
{
    return v >= 0 ? ((v + 524288) >> 20) : -(((-v) + 524288) >> 20);
}
// 32-bit overflow-free RoundQ20(dot(c, o)) for 12-bit limited offsets o in [-256..3839].
int p13_dot_round_q20_12(ivec3 c, ivec3 o)
{
    ivec3 ob = o + 256;
    ivec3 q = (ob >> 2) - 64;
    ivec3 r = ob & 3;
    int acc_q = c.x * q.x + c.y * q.y + c.z * q.z;
    int acc_r = c.x * r.x + c.y * r.y + c.z * r.z;
    int q_hi = acc_q / 262144;
    int q_lo = acc_q - q_hi * 262144;
    int tot_hi = q_hi;
    int tot_lo = 4 * q_lo + acc_r;
    int step = tot_lo / 1048576;
    tot_hi += step;
    tot_lo -= step * 1048576;
    if (tot_hi > 0 && tot_lo < 0) { tot_hi -= 1; tot_lo += 1048576; }
    else if (tot_hi < 0 && tot_lo > 0) { tot_hi += 1; tot_lo -= 1048576; }
    return tot_hi + p13_round_q20(tot_lo);
}
// 32-bit overflow-free twins of AnalysisDomain::FullLumaToLimited / FullChromaToLimited (AnalysisLumaDomain.h:91-101):
//   876 / (1023 * 65536) == 219 / 16760832 (half = 8380416); 896 / (1023 * 65536) == 14 / 1047552 (half = 523776).
int p13_full_luma10(int y_sum)
{
    uint s = uint(max(0, y_sum));
    uint q = s / 16760832u;
    uint r = s - q * 16760832u;
    return clamp(64 + int(q * 219u + (r * 219u + 8380416u) / 16760832u), 0, 1023);
}
int p13_full_chroma10(int c_sum)
{
    int n = c_sum >= 0
        ? ((c_sum * 14 + 523776) / 1047552)
        : -(((-c_sum) * 14 + 523776) / 1047552);
    return clamp(512 + n, 0, 1023);
}
// 12-bit studio-limited full->limited mapping (black 256, white 3760 [span 3504], chroma 2048 +/- 1792 [span 3584]):
//   3504 / (4095 * 65536) == 219 / 16773120 (half = 8386560); 3584 / (4095 * 65536) == 14 / 1048320 (half = 524160).
int p13_full_luma12(int y_sum)
{
    uint s = min(uint(max(0, y_sum)), 268369920u);
    uint q = s / 16773120u;
    uint r = s - q * 16773120u;
    return clamp(256 + int(q * 219u + (r * 219u + 8386560u) / 16773120u), 0, 4095);
}
int p13_full_chroma12(int c_sum)
{
    int n = c_sum >= 0
        ? ((c_sum * 14 + 524160) / 1048320)
        : -(((-c_sum) * 14 + 524160) / 1048320);
    return clamp(2048 + n, 0, 4095);
}
)GLSL";

	// The raw frame is an rgba8 texture: one texel per four source bytes (a little-endian 32-bit word in x, y, z, w).
	const std::string& UnpackHeader()
	{
		static const std::string header =
			std::string(DvTunnelGlsl::kHeader) + CaptureUnpackGlsl::kHeader + P13_RGB_CHROMA_HEADER;
		return header;
	}

	// ---- Luma bodies (dst = storable R16 unorm, frame_width x frame_height) ----

	// P010 / P210 luma: word16 >> 6 (the ten-bit code), back to the high bits.
	const char* const PLANAR16_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uint w = cu_word(g.x >> 1, g.y);
    uint s16 = (g.x & 1) != 0 ? (w >> 16) : (w & 0xFFFFu);
    imageStore(dst, g, vec4(dv_u16((s16 >> 6) << 6), 0.0, 0.0, 1.0));
}
)GLSL";

	// NV12 8-bit luma: one byte per luma sample, << 8.
	const char* const PLANAR8_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uint y8 = p13_byte(g.x, g.y);
    imageStore(dst, g, vec4(dv_u16(y8 << 8), 0.0, 0.0, 1.0));
}
)GLSL";

	// P016 16-bit luma unpacked to 12-bit MSB lane ceiling ((s16 >> 4) << 4).
	const char* const PLANAR16_P016_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uint w = cu_word(g.x >> 1, g.y);
    uint s16 = (g.x & 1) != 0 ? (w >> 16) : (w & 0xFFFFu);
    imageStore(dst, g, vec4(dv_u16((s16 >> 4) << 4), 0.0, 0.0, 1.0));
}
)GLSL";

	// v210: pixel x is group x / 6, slot k = x % 6; its Y field is word (2k + 1) / 3 at bit 10, 0 or 20 (k % 3).
	const char* const V210_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    int group = g.x / 6;
    int k = g.x - group * 6;
    int wi = (k * 2 + 1) / 3;
    int ph = k % 3;
    uint sh = ph == 0 ? 10u : (ph == 1 ? 0u : 20u);
    uint code = (cu_word(group * 4 + wi, g.y) >> sh) & 1023u;
    imageStore(dst, g, vec4(dv_u16(code << 6), 0.0, 0.0, 1.0));
}
)GLSL";

	// UYVY / HDYC: U Y0 V Y1 per 4 bytes, 8-bit luma << 8.
	const char* const UYVY_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uvec4 b = cu_bytes(g.x >> 1, g.y);
    uint y8 = (g.x & 1) != 0 ? b.w : b.y;
    imageStore(dst, g, vec4(dv_u16(y8 << 8), 0.0, 0.0, 1.0));
}
)GLSL";

	// DV tunnel, limited: tap12 = I (12 bit), out = tap12 << 4 (the intensity is already in the high bits of 16).
	const char* const DV_LIMITED_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uint i16 = dv_intensity(dv_word(g.x, g.y), uint(shift)) & 0xFFF0u;
    imageStore(dst, g, vec4(dv_u16(i16), 0.0, 0.0, 1.0));
}
)GLSL";

	// DV tunnel, full range: the 12-bit code goes through the CPU-built table (entry = FullLumaToLimited12 << 4).
	const char* const DV_FULL_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uint code12 = dv_intensity(dv_word(g.x, g.y), uint(shift)) >> 4; // PRECISION-OK DV-12BIT: unpack 16-bit container into full 12-bit code12
    uint t16 = uint(round(texelFetch(range_tab, ivec2(int(code12), 0), 0).r * 65535.0));
    imageStore(dst, g, vec4(dv_u16(t16), 0.0, 0.0, 1.0));
}
)GLSL";

	// r210 luma: [00 R10 G10 B10] big-endian -> 10-bit studio-limited Y << 6.
	const char* const RGB10_R210_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uint w = p13_word32(g.x, g.y);
    ivec3 v = ivec3(int((w >> 20) & 1023u), int((w >> 10) & 1023u), int(w & 1023u));
    int y10;
    if (rgb_full != 0) {
        y10 = p13_full_luma10(cy.x * v.x + cy.y * v.y + cy.z * v.z);
    } else {
        ivec3 o = v - 64;
        y10 = clamp(64 + p13_round_q20(cy.x * o.x + cy.y * o.y + cy.z * o.z), 0, 1023);
    }
    imageStore(dst, g, vec4(dv_u16(uint(y10) << 6), 0.0, 0.0, 1.0));
}
)GLSL";

	// R10b / R10l luma: [R10 G10 B10 00] big / little endian -> 10-bit studio-limited Y << 6.
	const char* const RGB10_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uint w = p13_word32(g.x, g.y);
    ivec3 v = ivec3(int((w >> 22) & 1023u), int((w >> 12) & 1023u), int((w >> 2) & 1023u));
    int y10;
    if (rgb_full != 0) {
        y10 = p13_full_luma10(cy.x * v.x + cy.y * v.y + cy.z * v.z);
    } else {
        ivec3 o = v - 64;
        y10 = clamp(64 + p13_round_q20(cy.x * o.x + cy.y * o.y + cy.z * o.z), 0, 1023);
    }
    imageStore(dst, g, vec4(dv_u16(uint(y10) << 6), 0.0, 0.0, 1.0));
}
)GLSL";

	// R12B / R12L luma: SMPTE 268M C.4 12-bit RGB -> 12-bit studio-limited Y << 4.
	const char* const RGB12_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    ivec3 v = p13_unpack_r12(g.x, g.y);
    int y12;
    if (rgb_full != 0) {
        y12 = p13_full_luma12(cy.x * v.x + cy.y * v.y + cy.z * v.z);
    } else {
        ivec3 o = v - 256;
        y12 = clamp(256 + p13_dot_round_q20_12(cy, o), 0, 4095);
    }
    imageStore(dst, g, vec4(dv_u16(uint(y12) << 4), 0.0, 0.0, 1.0));
}
)GLSL";

	// ARGB_8BIT / BGRA_8BIT luma: Expand8To10 + MapFullRgb (or limited << 2 + Q20) -> 10-bit studio-limited Y << 6.
	const char* const RGB8_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uvec4 b = cu_bytes(g.x, g.y);
    uvec3 v8 = big_endian != 0 ? uvec3(b.y, b.z, b.w) : uvec3(b.z, b.y, b.x);
    int y10;
    if (rgb_full != 0) {
        ivec3 t = ivec3((v8 * 1023u + 127u) / 255u);
        y10 = p13_full_luma10(cy.x * t.x + cy.y * t.y + cy.z * t.z);
    } else {
        ivec3 o = ivec3(v8 << 2) - 64;
        y10 = clamp(64 + p13_round_q20(cy.x * o.x + cy.y * o.y + cy.z * o.z), 0, 1023);
    }
    imageStore(dst, g, vec4(dv_u16(uint(y10) << 6), 0.0, 0.0, 1.0));
}
)GLSL";

	// ---- Demand-gated Chroma bodies (dst = storable RG16 unorm, chroma_width x chroma_height) ----

	// P010 (4:2:0) / P210 (4:2:2) interleaved 16-bit LE UV rows starting at raw row `frame_height`.
	const char* const PLANAR16_CHROMA_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < chroma_width && g.y < chroma_height) {
    uint w = cu_word(g.x, frame_height + g.y);
    uint cb16 = ((w & 0xFFFFu) >> 6) << 6;
    uint cr16 = ((w >> 16) >> 6) << 6;
    imageStore(dst, g, vec4(dv_u16(cb16), dv_u16(cr16), 0.0, 1.0));
}
)GLSL";

	// NV12 (4:2:0) interleaved 8-bit UV rows starting at raw row `frame_height`.
	const char* const PLANAR8_CHROMA_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < chroma_width && g.y < chroma_height) {
    int row = frame_height + g.y;
    uint cb8 = p13_byte(2 * g.x, row);
    uint cr8 = p13_byte(2 * g.x + 1, row);
    imageStore(dst, g, vec4(dv_u16(cb8 << 8), dv_u16(cr8 << 8), 0.0, 1.0));
}
)GLSL";

	// P016 (4:2:0) interleaved 16-bit LE UV rows unpacked to 12-bit MSB lane ceiling ((s16 >> 4) << 4).
	const char* const PLANAR16_P016_CHROMA_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < chroma_width && g.y < chroma_height) {
    uint w = cu_word(g.x, frame_height + g.y);
    uint cb16 = ((w & 0xFFFFu) >> 4) << 4;
    uint cr16 = ((w >> 16) >> 4) << 4;
    imageStore(dst, g, vec4(dv_u16(cb16), dv_u16(cr16), 0.0, 1.0));
}
)GLSL";

	// v210 (4:2:2): three (Cb, Cr) 10-bit pairs per four 32-bit little-endian words.
	const char* const V210_CHROMA_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < chroma_width && g.y < chroma_height) {
    int group = g.x / 3;
    int p = g.x - group * 3;
    int base = group * 4;
    uint cb10;
    uint cr10;
    if (p == 0) {
        uint w0 = cu_word(base, g.y);
        cb10 = w0 & 1023u;
        cr10 = (w0 >> 20) & 1023u;
    } else if (p == 1) {
        cb10 = (cu_word(base + 1, g.y) >> 10) & 1023u;
        cr10 = cu_word(base + 2, g.y) & 1023u;
    } else {
        cb10 = (cu_word(base + 2, g.y) >> 20) & 1023u;
        cr10 = (cu_word(base + 3, g.y) >> 10) & 1023u;
    }
    imageStore(dst, g, vec4(dv_u16(cb10 << 6), dv_u16(cr10 << 6), 0.0, 1.0));
}
)GLSL";

	// UYVY / HDYC (4:2:2): [U Y0 V Y1] per rgba8 texel -> Cb = b.x << 8, Cr = b.z << 8.
	const char* const UYVY_CHROMA_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < chroma_width && g.y < chroma_height) {
    uvec4 b = cu_bytes(g.x, g.y);
    imageStore(dst, g, vec4(dv_u16(b.x << 8), dv_u16(b.z << 8), 0.0, 1.0));
}
)GLSL";

	// r210 4:4:4 synthesized studio-limited (Cb10 << 6, Cr10 << 6).
	const char* const RGB10_R210_CHROMA_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < chroma_width && g.y < chroma_height) {
    uint w = p13_word32(g.x, g.y);
    ivec3 v = ivec3(int((w >> 20) & 1023u), int((w >> 10) & 1023u), int(w & 1023u));
    int cb10;
    int cr10;
    if (rgb_full != 0) {
        cb10 = p13_full_chroma10(ccb.x * v.x + ccb.y * v.y + ccb.z * v.z);
        cr10 = p13_full_chroma10(ccr.x * v.x + ccr.y * v.y + ccr.z * v.z);
    } else {
        ivec3 o = v - 64;
        cb10 = clamp(512 + p13_round_q20(ccb.x * o.x + ccb.y * o.y + ccb.z * o.z), 0, 1023);
        cr10 = clamp(512 + p13_round_q20(ccr.x * o.x + ccr.y * o.y + ccr.z * o.z), 0, 1023);
    }
    imageStore(dst, g, vec4(dv_u16(uint(cb10) << 6), dv_u16(uint(cr10) << 6), 0.0, 1.0));
}
)GLSL";

	// R10b / R10l 4:4:4 synthesized studio-limited (Cb10 << 6, Cr10 << 6).
	const char* const RGB10_CHROMA_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < chroma_width && g.y < chroma_height) {
    uint w = p13_word32(g.x, g.y);
    ivec3 v = ivec3(int((w >> 22) & 1023u), int((w >> 12) & 1023u), int((w >> 2) & 1023u));
    int cb10;
    int cr10;
    if (rgb_full != 0) {
        cb10 = p13_full_chroma10(ccb.x * v.x + ccb.y * v.y + ccb.z * v.z);
        cr10 = p13_full_chroma10(ccr.x * v.x + ccr.y * v.y + ccr.z * v.z);
    } else {
        ivec3 o = v - 64;
        cb10 = clamp(512 + p13_round_q20(ccb.x * o.x + ccb.y * o.y + ccb.z * o.z), 0, 1023);
        cr10 = clamp(512 + p13_round_q20(ccr.x * o.x + ccr.y * o.y + ccr.z * o.z), 0, 1023);
    }
    imageStore(dst, g, vec4(dv_u16(uint(cb10) << 6), dv_u16(uint(cr10) << 6), 0.0, 1.0));
}
)GLSL";

	// R12B / R12L 4:4:4 synthesized 12-bit studio-limited (Cb12 << 4, Cr12 << 4).
	const char* const RGB12_CHROMA_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < chroma_width && g.y < chroma_height) {
    ivec3 v = p13_unpack_r12(g.x, g.y);
    int cb12;
    int cr12;
    if (rgb_full != 0) {
        cb12 = p13_full_chroma12(ccb.x * v.x + ccb.y * v.y + ccb.z * v.z);
        cr12 = p13_full_chroma12(ccr.x * v.x + ccr.y * v.y + ccr.z * v.z);
    } else {
        ivec3 o = v - 256;
        cb12 = clamp(2048 + p13_dot_round_q20_12(ccb, o), 0, 4095);
        cr12 = clamp(2048 + p13_dot_round_q20_12(ccr, o), 0, 4095);
    }
    imageStore(dst, g, vec4(dv_u16(uint(cb12) << 4), dv_u16(uint(cr12) << 4), 0.0, 1.0));
}
)GLSL";

	// ARGB_8BIT / BGRA_8BIT 4:4:4 synthesized 10-bit studio-limited (Cb10 << 6, Cr10 << 6).
	const char* const RGB8_CHROMA_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < chroma_width && g.y < chroma_height) {
    uvec4 b = cu_bytes(g.x, g.y);
    uvec3 v8 = big_endian != 0 ? uvec3(b.y, b.z, b.w) : uvec3(b.z, b.y, b.x);
    int cb10;
    int cr10;
    if (rgb_full != 0) {
        ivec3 t = ivec3((v8 * 1023u + 127u) / 255u);
        cb10 = p13_full_chroma10(ccb.x * t.x + ccb.y * t.y + ccb.z * t.z);
        cr10 = p13_full_chroma10(ccr.x * t.x + ccr.y * t.y + ccr.z * t.z);
    } else {
        ivec3 o = ivec3(v8 << 2) - 64;
        cb10 = clamp(512 + p13_round_q20(ccb.x * o.x + ccb.y * o.y + ccb.z * o.z), 0, 1023);
        cr10 = clamp(512 + p13_round_q20(ccr.x * o.x + ccr.y * o.y + ccr.z * o.z), 0, 1023);
    }
    imageStore(dst, g, vec4(dv_u16(uint(cb10) << 6), dv_u16(uint(cr10) << 6), 0.0, 1.0));
}
)GLSL";

	pl_tex CreateDvRangeTable(pl_gpu gpu)
	{
		const enum pl_fmt_caps caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE);
		pl_fmt r16 = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, caps);
		if (!r16)
			return nullptr;
		uint16_t table[DvTunnelTapLaw::kLevels];
		DvTunnelTapLaw::BuildRangeTable(table);
		for (int i = 0; i < DvTunnelTapLaw::kLevels; ++i)
			table[i] = static_cast<uint16_t>(table[i] << 4);   // the tap's 16-bit form
		pl_tex_params params = VpvGpu::MakeRawUploadParams(DvTunnelTapLaw::kLevels, 1, r16);
		params.initial_data = table;
		return pl_tex_create(gpu, &params);
	}

	// IN-A-05: one 4096-entry DV range table per pl_gpu, created on first use and reused by every unpack on that gpu
	// (the table is a pure function of the CPU law, so it never changes). A failed creation is not cached: the next
	// call retries. Threading: the render thread owns the pl_gpu, the mutex only guards the map (and the test counter).
	std::mutex g_rangeTableMutex;
	std::map<pl_gpu, pl_tex> g_rangeTables;
	std::atomic<uint64_t> g_rangeTableCreations{ 0 };

	pl_tex CachedDvRangeTable(pl_gpu gpu)
	{
		std::lock_guard<std::mutex> lock(g_rangeTableMutex);
		const auto it = g_rangeTables.find(gpu);
		if (it != g_rangeTables.end() && it->second)
			return it->second;
		pl_tex table = CreateDvRangeTable(gpu);
		if (!table)
			return nullptr;
		g_rangeTableCreations.fetch_add(1, std::memory_order_relaxed);
		g_rangeTables[gpu] = table;
		return table;
	}

	int EffectiveBigEndian(const SourceUnpack::Request& request)
	{
		if (request.packing == SourceUnpack::Packing::DvTunnel)
			return DolbyVisionTunnelUnpackReference::ContainerBigEndian(request.container) ? 1 : 0;
		if (request.packing == SourceUnpack::Packing::Rgb10R210)
			return 1;
		if (SourceUnpack::IsRgbPacking(request.packing))
			return request.containerBigEndian ? 1 : 0;
		return 0;
	}

	bool DispatchUnpackPass(pl_dispatch dispatch, const SourceUnpack::Request& request, pl_tex source, pl_tex dstOut,
		pl_tex rangeTable, bool chromaPlane, pl_timer timer, SourceUnpack::Cause& causeOut, std::string& errorOut)
	{
		const bool dvFull = !chromaPlane && request.packing == SourceUnpack::Packing::DvTunnel && request.fullRange;
		const char* body = chromaPlane ? PLANAR16_CHROMA_BODY : PLANAR16_BODY;
		switch (request.packing)
		{
		case SourceUnpack::Packing::Planar8:
			body = chromaPlane ? PLANAR8_CHROMA_BODY : PLANAR8_BODY;
			break;
		case SourceUnpack::Packing::Planar16P016:
			body = chromaPlane ? PLANAR16_P016_CHROMA_BODY : PLANAR16_P016_BODY;
			break;
		case SourceUnpack::Packing::V210:
			body = chromaPlane ? V210_CHROMA_BODY : V210_BODY;
			break;
		case SourceUnpack::Packing::Uyvy8:
			body = chromaPlane ? UYVY_CHROMA_BODY : UYVY_BODY;
			break;
		case SourceUnpack::Packing::DvTunnel:
			body = dvFull ? DV_FULL_BODY : DV_LIMITED_BODY;
			break;
		case SourceUnpack::Packing::Rgb10R210:
			body = chromaPlane ? RGB10_R210_CHROMA_BODY : RGB10_R210_BODY;
			break;
		case SourceUnpack::Packing::Rgb10:
			body = chromaPlane ? RGB10_CHROMA_BODY : RGB10_BODY;
			break;
		case SourceUnpack::Packing::Rgb12:
			body = chromaPlane ? RGB12_CHROMA_BODY : RGB12_BODY;
			break;
		case SourceUnpack::Packing::Rgb8:
			body = chromaPlane ? RGB8_CHROMA_BODY : RGB8_BODY;
			break;
		default:
			break;
		}
		const int shift = request.packing == SourceUnpack::Packing::DvTunnel ?
			static_cast<int>(DolbyVisionTunnelUnpackReference::ContainerShift(request.container, request.rgbBitAlignment == 1)) : 0;
		const int bigEndian = EffectiveBigEndian(request);
		const int rgbFull = (SourceUnpack::IsRgbPacking(request.packing) && request.fullRange) ? 1 : 0;
		const int chromaW = SourceUnpack::ChromaWidth(request);
		const int chromaH = SourceUnpack::ChromaHeight(request);
		int cy[3] = { 0, 0, 0 };
		int ccb[3] = { 0, 0, 0 };
		int ccr[3] = { 0, 0, 0 };
		if (SourceUnpack::IsRgbPacking(request.packing))
			SelectRgbMatrices(request, cy, ccb, ccr);

		pl_shader_desc descriptors[3] = { VpvGpu::Sampled("raw", source), VpvGpu::Storage("dst", dstOut), {} };
		int descriptorCount = 2;
		if (dvFull)
			descriptors[descriptorCount++] = VpvGpu::Sampled("range_tab", rangeTable);
		// Packed into 1 UBO / CBV slot (<= 14 D3D11 common-shader CBV slots).
		const pl_shader_var variables[10] = {
			{ pl_var_int("frame_width"), &request.width, false },
			{ pl_var_int("frame_height"), &request.height, false },
			{ pl_var_int("chroma_width"), &chromaW, false },
			{ pl_var_int("chroma_height"), &chromaH, false },
			{ pl_var_int("shift"), &shift, false },
			{ pl_var_int("big_endian"), &bigEndian, false },
			{ pl_var_int("rgb_full"), &rgbFull, false },
			{ pl_var_ivec3("cy"), cy, false },
			{ pl_var_ivec3("ccb"), ccb, false },
			{ pl_var_ivec3("ccr"), ccr, false } };
		const int dispatchW = chromaPlane ? chromaW : request.width;
		const int dispatchH = chromaPlane ? chromaH : request.height;
		const char* passDesc = chromaPlane
			? "VideoProcessor capture: P13 chroma plane unpack (GPU)"
			: "VideoProcessor capture: P13 luma plane unpack (GPU)";
		const VpvGpu::PassStatus st = VpvGpu::PassDetailed(dispatch,
			passDesc, UnpackHeader().c_str(), body,
			descriptors, descriptorCount, variables, 10, (dispatchW + 15) / 16, (dispatchH + 15) / 16,
			0, 16, 16, timer);
		if (st != VpvGpu::PassStatus::Ok)
		{
			const bool dispatchFailed = st == VpvGpu::PassStatus::DispatchFailed;
			causeOut = dispatchFailed ? SourceUnpack::Cause::DispatchFailed : SourceUnpack::Cause::ShaderRejected;
			errorOut = dispatchFailed ? "P13 unpack dispatch failed" : "P13 unpack shader rejected";
			return false;
		}
		return true;
	}
}

namespace SourceUnpack
{
	uint64_t RangeTableCreations()
	{
		return g_rangeTableCreations.load(std::memory_order_relaxed);
	}

	void ReleaseRangeTableCache(pl_gpu gpu)
	{
		pl_tex table = nullptr;
		{
			std::lock_guard<std::mutex> lock(g_rangeTableMutex);
			const auto it = g_rangeTables.find(gpu);
			if (it == g_rangeTables.end())
				return;
			table = it->second;
			g_rangeTables.erase(it);
		}
		if (gpu && table)
			pl_tex_destroy(gpu, &table);
	}

	void ResetRangeTableCacheForTest(pl_gpu gpu)
	{
		ReleaseRangeTableCache(gpu);
	}

	const char* CauseName(Cause cause)
	{
		switch (cause)
		{
		case Cause::None: return "none";
		case Cause::NoGpu: return "no gpu";
		case Cause::BadGeometry: return "geometry";
		case Cause::DvContainer: return "dv container";
		case Cause::DvAlignment: return "dv alignment";
		case Cause::FullRangeYuv: return "full-range yuv";
		case Cause::NoFormat: return "no format";
		case Cause::RawUploadFailed: return "raw upload";
		case Cause::UploadedSizeDiffers: return "uploaded size";
		case Cause::OutputCreateFailed: return "output plane";
		case Cause::RangeTableFailed: return "dv range table";
		case Cause::ShaderRejected: return "shader";
		case Cause::DispatchFailed: return "dispatch";
		case Cause::DvChromaUnsupported: return "dv tunnel chroma uses reshaped IPT";
		default: return "unknown";
		}
	}

	int ChromaWidth(const Request& request)
	{
		if (request.width <= 0)
			return 0;
		const int subX = ChromaSubsampleX(request.packing);
		return request.width / subX;
	}

	int ChromaHeight(const Request& request)
	{
		if (request.height <= 0 || request.chromaSubsampleY < 1)
			return 0;
		return request.height / request.chromaSubsampleY;
	}

	int RequiredRawRows(const Request& request, bool includeChromaPlane)
	{
		if (request.height <= 0)
			return 0;
		if (!includeChromaPlane || !IsTwoPlanePacking(request.packing))
			return request.height;
		return request.height + ChromaHeight(request);
	}

	size_t MinRowBytes(Packing packing, int width)
	{
		const size_t w = width > 0 ? static_cast<size_t>(width) : 0;
		switch (packing)
		{
		case Packing::V210: return ((w + 5u) / 6u) * 16u;
		case Packing::DvTunnel:
		case Packing::Rgb10R210:
		case Packing::Rgb10:
		case Packing::Rgb8: return w * 4u;
		case Packing::Rgb12: return (w / 2u) * 9u;
		case Packing::Uyvy8: return ((w + 1u) / 2u) * 4u;
		case Packing::Planar8: return w;
		default: return w * 2u;
		}
	}

	Cause Validate(const Request& request)
	{
		if (request.width <= 0 || request.height <= 0 || request.rowBytes % 4 != 0 ||
			request.rowBytes < MinRowBytes(request.packing, request.width))
			return Cause::BadGeometry;
		// The CPU reference (AnalysisLumaSource::IsValid / GpuRgbUnpack) refuses dimensions the packing cannot tile.
		if (request.chromaSubsampleY < 1 || request.width % ChromaSubsampleX(request.packing) != 0 ||
			request.height % request.chromaSubsampleY != 0)
			return Cause::BadGeometry;
		if (request.packing == Packing::Planar8 || request.packing == Packing::Planar16P016)
		{
			if (request.chromaSubsampleY != 2)
				return Cause::BadGeometry;
		}
		if (IsRgbPacking(request.packing))
		{
			if (request.chromaSubsampleY != 1 || (request.width & 1) != 0)
				return Cause::BadGeometry;
			if (request.packing == Packing::Rgb12 && (request.width % 8) != 0)
				return Cause::BadGeometry;
			return Cause::None;
		}
		if (request.packing == Packing::DvTunnel)
		{
			if (!DolbyVisionTunnelUnpackReference::SupportsContainer(request.container))
				return Cause::DvContainer;
			if (!DvTunnelTapLaw::SupportsAlignment(request.rgbBitAlignment))
				return Cause::DvAlignment;
			if ((request.width & 1) != 0)
				return Cause::BadGeometry;
		}
		else if (request.fullRange)
		{
			return Cause::FullRangeYuv;
		}
		return Cause::None;
	}

	Cause ValidateChroma(const Request& request)
	{
		const Cause base = Validate(request);
		if (base != Cause::None)
			return base;
		if (request.packing == Packing::DvTunnel)
			return Cause::DvChromaUnsupported;
		return Cause::None;
	}

	SourceUnpackGpu::SourceUnpackGpu(pl_log log, pl_gpu gpuIn)
		: gpu(gpuIn)
	{
		dispatch = gpu ? pl_dispatch_create(log, gpu) : nullptr;
		GpuAttribution::Watch(dispatch, "capture_unpack");
	}

	SourceUnpackGpu::~SourceUnpackGpu()
	{
		if (gpu)
		{
			pl_tex_destroy(gpu, &raw);
			// Per-pl_gpu range-table cache is shared across sibling SourceUnpackGpu instances and UnpackToTarget();
			// LvrHostTeardown calls ReleaseRangeTableCache(gpu) when the pl_gpu itself tears down.
			rangeTable = nullptr;
		}
		pl_dispatch_destroy(&dispatch);
	}

	bool SourceUnpackGpu::Fail(Cause c, const char* message)
	{
		cause = c;
		error = message;
		return false;
	}

	bool SourceUnpackGpu::EnsureRangeTable()
	{
		rangeTable = CachedDvRangeTable(gpu);
		return rangeTable != nullptr;
	}

	bool UnpackToTarget(pl_gpu gpu, pl_dispatch dispatch, const Request& request, const void* data, pl_tex uploaded,
		pl_tex dstOut, Cause* outCause, std::string* outError, pl_timer timer)
	{
		auto fail = [&](Cause c, const char* msg) {
			if (outCause) *outCause = c;
			if (outError) *outError = msg ? msg : "";
			return false;
		};
		if (outCause) *outCause = Cause::None;
		if (outError) outError->clear();
		if (!gpu || !dispatch || !dstOut)
			return fail(Cause::NoGpu, "no GPU");
		const Cause invalid = Validate(request);
		if (invalid != Cause::None)
			return fail(invalid, CauseName(invalid));
		if (!data && !uploaded)
			return fail(Cause::BadGeometry, "no raw bytes and no uploaded texture");
		if (dstOut->params.w != request.width || dstOut->params.h != request.height || !dstOut->params.storable ||
			!dstOut->params.format || dstOut->params.format->type != PL_FMT_UNORM ||
			dstOut->params.format->num_components != 1 || dstOut->params.format->component_depth[0] != 16)
			return fail(Cause::OutputCreateFailed, "target texture is not storable R16 of the requested size");
		const int texelsPerRow = static_cast<int>(request.rowBytes / 4);
		const int rawRows = RequiredRawRows(request, false);
		pl_tex tempRaw = nullptr;
		if (!uploaded)
		{
			pl_fmt rgba8 = VpvGpu::RawRgba8Format(gpu);
			if (!rgba8)
				return fail(Cause::NoFormat, "no rgba8 format");
			const pl_tex_params rawParams = VpvGpu::MakeRawUploadParams(texelsPerRow, rawRows, rgba8);
			tempRaw = pl_tex_create(gpu, &rawParams);
			if (!tempRaw)
				return fail(Cause::RawUploadFailed, "cannot create the raw texture");
			if (!VpvGpu::UploadPlane(gpu, tempRaw, data, request.rowBytes))
			{
				pl_tex_destroy(gpu, &tempRaw);
				return fail(Cause::RawUploadFailed, "raw upload failed");
			}
		}
		else if (uploaded->params.w != texelsPerRow || uploaded->params.h < rawRows)
			return fail(Cause::UploadedSizeDiffers, "the uploaded frame's size differs");
		const bool dvFull = request.packing == Packing::DvTunnel && request.fullRange;
		pl_tex rangeTable = nullptr;
		if (dvFull)
		{
			rangeTable = CachedDvRangeTable(gpu);
			if (!rangeTable)
			{
				if (tempRaw) pl_tex_destroy(gpu, &tempRaw);
				return fail(Cause::RangeTableFailed, "cannot create the DV range table");
			}
		}
		Cause c = Cause::None;
		std::string err;
		const bool ok = DispatchUnpackPass(dispatch, request, uploaded ? uploaded : tempRaw, dstOut, rangeTable, false, timer, c, err);
		if (tempRaw) pl_tex_destroy(gpu, &tempRaw);
		if (!ok)
			return fail(c, err.c_str());
		return true;
	}

	bool UnpackChromaToTarget(pl_gpu gpu, pl_dispatch dispatch, const Request& request, const void* data, pl_tex uploaded,
		pl_tex dstChromaOut, Cause* outCause, std::string* outError, pl_timer timer)
	{
		auto fail = [&](Cause c, const char* msg) {
			if (outCause) *outCause = c;
			if (outError) *outError = msg ? msg : "";
			return false;
		};
		if (outCause) *outCause = Cause::None;
		if (outError) outError->clear();
		if (!gpu || !dispatch || !dstChromaOut)
			return fail(Cause::NoGpu, "no GPU");
		const Cause invalid = ValidateChroma(request);
		if (invalid != Cause::None)
			return fail(invalid, CauseName(invalid));
		if (!data && !uploaded)
			return fail(Cause::BadGeometry, "no raw bytes and no uploaded texture");
		const int chromaW = ChromaWidth(request);
		const int chromaH = ChromaHeight(request);
		if (dstChromaOut->params.w != chromaW || dstChromaOut->params.h != chromaH || !dstChromaOut->params.storable ||
			!dstChromaOut->params.format || dstChromaOut->params.format->type != PL_FMT_UNORM ||
			dstChromaOut->params.format->num_components != 2 ||
			dstChromaOut->params.format->component_depth[0] != 16 || dstChromaOut->params.format->component_depth[1] != 16)
			return fail(Cause::OutputCreateFailed, "target texture is not storable RG16 of the requested chroma size");
		const int texelsPerRow = static_cast<int>(request.rowBytes / 4);
		const int rawRows = RequiredRawRows(request, true);
		pl_tex tempRaw = nullptr;
		if (!uploaded)
		{
			pl_fmt rgba8 = VpvGpu::RawRgba8Format(gpu);
			if (!rgba8)
				return fail(Cause::NoFormat, "no rgba8 format");
			const pl_tex_params rawParams = VpvGpu::MakeRawUploadParams(texelsPerRow, rawRows, rgba8);
			tempRaw = pl_tex_create(gpu, &rawParams);
			if (!tempRaw)
				return fail(Cause::RawUploadFailed, "cannot create the raw texture");
			if (!VpvGpu::UploadPlane(gpu, tempRaw, data, request.rowBytes))
			{
				pl_tex_destroy(gpu, &tempRaw);
				return fail(Cause::RawUploadFailed, "raw upload failed");
			}
		}
		else if (uploaded->params.w != texelsPerRow || uploaded->params.h < rawRows)
			return fail(Cause::UploadedSizeDiffers, "the uploaded frame's size differs");
		Cause c = Cause::None;
		std::string err;
		const bool ok = DispatchUnpackPass(dispatch, request, uploaded ? uploaded : tempRaw, dstChromaOut, nullptr, true, timer, c, err);
		if (tempRaw) pl_tex_destroy(gpu, &tempRaw);
		if (!ok)
			return fail(c, err.c_str());
		return true;
	}

	bool SourceUnpackGpu::Unpack(const Request& request, const void* data, pl_tex uploaded, pl_tex* out)
	{
		cause = Cause::None;
		error.clear();
		if (!gpu || !dispatch || !out)
			return Fail(Cause::NoGpu, "no GPU");
		const Cause invalid = Validate(request);
		if (invalid != Cause::None)
			return Fail(invalid, CauseName(invalid));
		if (!data && !uploaded)
			return Fail(Cause::BadGeometry, "no raw bytes and no uploaded texture");
		pl_fmt rgba8 = VpvGpu::RawRgba8Format(gpu);
		pl_fmt r16 = VpvGpu::Unorm16Linear(gpu, 1);
		if (!rgba8 || !r16)
			return Fail(Cause::NoFormat, "no rgba8 / storable r16 format");
		const int texelsPerRow = static_cast<int>(request.rowBytes / 4);
		const int rawRows = RequiredRawRows(request, false);
		if (!uploaded)
		{
			const pl_tex_params rawParams = VpvGpu::MakeRawUploadParams(texelsPerRow, rawRows, rgba8);
			if (!pl_tex_recreate(gpu, &raw, &rawParams))
				return Fail(Cause::RawUploadFailed, "cannot create the raw texture");
			if (!VpvGpu::UploadPlane(gpu, raw, data, request.rowBytes))
				return Fail(Cause::RawUploadFailed, "raw upload failed");
		}
		else if (uploaded->params.w != texelsPerRow || uploaded->params.h < rawRows)
			return Fail(Cause::UploadedSizeDiffers, "the uploaded frame's size differs");
		const pl_tex source = uploaded ? uploaded : raw;
		const bool dvFull = request.packing == Packing::DvTunnel && request.fullRange;
		if (dvFull && !EnsureRangeTable())
			return Fail(Cause::RangeTableFailed, "cannot create the DV range table");
		const pl_tex_params outParams = VpvGpu::MakeStorablePlaneParams(request.width, request.height, r16, hostReadable);
		if (!pl_tex_recreate(gpu, out, &outParams))
			return Fail(Cause::OutputCreateFailed, "cannot create the P13 plane");

		return DispatchUnpackPass(dispatch, request, source, *out, rangeTable, false, timer, cause, error);
	}
}
