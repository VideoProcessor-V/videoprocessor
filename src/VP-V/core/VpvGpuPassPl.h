// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Shared libplacebo shader/pass helpers across VP-V modules (core/VpvGpuPassPl.h).
// Keeps texture-creation wrappers out of src/VP-V/core/ so PrivateTextureScanTests
// allow-list invariants stay strictly enforced on individual owning modules.
#pragma once

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <string>

namespace VpvGpu
{
	inline std::string Num(double v)
	{
		char s[48];
		std::snprintf(s, sizeof(s), "%.9g", v);
		std::string r = s;
		if (r.find_first_of(".eEn") == std::string::npos) r += ".0";
		return r;
	}

	inline std::string Define(const char* name, double v) { return std::string("#define ") + name + " " + Num(v) + "\n"; }
	inline std::string DefineInt(const char* name, long long v) { return std::string("#define ") + name + " " + std::to_string(v) + "\n"; }

	// const float NAME[n] = float[n](...);
	template <typename F>
	std::string ConstArray(const char* name, int n, F value)
	{
		std::string s = "const float " + std::string(name) + "[" + std::to_string(n) + "] = float[" + std::to_string(n) + "](";
		for (int i = 0; i < n; ++i)
		{
			s += Num(value(i));
			if (i + 1 < n) s += ", ";
		}
		return s + ");\n";
	}

	inline pl_fmt FloatFormatWithCaps(pl_gpu gpu, int components, enum pl_fmt_caps caps, int bits = 32)
	{
		for (int n = (std::max)(1, components); n <= 4; ++n)
			if (pl_fmt f = pl_find_fmt(gpu, PL_FMT_FLOAT, n, bits, bits, caps))
				return f;
		return nullptr;
	}

	inline pl_fmt FloatFormat(pl_gpu gpu, int components, int bits = 32)
	{
		const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE);
		return FloatFormatWithCaps(gpu, components, caps, bits);
	}

	inline pl_fmt FloatFormatLinear(pl_gpu gpu, int components, bool linear, bool allowHalfFallback = false)
	{
		const auto caps = static_cast<enum pl_fmt_caps>(
			PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | (linear ? PL_FMT_CAP_LINEAR : 0));
		if (pl_fmt f32 = FloatFormatWithCaps(gpu, components, caps, 32))
			return f32;
		return allowHalfFallback ? FloatFormatWithCaps(gpu, components, caps, 16) : nullptr;
	}

	inline pl_fmt FindFormatWideningRgb(pl_gpu gpu, enum pl_fmt_type type, int components, int bits, enum pl_fmt_caps caps)
	{
		pl_fmt f = pl_find_fmt(gpu, type, components, bits, bits, caps);
		if (!f && components == 3)
			f = pl_find_fmt(gpu, type, 4, bits, bits, caps);
		return f;
	}

	inline pl_fmt Unorm16(pl_gpu gpu, int components)
	{
		const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE);
		return pl_find_fmt(gpu, PL_FMT_UNORM, components, 16, 16, caps);
	}

	inline pl_fmt Unorm16Linear(pl_gpu gpu, int components)
	{
		const auto caps = static_cast<enum pl_fmt_caps>(
			PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_LINEAR);
		return pl_find_fmt(gpu, PL_FMT_UNORM, components, 16, 16, caps);
	}

	inline pl_fmt RawRgba8Format(pl_gpu gpu)
	{
		return pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, PL_FMT_CAP_SAMPLEABLE);
	}

	// A storable texture like `like` (at least 16 bits: a restored value is finer than an 8-bit code).
	// W23-C2-S3-M1: never demote float picture planes to UNORM (preserves BTB < 0 and WTW > 1).
	inline pl_fmt StorableLike(pl_gpu gpu, pl_fmt like, int components = 0)
	{
		const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_LINEAR);
		const int n = components > 0 ? components : (like ? like->num_components : 1);
		if (like && like->num_components == n && (like->caps & caps) == caps && like->component_depth[0] >= 16) return like;
		if (like && like->type == PL_FMT_FLOAT)
		{
			const int minDepth = like->component_depth[0] >= 32 ? 32 : 16;
			for (int c = n; c <= 4; ++c)
				if (pl_fmt f = pl_find_fmt(gpu, PL_FMT_FLOAT, c, minDepth, 32, caps))
					return f;
			for (int c = n; c <= 4; ++c)
				if (pl_fmt f = pl_find_fmt(gpu, PL_FMT_FLOAT, c, 16, 32, caps)) // PRECISION-OK: fallback only when 32-bit float storable format unavailable
					return f;
			return nullptr;
		}
		pl_fmt f = pl_find_fmt(gpu, PL_FMT_UNORM, n, 16, 16, caps);
		return f ? f : pl_find_fmt(gpu, PL_FMT_FLOAT, n, 16, 32, caps); // PRECISION-OK: float fallback when UNORM16 unavailable
	}

	inline pl_tex_params MakeRawUploadParams(int w, int h, pl_fmt fmt)
	{
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = fmt;
		tp.sampleable = true;
		tp.host_writable = true;
		return tp;
	}

	inline pl_tex_params MakeStorablePlaneParams(int w, int h, pl_fmt fmt, bool hostReadable = false, bool blitSrc = false)
	{
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = fmt;
		tp.sampleable = true;
		tp.storable = true;
		tp.blit_src = blitSrc;
		tp.host_readable = hostReadable && fmt && (fmt->caps & PL_FMT_CAP_HOST_READABLE) != 0;
		return tp;
	}

	inline bool UploadPlane(pl_gpu gpu, pl_tex tex, const void* data, size_t rowPitch)
	{
		pl_tex_transfer_params upload{};
		upload.tex = tex;
		upload.ptr = const_cast<void*>(data);
		upload.row_pitch = rowPitch;
		return pl_tex_upload(gpu, &upload);
	}

	inline pl_shader_desc Sampled(const char* name, pl_tex tex, bool linear = false)
	{
		pl_shader_desc d{};
		d.desc.name = name;
		d.desc.type = PL_DESC_SAMPLED_TEX;
		d.binding.object = tex;
		d.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
		d.binding.sample_mode = linear ? PL_TEX_SAMPLE_LINEAR : PL_TEX_SAMPLE_NEAREST;
		return d;
	}

	inline pl_shader_desc Storage(const char* name, pl_tex tex, enum pl_desc_access access = PL_DESC_ACCESS_WRITEONLY)
	{
		pl_shader_desc d{};
		d.desc.name = name;
		d.desc.type = PL_DESC_STORAGE_IMG;
		d.desc.access = access;
		d.binding.object = tex;
		return d;
	}

	inline pl_shader_var Var(const char* name, const float* value, bool dynamic = true)
	{
		return { pl_var_float(name), value, dynamic };
	}

	inline pl_shader_var VarInt(const char* name, const int* value, bool dynamic = true)
	{
		return { pl_var_int(name), value, dynamic };
	}

	inline int DispatchGroups(int size, int groupSize = 16)
	{
		return (size + groupSize - 1) / groupSize;
	}

	enum class PassStatus
	{
		Ok = 0,
		BeginFailed = 1,
		ShaderRejected = 2,
		DispatchFailed = 3,
	};

	inline PassStatus PassDetailed(pl_dispatch dispatch, const char* description, const char* header, const char* body,
		const pl_shader_desc* desc, int numDesc, const pl_shader_var* vars, int numVars, int groupsX, int groupsY,
		size_t shmem = 0, int groupW = 16, int groupH = 16, pl_timer timer = nullptr, int width = 0, int height = 0)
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
		custom.compute_shmem = shmem;
		custom.compute_group_size[0] = groupW;
		custom.compute_group_size[1] = groupH;
		pl_shader sh = pl_dispatch_begin(dispatch);
		if (!sh)
			return PassStatus::BeginFailed;
		if (!pl_shader_custom(sh, &custom))
		{
			pl_dispatch_abort(dispatch, &sh);
			return PassStatus::ShaderRejected;
		}
		pl_dispatch_compute_params compute{};
		compute.shader = &sh;
		compute.dispatch_size[0] = (std::max)(1, groupsX);
		compute.dispatch_size[1] = (std::max)(1, groupsY);
		compute.dispatch_size[2] = 1;
		compute.width = width;
		compute.height = height;
		compute.timer = timer;
		if (!pl_dispatch_compute(dispatch, &compute))
		{
			if (sh) pl_dispatch_abort(dispatch, &sh);
			return PassStatus::DispatchFailed;
		}
		return PassStatus::Ok;
	}

	inline PassStatus PassFragmentDetailed(pl_dispatch dispatch, pl_tex target, const char* description, const char* header,
		const char* body, const pl_shader_desc* desc, int numDesc, const pl_shader_var* vars, int numVars,
		pl_timer timer = nullptr)
	{
		pl_custom_shader custom{};
		custom.description = description;
		custom.header = header;
		custom.body = body;
		custom.input = PL_SHADER_SIG_NONE;
		custom.output = PL_SHADER_SIG_COLOR;
		custom.descriptors = desc;
		custom.num_descriptors = numDesc;
		custom.variables = vars;
		custom.num_variables = numVars;
		pl_shader sh = pl_dispatch_begin(dispatch);
		if (!sh)
			return PassStatus::BeginFailed;
		if (!pl_shader_custom(sh, &custom))
		{
			pl_dispatch_abort(dispatch, &sh);
			return PassStatus::ShaderRejected;
		}
		pl_dispatch_params dp{};
		dp.shader = &sh;
		dp.target = target;
		dp.timer = timer;
		if (!pl_dispatch_finish(dispatch, &dp))
		{
			if (sh) pl_dispatch_abort(dispatch, &sh);
			return PassStatus::DispatchFailed;
		}
		return PassStatus::Ok;
	}

	// One compute dispatch. group: the workgroup edge (groupW x groupH threads), groups: the grid.
	inline bool Pass(pl_dispatch dispatch, const char* description, const std::string& header, const char* body,
		const pl_shader_desc* desc, int numDesc, const pl_shader_var* vars, int numVars, int groupsX, int groupsY,
		size_t shmem = 0, int groupW = 16, int groupH = 16, pl_timer timer = nullptr)
	{
		return PassDetailed(dispatch, description, header.c_str(), body, desc, numDesc, vars, numVars,
			groupsX, groupsY, shmem, groupW, groupH, timer) == PassStatus::Ok;
	}

	inline bool Pass(pl_dispatch dispatch, const char* description, const char* header, const char* body,
		const pl_shader_desc* desc, int numDesc, const pl_shader_var* vars, int numVars, int groupsX, int groupsY,
		size_t shmem = 0, int groupW = 16, int groupH = 16, pl_timer timer = nullptr)
	{
		return PassDetailed(dispatch, description, header, body, desc, numDesc, vars, numVars,
			groupsX, groupsY, shmem, groupW, groupH, timer) == PassStatus::Ok;
	}

	// One code of the signal in the plane texture's normalised units (as texture_restore / VpDebander).
	inline double CodeUnit(pl_tex tex, const pl_bit_encoding& bits, int colorDepth)
	{
		if (!tex || !tex->params.format) return 0.0;
		const int sampleDepth = bits.sample_depth > 0 ? bits.sample_depth : tex->params.format->component_depth[0];
		if (tex->params.format->type == PL_FMT_FLOAT)
		{
			double m = 1.0;
			for (int i = 0; i < colorDepth; ++i) m *= 2.0;
			return 1.0 / (m - 1.0);
		}
		double num = 1.0, den = 1.0;
		for (int i = 0; i < bits.bit_shift; ++i) num *= 2.0;
		for (int i = 0; i < sampleDepth; ++i) den *= 2.0;
		return num / (den - 1.0);
	}
}
