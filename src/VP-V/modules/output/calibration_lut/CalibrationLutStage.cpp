// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "CalibrationLutStage.h"

#include <DebugLog.h>
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/core/GpuAttribution.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/sampling.h>

#include <algorithm>
#include <vector>

namespace CalibrationLutStage
{
	Hook::Hook()
	{
		hook.stages = PL_HOOK_PRE_OUTPUT;
		hook.input = PL_HOOK_SIG_TEX;
		hook.priv = this;
		hook.hook = &Hook::Run;
		hook.signature = 0x5650434C4C555400ull;   // "VPCLLUT"
	}

	Hook::~Hook()
	{
		Release(nullptr);
	}

	void Hook::SetLut(const pl_custom_lut* value)
	{
		if (!value || value != lut)
		{
			slopeFallbackActive = false;
			clampedBoundarySlopes = 0;
		}
		lut = value;
	}

	unsigned long long Hook::Applied() const
	{
		return applied;
	}

	unsigned long long Hook::Failures() const
	{
		return failures;
	}

	unsigned long long Hook::SlopeApplied() const
	{
		return slopeApplied;
	}

	unsigned long long Hook::SlopeFallbacks() const
	{
		return slopeFallbacks;
	}

	bool Hook::SlopeFallbackActive() const
	{
		return slopeFallbackActive;
	}

	size_t Hook::ClampedBoundarySlopes() const
	{
		return clampedBoundarySlopes;
	}

	void Hook::Release(pl_gpu liveGpu)
	{
		failures = 0;
		if (liveGpu && liveGpu == gpu)
		{
			pl_shader_obj_destroy(&state);
			if (slopeTex)
				pl_tex_destroy(liveGpu, &slopeTex);
		}
		else
		{
			if (state || slopeTex)
				DebugLog::Log("CalibrationLutStage: dropping live GPU handles on %s (liveGpu=%p, ownerGpu=%p)",
					liveGpu ? "owner mismatch" : "teardown with null liveGpu",
					static_cast<const void*>(liveGpu),
					static_cast<const void*>(gpu));
			state = nullptr;
			slopeTex = nullptr;
		}
		slopeTex = nullptr;
		slopeLut = nullptr;
		slopeData = nullptr;
		slopeSignature = 0;
		gpu = nullptr;
		slopeFallbackActive = false;
		clampedBoundarySlopes = 0;
	}

	bool Hook::EnsureSlopeTexture(pl_gpu g)
	{
		if (gpu && gpu != g)
		{
			// SCO-S-3: old gpu may already be destroyed; forget handles without dereferencing it.
			slopeTex = nullptr;
			slopeLut = nullptr;
			slopeData = nullptr;
			slopeSignature = 0;
			state = nullptr;
		}
		gpu = g;
		// The LUT's own copy for the edge slope (pl_custom_lut keeps its texture private): as
		// ExtendedRange's late LUT restore, rgba32f, only for a LUT it can carry.
		if (!gpu || !ExtendedRange::LutCarryable(lut))
			return false;
		if (slopeTex && slopeLut == lut && slopeData == lut->data && slopeSignature == lut->signature &&
			slopeTex->params.w == lut->size[0] && slopeTex->params.h == lut->size[1] && slopeTex->params.d == lut->size[2])
			return true;
		if (slopeTex)
			pl_tex_destroy(gpu, &slopeTex);
		slopeLut = nullptr;
		ExtendedRange::CarryableLut3dUpload upload;
		if (!ExtendedRange::PrepareCarryableLut3dUpload(gpu, lut, upload))
			return false;
		slopeTex = pl_tex_create(gpu, &upload.texParams);
		if (!slopeTex)
			return false;
		slopeLut = lut;
		slopeData = lut->data;
		slopeSignature = lut->signature;
		clampedBoundarySlopes = upload.clampedBoundarySlopes;
		return true;
	}

	pl_hook_res Hook::Run(void* priv, const pl_hook_params* params)
	{
		if (!priv) { pl_hook_res none{}; none.output = PL_HOOK_SIG_NONE; return none; }
		return static_cast<Hook*>(priv)->Apply(params);
	}

	pl_hook_res Hook::Apply(const pl_hook_params* params)
	{
		const GpuAttribution::OwnerScope ownerScope("calibration_lut");
		pl_hook_res none{};
		none.output = PL_HOOK_SIG_NONE;
		if (!params || !params->tex || !lut)
			return none;
		auto failed = [this]()
		{
			++failures;
			pl_hook_res res{};
			res.failed = true;
			return res;
		};
		if (!params->dispatch || !params->get_tex)
			return failed();

		pl_shader sh = pl_dispatch_begin(params->dispatch);
		if (!sh)
			return failed();
		pl_sample_src src{};
		src.tex = params->tex;
		src.components = params->components;
		if (!pl_shader_sample_nearest(sh, &src))
		{
			pl_dispatch_abort(params->dispatch, &sh);
			return failed();
		}
		// BTB/WTW: the part outside 0..1 is kept aside (shader-globals, declared in the
		// prelude) and added back after the LUT, which clamps its input to 0..1. Bug hunt
		// 2026-10-31 F2: added through the LUT's edge slope at the clamped point, per axis, as a
		// libplacebo-stage LUT's is (ExtendedRange's late LUT restore, LutExtrapolate), so the
		// out-of-range part gets the LUT's gain and cross-channel correction too. Slope 1 (the
		// excess unchanged) only when the LUT cannot be carried (shaper matrices, a side over 256,
		// no 3D texture): counted in SlopeFallbacks().
		const bool slope = EnsureSlopeTexture(params->gpu);
		pl_custom_shader keep{};
		keep.prelude = "vec3 vp_calibration_excess;\nvec3 vp_calibration_clamped;";
		keep.body =
			"vec3 vp_cal_in = vec3(\n"
			"    (floatBitsToUint(color.r) & 0x7f800000u) != 0x7f800000u ? color.r : 0.0,\n"
			"    (floatBitsToUint(color.g) & 0x7f800000u) != 0x7f800000u ? color.g : 0.0,\n"
			"    (floatBitsToUint(color.b) & 0x7f800000u) != 0x7f800000u ? color.b : 0.0);\n"
			"vp_calibration_clamped = clamp(vp_cal_in, 0.0, 1.0);\n"
			"vp_calibration_excess = vp_cal_in - vp_calibration_clamped;\n"
			"color.rgb = vp_calibration_clamped;";
		keep.description = "VideoProcessor calibration LUT: keep the out-of-range part";
		keep.input = PL_SHADER_SIG_COLOR;
		keep.output = PL_SHADER_SIG_COLOR;
		if (!pl_shader_custom(sh, &keep))
		{
			pl_dispatch_abort(params->dispatch, &sh);
			return failed();
		}
		pl_shader_custom_lut(sh, lut, &state);
		pl_custom_shader restore{};
		const float lutMax[3] = { static_cast<float>(lut->size[0] - 1), static_cast<float>(lut->size[1] - 1),
			static_cast<float>(lut->size[2] - 1) };
		const pl_shader_var slopeVars[1] = { { pl_var_vec3("er_lut_max"), lutMax, true } };
		pl_shader_desc slopeDesc[1]{};
		if (slope)
		{
			slopeDesc[0].desc.name = "er_lut";
			slopeDesc[0].desc.type = PL_DESC_SAMPLED_TEX;
			slopeDesc[0].binding.object = slopeTex;
			slopeDesc[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			slopeDesc[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
			restore.header = ExtendedRange::LutSlopeGlsl();
			restore.descriptors = slopeDesc;
			restore.num_descriptors = 1;
			restore.variables = slopeVars;
			restore.num_variables = 1;
			restore.body =
				"color.rgb += er_lut_extrapolate_delta(vp_calibration_clamped, vp_calibration_excess);";
		}
		else
			restore.body = "color.rgb += vp_calibration_excess;";
		restore.description = "VideoProcessor calibration LUT: restore the out-of-range part";
		restore.input = PL_SHADER_SIG_COLOR;
		restore.output = PL_SHADER_SIG_COLOR;
		if (!pl_shader_custom(sh, &restore))
		{
			pl_dispatch_abort(params->dispatch, &sh);
			return failed();
		}
		pl_tex out = params->get_tex(params->priv, params->tex->params.w, params->tex->params.h);
		if (!out)
		{
			pl_dispatch_abort(params->dispatch, &sh);
			return failed();
		}
		pl_dispatch_params dispatch{};
		dispatch.shader = &sh;
		dispatch.target = out;
		if (!pl_dispatch_finish(params->dispatch, &dispatch))
			return failed();
		++applied;
		if (slope) ++slopeApplied; else ++slopeFallbacks;
		slopeFallbackActive = !slope;
		pl_hook_res res{};
		res.output = PL_HOOK_SIG_TEX;
		res.tex = out;
		res.repr = params->repr;
		res.color = params->color;
		res.components = params->components;
		res.rect = params->rect;
		return res;
	}
}
