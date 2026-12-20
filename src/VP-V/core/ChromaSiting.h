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
#include <limits>

namespace ChromaSiting
{
	// The plane shift after an edge-aligned resample of the picture by `factor` on that axis.
	inline float ShiftAfterResample(float shift, double factor)
	{
		return static_cast<float>(static_cast<double>(shift) * factor);
	}

	// Exact integer subsampling factor per libplacebo src/renderer.c:1870-1877:
	//   rx = (float)planeDim / lumaDim; rrx = rx >= 1 ? roundf(rx) : 1.0 / roundf(1.0 / rx);
	// Returns 1 when planeDim >= lumaDim or invalid.
	inline int SubsamplingFactor(int planeDim, int lumaDim)
	{
		if (planeDim <= 0 || lumaDim <= 0 || planeDim >= lumaDim)
			return 1;
		const float r = static_cast<float>(planeDim) / static_cast<float>(lumaDim);
		const float inv = std::roundf(static_cast<float>(1.0 / static_cast<double>(r)));
		if (!std::isfinite(inv) || static_cast<double>(inv) >= static_cast<double>((std::numeric_limits<int>::max)()))
			return lumaDim;
		return (std::max)(1, static_cast<int>(std::lround(inv)));
	}

	// Siting-aware inward active-picture half-open span [outLo, outHi) using an explicit
	// subsampling factor and clamping/sanitizing shiftLumaPx for finite arithmetic safety.
	inline void SubsampledActiveSpanForFactor(
		double lumaLo,
		double lumaHi,
		int lumaSize,
		int chromaSize,
		double factor,
		double shiftLumaPx,
		int& outLo,
		int& outHi)
	{
		if (chromaSize <= 0 || lumaSize <= 0 || !std::isfinite(factor) || factor <= 0.0)
		{
			outLo = 0;
			outHi = (std::max)(0, chromaSize);
			return;
		}
		// Match Route4k.cpp siting-shift sanitization before arithmetic and integer conversion.
		const double shift = std::isfinite(shiftLumaPx) ? (std::max)(-4.0, (std::min)(4.0, shiftLumaPx)) : 0.0;
		const double loIn = std::isfinite(lumaLo) ? lumaLo : 0.0;
		const double hiIn = std::isfinite(lumaHi) ? lumaHi : static_cast<double>(lumaSize);
		int lo = 0;
		if (loIn > 0.0)
		{
			const double loExpr = (loIn + 0.5 - shift) / factor - 0.5 - 1e-9;
			if (!std::isfinite(loExpr))
				lo = (loExpr > 0.0) ? (chromaSize - 1) : 0;
			else
				lo = static_cast<int>((std::max)(0.0, (std::min)(static_cast<double>(chromaSize - 1), std::ceil(loExpr))));
		}
		int hi = chromaSize;
		if (hiIn < static_cast<double>(lumaSize))
		{
			const double hiExpr = (hiIn - 0.5 - shift) / factor - 0.5 + 1e-9;
			if (!std::isfinite(hiExpr))
				hi = (hiExpr > 0.0) ? chromaSize : (std::min)(chromaSize, lo + 1);
			else
				hi = (std::max)(lo + 1, (std::min)(chromaSize,
					static_cast<int>((std::max)(0.0, (std::min)(static_cast<double>(chromaSize), std::floor(hiExpr) + 1.0)))));
		}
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
		const int sub = SubsamplingFactor(chromaSize, lumaSize);
		const double factor = (sub > 1)
			? static_cast<double>(sub)
			: (static_cast<double>(lumaSize) / static_cast<double>(chromaSize));
		SubsampledActiveSpanForFactor(lumaLo, lumaHi, lumaSize, chromaSize, factor, shiftLumaPx, outLo, outHi);
	}
}
