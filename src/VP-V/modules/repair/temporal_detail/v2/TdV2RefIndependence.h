// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 - blind reference-independence score (TD-ROLES2, brief F2, 2026-11-29).
//
// Read-only scoring interface for the reference selector (package K): given the candidates' per-cell, per-band difference
// statistics against the current frame, it ranks the candidates by how much NEW (independent) error information each one
// brings, without the master. No state, no selector policy, no engine call sites: the selector calls it on statistics it
// already has.
//
// Model. Per band b and cell, d_k = X - W(ref_k) (X = the current grain-free picture, W = the warp to the current frame),
// G_jk = E[d_j d_k] over the cell's pixels. With e_0 = X - T (the current frame's own error vs the unknown truth T) and
// e_k = W(ref_k) - T: G_jk = E[e_0^2] - E[e_0 e_j] - E[e_0 e_k] + E[e_j e_k]. When the errors of j, k and the current frame
// are mutually independent, G_jk (j != k) = E[e_0^2]: the three-cornered hat. The import a candidate allows is set by
// c_j = E[e_0 d_j] = E[e_0^2] - E[e_0 e_j]; the hat estimates it from the OTHER candidates, c_j ~ hat_j = robust mean over
// k != j of G_jk. A candidate whose error is correlated with the current frame's has a small c_j relative to G_jj and earns
// little; one with independent error earns 2 w c - w^2 G_jj at w = clip(c / G_jj, 0, 1).
// Greedy blind selection: the same convex per-cell solve (SolveConvexWeights, ActiveSetExact) as the engine, with the hat
// c vector, maximised over the subset, one candidate at a time.
//
// Header-only, C++14/17, no Windows headers.
#pragma once

#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace TdV2
{
	namespace RefIndependence
	{
		// INERT interface (TD-ROLES2 step 4 scaffold): the declarations the selector will call; every score abstains (0 / empty)
		// until the blind score lands.
		enum class HatPool { Mean = 0, Median = 1 };
		struct CellGram
		{
			const double* G = nullptr;
			int n = 0;
			double pixels = 0.0;
		};
		constexpr double kMinCellPixels = 16.0;
		inline double HatC(const CellGram&, int, HatPool) { return 0.0; }
		inline double SingleGain(const CellGram&, int, HatPool) { return 0.0; }
		inline double SubsetGain(const CellGram&, const int*, int, HatPool) { return 0.0; }
		inline std::vector<int> GreedyOrder(const std::vector<CellGram>&, int, int, HatPool, std::vector<double>* = nullptr) { return {}; }
	} // namespace RefIndependence
} // namespace TdV2
