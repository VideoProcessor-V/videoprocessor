// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/input/capture/GpuRgbUnpack.h>
#include <VP-V/core/GpuAttributionPl.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <DebugLog.h>

#include <libplacebo/shaders/custom.h>

#include <VP-V/modules/input/source_analysis/AnalysisAxis10.h>

namespace
{
	// The raw frame is uploaded as rgba8: one texel per 4 source bytes, unorm8
	// exact for 0..255, so the bytes come back exactly.
	const char* const RGB_UNPACK_HEADER = R"GLSL(
uint ru_byte(int o, int y)
{
    vec4 t = texelFetch(raw, ivec2(o >> 2, y), 0);
    int c = o & 3;
    float v = c == 0 ? t.x : c == 1 ? t.y : c == 2 ? t.z : t.w;
    return uint(round(v * 255.0));
}
float ru_u16(uint v) { return float(v) / 65535.0; }
// CDeckLinkRGBToP010's RoundQ20 (symmetric round half away from zero).
int ru_round_q20(int v) { return v >= 0 ? (v + 524288) >> 20 : -(((-v) + 524288) >> 20); }
int ru_clamp10(int v) { return clamp(v, 0, 1023); }
)GLSL";

	// R12B / R12L: one invocation per block of 8 pixels (4 pairs, 36 bytes =
	// 9 texels, read once; rows are whole blocks since widths are multiples of
	// 8). R12L's stream is the bytes in order; R12B reverses every 32-bit word,
	// so stream byte k of a block is its byte k ^ 3 (as CDeckLinkRGBToP010's
	// ReadPixelPair). Then each pair's nine bytes as SMPTE 268M C4.
	const char* const R12_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < pairs / 4 && g.y < frame_height) {
    uint blk[36];
    for (int t = 0; t < 9; t++) {
        uvec4 c = uvec4(round(texelFetch(raw, ivec2(g.x * 9 + t, g.y), 0) * 255.0));
        blk[4 * t] = c.x;
        blk[4 * t + 1] = c.y;
        blk[4 * t + 2] = c.z;
        blk[4 * t + 3] = c.w;
    }
    for (int j = 0; j < 4; j++) {
        uint b[9];
        if (big_endian != 0) {
            for (int k = 0; k < 9; k++)
                b[k] = blk[(9 * j + k) ^ 3];
        } else {
            for (int k = 0; k < 9; k++)
                b[k] = blk[9 * j + k];
        }
        uvec3 p0 = uvec3(b[0] | ((b[1] & 15u) << 8), (b[1] >> 4) | (b[2] << 4), b[3] | ((b[4] & 15u) << 8));
        uvec3 p1 = uvec3((b[4] >> 4) | (b[5] << 4), b[6] | ((b[7] & 15u) << 8), (b[7] >> 4) | (b[8] << 4));
        for (int k = 0; k < 2; k++) {
            uvec3 p = k == 0 ? p0 : p1;
            ivec2 at = ivec2(8 * g.x + 2 * j + k, g.y);
    #ifndef LUMA_ONLY
            imageStore(dst_rgb, at, vec4(ru_u16(p.x << 4), ru_u16(p.y << 4), ru_u16(p.z << 4), 1.0));
#endif
            // The matcher's luma: full-range Q16 by default, or Q20 limited when source_range=limited is active.
            if (luma_full == 0) {
                ivec3 o = ivec3(p >> 2) - 64;
                int y10 = ru_clamp10(64 + ru_round_q20(cy.x * o.x + cy.y * o.y + cy.z * o.z));
                imageStore(dst_luma, at, vec4(ru_u16(uint(y10) << 6), 0.0, 0.0, 1.0));
            } else if (luma_wide != 0) {
                // S-2a (default off): the 12-bit luma carried as Q6 fractions on the 10-bit axis (AnalysisAxis10.h,
                // au_axis_q6_scale); the default branch below stays the CPU formatter's law, bit for bit.
                int y12 = clamp((cy.x * int(p.x) + cy.y * int(p.y) + cy.z * int(p.z) + 32768) >> 16, 0, 4095);
                imageStore(dst_luma, at, vec4(ru_u16(uint(au_axis_q6_scale(y12, 4095))), 0.0, 0.0, 1.0));
            } else {
                ivec3 t = ivec3((p * 1023u + 2047u) / 4095u);
                int y10 = ru_clamp10((cy.x * t.x + cy.y * t.y + cy.z * t.z + 32768) >> 16);
                imageStore(dst_luma, at, vec4(ru_u16(uint(y10) << 6), 0.0, 0.0, 1.0));
            }
        }
    }
}
)GLSL";

	// R10b / R10l: one invocation per pixel ([R10 G10 B10 00]; big_endian 1 =
	// R10b), levels 64-940 as libplacebo's limited 10-bit: the value << 6.
	const char* const R10_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uint b0 = ru_byte(4 * g.x, g.y), b1 = ru_byte(4 * g.x + 1, g.y), b2 = ru_byte(4 * g.x + 2, g.y), b3 = ru_byte(4 * g.x + 3, g.y);
    uint w = big_endian != 0 ? (b0 << 24) | (b1 << 16) | (b2 << 8) | b3 : (b3 << 24) | (b2 << 16) | (b1 << 8) | b0;
    ivec3 v = ivec3(int((w >> 22) & 1023u), int((w >> 12) & 1023u), int((w >> 2) & 1023u));
#ifndef LUMA_ONLY
    imageStore(dst_rgb, g, vec4(ru_u16(uint(v.x) << 6), ru_u16(uint(v.y) << 6), ru_u16(uint(v.z) << 6), 1.0));
#endif
    int y10;
    if (luma_full != 0) {
        y10 = ru_clamp10((cy.x * v.x + cy.y * v.y + cy.z * v.z + 32768) >> 16);
    } else {
        ivec3 o = v - 64;
        y10 = ru_clamp10(64 + ru_round_q20(cy.x * o.x + cy.y * o.y + cy.z * o.z));
    }
    imageStore(dst_luma, g, vec4(ru_u16(uint(y10) << 6), 0.0, 0.0, 1.0));
}
)GLSL";

	// ARGB / BGRA (big_endian 1 = ARGB's [A R G B] bytes, 0 = BGRA's
	// [B G R A]): the 8-bit value << 8; the luma as CARGBtoP010's (8 to 10
	// bits, both endpoints exact, then the Q16 full-range Y).
	const char* const RGB8_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uint b0 = ru_byte(4 * g.x, g.y), b1 = ru_byte(4 * g.x + 1, g.y), b2 = ru_byte(4 * g.x + 2, g.y), b3 = ru_byte(4 * g.x + 3, g.y);
    uvec3 v = big_endian != 0 ? uvec3(b1, b2, b3) : uvec3(b2, b1, b0);
#ifndef LUMA_ONLY
    imageStore(dst_rgb, g, vec4(ru_u16(v.x << 8), ru_u16(v.y << 8), ru_u16(v.z << 8), 1.0));
#endif
    int y10;
    if (luma_full != 0) {
        ivec3 t = ivec3((v * 1023u + 127u) / 255u);
        y10 = ru_clamp10((cy.x * t.x + cy.y * t.y + cy.z * t.z + 32768) >> 16);
    } else {
        ivec3 o = ivec3(v << 2) - 64;
        y10 = ru_clamp10(64 + ru_round_q20(cy.x * o.x + cy.y * o.y + cy.z * o.z));
    }
    imageStore(dst_luma, g, vec4(ru_u16(uint(y10) << 6), 0.0, 0.0, 1.0));
}
)GLSL";

	// R210: one invocation per pixel ([00 R10 G10 B10], big-endian word).
	const char* const R210_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uint w = (ru_byte(4 * g.x, g.y) << 24) | (ru_byte(4 * g.x + 1, g.y) << 16) |
        (ru_byte(4 * g.x + 2, g.y) << 8) | ru_byte(4 * g.x + 3, g.y);
    ivec3 v = ivec3(int((w >> 20) & 1023u), int((w >> 10) & 1023u), int(w & 1023u));
    // 64-960 to 16-bit limited 4096-60160: 4096 + (v - 64) x 438/7, rounded
    // (never a tie: n/7 has no half), below-black and above-white kept.
    ivec3 n = 4096 * 7 + (v - 64) * 438;
    uvec3 q = uvec3((n + 3) / 7);
    // source_range full: the raw codes at full range, 10 bits in the high bits (v << 6), nothing clamped.
    if (r210_full != 0)
        q = uvec3(v) << 6;
#ifndef LUMA_ONLY
    imageStore(dst_rgb, g, vec4(ru_u16(q.x), ru_u16(q.y), ru_u16(q.z), 1.0));
#endif
    // The matcher's luma: Q16 full-range when luma_full != 0, else the CPU formatter's Q20 limited matrix.
    int y10;
    if (luma_full != 0) {
        y10 = ru_clamp10((cy.x * v.x + cy.y * v.y + cy.z * v.z + 32768) >> 16);
    } else {
        ivec3 o = v - 64;
        y10 = ru_clamp10(64 + ru_round_q20(cy.x * o.x + cy.y * o.y + cy.z * o.z));
    }
    imageStore(dst_luma, g, vec4(ru_u16(uint(y10) << 6), 0.0, 0.0, 1.0));
}
)GLSL";
}

GpuRgbUnpack::GpuRgbUnpack(pl_log log, pl_gpu gpuIn)
	: gpu(gpuIn)
{
	dispatch = gpu ? pl_dispatch_create(log, gpu) : nullptr;
	GpuAttribution::Watch(dispatch, "capture_rgb_unpack");
	// Tests: VP_TEST_RGB_UNPACK_FAIL=1, read once per unpack object, not per frame.
	char v[4] = {};
	forceFail = GetEnvironmentVariableA("VP_TEST_RGB_UNPACK_FAIL", v, sizeof(v)) > 0 && v[0] == '1';
}

GpuRgbUnpack::~GpuRgbUnpack()
{
	if (gpu)
		pl_tex_destroy(gpu, &raw);
	pl_dispatch_destroy(&dispatch);
}

bool GpuRgbUnpack::Supports(VideoFrameEncoding encoding)
{
	return encoding == VideoFrameEncoding::R12B || encoding == VideoFrameEncoding::R12L ||
		encoding == VideoFrameEncoding::R210 || encoding == VideoFrameEncoding::R10b ||
		encoding == VideoFrameEncoding::R10l || Is8Bit(encoding);
}

bool GpuRgbUnpack::Unpack(VideoFrameEncoding encoding, bool bt2020, const void* data, size_t rowBytes, int width, int height,
	pl_tex& rgb, pl_tex& luma, bool lumaOnly, pl_tex uploaded, GpuRgbUnpack::RangeOverride range, bool bt601)
{
	error.clear();
	if (forceFail)
	{
		error = "forced by VP_TEST_RGB_UNPACK_FAIL";
		return false;
	}
	if (!gpu || !dispatch) { error = "no GPU"; return false; }
	if (!Supports(encoding)) { error = "unsupported encoding"; return false; }
	const bool r12 = encoding == VideoFrameEncoding::R12B || encoding == VideoFrameEncoding::R12L;
	const bool r10 = encoding == VideoFrameEncoding::R10b || encoding == VideoFrameEncoding::R10l;
	const bool rgb8 = Is8Bit(encoding);
	if ((!data && !uploaded) || width <= 0 || height <= 0 || (r12 && width % 8 != 0) || rowBytes % 4 != 0)
	{
		error = "bad frame geometry";
		return false;
	}
	const size_t needed = r12 ? static_cast<size_t>(width / 2) * 9 : static_cast<size_t>(width) * 4;
	if (rowBytes < needed) { error = "row shorter than the frame"; return false; }
	pl_fmt rgba8 = VpvGpu::RawRgba8Format(gpu);
	pl_fmt rgba16 = VpvGpu::Unorm16Linear(gpu, 4);
	pl_fmt r16 = VpvGpu::Unorm16Linear(gpu, 1);
	if (!rgba8 || !rgba16 || !r16) { error = "no rgba8 / storable rgba16 / r16 format"; return false; }
	if (!uploaded)
	{
		const pl_tex_params rawParams = VpvGpu::MakeRawUploadParams(static_cast<int>(rowBytes / 4), height, rgba8);
		if (!pl_tex_recreate(gpu, &raw, &rawParams)) { error = "cannot create the raw texture"; return false; }
		if (!VpvGpu::UploadPlane(gpu, raw, data, rowBytes)) { error = "raw upload failed"; return false; }
	}
	else if (uploaded->params.w != static_cast<int>(rowBytes / 4) || uploaded->params.h != height)
	{
		error = "the uploaded frame's size differs";
		return false;
	}
	const pl_tex source = uploaded ? uploaded : raw;
	auto plane = [this](pl_tex* tex, pl_fmt fmt, int w, int h) -> bool
	{
		const pl_tex_params params = VpvGpu::MakeStorablePlaneParams(w, h, fmt, hostReadable);
		return pl_tex_recreate(gpu, tex, &params);
	};
	if ((!lumaOnly && !plane(&rgb, rgba16, width, height)) || !plane(&luma, r16, width, height))
	{
		error = "cannot create the output planes";
		return false;
	}
	// M4-03: when rangeAwareLuma is enabled, honour resolved Repr(encoding, range).full for matcher luma;
	// otherwise use the encoding's nominal range (r12 || rgb8) for INA2 test parity.
	const bool lumaIsFull = rangeAwareLuma ? Repr(encoding, range).full : (r12 || rgb8);
	int cy[3];
	if (lumaIsFull)
	{
		const int bt709[3] = { 13933, 46871, 4732 }, rec2020[3] = { 17218, 44444, 3886 }, rec601[3] = { 19595, 38470, 7471 };
		for (int k = 0; k < 3; ++k) cy[k] = bt2020 ? rec2020[k] : (bt601 ? rec601[k] : bt709[k]);
	}
	else if (r10 || r12 || rgb8)
	{
		// BT709_R10 / BT2020_R10 / BT601_R10 (64-940 limited 10-bit input; R12 >> 2 and RGB8 << 2 map onto 64-940).
		const int bt709[3] = { 222927, 749942, 75707 }, rec2020[3] = { 275461, 710935, 62181 }, rec601[3] = { 313524, 615514, 119538 };
		for (int k = 0; k < 3; ++k) cy[k] = bt2020 ? rec2020[k] : (bt601 ? rec601[k] : bt709[k]);
	}
	else
	{
		const int bt709[3] = { 217951, 733202, 74017 }, rec2020[3] = { 269312, 695065, 60793 }, rec601[3] = { 306526, 601775, 116869 };
		for (int k = 0; k < 3; ++k) cy[k] = bt2020 ? rec2020[k] : (bt601 ? rec601[k] : bt709[k]);
	}
	const int pairs = width / 2;
	const int bigEndian = encoding == VideoFrameEncoding::R12B || encoding == VideoFrameEncoding::R10b ||
		encoding == VideoFrameEncoding::ARGB_8BIT ? 1 : 0;
	const pl_shader_desc descriptors[3] = {
		VpvGpu::Sampled("raw", source),
		VpvGpu::Storage("dst_luma", luma),
		VpvGpu::Storage("dst_rgb", rgb) };
	const int lumaWide = wideLuma ? 1 : 0;
	const int lumaFull = lumaIsFull ? 1 : 0;
	const int r210Full = encoding == VideoFrameEncoding::R210 && range == GpuRgbUnpack::RangeOverride::Full ? 1 : 0;
	pl_shader_var variables[8] = {
		{ pl_var_int("pairs"), &pairs, false },
		{ pl_var_int("frame_width"), &width, false },
		{ pl_var_int("frame_height"), &height, false },
		{ pl_var_int("big_endian"), &bigEndian, false },
		{ pl_var_ivec3("cy"), cy, false },
		{ pl_var_int("luma_wide"), &lumaWide, false },
		{ pl_var_int("r210_full"), &r210Full, false },
		{ pl_var_int("luma_full"), &lumaFull, false } };
	const char* desc = r12 ? "VideoProcessor capture: R12 to RGB (GPU)" : r10 ? "VideoProcessor capture: R10 to RGB (GPU)" :
		rgb8 ? "VideoProcessor capture: 8-bit RGB (GPU)" : "VideoProcessor capture: r210 to RGB (GPU)";
	static const std::string fullHeader = std::string(RGB_UNPACK_HEADER) + Vpv::AnalysisDomain::AxisGlsl();
	static const std::string lumaOnlyHeader = std::string("#define LUMA_ONLY 1\n") + fullHeader;
	const int columns = r12 ? pairs / 4 : width;
	const VpvGpu::PassStatus st = VpvGpu::PassDetailed(dispatch, desc,
		lumaOnly ? lumaOnlyHeader.c_str() : fullHeader.c_str(),
		r12 ? R12_BODY : r10 ? R10_BODY : rgb8 ? RGB8_BODY : R210_BODY,
		descriptors, lumaOnly ? 2 : 3, variables, 8, (columns + 15) / 16, (height + 15) / 16, 0, 16, 16, timer);
	if (st != VpvGpu::PassStatus::Ok)
	{
		error = st == VpvGpu::PassStatus::DispatchFailed ? "RGB unpack dispatch failed" : "RGB unpack shader rejected";
		return false;
	}
	return true;
}

bool GpuRgbUnpack::FinishSession(bool unpacked, VideoFrameEncoding encoding, int width, int height,
	bool& logged, std::atomic<bool>& failed, const std::function<void(const char*, const std::string&)>& engageFallback) const
{
	if (unpacked)
	{
		if (!logged)
		{
			const char* const name = encoding == VideoFrameEncoding::R210 ? "r210"
				: encoding == VideoFrameEncoding::R12B ? "R12B"
				: encoding == VideoFrameEncoding::R12L ? "R12L"
				: encoding == VideoFrameEncoding::R10b ? "R10b"
				: encoding == VideoFrameEncoding::R10l ? "R10l"
				: encoding == VideoFrameEncoding::ARGB_8BIT ? "ARGB" : "BGRA";
			DebugLog::Log("Native RGB ingest: %s unpacked on the GPU to RGB 4:4:4 (%dx%d, no CPU conversion)", name, width, height);
			logged = true;
		}
		return true;
	}
	if (!failed.exchange(true))
	{
		DebugLog::Log("Native RGB ingest: the GPU unpack failed (%s); the CPU conversion for the rest of the session", error.c_str()); // VPV-FALLBACK native-rgb-gpu-unpack-session: engageFallback("native RGB GPU unpack", ...) invoked on next line
		engageFallback("native RGB GPU unpack", "CPU conversion to 10-bit 4:2:0 for the session: " + error);
	}
	return false;
}
