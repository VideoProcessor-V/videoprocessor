// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <vprenderer/NlsHookRecovery.h>

#include <cstddef>
#include <vector>

namespace Vpv
{
	namespace NlsHookRecovery
	{
		// Bug hunt 2026-10-17: withdraws `hook` from the caller-owned list and
		// points params at that list so params never refers to local storage.
		inline bool WithdrawHook(
			std::vector<const pl_hook*>& hooks,
			pl_render_params& params,
			const pl_hook* hook)
		{
			const size_t before = hooks.size();
			for (size_t i = 0; i < hooks.size();)
			{
				if (hooks[i] == hook)
					hooks.erase(hooks.begin() + static_cast<std::ptrdiff_t>(i));
				else
					++i;
			}
			params.hooks = hooks.empty() ? nullptr : hooks.data();
			params.num_hooks = static_cast<int>(hooks.size());
			return hooks.size() != before;
		}

		// Caller-owned hook list recovery: withdraws only the failed NLS hook from
		// `hooks` so `params.hooks` stays valid across the retry and post-render reads.
		template<class RebuildFallback, class Draw>
		::NlsHookRecovery::Result RenderOwned(
			pl_renderer renderer,
			pl_gpu gpu,
			const pl_frame& source,
			pl_frame& target,
			const pl_frame& fullTarget,
			pl_render_params& params,
			std::vector<const pl_hook*>& hooks,
			const pl_hook* activeNls,
			RebuildFallback rebuildFallback,
			Draw draw)
		{
			::NlsHookRecovery::Result result;
			result.rendered = draw(source, target, params);
			// VPV-FALLBACK nls-hook-recovery: errors returned in Result for caller fallback reporting
			const auto errors = pl_renderer_get_errors(renderer);
			result.errors = static_cast<unsigned>(errors.errors);
			if (!activeNls)
				return result;
			bool disabled = false;
			for (int i = 0; i < errors.num_disabled_hooks; ++i)
				disabled |= errors.disabled_hooks[i] == activeNls->signature;
			if (!disabled)
				return result;
			result.retried = true;
			result.failedSignature = activeNls->signature;
			WithdrawHook(hooks, params, activeNls);
			rebuildFallback();
			const float black[] = { 0.0f, 0.0f, 0.0f };
			pl_frame_clear(gpu, &fullTarget, black);
			result.rendered = draw(source, target, params);
			return result;
		}
	}
}
