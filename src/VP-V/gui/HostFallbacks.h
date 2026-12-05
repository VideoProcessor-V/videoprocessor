// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>

// The "Fallbacks engaged" entries owned by the GUI executable (HI-1): a fallback the dialog side decides
// (not the renderer) is a FallbackCatalog::Decision synced into this registry; VpvGui::WithHostFallbacks
// adds its entries to every poll's heading (Config status + one-time notice, Ctrl+I, crash state, bundle).
namespace HostFallbacks
{
	inline FallbackStatus::Registry& Registry()
	{
		static FallbackStatus::Registry registry;
		return registry;
	}

	// Engages or releases the entry of one decision; true when the heading changed.
	inline bool Sync(const FallbackCatalog::Decision& decision)
	{
		return FallbackCatalog::Sync(Registry(), decision);
	}
}
