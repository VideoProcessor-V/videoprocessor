// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>

#include <VP-V/core/ChromaSiting.h>   // VP-V: the plane shifts after the resample
#include <VP-V/core/VpvGpuPassPl.h>

#include <VP-V/modules/scaling/rebase/KernelInverse.h>
#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>
#include <libplacebo/shaders/custom.h>

#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace SourceRebase
{
	int ClassHeight(const std::string& setting)
	{
		// General (owner's standing rule): any height, not a fixed list -
		// 1440, 1080, 900, 720, 576 ... native and auto (until step B) are 0.
		// "WIDTHxHEIGHT": the height after the x.
		const size_t x = setting.find('x');
		if (x != std::string::npos)
			return ClassWidth(setting) > 0 ? ClassHeight(setting.substr(x + 1)) : 0;
		if (setting.empty() || setting.find_first_not_of("0123456789") != std::string::npos) return 0;
		const long value = std::strtol(setting.c_str(), nullptr, 10);
		return value >= kMinimumHeight && value <= kMaximumHeight ? static_cast<int>(value) : 0;
	}

	double Factor(const std::string& setting, int nativeHeight)
	{
		const int target = ClassHeight(setting);
		if (target <= 0 || nativeHeight <= 0 || target >= nativeHeight) return 1.0;
		return static_cast<double>(target) / nativeHeight;
	}

	int ClassWidth(const std::string& setting)
	{
		const size_t x = setting.find('x');
		if (x == std::string::npos || x == 0) return 0;
		const std::string w = setting.substr(0, x), h = setting.substr(x + 1);
		if (w.find_first_not_of("0123456789") != std::string::npos || h.empty() ||
			h.find_first_not_of("0123456789") != std::string::npos) return 0;
		const long value = std::strtol(w.c_str(), nullptr, 10);
		return value >= kMinimumHeight && value <= 2 * kMaximumHeight ? static_cast<int>(value) : 0;
	}

	double FactorX(const std::string& setting, int nativeWidth, int nativeHeight)
	{
		const int width = ClassWidth(setting);
		if (width <= 0) return Factor(setting, nativeHeight);
		if (nativeWidth <= 0 || width >= nativeWidth) return 1.0;
		return static_cast<double>(width) / nativeWidth;
	}

	int Scaled(int size, double factor)
	{
		return (std::max)(1, static_cast<int>(std::lround(size * factor)));
	}

	namespace
	{
		// Kernel inverse supports up to 80 taps (Lanczos-4, KernelInverse.cpp).
		// Tile geometry is derived directly from kMaxTaps and D3D11 CS 5.0's 32 KB (32,768 B)
		// shared-memory ceiling for 16-byte vec4 texels (#822).
		constexpr int kMaxTaps = 80;
		constexpr size_t kD3D11MaxShmemBytes = 32768;
		constexpr size_t kVec4Bytes = 4 * sizeof(float);

		constexpr int kHorizTileW = 64;
		constexpr int kHorizTileH = 4;
		constexpr int kHorizSpan = 2 * (kHorizTileW - 1) + kMaxTaps;
		constexpr size_t kHorizShmemBytes = static_cast<size_t>(kHorizTileH) * kHorizSpan * kVec4Bytes;

		constexpr int kVertCols = 8;
		constexpr int kVertGroupH = 32;
		constexpr int kVertRows64 = 64;
		constexpr int kVertSpan64 = 2 * (kVertRows64 - 1) + kMaxTaps;
		constexpr size_t kVertShmem64Bytes = static_cast<size_t>(kVertSpan64) * kVertCols * kVec4Bytes;

		constexpr int kVertRows32 = 32;
		constexpr int kVertSpan32 = 2 * (kVertRows32 - 1) + kMaxTaps;
		constexpr size_t kVertShmem32Bytes = static_cast<size_t>(kVertSpan32) * kVertCols * kVec4Bytes;

		static_assert(kHorizSpan == 206, "SR_HSPAN must equal 2 * (SR_TW - 1) + kMaxTaps");
		static_assert(kHorizShmemBytes == 13184 && kHorizShmemBytes <= kD3D11MaxShmemBytes,
			"Horizontal kernel inverse shared memory exceeds D3D11 CS 5.0 32 KB limit");
		static_assert(kVertSpan64 == 206, "SR_VSPAN64 must equal 2 * (SR_TR64 - 1) + kMaxTaps");
		static_assert(kVertShmem64Bytes == 26368 && kVertShmem64Bytes <= kD3D11MaxShmemBytes,
			"Vertical 64-row kernel inverse shared memory exceeds D3D11 CS 5.0 32 KB limit");
		static_assert(kVertSpan32 == 142, "SR_VSPAN32 must equal 2 * (SR_TR32 - 1) + kMaxTaps");
		static_assert(kVertShmem32Bytes == 18176 && kVertShmem32Bytes <= kD3D11MaxShmemBytes,
			"Vertical 32-row kernel inverse shared memory exceeds D3D11 CS 5.0 32 KB limit");

		// Shared-memory horizontal kernel inverse: 64x4 tile (256 threads), 13,184 B shmem.
		// Cooperative load of 2*(64-1)+taps <= 206 clamped texels per row; exact t=0..taps-1 order, zero inner-loop branches.
		const char* const INVERSE_H_HEADER = R"GLSL(
#define SR_TW 64
#define SR_TH 4
#define SR_HSPAN 206
shared vec4 sr_h[SR_TH * SR_HSPAN];
)GLSL";

		const char* const INVERSE_H_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(SR_TW, SR_TH);
ivec2 size = imageSize(dst);
ivec2 last = textureSize(src, 0) - ivec2(1);
int loadSpan = 2 * (SR_TW - 1) + taps;
int rowBase = lid.y * SR_HSPAN;
int sy = min(org.y + lid.y, last.y);
int x0 = 2 * org.x + first;
for (int k = lid.x; k < loadSpan; k += SR_TW) {
    sr_h[rowBase + k] = texelFetch(src, ivec2(clamp(x0 + k, 0, last.x), sy), 0);
}
barrier();
ivec2 p = org + lid;
if (p.x < size.x && p.y < size.y) {
    int domLo = p.x < out_crop_lo ? 0 : (p.x > out_crop_hi ? min(last.x, in_crop_hi + 1) : in_crop_lo);
    int domHi = p.x < out_crop_lo ? max(0, in_crop_lo - 1) : (p.x > out_crop_hi ? last.x : in_crop_hi);
    int kLo = domLo - x0;
    int kHi = domHi - x0;
    vec4 acc = vec4(0.0);
    int base = 2 * lid.x;
    for (int t = 0; t < taps; t++) {
        int k = clamp(base + t, kLo, kHi);
        vec4 s = (k >= 0 && k < loadSpan) ? sr_h[rowBase + k] : texelFetch(src, ivec2(clamp(x0 + k, 0, last.x), sy), 0);
        acc += weights[t] * s;
    }
    imageStore(dst, p, acc);
}
)GLSL";

		// Shared-memory vertical kernel inverse Tier 1: 8x64 output tile (8x32 = 256 threads, 2 outputs/thread),
		// 26,368 B shmem (< 32 KB D3D11 CS 5.0 limit); exact t=0..taps-1 order.
		const char* const INVERSE_V64_HEADER = R"GLSL(
#define SR_TC 8
#define SR_TR64 64
#define SR_VG 32
#define SR_VSPAN64 206
shared vec4 sr_v[SR_VSPAN64 * SR_TC];
)GLSL";

		const char* const INVERSE_V64_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(SR_TC, SR_TR64);
ivec2 size = imageSize(dst);
ivec2 last = textureSize(src, 0) - ivec2(1);
int loadSpan = 2 * (SR_TR64 - 1) + taps;
int sx = min(org.x + lid.x, last.x);
int y0 = 2 * org.y + first;
for (int k = lid.y; k < loadSpan; k += SR_VG) {
    sr_v[k * SR_TC + lid.x] = texelFetch(src, ivec2(sx, clamp(y0 + k, 0, last.y)), 0);
}
barrier();
int px = org.x + lid.x;
if (px < size.x) {
    for (int r = 0; r < 2; r++) {
        int ly = lid.y + r * SR_VG;
        int py = org.y + ly;
        if (py < size.y) {
            int domLo = py < out_crop_lo ? 0 : (py > out_crop_hi ? min(last.y, in_crop_hi + 1) : in_crop_lo);
            int domHi = py < out_crop_lo ? max(0, in_crop_lo - 1) : (py > out_crop_hi ? last.y : in_crop_hi);
            int kLo = domLo - y0;
            int kHi = domHi - y0;
            vec4 acc = vec4(0.0);
            int base = 2 * ly;
            for (int t = 0; t < taps; t++) {
                int k = clamp(base + t, kLo, kHi);
                vec4 s = (k >= 0 && k < loadSpan) ? sr_v[k * SR_TC + lid.x] : texelFetch(src, ivec2(sx, clamp(y0 + k, 0, last.y)), 0);
                acc += weights[t] * s;
            }
            imageStore(dst, ivec2(px, py), acc);
        }
    }
}
)GLSL";

		// Shared-memory vertical kernel inverse Tier 2: 8x32 output tile (8x32 = 256 threads, 1 output/thread),
		// 18,176 B shmem (used when max_shmem_size is in [18176, 26367]).
		const char* const INVERSE_V32_HEADER = R"GLSL(
#define SR_TC 8
#define SR_TR32 32
#define SR_VSPAN32 142
shared vec4 sr_v[SR_VSPAN32 * SR_TC];
)GLSL";

		const char* const INVERSE_V32_BODY = R"GLSL(
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(SR_TC, SR_TR32);
ivec2 size = imageSize(dst);
ivec2 last = textureSize(src, 0) - ivec2(1);
int loadSpan = 2 * (SR_TR32 - 1) + taps;
int sx = min(org.x + lid.x, last.x);
int y0 = 2 * org.y + first;
for (int k = lid.y; k < loadSpan; k += SR_TR32) {
    sr_v[k * SR_TC + lid.x] = texelFetch(src, ivec2(sx, clamp(y0 + k, 0, last.y)), 0);
}
barrier();
ivec2 p = org + lid;
if (p.x < size.x && p.y < size.y) {
    int domLo = p.y < out_crop_lo ? 0 : (p.y > out_crop_hi ? min(last.y, in_crop_hi + 1) : in_crop_lo);
    int domHi = p.y < out_crop_lo ? max(0, in_crop_lo - 1) : (p.y > out_crop_hi ? last.y : in_crop_hi);
    int kLo = domLo - y0;
    int kHi = domHi - y0;
    vec4 acc = vec4(0.0);
    int base = 2 * lid.y;
    for (int t = 0; t < taps; t++) {
        int k = clamp(base + t, kLo, kHi);
        vec4 s = (k >= 0 && k < loadSpan) ? sr_v[k * SR_TC + lid.x] : texelFetch(src, ivec2(sx, clamp(y0 + k, 0, last.y)), 0);
        acc += weights[t] * s;
    }
    imageStore(dst, p, acc);
}
)GLSL";

		// Fallback separable pass (0 B shmem) when device max_shmem_size is below the tiled minimum.
		// One separable pass of the kernel's inverse: each output sample from up to 80
		// input samples along the axis (2i + first + t), clamped to its active-picture or bar domain.
		const char* const INVERSE_BODY = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 size = imageSize(dst);
if (p.x < size.x && p.y < size.y) {
    ivec2 last = textureSize(src, 0) - ivec2(1);
    int coord = horizontal != 0 ? p.x : p.y;
    int axisLast = horizontal != 0 ? last.x : last.y;
    int domLo = coord < out_crop_lo ? 0 : (coord > out_crop_hi ? min(axisLast, in_crop_hi + 1) : in_crop_lo);
    int domHi = coord < out_crop_lo ? max(0, in_crop_lo - 1) : (coord > out_crop_hi ? axisLast : in_crop_hi);
    vec4 acc = vec4(0.0);
    for (int t = 0; t < taps; t++) {
        int j = clamp(2 * coord + first + t, domLo, domHi);
        ivec2 q = horizontal != 0 ? ivec2(j, p.y) : ivec2(p.x, j);
        acc += weights[t] * texelFetch(src, q, 0);
    }
    imageStore(dst, p, acc);
}
)GLSL";

		void AppendNote(std::string& note, const std::string& entry)
		{
			if (!note.empty())
				note += "; ";
			note += entry;
		}

		// GEM-065: 2-pass intermediate format policy (inverseTemp, separableTemp).
		// Prefer signed 32-bit float (IEEE 754 binary32, 24-bit significand: preserves
		// negative filter lobes and >1 overshoot between passes without clipping, above
		// 16-bit source precision). Fall back to 16-bit float (binary16, 11-bit significand)
		// and then the plane's UNORM/fallback format, recording every degraded step visibly
		// in `note` (no silent fallback).
		pl_fmt SelectIntermediateFormat(pl_gpu gpu, pl_fmt fallbackFormat, enum pl_fmt_caps caps,
			enum pl_fmt_caps fallbackCaps, int plane, const char* role, std::string& note)
		{
			if (!fallbackFormat)
				return nullptr;
			const int numComponents = fallbackFormat->num_components;
			const std::string prefix = "plane " + std::to_string(plane) + " (" + role + "): ";

			if (pl_fmt f32 = pl_find_fmt(gpu, PL_FMT_FLOAT, numComponents, 32, 32, caps))
				return f32;

			if (pl_fmt f16 = pl_find_fmt(gpu, PL_FMT_FLOAT, numComponents, 16, 16, caps))
			{
				AppendNote(note, prefix + (f16->name ? f16->name : "float16") +
					" (half float: 32-bit float unavailable)");
				return f16;
			}

			if ((fallbackFormat->caps & fallbackCaps) != fallbackCaps)
				return nullptr;

			AppendNote(note, prefix + (fallbackFormat->name ? fallbackFormat->name : "unorm") +
				(fallbackFormat->type == PL_FMT_UNORM
					? " (UNORM fallback: 32-bit and 16-bit float unavailable)"
					: " (fallback: 32-bit and 16-bit float unavailable)"));
			return fallbackFormat;
		}
	}

	bool Module::InversePlane(pl_gpu gpu, pl_dispatch dispatch, pl_tex in, int w, int h, bool acrossInverse, bool downInverse,
		pl_tex out, int slot, std::string& note,
		const int* inCropLo, const int* inCropHi, const int* outCropLo, const int* outCropHi)
	{
		const auto& list = KernelInverse::Candidates();
		if (kernel < 0 || kernel >= static_cast<int>(list.size()) || (!acrossInverse && !downInverse))
		{
			error = "no kernel";
			return false;
		}
		const KernelInverse::Candidate& c = list[static_cast<size_t>(kernel)];
		if (c.weights.empty() || c.weights.size() > static_cast<size_t>(kMaxTaps))
		{
			error = "kernel tap count out of range";
			return false;
		}
		float weights[kMaxTaps] = {};
		const int taps = static_cast<int>(c.weights.size());
		for (int t = 0; t < taps; ++t) weights[t] = c.weights[static_cast<size_t>(t)];
		const int first = c.first;
		const size_t maxShmem = gpu ? static_cast<size_t>(gpu->glsl.max_shmem_size) : 0u;
		auto groupFits = [&](int gw, int gh) {
			return gpu != nullptr
				&& gpu->glsl.max_group_size[0] >= static_cast<uint32_t>(gw)
				&& gpu->glsl.max_group_size[1] >= static_cast<uint32_t>(gh)
				&& gpu->glsl.max_group_threads >= static_cast<uint32_t>(gw * gh);
		};
		auto pass = [&](pl_tex src, pl_tex dst, int horizontal, int ow, int oh) {
			const int axis = horizontal ? 0 : 1;
			const int srcAxisLen = horizontal ? src->params.w : src->params.h;
			const int dstAxisLen = horizontal ? ow : oh;
			const int inLo = inCropLo ? (std::max)(0, (std::min)(srcAxisLen - 1, inCropLo[axis])) : 0;
			const int inHi = inCropHi ? (std::max)(inLo, (std::min)(srcAxisLen - 1, inCropHi[axis])) : (srcAxisLen - 1);
			const int outLo = outCropLo ? (std::max)(0, (std::min)(dstAxisLen - 1, outCropLo[axis])) : 0;
			const int outHi = outCropHi ? (std::max)(outLo, (std::min)(dstAxisLen - 1, outCropHi[axis])) : (dstAxisLen - 1);
			const pl_shader_desc d[2] = { VpvGpu::Sampled("src", src), VpvGpu::Storage("dst", dst) };
			pl_var weightVar = pl_var_float("weights");
			weightVar.dim_a = kMaxTaps;
			const pl_shader_var v[8] = {
				{ weightVar, weights, false },
				{ pl_var_int("taps"), &taps, false },
				{ pl_var_int("first"), &first, false },
				{ pl_var_int("in_crop_lo"), &inLo, true },
				{ pl_var_int("in_crop_hi"), &inHi, true },
				{ pl_var_int("out_crop_lo"), &outLo, true },
				{ pl_var_int("out_crop_hi"), &outHi, true },
				{ pl_var_int("horizontal"), &horizontal, false } };
			const char* desc = horizontal ? "VideoProcessor re-base: kernel inverse across" : "VideoProcessor re-base: kernel inverse down";
			if (horizontal && maxShmem >= kHorizShmemBytes && groupFits(kHorizTileW, kHorizTileH))
			{
				return VpvGpu::Pass(dispatch, desc, INVERSE_H_HEADER, INVERSE_H_BODY,
					d, 2, v, 7,
					(ow + kHorizTileW - 1) / kHorizTileW, (oh + kHorizTileH - 1) / kHorizTileH,
					kHorizShmemBytes, kHorizTileW, kHorizTileH);
			}
			if (!horizontal && maxShmem >= kVertShmem64Bytes && groupFits(kVertCols, kVertGroupH))
			{
				return VpvGpu::Pass(dispatch, desc, INVERSE_V64_HEADER, INVERSE_V64_BODY,
					d, 2, v, 7,
					(ow + kVertCols - 1) / kVertCols, (oh + kVertRows64 - 1) / kVertRows64,
					kVertShmem64Bytes, kVertCols, kVertGroupH);
			}
			if (!horizontal && maxShmem >= kVertShmem32Bytes && groupFits(kVertCols, kVertRows32))
			{
				return VpvGpu::Pass(dispatch, desc, INVERSE_V32_HEADER, INVERSE_V32_BODY,
					d, 2, v, 7,
					(ow + kVertCols - 1) / kVertCols, (oh + kVertRows32 - 1) / kVertRows32,
					kVertShmem32Bytes, kVertCols, kVertRows32);
			}
			return VpvGpu::Pass(dispatch, desc, static_cast<const char*>(nullptr), INVERSE_BODY,
				d, 2, v, 8, (ow + 15) / 16, (oh + 15) / 16);
		};
		if (acrossInverse && downInverse)
		{
			const auto inverseCaps = static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE);
			pl_tex_params tp{};
			tp.w = w;
			tp.h = in->params.h;
			tp.format = SelectIntermediateFormat(gpu, out ? out->params.format : nullptr, inverseCaps, inverseCaps,
				0, "inverse temp", note);
			if (!tp.format)
			{
				error = "no storable format for kernel inverse temp";
				return false;
			}
			tp.sampleable = true;
			tp.storable = true;
			if (!pl_tex_recreate(gpu, &inverseTemp[slot], &tp) ||
				!pass(in, inverseTemp[slot], 1, w, in->params.h) || !pass(inverseTemp[slot], out, 0, w, h))
			{
				error = "kernel inverse pass failed";
				return false;
			}
			return true;
		}
		if (!pass(in, out, acrossInverse ? 1 : 0, w, h))
		{
			error = "kernel inverse pass failed";
			return false;
		}
		return true;
	}

	Module::~Module()
	{
		// R9-F5-D2-L2: clear any published slot stamps even if destroyed without Release().
		// Textures belong to a device that may already be gone; the renderer
		// calls Release while it exists.
		InvalidateSlotStamps();
	}

	void Module::InvalidateSlotStamp(int slot)
	{
		if (slot < 0 || slot >= kSlots)
			return;
		const void* released[PL_MAX_PLANES + 1] = {};
		size_t count = 0;
		if (textures[slot][0] != nullptr)
			released[count++] = textures[slot][0];
		for (int plane = 0; plane < PL_MAX_PLANES; ++plane)
		{
			if (slotPlanes[slot][plane] != nullptr)
			{
				released[count++] = slotPlanes[slot][plane];
				slotPlanes[slot][plane] = nullptr;
			}
		}
		if (count > 0)
			VpRebase::OwnerFills::NoteTexturesReleased(released, count);
	}

	void Module::InvalidateSlotStamps()
	{
		const void* released[kSlots * (PL_MAX_PLANES + 1)] = {};
		size_t count = 0;
		for (int slot = 0; slot < kSlots; ++slot)
		{
			if (textures[slot][0] != nullptr)
				released[count++] = textures[slot][0];
			for (int plane = 0; plane < PL_MAX_PLANES; ++plane)
			{
				if (slotPlanes[slot][plane] != nullptr)
				{
					released[count++] = slotPlanes[slot][plane];
					slotPlanes[slot][plane] = nullptr;
				}
			}
		}
		if (count > 0)
			VpRebase::OwnerFills::NoteTexturesReleased(released, count);
	}

	void Module::Release(pl_gpu gpu)
	{
		// R9-F5-D2-L2: invalidate every published rebased-plane stamp backed by this module's
		// slot textures and bump their slot run numbers BEFORE destroying handles.
		InvalidateSlotStamps();
		// SCO-S-3: textures of another device are forgotten, never destroyed through this one.
		const bool stale = ownerGpu && gpu && ownerGpu != gpu;
		for (int slot = 0; slot < kSlots; ++slot)
		{
			if (inverseTemp[slot] && gpu && !stale) pl_tex_destroy(gpu, &inverseTemp[slot]);
			inverseTemp[slot] = nullptr;
			if (textures[slot][0] && gpu && !stale) pl_tex_destroy(gpu, &textures[slot][0]);
			textures[slot][0] = nullptr;
		}
		for (int plane = 0; plane < PL_MAX_PLANES; ++plane)
		{
			scalerPasses[plane].Release(gpu);
			chromaTempPasses[plane].Release(gpu);
		}
		ownerGpu = nullptr;
	}

	bool Module::Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, double factorX, double factorY, pl_frame& out, int slot)
	{
		error.clear();
		kernelUsed = false;
		factorX = factorX > 0.0 && factorX < 1.0 ? factorX : 1.0;
		factorY = factorY > 0.0 && factorY < 1.0 ? factorY : 1.0;
		if (!gpu || !dispatch || source.num_planes <= 0 || (factorX >= 1.0 && factorY >= 1.0))
		{
			error = "nothing to re-base";
			return false;
		}
		if (ownerGpu && ownerGpu != gpu)
		{
			// SCO-S-3 / R9-F5-D2-L2: a skipped host Release left handles of another device; invalidate stamps and forget them.
			InvalidateSlotStamps();
			for (int s = 0; s < kSlots; ++s)
			{
				inverseTemp[s] = nullptr;
				textures[s][0] = nullptr;
			}
		}
		ownerGpu = gpu;
		const bool oneAxis = factorX >= 1.0 || factorY >= 1.0;
		slot = (std::max)(0, (std::min)(slot, kSlots - 1));
		// Invalidate previously published stamps for this slot BEFORE recreating textures[slot][0] or scalerPasses
		// so a failure on plane >= 1 never leaves a freed pl_tex in slotPlanes[slot].
		InvalidateSlotStamp(slot);
		pl_frame result = source;
		// This call's precision-fallback note: FormatNote() describes the last successful re-base,
		// so "re-base precision" is released once the full-precision path is used again (finding R1).
		std::string note;
		const auto renderCaps = static_cast<enum pl_fmt_caps>(
			PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_LINEAR);
		for (int plane = 0; plane < source.num_planes; ++plane)
		{
			const pl_tex in = source.planes[plane].texture;
			if (!in || !in->params.sampleable || !in->params.format)
			{
				error = "plane " + std::to_string(plane) + " is not sampleable";
				++failures;
				return false;
			}
			const int w = Scaled(in->params.w, factorX), h = Scaled(in->params.h, factorY);
			// A storable (or renderable) format of the plane's own kind: the
			// shader writes the plane's components, its mapping is unchanged.
			pl_tex_params params{};
			params.w = w;
			params.h = h;
			params.format = in->params.format;
			// Never below 16 bits: an 8-bit (or 10-bit packed) source plane would requantise the
			// downscale and lose what the 2:1 average gains (audit 2026-10-16).
			// POD2-L10: when 16-bit UNORM with matching component count is unavailable (e.g. 3-comp RGB8
			// on GPUs without RGB16), widen to 4-comp UNORM16 or F32 rather than silently staying 8-bit.
			if (params.format->component_depth[0] < 16)
			{
				const int comps = params.format->num_components;
				pl_fmt wide = VpvGpu::FindFormatWideningRgb(gpu, PL_FMT_UNORM, comps, 16, renderCaps);
				if (!wide)
					wide = VpvGpu::FindFormatWideningRgb(gpu, PL_FMT_FLOAT, comps, 32, renderCaps);
				if (wide)
					params.format = wide;
				else
					AppendNote(note, "plane " + std::to_string(plane) + ": kept " +
						(params.format->name ? params.format->name : "<16-bit") +
						" (no 16-bit UNORM or 32-bit float renderable format)");
			}
			params.sampleable = true;
			params.renderable = true;
			params.blit_src = true;   // the smooth-motion history copies source planes
			params.storable = plane == 0 && kernel >= 0 && (params.format->caps & PL_FMT_CAP_STORABLE);   // the inverse passes write it
			if (!(params.format->caps & PL_FMT_CAP_RENDERABLE))
			{
				// Fall back to a float format with the same component count (widening 3 -> 4 if needed):
				// 32-bit first (C19 / hunt 2 07-L4: fp16 holds 11 bits, about half a 10-bit code near
				// white, below the 16 bits asked for), half float only when 32-bit is not renderable.
				const pl_fmt wanted = params.format;
				params.format = VpvGpu::FindFormatWideningRgb(gpu, PL_FMT_FLOAT, wanted->num_components, 32, renderCaps);
				const bool half = !params.format;
				if (half)
					params.format = VpvGpu::FindFormatWideningRgb(gpu, PL_FMT_FLOAT, wanted->num_components, 16, renderCaps);
				if (!params.format)
				{
					error = "no renderable format for plane " + std::to_string(plane);
					++failures;
					return false;
				}
				params.storable = plane == 0 && kernel >= 0 && (params.format->caps & PL_FMT_CAP_STORABLE);
				AppendNote(note, "plane " + std::to_string(plane) + ": " + (wanted->name ? wanted->name : "?") +
					" not renderable, " + (params.format->name ? params.format->name : "float") +
					(half ? " (half float: 32-bit float not renderable)" : ""));
			}
			// Kernel-matched (luma, exactly 2:1 on each re-based axis, a kernel identified).
			const bool acrossHalf = factorX < 1.0 && w * 2 == in->params.w;
			const bool downHalf = factorY < 1.0 && h * 2 == in->params.h;
			if (plane == 0 && kernel >= 0 && (factorX >= 1.0 || acrossHalf) && (factorY >= 1.0 || downHalf) &&
				(params.format->caps & PL_FMT_CAP_STORABLE))
			{
				if (!pl_tex_recreate(gpu, &textures[slot][0], &params))
				{
					error = "texture allocation failed";
					++failures;
					return false;
				}
				int inCropLo[2] = { 0, 0 };
				int inCropHi[2] = { in->params.w - 1, in->params.h - 1 };
				int outCropLo[2] = { 0, 0 };
				int outCropHi[2] = { w - 1, h - 1 };
				const float cx0 = (std::min)(source.crop.x0, source.crop.x1);
				const float cx1 = (std::max)(source.crop.x0, source.crop.x1);
				const float cy0 = (std::min)(source.crop.y0, source.crop.y1);
				const float cy1 = (std::max)(source.crop.y0, source.crop.y1);
				if (cx1 > cx0 && cy1 > cy0 &&
					(cx0 > 0.5f || cy0 > 0.5f || cx1 < static_cast<float>(in->params.w) - 0.5f || cy1 < static_cast<float>(in->params.h) - 0.5f))
				{
					inCropLo[0] = (std::max)(0, (std::min)(in->params.w - 1, static_cast<int>(std::floor(cx0 + 1e-4f))));
					inCropLo[1] = (std::max)(0, (std::min)(in->params.h - 1, static_cast<int>(std::floor(cy0 + 1e-4f))));
					inCropHi[0] = (std::max)(inCropLo[0], (std::min)(in->params.w - 1, static_cast<int>(std::ceil(cx1 - 1e-4f)) - 1));
					inCropHi[1] = (std::max)(inCropLo[1], (std::min)(in->params.h - 1, static_cast<int>(std::ceil(cy1 - 1e-4f)) - 1));
					outCropLo[0] = (std::max)(0, (std::min)(w - 1, static_cast<int>(std::floor(cx0 * factorX + 1e-4f))));
					outCropLo[1] = (std::max)(0, (std::min)(h - 1, static_cast<int>(std::floor(cy0 * factorY + 1e-4f))));
					outCropHi[0] = (std::max)(outCropLo[0], (std::min)(w - 1, static_cast<int>(std::ceil(cx1 * factorX - 1e-4f)) - 1));
					outCropHi[1] = (std::max)(outCropLo[1], (std::min)(h - 1, static_cast<int>(std::ceil(cy1 * factorY - 1e-4f)) - 1));
				}
				if (!InversePlane(gpu, dispatch, in, w, h, acrossHalf, downHalf, textures[slot][0], slot, note,
					inCropLo, inCropHi, outCropLo, outCropHi))
				{
					++failures;
					return false;
				}
				kernelUsed = true;
				result.planes[plane].texture = textures[slot][0];
				continue;
			}
			const ScalerPass::Source src = {
				in, 0.0f, 0.0f, static_cast<float>(in->params.w), static_cast<float>(in->params.h)
			};
			if (!oneAxis && separable && plane > 0)   // chroma only: a 1D Lanczos rings into black bars (luma stays polar)
			{
				// Two 1D Lanczos passes via ScalerPass (B5b): across into a temporary, then down.
				// GEM-065 / GEM-072: SelectIntermediateFormat prefers 32-bit float -> 16-bit float -> UNORM
				// with every degraded step recorded visibly in `note` so negative Lanczos lobes and >1
				// overshoot are preserved between passes without clipping.
				const auto separableFallbackCaps = static_cast<enum pl_fmt_caps>(
					PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE);
				pl_fmt tempFmt = SelectIntermediateFormat(gpu, params.format, renderCaps, separableFallbackCaps,
					plane, "separable temp", note);
				if (!tempFmt)
				{
					error = "no renderable format for plane " + std::to_string(plane) + " separable temp";
					++failures;
					return false;
				}
				ScalerPass::Settings passX;
				passX.filter.kind = ScalerKernels::Kind::Lanczos;
				passX.filter.radius = 3;
				passX.axis = ScalerPass::Axis::X;
				passX.plane = ScalerPass::Plane::Chroma;
				passX.precision = ScalerPass::Precision::Target;
				passX.targetFormat = tempFmt;
				passX.antiring = antiring;
				pl_tex tempTex = nullptr;
				if (!chromaTempPasses[plane].Apply(gpu, dispatch, src, w, in->params.h, passX, tempTex, slot))
				{
					error = "downscale pass failed: " + chromaTempPasses[plane].LastError();
					++failures;
					return false;
				}
				const ScalerPass::Source tempSrc = {
					tempTex, 0.0f, 0.0f, static_cast<float>(tempTex->params.w), static_cast<float>(tempTex->params.h)
				};
				ScalerPass::Settings passY = passX;
				passY.axis = ScalerPass::Axis::Y;
				passY.targetFormat = params.format;
				pl_tex outTex = nullptr;
				if (!scalerPasses[plane].Apply(gpu, dispatch, tempSrc, w, h, passY, outTex, slot))
				{
					error = "downscale pass failed: " + scalerPasses[plane].LastError();
					++failures;
					return false;
				}
				result.planes[plane].texture = outTex;
				continue;
			}
			// B5b: one-axis uses 1D Lanczos(3) along the re-based axis; both-axes luma (and
			// non-separable chroma) stays polar EWA Lanczos sharp, all through ScalerPass.
			ScalerPass::Settings st;
			if (oneAxis)
			{
				st.filter.kind = ScalerKernels::Kind::Lanczos;
				st.filter.radius = 3;
				st.axis = factorX < 1.0 ? ScalerPass::Axis::X : ScalerPass::Axis::Y;
			}
			else
			{
				st.filter.kind = ScalerKernels::Kind::EwaLanczosSharp;
				st.axis = ScalerPass::Axis::Both;
			}
			st.plane = plane == 0 ? ScalerPass::Plane::Luma : ScalerPass::Plane::Chroma;
			st.precision = ScalerPass::Precision::Target;
			st.targetFormat = params.format;
			st.antiring = antiring;
			pl_tex outTex = nullptr;
			if (!scalerPasses[plane].Apply(gpu, dispatch, src, w, h, st, outTex, slot))
			{
				error = "downscale pass failed: " + scalerPasses[plane].LastError();
				++failures;
				return false;
			}
			result.planes[plane].texture = outTex;
		}
		// Chroma siting (research/chroma 2026-10-24 + Wave-2 B-13/2.3.3 rounded-dimension fix):
		// scale siting shifts and active crop by the actual integer-rounded luma output/input ratio
		// (exact factorX/factorY when unrounded; prevents progressive sub-pel siting drift on odd dimensions).
		const pl_tex srcLumaTex = (source.num_planes > 0) ? source.planes[0].texture : nullptr;
		const pl_tex dstLumaTex = (result.num_planes > 0) ? result.planes[0].texture : nullptr;
		const double actualFx = (srcLumaTex && dstLumaTex && srcLumaTex->params.w > 0 && dstLumaTex->params.w > 0)
			? (static_cast<double>(dstLumaTex->params.w) / static_cast<double>(srcLumaTex->params.w)) : factorX;
		const double actualFy = (srcLumaTex && dstLumaTex && srcLumaTex->params.h > 0 && dstLumaTex->params.h > 0)
			? (static_cast<double>(dstLumaTex->params.h) / static_cast<double>(srcLumaTex->params.h)) : factorY;
		for (int plane = 0; plane < result.num_planes; ++plane)
		{
			result.planes[plane].shift_x = ChromaSiting::ShiftAfterResample(source.planes[plane].shift_x, actualFx);
			result.planes[plane].shift_y = ChromaSiting::ShiftAfterResample(source.planes[plane].shift_y, actualFy);
		}
		// The crop in the luma plane's (now re-based) pixels.
		result.crop.x0 = static_cast<float>(source.crop.x0 * factorX);
		result.crop.y0 = static_cast<float>(source.crop.y0 * factorY);
		result.crop.x1 = static_cast<float>(source.crop.x1 * factorX);
		result.crop.y1 = static_cast<float>(source.crop.y1 * factorY);
		if (!kernelUsed)
		{
			if (textures[slot][0]) pl_tex_destroy(gpu, &textures[slot][0]);
			if (inverseTemp[slot]) pl_tex_destroy(gpu, &inverseTemp[slot]);
		}
		for (int plane = 0; plane < PL_MAX_PLANES; ++plane)
			slotPlanes[slot][plane] = plane < result.num_planes ? result.planes[plane].texture : nullptr;
		out = result;
		formatNote = note;
		return true;
	}
}
