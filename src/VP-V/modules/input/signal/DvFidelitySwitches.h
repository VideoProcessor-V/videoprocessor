// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// R2-FIX-DVFID H1: the DV metadata fidelity switches (one key each, default off; keys, docs and bodies in DvFidelity.cpp).
#include <cstddef>
namespace DvFidelity
{
	struct Switches
	{
		bool l1Authority = false, l1CieY = false, l3SceneMin = false, l9Primaries = false, sceneRefreshReset = false, l5Bounds = false, msWeight = false;
		bool l8Targets = false, l8GamutMatch = false, l254Level = false, ictcpHue = false, toneChroma = false, l11Whitepoint = false, resyncRelatch = false;
		bool Any() const;
	};
	struct SwitchKey { const char* key; bool Switches::* member; const char* label; };
	constexpr size_t kSwitchCount = 14;
	const SwitchKey* SwitchKeys();
	Switches AllSwitchesOn();   // tests of the opt-in behaviour only; never a production default
}
