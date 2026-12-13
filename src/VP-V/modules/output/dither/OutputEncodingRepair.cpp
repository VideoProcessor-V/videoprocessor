// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>
#include <VP-V/core/GpuAttribution.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/sampling.h>

namespace OutputEncodingRepair
{
	bool DisabledBy(const pl_render_errors& errors)
	{
		if (!errors.disabled_hooks || errors.num_disabled_hooks <= 0)
			return false;
		for (int i = 0; i < errors.num_disabled_hooks; ++i)
			if (errors.disabled_hooks[i] == kSignature)
				return true;
		return false;
	}

	bool Needed(const std::vector<const pl_hook*>& hooks, const pl_render_errors* errors,
		enum pl_lut_type targetLut, const DisableLatch* latch)
	{
		if (targetLut == PL_LUT_CONVERSION)
			return false;
		if (latch && latch->Disabled())
			return false;
#if PL_API_VER >= 377
		// The VP Renderer Beta's libplacebo (master, API 377) applies the
		// output encoding after PRE_OUTPUT hooks itself: the repair would
		// encode twice (BetaGpuTests: a x0.25 PREOUTPUT probe gives 283 alone,
		// 306 with the repair). 7.360.1 still has the bug (the stable GPU test
		// PreOutputHooksKeepTheOutputEncodingWithTheRepair asserts it).
		(void)hooks;
		(void)errors;
		return false;
#else
		for (const pl_hook* hook : hooks)
		{
			if (!hook || !(hook->stages & PL_HOOK_PRE_OUTPUT) || hook->input != PL_HOOK_SIG_TEX)
				continue;
			bool disabled = false;
			if (errors && errors->disabled_hooks)
				for (int i = 0; i < errors->num_disabled_hooks; ++i)
					disabled = disabled || errors->disabled_hooks[i] == hook->signature;
			if (!disabled)
				return true;
		}
		return false;
#endif
	}

	Hook::Hook()
	{
		hook.stages = PL_HOOK_OUTPUT;
		hook.input = PL_HOOK_SIG_TEX;
		hook.priv = this;
		hook.hook = &Hook::Run;
		hook.signature = kSignature;   // "VPOUTREP"
	}

	pl_hook_res Hook::Run(void* priv, const pl_hook_params* params)
	{
		if (!priv)
		{
			pl_hook_res none{};
			none.output = PL_HOOK_SIG_NONE;
			return none;
		}
		return static_cast<Hook*>(priv)->Repair(params);
	}

	pl_hook_res Hook::Repair(const pl_hook_params* params)
	{
		const GpuAttribution::OwnerScope ownerScope("output_encoding_repair");
		pl_hook_res none{};
		none.output = PL_HOOK_SIG_NONE;
		if (!params || !params->tex) return none;
		if (!params->dispatch || !params->get_tex)
		{
			pl_hook_res failed{};
			failed.failed = true;
			return failed;
		}

		// What pass_output_target() would have done between PRE_OUTPUT and
		// OUTPUT: encode to the normalised target representation, with the
		// alpha mode left alone for images of fewer than 4 components.
		pl_color_repr repr = target;
		pl_color_repr_normalize(&repr);
		if (params->repr.alpha == repr.alpha || params->components < 4)
			repr.alpha = PL_ALPHA_NONE;

		pl_shader sh = pl_dispatch_begin(params->dispatch);
		if (!sh)
		{
			pl_hook_res failed{};
			failed.failed = true;
			return failed;
		}
		pl_sample_src src{};
		src.tex = params->tex;
		src.components = params->components;
		if (!pl_shader_sample_nearest(sh, &src))
		{
			pl_dispatch_abort(params->dispatch, &sh);
			pl_hook_res failed{};
			failed.failed = true;
			return failed;
		}
		pl_shader_encode_color(sh, &repr);
		pl_tex out = params->get_tex(params->priv, params->tex->params.w, params->tex->params.h);
		if (!out)
		{
			pl_dispatch_abort(params->dispatch, &sh);
			pl_hook_res failed{};
			failed.failed = true;
			return failed;
		}
		pl_dispatch_params dispatch{};
		dispatch.shader = &sh;
		dispatch.target = out;
		if (!pl_dispatch_finish(params->dispatch, &dispatch))
		{
			pl_hook_res failed{};
			failed.failed = true;
			return failed;
		}
		++applied;
		pl_hook_res res{};
		res.output = PL_HOOK_SIG_TEX;
		res.tex = out;
		res.repr = target;
		res.color = params->color;
		res.components = params->components;
		res.rect = params->rect;
		return res;
	}
}
