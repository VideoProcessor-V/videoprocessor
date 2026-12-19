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
#include <clocale>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <locale.h>
#include <string>
#include <vector>

namespace VpvGpu
{
	inline std::string Num(double v)
	{
		if (!std::isfinite(v))
			return "0.0";
		if (v == 0.0)
			v = 0.0;   // canonicalize -0.0
		char s[48]{};
#if defined(_MSC_VER)
		static const _locale_t cLocale = _create_locale(LC_NUMERIC, "C");
		if (cLocale)
			_snprintf_s_l(s, sizeof(s), _TRUNCATE, "%.9g", cLocale, v);
		else
			std::snprintf(s, sizeof(s), "%.9g", v);
#else
		std::snprintf(s, sizeof(s), "%.9g", v);
#endif
		std::string r = s;
		std::replace(r.begin(), r.end(), ',', '.');
		if (r.empty() || r.find_first_of("nNiI") != std::string::npos)
			return "0.0";
		if (r.find_first_of(".eE") == std::string::npos)
			r += ".0";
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
		for (int c = n; c <= 4; ++c)
			if (pl_fmt f = pl_find_fmt(gpu, PL_FMT_UNORM, c, 16, 16, caps))
				return f;
		for (int c = n; c <= 4; ++c)
			if (pl_fmt f = pl_find_fmt(gpu, PL_FMT_FLOAT, c, 16, 32, caps)) // PRECISION-OK: float fallback when UNORM16 unavailable
				return f;
		return nullptr;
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
		size_t shmem = 0, int groupW = 16, int groupH = 16, pl_timer timer = nullptr, int width = 0, int height = 0);

	namespace Detail
	{
		inline PassStatus PassComputeRaw(pl_dispatch dispatch, const char* description, const char* header, const char* body,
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

		inline PassStatus PassFragmentRaw(pl_dispatch dispatch, pl_tex target, const char* description, const char* header,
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

		inline pl_gpu ProbeDispatchGpu(pl_dispatch dispatch)
		{
			if (!dispatch)
				return nullptr;
			pl_shader probe = pl_dispatch_begin(dispatch);
			if (!probe)
				return nullptr;
			pl_gpu gpu = nullptr;
			pl_custom_shader pc{};
			pc.description = "vpv_gpu_probe";
			pc.body = "color = vec4(0.0);";
			pc.input = PL_SHADER_SIG_NONE;
			pc.output = PL_SHADER_SIG_COLOR;
			if (pl_shader_custom(probe, &pc))
			{
				const pl_shader_res* res = pl_shader_finalize(probe);
				if (res && res->info)
					gpu = res->info->params.gpu;
			}
			pl_dispatch_abort(dispatch, &probe);
			return gpu;
		}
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

	// D3D11 hardware API contracts:
	//   - D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT = 14 CBV slots (b0..b13).
	//   - D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT             = 16 sampler slots (s0..s15; 1 per PL_DESC_SAMPLED_TEX).
	//   - D3D11_PS_CS_UAV_REGISTER_COUNT                    =  8 UAV slots (u0..u7 on Feature Level 11_0).
	// libplacebo >= 7.388 maps SPIR-V bindings directly to HLSL registers and appends its auto-UBO at
	// binding == nDescs, rejecting any compute shader with nDescs >= 14 and nVars > 0.
	constexpr int kD3D11CommonShaderCbvSlotCount = 14;
	constexpr int kD3D11CommonShaderSamplerSlotCount = 16;
	constexpr int kD3D11FeatureLevel11_0UavSlotCount = 8;
	// GLSL std430 / D3D11 raw-buffer alignment granularity (16-byte vec4 block boundary).
	constexpr size_t kStd430BlockAlignBytes = 16;
	// Initial reusable param-SSBO floor: 16 std430 vec4 slots (256 bytes) to avoid recreation churn
	// across passes with small varying parameter counts.
	constexpr size_t kMinParamSsboBytes = 16 * kStd430BlockAlignBytes;
	// Triple-buffered in-flight frame depth (backbuffer + 2 queued frames) before reusing a param-SSBO slot.
	constexpr uint64_t kParamSsboInFlightFrames = 3;
	// Upper bound on parameter-SSBO overflow passes (nDescs >= 14) per engine per frame:
	// TD v2 Luma runs up to 4 (p1_anchor_audit, p2a, p2b, p3) and Chroma up to 3 (c2a, c2b, c3); 8 gives multi-pass headroom.
	constexpr size_t kMaxParamSsboOverflowPassesPerFrame = 8;
	// Hard pool capacity ceiling: max overflow passes per frame x triple-buffered in-flight frame depth (24 slots).
	constexpr size_t kMaxParamSsboPoolSlots = kMaxParamSsboOverflowPassesPerFrame * static_cast<size_t>(kParamSsboInFlightFrames);

	// Bounded per-pass parameter SSBO pool preventing same-frame and cross-frame pl_buf_write(offset 0) hazards
	// on asynchronous D3D11 hardware command queues (e.g. back-to-back C2B -> C3 or P2A -> P2B -> P3).
	struct ParamSsboPool
	{
		struct Slot
		{
			pl_buf buf = nullptr;
			uint64_t lastFrame = 0;
		};

		std::vector<Slot> slots;
		uint64_t frameGen = 0;
		uint64_t lastRenderKey_ = UINT64_MAX;

		void BeginFrame() noexcept
		{
			++frameGen;
		}

		void BeginRenderFrame(uint64_t renderKey) noexcept
		{
			if (renderKey != lastRenderKey_)
			{
				lastRenderKey_ = renderKey;
				BeginFrame();
			}
		}

		bool AnyAllocated() const
		{
			for (const Slot& s : slots)
				if (s.buf != nullptr)
					return true;
			return false;
		}

		void Destroy(pl_gpu gpu)
		{
			if (gpu != nullptr)
			{
				for (Slot& s : slots)
				{
					if (s.buf != nullptr)
						pl_buf_destroy(gpu, &s.buf);
				}
			}
			slots.clear();
			frameGen = 0;
			lastRenderKey_ = UINT64_MAX;
		}

		void Forget()
		{
			slots.clear();
			frameGen = 0;
			lastRenderKey_ = UINT64_MAX;
		}

		pl_buf Acquire(pl_gpu gpu, size_t totalBytes)
		{
			if (gpu == nullptr)
				return nullptr;
			if (frameGen == 0)
				frameGen = 1;

			auto ensureBufSize = [&](pl_buf& buf) -> bool {
				if (buf != nullptr && buf->params.size >= totalBytes)
					return true;
				if (buf != nullptr)
					pl_buf_destroy(gpu, &buf);
				pl_buf_params bp{};
				bp.size = (std::max)(kMinParamSsboBytes, totalBytes);
				bp.storable = true;
				bp.host_writable = true;
				buf = pl_buf_create(gpu, &bp);
				return buf != nullptr;
			};

			auto trimOverflowTail = [&](const Slot* keep) {
				while (slots.size() > kMaxParamSsboPoolSlots)
				{
					Slot& tail = slots.back();
					if (&tail == keep || tail.lastFrame == frameGen)
						break;
					if (tail.buf != nullptr)
					{
						if (frameGen > tail.lastFrame && (frameGen - tail.lastFrame) < kParamSsboInFlightFrames)
							break;
						if (pl_buf_poll(gpu, tail.buf, 0))
							break;
						pl_buf_destroy(gpu, &tail.buf);
					}
					slots.pop_back();
				}
			};
			trimOverflowTail(nullptr);

			Slot* deadSlot = nullptr;
			for (Slot& s : slots)
			{
				if (s.buf == nullptr)
				{
					if (!deadSlot)
						deadSlot = &s;
					continue;
				}
				if (s.lastFrame == frameGen)
					continue;
				if (frameGen > s.lastFrame && (frameGen - s.lastFrame) < kParamSsboInFlightFrames)
					continue;
				if (pl_buf_poll(gpu, s.buf, 0))
					continue;
				if (!ensureBufSize(s.buf))
					return nullptr;
				s.lastFrame = frameGen;
				return s.buf;
			}
			if (deadSlot != nullptr)
			{
				if (!ensureBufSize(deadSlot->buf))
					return nullptr;
				deadSlot->lastFrame = frameGen;
				return deadSlot->buf;
			}
			if (slots.size() < kMaxParamSsboPoolSlots)
			{
				pl_buf created = nullptr;
				if (!ensureBufSize(created))
					return nullptr;
				slots.push_back(Slot{ created, frameGen });
				return created;
			}
			// At baseline capacity: reuse the oldest prior-frame slot once the GPU finishes reading it.
			// If every slot in the pool was already consumed in this SAME frame (> kMaxParamSsboPoolSlots
			// overflow dispatches in one frame), allocate an overflow slot rather than failing or clobbering.
			Slot* oldest = nullptr;
			for (Slot& s : slots)
			{
				if (s.buf == nullptr || s.lastFrame == frameGen)
					continue;
				if (!oldest || s.lastFrame < oldest->lastFrame)
					oldest = &s;
			}
			if (oldest == nullptr)
			{
				pl_buf created = nullptr;
				if (!ensureBufSize(created))
					return nullptr;
				slots.push_back(Slot{ created, frameGen });
				return created;
			}
			while (pl_buf_poll(gpu, oldest->buf, UINT64_MAX)) {}
			if (!ensureBufSize(oldest->buf))
				return nullptr;
			oldest->lastFrame = frameGen;
			trimOverflowTail(oldest);
			return oldest->buf;
		}
	};

	// Strided layout copy matching libplacebo's memcpy_layout semantics without linking the
	// unexported non-pl_* memcpy_layout symbol in libplacebo-388.lib.
	inline void CopyVarLayout(void* dstPtr, pl_var_layout dstLayout, const void* srcPtr, pl_var_layout srcLayout)
	{
		if (!dstPtr || !srcPtr || srcLayout.size == 0 || dstLayout.size == 0)
			return;
		auto* dst = static_cast<uint8_t*>(dstPtr) + dstLayout.offset;
		const auto* src = static_cast<const uint8_t*>(srcPtr) + srcLayout.offset;
		if (srcLayout.stride == dstLayout.stride)
		{
			std::memcpy(dst, src, (std::min)(srcLayout.size, dstLayout.size));
			return;
		}
		const size_t elemBytes = (std::min)(srcLayout.stride, dstLayout.stride);
		if (elemBytes == 0)
			return;
		size_t srcOff = 0;
		size_t dstOff = 0;
		while (srcOff < srcLayout.size && dstOff < dstLayout.size)
		{
			const size_t copyBytes = (std::min)(elemBytes, (std::min)(srcLayout.size - srcOff, dstLayout.size - dstOff));
			std::memcpy(dst + dstOff, src + srcOff, copyBytes);
			srcOff += srcLayout.stride;
			dstOff += dstLayout.stride;
		}
	}

	namespace Detail
	{
		inline bool PackParamSsboVars(const pl_shader_var* vars, int nVars,
			std::vector<pl_buffer_var>& bvars, std::vector<uint8_t>& bytes, size_t& totalBytes)
		{
			bvars.resize(static_cast<size_t>(nVars));
			size_t offset = 0;
			for (int i = 0; i < nVars; ++i)
			{
				if (vars[i].data == nullptr)
					return false;
				bvars[static_cast<size_t>(i)].var = vars[i].var;
				bvars[static_cast<size_t>(i)].layout = pl_std430_layout(offset, &vars[i].var);
				offset = bvars[static_cast<size_t>(i)].layout.offset + bvars[static_cast<size_t>(i)].layout.size;
			}
			const size_t alignMask = kStd430BlockAlignBytes - 1u;
			if (offset > (std::numeric_limits<size_t>::max)() - alignMask)
				return false;
			totalBytes = (std::max)(kStd430BlockAlignBytes, (offset + alignMask) & ~alignMask);
			bytes.assign(totalBytes, 0);
			for (int i = 0; i < nVars; ++i)
				CopyVarLayout(bytes.data(), bvars[static_cast<size_t>(i)].layout,
					vars[i].data, pl_var_host_layout(0, &vars[i].var));
			return true;
		}

		inline PassStatus DispatchDetailedWithParamSsbo(pl_gpu gpu, pl_dispatch dispatch, pl_buf ssbo,
			const char* description, const char* header, const char* body,
			const pl_shader_desc* descs, int nDescs,
			std::vector<pl_buffer_var>& bvars, const std::vector<uint8_t>& bytes,
			int gx, int gy, size_t shmem, int gw, int gh, pl_timer timer, int width = 0, int height = 0)
		{
			pl_buf_write(gpu, ssbo, 0, bytes.data(), bytes.size());

			std::vector<pl_shader_desc> extDescs(descs, descs + nDescs);
			pl_shader_desc pb{};
			pb.desc.name = "td_params";
			pb.desc.type = PL_DESC_BUF_STORAGE;
			pb.desc.access = PL_DESC_ACCESS_READONLY;
			pb.binding.object = ssbo;
			pb.buffer_vars = bvars.data();
			pb.num_buffer_vars = static_cast<int>(bvars.size());
			extDescs.push_back(pb);

			return PassComputeRaw(dispatch, description, header, body, extDescs.data(), static_cast<int>(extDescs.size()),
				nullptr, 0, gx, gy, shmem, gw, gh, timer, width, height);
		}

		inline PassStatus DispatchFragmentDetailedWithParamSsbo(pl_gpu gpu, pl_dispatch dispatch, pl_buf ssbo, pl_tex target,
			const char* description, const char* header, const char* body,
			const pl_shader_desc* descs, int nDescs,
			std::vector<pl_buffer_var>& bvars, const std::vector<uint8_t>& bytes, pl_timer timer)
		{
			pl_buf_write(gpu, ssbo, 0, bytes.data(), bytes.size());

			std::vector<pl_shader_desc> extDescs(descs, descs + nDescs);
			pl_shader_desc pb{};
			pb.desc.name = "td_params";
			pb.desc.type = PL_DESC_BUF_STORAGE;
			pb.desc.access = PL_DESC_ACCESS_READONLY;
			pb.binding.object = ssbo;
			pb.buffer_vars = bvars.data();
			pb.num_buffer_vars = static_cast<int>(bvars.size());
			extDescs.push_back(pb);

			return PassFragmentRaw(dispatch, target, description, header, body,
				extDescs.data(), static_cast<int>(extDescs.size()), nullptr, 0, timer);
		}
	}

	inline PassStatus PassFragmentDetailedWithParamSsboOverflow(pl_gpu gpu, pl_dispatch dispatch, ParamSsboPool& pool,
		pl_tex target, const char* description, const char* header, const char* body,
		const pl_shader_desc* descs, int nDescs, const pl_shader_var* vars, int nVars, pl_timer timer = nullptr)
	{
		if (nDescs < kD3D11CommonShaderCbvSlotCount || nVars <= 0 || gpu == nullptr)
			return Detail::PassFragmentRaw(dispatch, target, description, header, body, descs, nDescs, vars, nVars, timer);
		if (descs == nullptr || vars == nullptr)
			return PassStatus::DispatchFailed;

		std::vector<pl_buffer_var> bvars;
		std::vector<uint8_t> bytes;
		size_t totalBytes = 0;
		if (!Detail::PackParamSsboVars(vars, nVars, bvars, bytes, totalBytes))
			return PassStatus::DispatchFailed;

		pl_buf ssbo = pool.Acquire(gpu, totalBytes);
		if (!ssbo)
			return PassStatus::DispatchFailed;
		return Detail::DispatchFragmentDetailedWithParamSsbo(gpu, dispatch, ssbo, target, description, header, body,
			descs, nDescs, bvars, bytes, timer);
	}

	inline PassStatus PassFragmentDetailed(pl_dispatch dispatch, pl_tex target, const char* description, const char* header,
		const char* body, const pl_shader_desc* desc, int numDesc, const pl_shader_var* vars, int numVars,
		pl_timer timer = nullptr)
	{
		if (numDesc < kD3D11CommonShaderCbvSlotCount || numVars <= 0)
			return Detail::PassFragmentRaw(dispatch, target, description, header, body, desc, numDesc, vars, numVars, timer);
		if (desc == nullptr || vars == nullptr)
			return PassStatus::DispatchFailed;
		pl_gpu gpu = Detail::ProbeDispatchGpu(dispatch);
		if (!gpu)
			return Detail::PassFragmentRaw(dispatch, target, description, header, body, desc, numDesc, vars, numVars, timer);

		std::vector<pl_buffer_var> bvars;
		std::vector<uint8_t> bytes;
		size_t totalBytes = 0;
		if (!Detail::PackParamSsboVars(vars, numVars, bvars, bytes, totalBytes))
			return PassStatus::DispatchFailed;

		pl_buf_params bp{};
		bp.size = (std::max)(kMinParamSsboBytes, totalBytes);
		bp.storable = true;
		bp.host_writable = true;
		pl_buf ssbo = pl_buf_create(gpu, &bp);
		if (!ssbo)
			return PassStatus::DispatchFailed;
		const PassStatus st = Detail::DispatchFragmentDetailedWithParamSsbo(gpu, dispatch, ssbo, target,
			description, header, body, desc, numDesc, bvars, bytes, timer);
		pl_buf_destroy(gpu, &ssbo);
		return st;
	}

	inline PassStatus PassDetailed(pl_dispatch dispatch, const char* description, const char* header, const char* body,
		const pl_shader_desc* desc, int numDesc, const pl_shader_var* vars, int numVars, int groupsX, int groupsY,
		size_t shmem, int groupW, int groupH, pl_timer timer, int width, int height)
	{
		if (numDesc < kD3D11CommonShaderCbvSlotCount || numVars <= 0)
			return Detail::PassComputeRaw(dispatch, description, header, body, desc, numDesc, vars, numVars,
				groupsX, groupsY, shmem, groupW, groupH, timer, width, height);
		if (desc == nullptr || vars == nullptr)
			return PassStatus::DispatchFailed;
		pl_gpu gpu = Detail::ProbeDispatchGpu(dispatch);
		if (!gpu)
			return Detail::PassComputeRaw(dispatch, description, header, body, desc, numDesc, vars, numVars,
				groupsX, groupsY, shmem, groupW, groupH, timer, width, height);

		std::vector<pl_buffer_var> bvars;
		std::vector<uint8_t> bytes;
		size_t totalBytes = 0;
		if (!Detail::PackParamSsboVars(vars, numVars, bvars, bytes, totalBytes))
			return PassStatus::DispatchFailed;

		pl_buf_params bp{};
		bp.size = (std::max)(kMinParamSsboBytes, totalBytes);
		bp.storable = true;
		bp.host_writable = true;
		pl_buf ssbo = pl_buf_create(gpu, &bp);
		if (!ssbo)
			return PassStatus::DispatchFailed;
		const PassStatus st = Detail::DispatchDetailedWithParamSsbo(gpu, dispatch, ssbo, description, header, body,
			desc, numDesc, bvars, bytes, groupsX, groupsY, shmem, groupW, groupH, timer, width, height);
		pl_buf_destroy(gpu, &ssbo);
		return st;
	}

	// Compute dispatch that spills shader variables into a readonly std430 SSBO (D3D11 raw SRV slot,
	// max 128) whenever nDescs >= kD3D11CommonShaderCbvSlotCount so libplacebo's auto-UBO never
	// exceeds D3D11's 14 CBV register slots. Preserves GLSL shader text and pass-cache hits 1:1.
	inline PassStatus PassDetailedWithParamSsboOverflow(pl_gpu gpu, pl_dispatch dispatch, pl_buf& paramSsbo,
		const char* description, const char* header, const char* body,
		const pl_shader_desc* descs, int nDescs, const pl_shader_var* vars, int nVars,
		int gx, int gy, size_t shmem = 0, int gw = 16, int gh = 16, pl_timer timer = nullptr, int width = 0, int height = 0)
	{
		if (nDescs < kD3D11CommonShaderCbvSlotCount || nVars <= 0 || gpu == nullptr)
			return Detail::PassComputeRaw(dispatch, description, header, body, descs, nDescs, vars, nVars, gx, gy, shmem, gw, gh, timer, width, height);
		if (descs == nullptr || vars == nullptr)
			return PassStatus::DispatchFailed;

		std::vector<pl_buffer_var> bvars;
		std::vector<uint8_t> bytes;
		size_t totalBytes = 0;
		if (!Detail::PackParamSsboVars(vars, nVars, bvars, bytes, totalBytes))
			return PassStatus::DispatchFailed;

		if (!paramSsbo || paramSsbo->params.size < totalBytes || pl_buf_poll(gpu, paramSsbo, 0))
		{
			pl_buf_destroy(gpu, &paramSsbo);
			pl_buf_params bp{};
			bp.size = (std::max)(kMinParamSsboBytes, totalBytes);
			bp.storable = true;
			bp.host_writable = true;
			paramSsbo = pl_buf_create(gpu, &bp);
			if (!paramSsbo)
				return PassStatus::DispatchFailed;
		}
		return Detail::DispatchDetailedWithParamSsbo(gpu, dispatch, paramSsbo, description, header, body,
			descs, nDescs, bvars, bytes, gx, gy, shmem, gw, gh, timer, width, height);
	}

	inline PassStatus PassDetailedWithParamSsboOverflow(pl_gpu gpu, pl_dispatch dispatch, ParamSsboPool& pool,
		const char* description, const char* header, const char* body,
		const pl_shader_desc* descs, int nDescs, const pl_shader_var* vars, int nVars,
		int gx, int gy, size_t shmem = 0, int gw = 16, int gh = 16, pl_timer timer = nullptr, int width = 0, int height = 0)
	{
		if (nDescs < kD3D11CommonShaderCbvSlotCount || nVars <= 0 || gpu == nullptr)
			return Detail::PassComputeRaw(dispatch, description, header, body, descs, nDescs, vars, nVars, gx, gy, shmem, gw, gh, timer, width, height);
		if (descs == nullptr || vars == nullptr)
			return PassStatus::DispatchFailed;

		std::vector<pl_buffer_var> bvars;
		std::vector<uint8_t> bytes;
		size_t totalBytes = 0;
		if (!Detail::PackParamSsboVars(vars, nVars, bvars, bytes, totalBytes))
			return PassStatus::DispatchFailed;

		pl_buf ssbo = pool.Acquire(gpu, totalBytes);
		if (!ssbo)
			return PassStatus::DispatchFailed;
		return Detail::DispatchDetailedWithParamSsbo(gpu, dispatch, ssbo, description, header, body,
			descs, nDescs, bvars, bytes, gx, gy, shmem, gw, gh, timer, width, height);
	}

	inline bool PassWithParamSsboOverflow(pl_gpu gpu, pl_dispatch dispatch, pl_buf& paramSsbo,
		const char* description, const std::string& header, const char* body,
		const pl_shader_desc* descs, int nDescs, const pl_shader_var* vars, int nVars,
		int gx, int gy, size_t shmem = 0, int gw = 16, int gh = 16, pl_timer timer = nullptr)
	{
		return PassDetailedWithParamSsboOverflow(gpu, dispatch, paramSsbo, description, header.c_str(), body,
			descs, nDescs, vars, nVars, gx, gy, shmem, gw, gh, timer) == PassStatus::Ok;
	}

	inline bool PassWithParamSsboOverflow(pl_gpu gpu, pl_dispatch dispatch, ParamSsboPool& pool,
		const char* description, const std::string& header, const char* body,
		const pl_shader_desc* descs, int nDescs, const pl_shader_var* vars, int nVars,
		int gx, int gy, size_t shmem = 0, int gw = 16, int gh = 16, pl_timer timer = nullptr)
	{
		return PassDetailedWithParamSsboOverflow(gpu, dispatch, pool, description, header.c_str(), body,
			descs, nDescs, vars, nVars, gx, gy, shmem, gw, gh, timer) == PassStatus::Ok;
	}

	// One code of the signal in the plane texture's normalised units (as texture_restore / VpDebander).
	// When a bit-encoded UNORM plane (bits.sample_depth in [1, 16], e.g. P010 {16,10,6}, LSB-aligned {16,10,0},
	// or 8-bit {8,8,0}) is resampled or widened into a float texture without clearing repr.bits, texel
	// magnitudes preserve the raw UNORM domain 2^bit_shift / (2^sample_depth - 1) per signal LSB.
	// Anchor {sample_depth, color_depth} from pre-widened Plane 0 (luma / single-plane RGB) without mutating
	// bit_shift so downstream VpvGpu::CodeUnit / ChromaCflGpu / libplacebo never see sample_depth == 0 after
	// 8-bit UNORM planes are widened to 16-bit UNORM or float textures.
	inline void AnchorOutputFrameBitEncoding(const pl_tex srcPlane0Tex, pl_bit_encoding& ioBits) noexcept
	{
		if (ioBits.sample_depth <= 0 && srcPlane0Tex != nullptr && srcPlane0Tex->params.format != nullptr &&
			srcPlane0Tex->params.format->type == PL_FMT_UNORM && srcPlane0Tex->params.format->component_depth[0] > 0)
		{
			ioBits.sample_depth = srcPlane0Tex->params.format->component_depth[0];
			if (ioBits.color_depth <= 0)
				ioBits.color_depth = ioBits.sample_depth;
		}
	}

	// Native float planes without a UNORM sample_depth (bits.sample_depth == 0 or > 16, e.g. FP32 container
	// sample_depth == 32, matching GLV-06) remain normalized [0, 1] -> 1/(2^colorDepth - 1).
	inline double CodeUnit(pl_tex tex, const pl_bit_encoding& bits, int colorDepth)
	{
		if (!tex || !tex->params.format) return 0.0;
		if (tex->params.format->type == PL_FMT_FLOAT)
		{
			if (colorDepth <= 0)
				return 0.0;
			if (bits.sample_depth > 0 && bits.sample_depth <= 16)
			{
				const int clampedShift = (std::max)(-64, (std::min)(bits.bit_shift, 64));
				const double num = std::ldexp(1.0, clampedShift);
				const double den = std::ldexp(1.0, bits.sample_depth);
				return den > 1.0 ? num / (den - 1.0) : 0.0;
			}
			const double m = std::ldexp(1.0, (std::min)(colorDepth, 64));
			return m > 1.0 ? 1.0 / (m - 1.0) : 0.0;
		}
		const int sampleDepth = bits.sample_depth > 0 ? bits.sample_depth : tex->params.format->component_depth[0];
		if (sampleDepth <= 0)
			return 0.0;
		const int clampedShift = (std::max)(-64, (std::min)(bits.bit_shift, 64));
		const double num = std::ldexp(1.0, clampedShift);
		const double den = std::ldexp(1.0, (std::min)(sampleDepth, 64));
		return den > 1.0 ? num / (den - 1.0) : 0.0;
	}
}
