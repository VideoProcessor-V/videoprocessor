// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/input/signal/GpuDolbyVisionTunnelUnpack.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelUnpackReference.h>
#include <VP-V/modules/input/signal/DvTunnelGlsl.h>
#include <VP-V/core/GpuAttributionPl.h>
#include <VP-V/core/VpvGpuPassPl.h>

#include <libplacebo/shaders/custom.h>

#include <cstdlib>

namespace
{
	// The DV word / intensity / chroma GLSL header is the shared DvTunnelGlsl::kHeader
	// (the same text the P13 luma kernel, SourceUnpackGpu, uses).
	// One invocation per pixel pair: both intensity samples and the pair's
	// (C0, C1) chroma texel, as CRGBDolbyVisionTunnelFormatter's planes.
	// Keep in lockstep with DolbyVisionTunnelUnpackReference.h.
	const char* const DV_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < pairs && g.y < frame_height) {
    uint s = uint(shift);
    uint p0 = dv_word(2 * g.x, g.y);
    uint p1 = dv_word(2 * g.x + 1, g.y);
    imageStore(dst_y, ivec2(2 * g.x, g.y), vec4(dv_u16(dv_intensity(p0, s)), 0.0, 0.0, 1.0));
    imageStore(dst_y, ivec2(2 * g.x + 1, g.y), vec4(dv_u16(dv_intensity(p1, s)), 0.0, 0.0, 1.0));
    imageStore(dst_uv, g, vec4(dv_u16(dv_chroma(p0, s)), dv_u16(dv_chroma(p1, s)), 0.0, 1.0));
}
)GLSL";
}

GpuDolbyVisionTunnelUnpack::GpuDolbyVisionTunnelUnpack(pl_log log, pl_gpu gpuIn)
	: gpu(gpuIn)
{
	dispatch = gpu ? pl_dispatch_create(log, gpu) : nullptr;
	GpuAttribution::Watch(dispatch, "dv_tunnel_unpack");
	// Tests: VP_TEST_DV_UNPACK_FAIL=1, read once per unpack object (one per
	// renderer device), not per frame.
	// The process environment itself (SetEnvironmentVariable / _putenv both).
	char v[4] = {};
	forceFail = GetEnvironmentVariableA("VP_TEST_DV_UNPACK_FAIL", v, sizeof(v)) > 0 && v[0] == '1';
}

GpuDolbyVisionTunnelUnpack::~GpuDolbyVisionTunnelUnpack()
{
	if (gpu)
		pl_tex_destroy(gpu, &raw);
	pl_dispatch_destroy(&dispatch);
}

bool GpuDolbyVisionTunnelUnpack::Supports(VideoFrameEncoding encoding)
{
	return DolbyVisionTunnelUnpackReference::SupportsContainer(encoding);
}

bool GpuDolbyVisionTunnelUnpack::Unpack(VideoFrameEncoding encoding, const void* data, size_t rowBytes, int width, int height, bool highAligned,
	pl_tex (&planes)[2], pl_tex uploaded)
{
	error.clear();
	// Tests: VP_TEST_DV_UNPACK_FAIL=1 forces the CPU fallback (renderer harness).
	if (forceFail) { error = "forced by VP_TEST_DV_UNPACK_FAIL"; return false; }
	if (!gpu || !dispatch) { error = "no GPU"; return false; }
	if (!Supports(encoding)) { error = "unsupported tunnel container"; return false; }
	if ((!data && !uploaded) || width <= 0 || height <= 0 || (width & 1) || rowBytes % 4 != 0)
	{
		error = "bad frame geometry";
		return false;
	}
	if (rowBytes < static_cast<size_t>(width) * 4) { error = "row shorter than the frame"; return false; }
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
	const int shift = static_cast<int>(DolbyVisionTunnelUnpackReference::ContainerShift(encoding, highAligned));
	const int bigEndian = DolbyVisionTunnelUnpackReference::ContainerBigEndian(encoding) ? 1 : 0;
	const pl_shader_desc descriptors[3] = {
		VpvGpu::Sampled("raw", source),
		VpvGpu::Storage("dst_y", planes[0]),
		VpvGpu::Storage("dst_uv", planes[1]) };
	const pl_shader_var variables[4] = {
		{ pl_var_int("pairs"), &pairs, false },
		{ pl_var_int("frame_height"), &height, false },
		{ pl_var_int("shift"), &shift, false },
		{ pl_var_int("big_endian"), &bigEndian, false } };
	const VpvGpu::PassStatus st = VpvGpu::PassDetailed(dispatch,
		"VideoProcessor capture: Dolby Vision tunnel to 12-bit 4:2:2 (GPU)", DvTunnelGlsl::kHeader, DV_BODY,
		descriptors, 3, variables, 4, (pairs + 15) / 16, (height + 15) / 16, 0, 16, 16, timer);
	if (st != VpvGpu::PassStatus::Ok)
	{
		error = st == VpvGpu::PassStatus::DispatchFailed ? "DV tunnel unpack dispatch failed" : "DV tunnel unpack shader rejected";
		return false;
	}
	return true;
}
