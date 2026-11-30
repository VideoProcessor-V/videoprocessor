// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// W6 fix A1 (tests-tools H1): the reference-renderer prerequisite of the identity tests (Kind::Baseline / BaselineIncompatible).
// Kept out of HardwarePrerequisites.h, which Bill test files include (check_hook_gating tu: their counted VP lines may not grow);
// only VP-V test files include this.
#pragma once

#include "HardwarePrerequisites.h"

#include <cstdint>
#include <string>

namespace HardwarePrerequisites
{
	// The reference renderer DLL named by the environment variable `envName`, for an identity test. True with `path` set
	// when the file exists and its VideoProcessorLibplaceboGetApiVersion export returns `expectedApi` (the harness
	// drives it through this build's ABI). Otherwise Kind::Baseline / Kind::BaselineIncompatible decides: a marker and
	// false, or a failure under VP_TEST_REQUIRE_HARDWARE=1 / VP_TEST_REQUIRE_ALL=1. Probes the file only (no device).
	bool BaselineRendererOrSkip(const char* test, const char* envName, uint32_t expectedApi, std::string& path);
	// Its decision without logging or failing: "" when the DLL can run (path set), else the reason, with `kind` set to
	// Kind::Baseline (no DLL) or Kind::BaselineIncompatible (other API version or no API export).
	std::string BaselineRendererProblem(const char* envName, uint32_t expectedApi, std::string& path, Kind& kind);
}
