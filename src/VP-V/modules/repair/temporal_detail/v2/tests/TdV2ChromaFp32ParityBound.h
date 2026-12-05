// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 tests: the OD-26 derived CPU (FP64) vs GPU (FP32) chroma output parity bound, shared by
// TdV2GpuWarpTests.cpp (P-TD2 D2-tol) and TdV2Ptd2D1Tests.cpp (P-TD2 D1). Test-only header.
#pragma once

#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace Tests
{
namespace TdV2ChromaParity
{
	using namespace TdV2;

	// P-TD2 D2 (OD-26): derived CPU (FP64) vs GPU (FP32) chroma output parity bound. RESTATED (not copied) from the P6
	// tests writer's DerivedChromaFp32ParityBound (TdV2P6OracleTests.cpp, branch claude/p6-td-tests 449571e30), which is
	// not on this base; same inputs, same formula. Owner OD-26 quotes it as ~4.0e-3 (4:2:0) / 5.4e-3 (4:2:2) codes.
	// Probabilistic FP32 rounding model (Higham): independent roundings, |e| <= u|x|, variance (u|x|)^2 / 3, u = 2^-24.
	//   (a) band evaluation, BandFromBase taps (sigmaFine 1.0, sigmaBase 2.5, radius ceil(3 sigma)): L = G_base (2 tB
	//       adds), M = G_fine - G_base (2 tF + 2 tB), H = x - G_fine (2 tF + 1); positive normalised taps keep every partial
	//       sum <= maxAbs. C3 forms diff = cur - ref (variance x2); the convex solve and corner mix keep sum_k w <= 1.
	//   (b) |band diff| ceiling D = 2 (1 + 1.5625) range / 2 (Catmull-Rom 2D L1 1.25^2 = 1.5625; band filter L1 <= 2).
	//   (c) C3 accumulation: 3 bands x 4 corners x K refs + 3 band sums, each |term| <= D.
	//   (d) weights: FP32 pooled moments of n samples (n = coded px per cell x pool window), first-order dw * D.
	//   (e) final FP32 store and FP32 upload of every input sample (2 roundings at maxAbs).
	// bound = z * sqrt(var_a + var_c + var_d + var_e), z = 6 (P(|e| > 6 sd) ~ 2e-9 per compared value).
	// Huber is C0 at its knee (taper k / diffSq = 1 there), so a knee-side rounding flip is inside the same bound.
	// ---------------------------------------------------------------------------------------------------------------
	constexpr double kFp32UnitRoundoff = 5.9604644775390625e-8;   // 2^-24 (IEEE binary32, round to nearest)
	constexpr double kFp32TailZ = 6.0;
	constexpr double kCatmullRom2dL1 = 1.5625;                    // (|-1/16| + 9/16 + 9/16 + |-1/16|)^2

	struct ChromaPlaneStats
	{
		double maxAbs = 0.0;
		double range = 0.0;
	};

	inline ChromaPlaneStats ChromaStatsOf(const std::vector<const TdV2Plane*>& planes)
	{
		double lo = std::numeric_limits<double>::infinity();
		double hi = -std::numeric_limits<double>::infinity();
		for (const TdV2Plane* p : planes)
		{
			for (double v : p->v)
			{
				lo = (std::min)(lo, v);
				hi = (std::max)(hi, v);
			}
		}
		ChromaPlaneStats s;
		s.maxAbs = (std::max)(std::fabs(lo), std::fabs(hi));
		s.range = hi - lo;
		return s;
	}

	// Coded samples feeding one cell's pooled moments: coded px per luma cell x the largest band pooling window.
	inline int ChromaPooledCellSamples(const Config& cfg, int cSubX, int cSubY)
	{
		const int cellPx = cfg.cellPx > 0 ? cfg.cellPx : kCanonicalBlockPx;
		int maxR = 0;
		for (int b = 0; b < 3; ++b)
			maxR = (std::max)(maxR, cfg.PoolRadiusForBand(b));
		const int win = 2 * maxR + 1;
		return (cellPx / cSubX) * (cellPx / cSubY) * win * win;
	}

	inline double DerivedChromaFp32ParityBound(int refK, const ChromaPlaneStats& st, int pooledSamples)
	{
		const double u = kFp32UnitRoundoff;
		const auto tapsF = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
		const auto tapsB = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaBase, 3.0, true, 0.0);
		const double tF = static_cast<double>(tapsF.size());
		const double tB = static_cast<double>(tapsB.size());
		const double nBandOps = (2.0 * tB) + (2.0 * tF + 2.0 * tB) + (2.0 * tF + 1.0);
		const double unitVar = (u * st.maxAbs) * (u * st.maxAbs) / 3.0;
		const double bandDiffMax = 2.0 * (1.0 + kCatmullRom2dL1) * st.range / 2.0;
		const double varBands = 2.0 * nBandOps * unitVar;
		const double nC3 = static_cast<double>(3 * 4 * refK + 3);
		const double varC3 = nC3 * (u * bandDiffMax) * (u * bandDiffMax) / 3.0;
		const double varWeights = static_cast<double>(pooledSamples) * (u * bandDiffMax) * (u * bandDiffMax) / 3.0;
		const double varStoreAndUpload = 2.0 * unitVar;
		return kFp32TailZ * std::sqrt(varBands + varC3 + varWeights + varStoreAndUpload);
	}
} // namespace TdV2ChromaParity
} // namespace Tests
