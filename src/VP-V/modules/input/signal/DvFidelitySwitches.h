// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstddef>

// R2-FIX-DVFID H1: the DV metadata fidelity switches, one key each, default off (keys, docs, bodies: DvFidelity.cpp).
namespace DvFidelity
{
	struct Switches
	{
		bool l1Authority = false;
		bool l1CieY = false;
		bool l3SceneMin = false;
		bool l9Primaries = false;
		bool sceneRefreshReset = false;
		bool l5Bounds = false;
		bool msWeight = false;
		bool l8Targets = false;
		bool l8GamutMatch = false;
		bool l254Level = false;
		bool ictcpHue = false;
		bool toneChroma = false;
		bool l11Whitepoint = false;
		bool resyncRelatch = false;
		bool Any() const;
	};

	struct SwitchKey
	{
		const char* key;
		bool Switches::* member;
		const char* label;
	};

	size_t SwitchCount();   // 14
	const SwitchKey* SwitchKeys();
	Switches AllSwitchesOn();   // tests of the opt-in behaviour only; never a production default
}
