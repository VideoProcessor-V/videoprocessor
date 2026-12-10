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
	// The raw frame is an rgba8 texture: one texel per four source bytes (a little-endian 32-bit word in x, y, z, w).
	// The helpers are the shared texts: DvTunnelGlsl::kHeader (dv_word / dv_intensity / dv_u16, one copy with the DV
	// kernel) and CaptureUnpackGlsl::kHeader (cu_bytes / cu_word, one copy with GpuCaptureUnpack).
	const std::string& UnpackHeader()
	{
		static const std::string header = std::string(DvTunnelGlsl::kHeader) + CaptureUnpackGlsl::kHeader;
		return header;
	}

	// P010 / P210 luma: word16 >> 6 (the ten-bit code), back to the high bits.
	const char* const PLANAR16_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < frame_width && g.y < frame_height) {
    uint w = cu_word(g.x >> 1, g.y);
    uint s16 = (g.x & 1) != 0 ? (w >> 16) : (w & 0xFFFFu);
    imageStore(dst, g, vec4(dv_u16((s16 >> 6) << 6), 0.0, 0.0, 1.0));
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

	bool DispatchUnpackPass(pl_dispatch dispatch, const SourceUnpack::Request& request, pl_tex source, pl_tex dstOut,
		pl_tex rangeTable, pl_timer timer, SourceUnpack::Cause& causeOut, std::string& errorOut)
	{
		const bool dvFull = request.packing == SourceUnpack::Packing::DvTunnel && request.fullRange;
		const char* body = PLANAR16_BODY;
		switch (request.packing)
		{
		case SourceUnpack::Packing::V210: body = V210_BODY; break;
		case SourceUnpack::Packing::Uyvy8: body = UYVY_BODY; break;
		case SourceUnpack::Packing::DvTunnel: body = dvFull ? DV_FULL_BODY : DV_LIMITED_BODY; break;
		default: break;
		}
		const int shift = request.packing == SourceUnpack::Packing::DvTunnel ?
			static_cast<int>(DolbyVisionTunnelUnpackReference::ContainerShift(request.container, request.rgbBitAlignment == 1)) : 0;
		const int bigEndian = request.packing == SourceUnpack::Packing::DvTunnel &&
			DolbyVisionTunnelUnpackReference::ContainerBigEndian(request.container) ? 1 : 0;
		pl_shader_desc descriptors[3] = { VpvGpu::Sampled("raw", source), VpvGpu::Storage("dst", dstOut), {} };
		int descriptorCount = 2;
		if (dvFull)
			descriptors[descriptorCount++] = VpvGpu::Sampled("range_tab", rangeTable);
		const pl_shader_var variables[4] = {
			{ pl_var_int("frame_width"), &request.width, false },
			{ pl_var_int("frame_height"), &request.height, false },
			{ pl_var_int("shift"), &shift, false },
			{ pl_var_int("big_endian"), &bigEndian, false } };
		const VpvGpu::PassStatus st = VpvGpu::PassDetailed(dispatch,
			"VideoProcessor capture: P13 luma plane unpack (GPU)", UnpackHeader().c_str(), body,
			descriptors, descriptorCount, variables, 4, (request.width + 15) / 16, (request.height + 15) / 16,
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
		default: return "unknown";
		}
	}

	size_t MinRowBytes(Packing packing, int width)
	{
		const size_t w = width > 0 ? static_cast<size_t>(width) : 0;
		switch (packing)
		{
		case Packing::V210: return ((w + 5u) / 6u) * 16u;
		case Packing::DvTunnel: return w * 4u;
		case Packing::Uyvy8: return ((w + 1u) / 2u) * 4u;
		default: return w * 2u;
		}
	}

	Cause Validate(const Request& request)
	{
		if (request.width <= 0 || request.height <= 0 || request.rowBytes % 4 != 0 ||
			request.rowBytes < MinRowBytes(request.packing, request.width))
			return Cause::BadGeometry;
		// The CPU reference (AnalysisLumaSource::IsValid) refuses a width or height the chroma subsampling cannot tile.
		if (request.chromaSubsampleY < 1 || request.width % ChromaSubsampleX(request.packing) != 0 ||
			request.height % request.chromaSubsampleY != 0)
			return Cause::BadGeometry;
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
		pl_tex tempRaw = nullptr;
		if (!uploaded)
		{
			pl_fmt rgba8 = VpvGpu::RawRgba8Format(gpu);
			if (!rgba8)
				return fail(Cause::NoFormat, "no rgba8 format");
			const pl_tex_params rawParams = VpvGpu::MakeRawUploadParams(texelsPerRow, request.height, rgba8);
			tempRaw = pl_tex_create(gpu, &rawParams);
			if (!tempRaw)
				return fail(Cause::RawUploadFailed, "cannot create the raw texture");
			if (!VpvGpu::UploadPlane(gpu, tempRaw, data, request.rowBytes))
			{
				pl_tex_destroy(gpu, &tempRaw);
				return fail(Cause::RawUploadFailed, "raw upload failed");
			}
		}
		else if (uploaded->params.w != texelsPerRow || uploaded->params.h < request.height)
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
		const bool ok = DispatchUnpackPass(dispatch, request, uploaded ? uploaded : tempRaw, dstOut, rangeTable, timer, c, err);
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
		if (!uploaded)
		{
			const pl_tex_params rawParams = VpvGpu::MakeRawUploadParams(texelsPerRow, request.height, rgba8);
			if (!pl_tex_recreate(gpu, &raw, &rawParams))
				return Fail(Cause::RawUploadFailed, "cannot create the raw texture");
			if (!VpvGpu::UploadPlane(gpu, raw, data, request.rowBytes))
				return Fail(Cause::RawUploadFailed, "raw upload failed");
		}
		else if (uploaded->params.w != texelsPerRow || uploaded->params.h < request.height)
			return Fail(Cause::UploadedSizeDiffers, "the uploaded frame's size differs");
		const pl_tex source = uploaded ? uploaded : raw;
		const bool dvFull = request.packing == Packing::DvTunnel && request.fullRange;
		if (dvFull && !EnsureRangeTable())
			return Fail(Cause::RangeTableFailed, "cannot create the DV range table");
		const pl_tex_params outParams = VpvGpu::MakeStorablePlaneParams(request.width, request.height, r16, hostReadable);
		if (!pl_tex_recreate(gpu, out, &outParams))
			return Fail(Cause::OutputCreateFailed, "cannot create the P13 plane");

		return DispatchUnpackPass(dispatch, request, source, *out, rangeTable, timer, cause, error);
	}
}
