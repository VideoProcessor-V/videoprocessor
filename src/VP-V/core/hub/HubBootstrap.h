// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <string>
#include <vector>

// Test seam (VP-V only) over the hub bootstrap registration (HubBootstrap.cpp): lets a test check the fan-out
// order the bootstrap really produced, instead of reading the order of literal strings out of the source text.
namespace HubBootstrap
{
	// The Name() of every module the bootstrap registered, in registration (= fan-out) order. Empty when
	// HubBootstrap.cpp is not linked into the image or its registration has not run (it runs at module load).
	std::vector<std::string> RegisteredModuleOrderForTest();
}
