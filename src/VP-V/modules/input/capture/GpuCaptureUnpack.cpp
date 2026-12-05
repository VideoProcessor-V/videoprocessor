// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/input/capture/GpuCaptureUnpack.h>
#include <VP-V/modules/input/capture/CaptureUnpackGlsl.h>
#include <VP-V/core/GpuAttributionPl.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <DebugLog.h>

#include <libplacebo/shaders/custom.h>

#include <atomic>
#include <cstdlib>

namespace
{
	std::atomic<uint64_t> envReads{ 0 };
	// The raw-frame helpers (cu_bytes / cu_word / cu_u16) are the shared CaptureUnpackGlsl::kHeader.

	// One invocation per pixel pair: its two luma samples and its CbCr.
	// V210: 6 pixels per 4 words. Pair k (0..2) of a pack takes
	//   k 0: Cb w0[0], Y w0[1], Cr w0[2], Y w1[0]
	//   k 1: Cb w1[1], Y w1[2], Cr w2[0], Y w2[1]
	//   k 2: Cb w2[2], Y w3[0], Cr w3[1], Y w3[2]
	// (10-bit fields at bits 0, 10, 20), each << 6.
	const char* const V210_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < pairs && g.y < frame_height) {
    int p = g.x;
    int pack = p / 3;
    int k = p - pack * 3;
    int w = pack * 4;
    uint cb, y0, cr, y1;
    if (k == 0) {
        uint a = cu_word(w, g.y), b = cu_word(w + 1, g.y);
        cb = a & 1023u; y0 = (a >> 10) & 1023u; cr = (a >> 20) & 1023u; y1 = b & 1023u;
    } else if (k == 1) {
        uint b = cu_word(w + 1, g.y), c = cu_word(w + 2, g.y);
        cb = (b >> 10) & 1023u; y0 = (b >> 20) & 1023u; cr = c & 1023u; y1 = (c >> 10) & 1023u;
    } else {
        uint c = cu_word(w + 2, g.y), d = cu_word(w + 3, g.y);
        cb = (c >> 20) & 1023u; y0 = d & 1023u; cr = (d >> 10) & 1023u; y1 = (d >> 20) & 1023u;
    }
    imageStore(dst_y, ivec2(2 * p, g.y), vec4(cu_u16(y0 << 6), 0.0, 0.0, 1.0));
    if (2 * p + 1 < frame_width)
        imageStore(dst_y, ivec2(2 * p + 1, g.y), vec4(cu_u16(y1 << 6), 0.0, 0.0, 1.0));
    imageStore(dst_uv, ivec2(p, g.y), vec4(cu_u16(cb << 6), cu_u16(cr << 6), 0.0, 1.0));
}
)GLSL";

	// UYVY / HDYC: U, Y0, V, Y1 per pair, each << 8.
	const char* const UYVY_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < pairs && g.y < frame_height) {
    uvec4 b = cu_bytes(g.x, g.y);
    imageStore(dst_y, ivec2(2 * g.x, g.y), vec4(cu_u16(b.y << 8), 0.0, 0.0, 1.0));
    if (2 * g.x + 1 < frame_width)
        imageStore(dst_y, ivec2(2 * g.x + 1, g.y), vec4(cu_u16(b.w << 8), 0.0, 0.0, 1.0));
    imageStore(dst_uv, ivec2(g.x, g.y), vec4(cu_u16(b.x << 8), cu_u16(b.z << 8), 0.0, 1.0));
}
)GLSL";
}

GpuCaptureUnpack::GpuCaptureUnpack(pl_log log, pl_gpu gpuIn)
	: gpu(gpuIn)
{
	dispatch = gpu ? pl_dispatch_create(log, gpu) : nullptr;
	GpuAttribution::Watch(dispatch, "capture_unpack");
	// Tests: VP_TEST_CAPTURE_UNPACK_FAIL=1 forces the fallback (renderer harness). Read once per object, not per frame
	// (as GpuDolbyVisionTunnelUnpack does), so an env change after construction has no effect.
	envReads.fetch_add(1, std::memory_order_relaxed);
	char* v = nullptr;
	size_t n = 0;
	forceFail = _dupenv_s(&v, &n, "VP_TEST_CAPTURE_UNPACK_FAIL") == 0 && v && v[0] == '1';
	std::free(v);
}

uint64_t GpuCaptureUnpack::ForceFailEnvReads()
{
	return envReads.load(std::memory_order_relaxed);
}

GpuCaptureUnpack::~GpuCaptureUnpack()
{
	if (gpu)
		pl_tex_destroy(gpu, &raw);
	pl_dispatch_destroy(&dispatch);
}

bool GpuCaptureUnpack::Supports(VideoFrameEncoding encoding)
{
	return encoding == VideoFrameEncoding::V210 || encoding == VideoFrameEncoding::UYVY ||
		encoding == VideoFrameEncoding::HDYC;
}

VideoFrameFormatterOutputContract GpuCaptureUnpack::Contract(VideoFrameEncoding encoding)
{
	// As CV210toP210 ({limited, 10, 6}) and CUYVYtoP210 ({limited, 8, 8}).
	VideoFrameFormatterOutputContract contract;
	contract.sampleRange = VideoFrameSampleRange::LIMITED;
	contract.colorDepth = encoding == VideoFrameEncoding::V210 ? 10 : 8;
	contract.bitShift = encoding == VideoFrameEncoding::V210 ? 6 : 8;
	return contract;
}

bool GpuCaptureUnpack::Unpack(VideoFrameEncoding encoding, const void* data, size_t rowBytes, int width, int height,
	pl_tex (&planes)[2], pl_tex uploaded)
{
	error.clear();
	// IN-A-06: forceFail was read once, in the constructor.
	if (forceFail) { error = "forced by VP_TEST_CAPTURE_UNPACK_FAIL"; return false; }
	if (!gpu || !dispatch) { error = "no GPU"; return false; }
	if (!Supports(encoding)) { error = "unsupported encoding"; return false; }
	if ((!data && !uploaded) || width <= 0 || height <= 0 || (width & 1) || rowBytes % 4 != 0)
	{
		error = "bad frame geometry";
		return false;
	}
	const size_t needed = encoding == VideoFrameEncoding::V210 ?
		static_cast<size_t>((width + 5) / 6) * 16 : static_cast<size_t>(width) * 2;
	if (rowBytes < needed) { error = "row shorter than the frame"; return false; }
	// The raw bytes, as they are.
	pl_fmt rgba8 = VpvGpu::RawRgba8Format(gpu);
	pl_fmt r16 = VpvGpu::Unorm16Linear(gpu, 1);
	pl_fmt rg16 = VpvGpu::Unorm16Linear(gpu, 2);
	if (!rgba8 || !r16 || !rg16) { error = "no rgba8 / storable r16 / rg16 format"; return false; }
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
	auto plane = [this](pl_tex* tex, int w, int h, pl_fmt fmt) -> bool
	{
		const pl_tex_params params = VpvGpu::MakeStorablePlaneParams(w, h, fmt, hostReadable);
		return pl_tex_recreate(gpu, tex, &params);
	};
	const int pairs = width / 2;
	if (!plane(&planes[0], width, height, r16) || !plane(&planes[1], pairs, height, rg16))
	{
		error = "cannot create the planes";
		return false;
	}
	const pl_shader_desc descriptors[3] = {
		VpvGpu::Sampled("raw", source),
		VpvGpu::Storage("dst_y", planes[0]),
		VpvGpu::Storage("dst_uv", planes[1]) };
	const pl_shader_var variables[3] = {
		{ pl_var_int("pairs"), &pairs, false },
		{ pl_var_int("frame_width"), &width, false },
		{ pl_var_int("frame_height"), &height, false } };
	const char* desc = encoding == VideoFrameEncoding::V210 ? "VideoProcessor capture: V210 to P210 (GPU)" :
		"VideoProcessor capture: UYVY to P210 (GPU)";
	const VpvGpu::PassStatus st = VpvGpu::PassDetailed(dispatch, desc, CaptureUnpackGlsl::kHeader,
		encoding == VideoFrameEncoding::V210 ? V210_BODY : UYVY_BODY,
		descriptors, 3, variables, 3, (pairs + 15) / 16, (height + 15) / 16, 0, 16, 16, timer);
	if (st != VpvGpu::PassStatus::Ok)
	{
		error = st == VpvGpu::PassStatus::DispatchFailed ? "unpack dispatch failed" : "unpack shader rejected";
		return false;
	}
	return true;
}

bool GpuCaptureUnpack::FinishSession(bool unpacked, VideoFrameEncoding encoding, int width, int height, bool sessionFallback,
	bool& logged, std::atomic<bool>& failed, const std::function<void(const char*, const std::string&)>& engageFallback) const
{
	if (unpacked)
	{
		if (!logged)
		{
			DebugLog::Log("Capture path gpu: %s unpacked on the GPU (%dx%d, no CPU conversion)",
				encoding == VideoFrameEncoding::V210 ? "V210" : "UYVY/HDYC", width, height);
			logged = true;
		}
		return true;
	}
	if (!sessionFallback)
	{
		DebugLog::Log("Capture path gpu: a de-judder frame's GPU unpack failed (%s); that frame skipped", error.c_str()); // VPV-FALLBACK capture-gpu-unpack-dejudder: per-frame ahead skip, session fallback governed by main frame via engageFallback
		return false;
	}
	if (!failed.exchange(true))
	{
		DebugLog::Log("Capture path gpu: the GPU unpack failed (%s); the CPU formatters for the rest of the session", error.c_str()); // VPV-FALLBACK capture-gpu-unpack-session: engageFallback("capture GPU unpack", ...) invoked on next line
		engageFallback("capture GPU unpack", "CPU formatters for the session: " + error);
	}
	return false;
}
