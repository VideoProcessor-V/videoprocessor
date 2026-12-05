// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "NlsRetryHooks.h"

#include <DebugLog.h>

#include <algorithm>
#include <string>

namespace Vpv
{
	namespace NlsRetry
	{
		bool WithdrawHook(std::vector<const pl_hook*>& hooks, pl_render_params& params, const pl_hook* hook)
		{
			const auto found = std::find(hooks.begin(), hooks.end(), hook);
			if (found == hooks.end())
				return false;
			hooks.erase(found);
			params.hooks = hooks.empty() ? nullptr : hooks.data();
			params.num_hooks = static_cast<int>(hooks.size());
			return true;
		}

		void Hooks::Snapshot(const pl_render_params& params, const pl_hook* submittedNls)
		{
			if (!withdrewThisFrame_)
				episodeLogged_ = false;
			withdrewThisFrame_ = false;
			snapshot_.clear();
			nls_ = submittedNls;
			if (params.hooks && params.num_hooks > 0)
				snapshot_.assign(params.hooks, params.hooks + params.num_hooks);
		}

		bool Hooks::WithdrawOnly(pl_render_params& params)
		{
			if (params.hooks != nullptr || params.num_hooks != 0)
				return false;
			if (!nls_ || std::find(snapshot_.begin(), snapshot_.end(), nls_) == snapshot_.end())
				return false;
			storage_ = snapshot_;
			WithdrawHook(storage_, params, nls_);
			++withdrawals_;
			withdrewThisFrame_ = true;
			if (!episodeLogged_)
			{
				episodeLogged_ = true;
				DebugLog::Log("NLS retry: withdrew only the failed NLS hook; %d VP-V/Bill hook(s) kept",
					static_cast<int>(storage_.size()));
			}
			return true;
		}

		void Hooks::Clear()
		{
			snapshot_.clear();
			storage_.clear();
			nls_ = nullptr;
		}
	}
}
