// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Chroma siting through VP's own resampling stages (chroma investigation research/chroma
// c7564afa, 2026-10-24).
//
// libplacebo positions a subsampled chroma plane by its shift (pl_plane::shift_x / shift_y,
// in the plane's luma-relative units: -0.5 for LEFT-sited 4:2:x). A VP stage that resamples the
// whole picture by a factor with an edge-aligned mapping (the re-base, later the 4K route or a
// chroma slot) scales that offset by the same factor: keeping the old shift would move the colour
// by a fraction of a resampled luma pixel (a quarter of one at 2:1 for the re-base).
//
// Header-only, C++14.
#include <algorithm>
#include <cmath>

namespace ChromaSiting
{
	// The plane shift after an edge-aligned resample of the picture by `factor` on that axis.
	inline float ShiftAfterResample(float shift, double factor)
	{
		return static_cast<float>(static_cast<double>(shift) * factor);
	}

	// Siting-aware inward active-picture half-open span [outLo, outHi) on one subsampled chroma axis
	// (matching ChromaUpscale::ChromaRect 1:1): excludes any chroma sample sited in a cropped bar
	// while keeping uncropped frame boundaries at 0 / chromaSize.
	inline void SubsampledActiveSpan(
		double lumaLo,
		double lumaHi,
		int lumaSize,
		int chromaSize,
		double shiftLumaPx,
		int& outLo,
		int& outHi)
	{
		if (chromaSize <= 0 || lumaSize <= 0)
		{
			outLo = 0;
			outHi = (std::max)(0, chromaSize);
			return;
		}
		const double factor = static_cast<double>(lumaSize) / static_cast<double>(chromaSize);
		const int lo = (lumaLo <= 0.0) ? 0 : (std::max)(0, (std::min)(chromaSize - 1,
			static_cast<int>(std::ceil((lumaLo + 0.5 - shiftLumaPx) / factor - 0.5 - 1e-9))));
		const int hi = (lumaHi >= static_cast<double>(lumaSize)) ? chromaSize : (std::max)(lo + 1, (std::min)(chromaSize,
			static_cast<int>(std::floor((lumaHi - 0.5 - shiftLumaPx) / factor - 0.5 + 1e-9)) + 1));
		if (hi <= lo)
		{
			outLo = 0;
			outHi = chromaSize;
		}
		else
		{
			outLo = lo;
			outHi = hi;
		}
	}
}
