// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Pure C++14 conversion from a native NVOF P2 FlowView (VectorEngine::FlowOf) into a
// 16-px source-grid RGBA32F motion field (vx, vy, trust, fbError_srcPx_or_neg1) in source-pixel units.
// Keeps zero GPU/libplacebo header dependencies so both Temporal Detail and unit tests
// can consume and verify it directly.

#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace VpMotion
{
	// Matches VpvSection default `dejudder_consistency_px` (2.0 engine px) used by grainSeparationHost.
	constexpr float kDefaultFlowTrustToleranceEnginePx = 2.0f;

	// Resamples a render-thread FlowView lease synchronously onto a targetBlockPx (typically 16 px)
	// source-pixel cell grid: RGBA32F = (vx_srcPx, vy_srcPx, trust_01, fbError_srcPx_or_neg1).
	// Uses per-axis enginePxToSource / enginePxToSourceY and blockSize / blockSizeY.
	// OpticalFlowTrust::FbError already outputs engine px, so .w scales by max(enginePxToSource, enginePxToSourceY)
	// into source px (never divides by extrasUnitsPerEnginePx), writing explicit -1.0f when unmeasured.
	// Fails closed (returns false) with an explicit outReason if inputs/raw vectors/CellTrust are absent
	// or if no cell has positive finite trust.
	inline bool ResampleFlowViewToRgbaField(
		const FlowView& fv,
		bool backward,
		float trustTolEnginePx,
		int srcW,
		int srcH,
		int targetBlockPx,
		std::vector<float>& outRgba,
		int& outCellsW,
		int& outCellsH,
		bool* outHasFbError = nullptr,
		const char** outReason = nullptr)
	{
		outRgba.clear();
		outCellsW = 0;
		outCellsH = 0;
		if (outHasFbError != nullptr)
			*outHasFbError = false;
		if (outReason != nullptr)
			*outReason = "";

		auto fail = [outReason](const char* why) -> bool {
			if (outReason != nullptr)
				*outReason = why;
			return false;
		};

		if (!std::isfinite(trustTolEnginePx) || trustTolEnginePx <= 0.0f)
			return fail("invalid trust tolerance");
		if (srcW <= 0 || srcH <= 0 || targetBlockPx <= 0 ||
			fv.gridW <= 0 || fv.gridH <= 0 ||
			!std::isfinite(fv.rawUnitsPerEnginePx) || fv.rawUnitsPerEnginePx <= 0.0 ||
			!std::isfinite(fv.enginePxToSource) || fv.enginePxToSource <= 0.0 ||
			!std::isfinite(fv.blockSize) || fv.blockSize <= 0.0)
		{
			return fail("invalid dimensions");
		}

		const int16_t* raw = backward ? fv.rawBackward : fv.rawForward;
		if (raw == nullptr)
			return fail(backward ? "missing raw backward" : "missing raw forward");
		const float* cellTrust = backward
			? fv.CellTrustBackward(trustTolEnginePx)
			: fv.CellTrust(trustTolEnginePx);
		if (cellTrust == nullptr)
			return fail(backward ? "missing backward cell trust" : "missing forward cell trust");

		const double ey = (std::isfinite(fv.enginePxToSourceY) && fv.enginePxToSourceY > 0.0)
			? fv.enginePxToSourceY
			: fv.enginePxToSource;
		const double stepX = fv.blockSize;
		const double stepY = (std::isfinite(fv.blockSizeY) && fv.blockSizeY > 0.0)
			? fv.blockSizeY
			: fv.blockSize;
		const double toSrcX = fv.enginePxToSource / fv.rawUnitsPerEnginePx;
		const double toSrcY = ey / fv.rawUnitsPerEnginePx;

		const float* const fbSrc = backward ? fv.fbErrorBackward : fv.fbError;
		const bool fbGridValid = fbSrc != nullptr &&
			fv.extrasCellPx > 0 &&
			fv.cellEnginePx > 0 &&
			fv.extrasCellPx == fv.cellEnginePx &&
			std::isfinite(fv.extrasUnitsPerEnginePx) && fv.extrasUnitsPerEnginePx > 0.0 &&
			std::isfinite(ey) && ey > 0.0;
		// OpticalFlowTrust::FbError already outputs engine pixels (divided by 32.0 from S10.5);
		// scale to source pixels with max(enginePxToSource, ey).
		const double fbToSrcScale = (std::max)(fv.enginePxToSource, ey);

		const int cw = (srcW + targetBlockPx - 1) / targetBlockPx;
		const int ch = (srcH + targetBlockPx - 1) / targetBlockPx;
		if (cw <= 0 || ch <= 0)
			return fail("invalid dimensions");

		const size_t totalFloats = static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4u;
		outRgba.resize(totalFloats);
		for (size_t i = 0; i < totalFloats; i += 4u)
		{
			outRgba[i + 0u] = 0.0f;
			outRgba[i + 1u] = 0.0f;
			outRgba[i + 2u] = 0.0f;
			outRgba[i + 3u] = -1.0f;
		}
		bool anyTrusted = false;
		bool anyFb = false;

		for (int cy = 0; cy < ch; ++cy)
		{
			const double sy0 = static_cast<double>(cy * targetBlockPx);
			const double sy1 = (std::min)(static_cast<double>(srcH), static_cast<double>((cy + 1) * targetBlockPx));
			const int gy0 = (std::max)(0, (std::min)(fv.gridH - 1, static_cast<int>(std::floor(sy0 / stepY))));
			const int gy1 = (std::max)(gy0, (std::min)(fv.gridH - 1, static_cast<int>(std::floor((sy1 - 1e-6) / stepY))));

			for (int cx = 0; cx < cw; ++cx)
			{
				const double sx0 = static_cast<double>(cx * targetBlockPx);
				const double sx1 = (std::min)(static_cast<double>(srcW), static_cast<double>((cx + 1) * targetBlockPx));
				const int gx0 = (std::max)(0, (std::min)(fv.gridW - 1, static_cast<int>(std::floor(sx0 / stepX))));
				const int gx1 = (std::max)(gx0, (std::min)(fv.gridW - 1, static_cast<int>(std::floor((sx1 - 1e-6) / stepX))));

				double sumW = 0.0;
				double sumVx = 0.0;
				double sumVy = 0.0;
				double fbSum = 0.0;
				double fbSumW = 0.0;
				int covered = 0;

				for (int gy = gy0; gy <= gy1; ++gy)
				{
					const size_t rowBase = static_cast<size_t>(gy) * static_cast<size_t>(fv.gridW);
					for (int gx = gx0; gx <= gx1; ++gx)
					{
						++covered;
						const size_t idx = rowBase + static_cast<size_t>(gx);
						const float tr = cellTrust[idx];
						if (!std::isfinite(tr) || tr <= 0.0f)
							continue;
						const double w = static_cast<double>((std::min)(1.0f, tr));
						const double vx = static_cast<double>(raw[idx * 2u + 0u]) * toSrcX;
						const double vy = static_cast<double>(raw[idx * 2u + 1u]) * toSrcY;
						if (!std::isfinite(vx) || !std::isfinite(vy))
							continue;
						sumW += w;
						sumVx += w * vx;
						sumVy += w * vy;
						if (fbGridValid)
						{
							const float fb = fbSrc[idx];
							if (std::isfinite(fb) && fb >= 0.0f)
							{
								fbSum += w * (static_cast<double>(fb) * fbToSrcScale);
								fbSumW += w;
							}
						}
					}
				}

				if (sumW > 0.0 && covered > 0)
				{
					const size_t outIdx = (static_cast<size_t>(cy) * static_cast<size_t>(cw) + static_cast<size_t>(cx)) * 4u;
					const double meanTrust = (std::max)(0.0, (std::min)(1.0, sumW / static_cast<double>(covered)));
					outRgba[outIdx + 0u] = static_cast<float>(sumVx / sumW);
					outRgba[outIdx + 1u] = static_cast<float>(sumVy / sumW);
					outRgba[outIdx + 2u] = static_cast<float>(meanTrust);
					if (fbSumW > 0.0)
					{
						outRgba[outIdx + 3u] = static_cast<float>(fbSum / fbSumW);
						anyFb = true;
					}
					else
					{
						outRgba[outIdx + 3u] = -1.0f;
					}
					anyTrusted = true;
				}
			}
		}

		if (!anyTrusted)
		{
			outRgba.clear();
			return fail("zero trusted cells");
		}
		outCellsW = cw;
		outCellsH = ch;
		if (outHasFbError != nullptr)
			*outHasFbError = anyFb;
		return true;
	}
}
