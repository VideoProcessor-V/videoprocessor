// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Pure C++14 conversion from a native NVOF P2 FlowView (VectorEngine::FlowOf) into a
// 16-px source-grid RGBA32F motion field (vx, vy, trust, 0.0f) in source-pixel units.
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
	// source-pixel cell grid. Uses per-axis enginePxToSource / enginePxToSourceY and blockSize / blockSizeY.
	// Fails closed (returns false) if the requested direction's raw vectors or CellTrust memo are absent,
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
		int& outCellsH)
	{
		outRgba.clear();
		outCellsW = 0;
		outCellsH = 0;

		if (srcW <= 0 || srcH <= 0 || targetBlockPx <= 0 ||
			!std::isfinite(trustTolEnginePx) || trustTolEnginePx <= 0.0f ||
			fv.gridW <= 0 || fv.gridH <= 0 ||
			!std::isfinite(fv.rawUnitsPerEnginePx) || fv.rawUnitsPerEnginePx <= 0.0 ||
			!std::isfinite(fv.enginePxToSource) || fv.enginePxToSource <= 0.0 ||
			!std::isfinite(fv.blockSize) || fv.blockSize <= 0.0)
		{
			return false;
		}

		const int16_t* raw = backward ? fv.rawBackward : fv.rawForward;
		const float* cellTrust = backward
			? fv.CellTrustBackward(trustTolEnginePx)
			: fv.CellTrust(trustTolEnginePx);
		if (raw == nullptr || cellTrust == nullptr)
			return false;

		const double ey = (std::isfinite(fv.enginePxToSourceY) && fv.enginePxToSourceY > 0.0)
			? fv.enginePxToSourceY
			: fv.enginePxToSource;
		const double stepX = fv.blockSize;
		const double stepY = (std::isfinite(fv.blockSizeY) && fv.blockSizeY > 0.0)
			? fv.blockSizeY
			: fv.blockSize;
		const double toSrcX = fv.enginePxToSource / fv.rawUnitsPerEnginePx;
		const double toSrcY = ey / fv.rawUnitsPerEnginePx;

		const int cw = (srcW + targetBlockPx - 1) / targetBlockPx;
		const int ch = (srcH + targetBlockPx - 1) / targetBlockPx;
		if (cw <= 0 || ch <= 0)
			return false;

		outRgba.assign(static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4u, 0.0f);
		bool anyTrusted = false;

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
					}
				}

				if (sumW > 0.0 && covered > 0)
				{
					const size_t outIdx = (static_cast<size_t>(cy) * static_cast<size_t>(cw) + static_cast<size_t>(cx)) * 4u;
					const double meanTrust = (std::max)(0.0, (std::min)(1.0, sumW / static_cast<double>(covered)));
					outRgba[outIdx + 0u] = static_cast<float>(sumVx / sumW);
					outRgba[outIdx + 1u] = static_cast<float>(sumVy / sumW);
					outRgba[outIdx + 2u] = static_cast<float>(meanTrust);
					outRgba[outIdx + 3u] = 0.0f;
					anyTrusted = true;
				}
			}
		}

		if (!anyTrusted)
		{
			outRgba.clear();
			return false;
		}
		outCellsW = cw;
		outCellsH = ch;
		return true;
	}
}
