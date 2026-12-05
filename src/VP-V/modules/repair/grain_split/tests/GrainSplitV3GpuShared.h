// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-GRAIN-FASTPATH (tests): the few helpers of GrainSplitV3GpuTests.cpp another test file needs, as plain functions (defined
// there, next to the code they wrap, so the derived FP32 budget of CheckV3Bound has ONE implementation):
//   MakePlane / UploadLuma  the fixture plane (codes, 1/64-code quantised) and its r16 upload (codeUnit 64 / 65535);
//   DownloadRGBA            any sampleable texture as four floats per texel;
//   CheckAgainstCpuLaw      CheckV3Bound: one GPU product against GrainSplit::Compute at the derived FP32 budget.
#pragma once

#include <VP-V/modules/repair/grain_split/GrainSplit.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace GrainSplitV3GpuShared
{
	// The code unit of the fixture upload (10-bit codes in a 16-bit plane, 1/64-code steps).
	constexpr double kFixtureCodeUnit = 64.0 / 65535.0;

	GrainSplit::Plane MakePlane(int w, int h, uint32_t seed);
	pl_tex UploadLuma(pl_gpu gpu, const GrainSplit::Plane& y);
	std::vector<float> DownloadRGBA(pl_gpu gpu, pl_dispatch dispatch, pl_tex tex);

	struct BoundCheck
	{
		bool precondition = true;
		std::string preconditionMiss;
		size_t checked = 0, violations = 0;
		std::string firstViolation;
		double worstRatio = 0.0;
	};

	// a / b / blocks as DownloadRGBA returns them: Full a = split (s1, s2, f, base), b empty; Compact a = split A, b = split B.
	BoundCheck CheckAgainstCpuLaw(const GrainSplit::Plane& y, double scale, int B, const GrainSplit::Params& p, bool compact,
		const std::vector<float>& a, const std::vector<float>& b, const std::vector<float>& blocks);
}
