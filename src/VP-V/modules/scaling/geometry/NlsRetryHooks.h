// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <vector>

#include <libplacebo/renderer.h>

namespace Vpv
{
	namespace NlsRetry
	{
		// Removes `hook` from `hooks` and re-points params at hooks.data() (nullptr/0 for an empty list).
		// Returns false, changing nothing, when the hook is absent.
		bool WithdrawHook(std::vector<const pl_hook*>& hooks, pl_render_params& params, const pl_hook* hook);

		// Bill's NlsHookRecovery nulls params.hooks before the retry redraw, which also drops VP-V's own hooks.
		// This keeps a per-frame copy of the submitted list in VP-V-owned storage so the retry can withdraw
		// only the failed NLS hook and keep every other hook.
		class Hooks
		{
		public:
			// Called after VP-V has added its hooks to params for this frame; replaces the previous frame's snapshot.
			void Snapshot(const pl_render_params& params, const pl_hook* submittedNls);
			// Acts only when params has no hooks and a snapshot containing the NLS hook exists.
			// Params then point at Storage(). Returns true when it re-pointed params.
			bool WithdrawOnly(pl_render_params& params);
			void Clear();
			uint64_t Withdrawals() const { return withdrawals_; }
			const pl_hook* const* Storage() const { return storage_.empty() ? nullptr : storage_.data(); }

		private:
			std::vector<const pl_hook*> snapshot_;
			std::vector<const pl_hook*> storage_;
			const pl_hook* nls_ = nullptr;
			uint64_t withdrawals_ = 0;
			bool withdrewThisFrame_ = false;
			bool episodeLogged_ = false;
		};
	}
}
