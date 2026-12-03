// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Compatibility forwarding shim: the Config editor's VP-V seams now live in compiled
// editor/VpvEditorLifecycle.cpp behind global-scope `struct VpvConfigEditorAccess`
// (ConfigEditorWindow.h carries only `friend struct VpvConfigEditorAccess; // VPV-HOOK`).

#include <VP-V/modules/control/config/editor/VpvConfigEditorAccess.h>

namespace Vpv
{
	inline void ConfigEditorAccess::BindFormApi(ConfigEditorWindow& window)
	{
		::VpvConfigEditorAccess::BindFormApi(window);
	}

	inline void ConfigEditorAccess::BuildVpvPages(ConfigEditorWindow& window)
	{
		::VpvConfigEditorAccess::OpenVpvDialog(window);
	}
}
