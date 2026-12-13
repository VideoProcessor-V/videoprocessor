// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// input.source_analysis/regions: the CPU reference of two owner-filled shared derivables (lead8/iface-L-B5.md sections B and C):
//   BusyShare      the S5 variant of P11: the share of "busy" pixels per consumer block (VpDebander GUARD_BODY arithmetic, moved),
//   SobelMagnitude the edge map: per-pixel 3x3 Sobel gradient magnitude of the source luma (AdaptiveDownscale's edge input, moved).
// Both are in the caller's tap units (10-bit tap codes for source planes; the VpDebander guard oracle passes normalised taps with
// thresholds in the same units); border = clamp to edge. Header-only, C++14, no Windows or
// libplacebo headers. The GLSL mirrors are the owner's lane kernel; these are the tolerance oracle and the tests' reference.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace RegionEvidence
{
	namespace BusyEdge
	{
		// One plane group: n component planes of w x h samples (row-major, tightly packed), n = 1..3.
		struct PlaneGroup
		{
			int w = 0, h = 0, n = 1;
			const float* comp[3] = { nullptr, nullptr, nullptr };
			float At(int c, int x, int y, int loX, int loY, int hiX, int hiY) const
			{
				x = (std::max)(loX, (std::min)(hiX, x));
				y = (std::max)(loY, (std::min)(hiY, y));
				return comp[c][static_cast<size_t>(y) * w + x];
			}
			float At(int c, int x, int y) const { return At(c, x, y, 0, 0, w - 1, h - 1); }
		};

		// Busy at (x, y): Laplacian |sum of the 4 neighbour differences| above lapMin, or a strict local extremum along a line
		// (h, v or a diagonal) by more than extMin on both sides; the largest over the group's components.
		inline bool IsBusy(const PlaneGroup& g, int x, int y, float lapMin, float extMin, int loX, int loY, int hiX, int hiY)
		{
			float m = 0.0f, e = 0.0f;
			for (int k = 0; k < g.n; ++k)
			{
				const float c = g.At(k, x, y, loX, loY, hiX, hiY);
				const float dw = c - g.At(k, x - 1, y, loX, loY, hiX, hiY), de = c - g.At(k, x + 1, y, loX, loY, hiX, hiY);
				const float dn = c - g.At(k, x, y - 1, loX, loY, hiX, hiY), ds = c - g.At(k, x, y + 1, loX, loY, hiX, hiY);
				const float d1 = c - g.At(k, x - 1, y - 1, loX, loY, hiX, hiY), d2 = c - g.At(k, x + 1, y + 1, loX, loY, hiX, hiY);
				const float d3 = c - g.At(k, x + 1, y - 1, loX, loY, hiX, hiY), d4 = c - g.At(k, x - 1, y + 1, loX, loY, hiX, hiY);
				const float l = std::fabs(dw + de + dn + ds);
				auto ext = [](float a, float b) { return (std::max)((std::min)(a, b), -(std::max)(a, b)); };
				const float xe = (std::max)((std::max)(ext(dw, de), ext(dn, ds)), (std::max)(ext(d1, d2), ext(d3, d4)));
				m = (std::max)(m, l);
				e = (std::max)(e, xe);
			}
			return m > lapMin || e > extMin;
		}
		inline bool IsBusy(const PlaneGroup& g, int x, int y, float lapMin, float extMin)
		{
			return IsBusy(g, x, y, lapMin, extMin, 0, 0, g.w - 1, g.h - 1);
		}

		// Cropped variant (E3b): taps clamp-replicate at active rect [x0, x1) x [y0, y1), and each cell averages over active pixels only.
		inline std::vector<float> BusyShare(const PlaneGroup& g, int block, float lapMin, float extMin, int x0, int y0, int x1, int y1)
		{
			if (g.w <= 0 || g.h <= 0 || block <= 0) return {};
			const int gw = (g.w + block - 1) / block, gh = (g.h + block - 1) / block;
			std::vector<float> out(static_cast<size_t>(gw) * gh, 0.0f);
			const int loX = (std::max)(0, (std::min)(g.w - 1, x0)), loY = (std::max)(0, (std::min)(g.h - 1, y0));
			const int hiX = (std::max)(loX, (std::min)(g.w - 1, x1 - 1)), hiY = (std::max)(loY, (std::min)(g.h - 1, y1 - 1));
			for (int by = 0; by < gh; ++by)
				for (int bx = 0; bx < gw; ++bx)
				{
					double busy = 0.0, count = 0.0;
					for (int y = (std::max)(by * block, loY); y <= (std::min)((by + 1) * block - 1, hiY); ++y)
						for (int x = (std::max)(bx * block, loX); x <= (std::min)((bx + 1) * block - 1, hiX); ++x)
						{
							busy += IsBusy(g, x, y, lapMin, extMin, loX, loY, hiX, hiY) ? 1.0 : 0.0;
							count += 1.0;
						}
					out[static_cast<size_t>(by) * gw + bx] = static_cast<float>(busy / (std::max)(count, 1.0));
				}
			return out;
		}

		// The share per block x block cell (ceil(w / block) x ceil(h / block), row-major), over in-plane pixels only.
		inline std::vector<float> BusyShare(const PlaneGroup& g, int block, float lapMin, float extMin)
		{
			return BusyShare(g, block, lapMin, extMin, 0, 0, g.w, g.h);
		}

		// The edge map: |G| = sqrt(gx^2 + gy^2), 3x3 Sobel (1,2,1 / -1,0,1), one component.
		inline std::vector<float> SobelMagnitude(const float* luma, int w, int h)
		{
			PlaneGroup g;
			g.w = w; g.h = h; g.n = 1; g.comp[0] = luma;
			std::vector<float> out(static_cast<size_t>(w) * h, 0.0f);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const float a = g.At(0, x - 1, y - 1), b = g.At(0, x, y - 1), c = g.At(0, x + 1, y - 1);
					const float d = g.At(0, x - 1, y), f = g.At(0, x + 1, y);
					const float i = g.At(0, x - 1, y + 1), j = g.At(0, x, y + 1), k = g.At(0, x + 1, y + 1);
					const float gx = (c + 2.0f * f + k) - (a + 2.0f * d + i);
					const float gy = (i + 2.0f * j + k) - (a + 2.0f * b + c);
					out[static_cast<size_t>(y) * w + x] = std::sqrt(gx * gx + gy * gy);
				}
			return out;
		}
	}
}
