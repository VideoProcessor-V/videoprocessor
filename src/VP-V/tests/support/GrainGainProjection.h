// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P-TD E4 (ptd-spec.md): grain amplitude of a production output measured as its projection on the KNOWN grain field,
// so texture gains do not count. With input = picture + G and output = input + d:
//   b = 1 + sum(d * G) / sum(G^2)   (the grain's amplitude ratio after / source; OLS slope of d on G, plus 1)
//   se = sqrt(sum(r^2) / (n - 1) / sum(G^2)) with r = d - (b - 1) * G (the slope's standard error: the texture change and
//   the output's code rounding are uncorrelated with G and only add sampling noise; a 3 * se term is that noise's
//   3-sigma bound, derived per region, not a tolerance pick).
// Test support only.

#include <cmath>
#include <cstddef>
#include <vector>

namespace VpvTestSupport
{
	namespace GrainGainProjection
	{
		struct Rect
		{
			int x0 = 0;
			int y0 = 0;
			int x1 = 0;
			int y1 = 0;
		};

		struct GainEstimate
		{
			double gain = 0.0;
			double se = 0.0;
			size_t n = 0;
		};

		template <typename Img>
		GainEstimate ProjectGrainGain(const Img& in, const Img& out, const Img& grain, const Rect& r)
		{
			GainEstimate e;
			double sgg = 0.0;
			double sdg = 0.0;
			for (int y = r.y0; y < r.y1; ++y)
			{
				for (int x = r.x0; x < r.x1; ++x)
				{
					const size_t i = static_cast<size_t>(y) * in.w + x;
					const double g = grain.v[i];
					sgg += g * g;
					sdg += (out.v[i] - in.v[i]) * g;
					++e.n;
				}
			}
			if (!(sgg > 0.0) || e.n < 2)
				return e;
			const double slope = sdg / sgg;
			double srr = 0.0;
			for (int y = r.y0; y < r.y1; ++y)
			{
				for (int x = r.x0; x < r.x1; ++x)
				{
					const size_t i = static_cast<size_t>(y) * in.w + x;
					const double res = (out.v[i] - in.v[i]) - slope * grain.v[i];
					srr += res * res;
				}
			}
			e.gain = 1.0 + slope;
			e.se = std::sqrt(srr / static_cast<double>(e.n - 1) / sgg);
			return e;
		}

		// Pearson correlation of (a - pa) and (b - pb) over a rectangle (lag-1 grain correlation, picture removed).
		template <typename Img>
		double Corr(const Img& a, const Img& pa, const Img& b, const Img& pb, const Rect& r)
		{
			double ma = 0.0;
			double mb = 0.0;
			size_t n = 0;
			for (int y = r.y0; y < r.y1; ++y)
			{
				for (int x = r.x0; x < r.x1; ++x)
				{
					const size_t i = static_cast<size_t>(y) * a.w + x;
					ma += a.v[i] - pa.v[i];
					mb += b.v[i] - pb.v[i];
					++n;
				}
			}
			ma /= static_cast<double>(n);
			mb /= static_cast<double>(n);
			double sab = 0.0;
			double saa = 0.0;
			double sbb = 0.0;
			for (int y = r.y0; y < r.y1; ++y)
			{
				for (int x = r.x0; x < r.x1; ++x)
				{
					const size_t i = static_cast<size_t>(y) * a.w + x;
					const double da = a.v[i] - pa.v[i] - ma;
					const double db = b.v[i] - pb.v[i] - mb;
					sab += da * db;
					saa += da * da;
					sbb += db * db;
				}
			}
			return sab / std::sqrt(saa * sbb + 1e-300);
		}

		// Crop a rectangle of a row-major plane (for the visibility measurement on one tile).
		template <typename Img>
		std::vector<double> Crop(const Img& a, const Rect& r)
		{
			std::vector<double> o;
			o.reserve(static_cast<size_t>(r.x1 - r.x0) * static_cast<size_t>(r.y1 - r.y0));
			for (int y = r.y0; y < r.y1; ++y)
			{
				for (int x = r.x0; x < r.x1; ++x)
					o.push_back(a.v[static_cast<size_t>(y) * a.w + x]);
			}
			return o;
		}
	}
}
