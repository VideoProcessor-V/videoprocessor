// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD-ROLES2 (brief F2, 2026-11-29): the blind reference-independence score (TdV2RefIndependence.h). Fixtures are per-cell
// error samples with a known truth: the current frame's error e0, and candidates whose errors are independent of e0,
// correlated with it (a near copy: small difference energy, little new information) or shared with another candidate.
// The blind score sees only the candidates' differences d_k = e0 - e_k (no truth). CPU only.
//   1. An independent candidate outranks a correlated near copy, although the copy has the smaller difference energy;
//      the blind top-1 equals the truth-informed (oracle) top-1.
//   2. GreedyOrder picks the two independent candidates first, not the near copy.
//   3. With two candidates sharing one error, the median-pooled hat estimates the current frame's own error variance
//      closer than the mean-pooled hat.
//   4. One candidate only (no partner): the score abstains (gain 0, empty order).
//   5. Identical references (zero differences): empty order.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/repair/temporal_detail/v2/TdV2RefIndependence.h>

#include <cmath>
#include <random>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace TdV2RefIndependenceNs
	{
		using namespace TdV2;

		// Per-cell sample set: errors[k][p] for the current frame (k = 0) and each candidate (k = 1..n).
		struct Fixture
		{
			int n = 0;
			int cells = 0;
			int px = 0;
			std::vector<std::vector<double>> G;  // per cell, n x n sums of d_j d_k
			std::vector<std::vector<double>> cv; // per cell, sums of e0 d_k (truth-informed, oracle only)
		};

		// e_k = sum of coefficient x shared source + independent noise (sigma_k), per pixel; d_k = e0 - e_k
		Fixture Make(int cells, int px, const std::vector<std::vector<double>>& mix, const std::vector<double>& sig, unsigned seed)
		{
			// mix[k] = coefficients on the shared sources (k = 0 is the current frame), sig[k] = independent noise sigma
			Fixture f;
			f.n = static_cast<int>(mix.size()) - 1;
			f.cells = cells;
			f.px = px;
			std::mt19937 rng(seed);
			std::normal_distribution<double> nd(0.0, 1.0);
			const size_t S = mix[0].size();
			for (int c = 0; c < cells; ++c)
			{
				std::vector<double> G(static_cast<size_t>(f.n) * f.n, 0.0), cv(f.n, 0.0);
				std::vector<double> src(S), e(f.n + 1), d(f.n);
				for (int p = 0; p < px; ++p)
				{
					for (size_t s = 0; s < S; ++s) src[s] = nd(rng);
					for (int k = 0; k <= f.n; ++k)
					{
						double v = sig[k] * nd(rng);
						for (size_t s = 0; s < S; ++s) v += mix[k][s] * src[s];
						e[k] = v;
					}
					for (int k = 0; k < f.n; ++k) d[k] = e[0] - e[k + 1];
					for (int i = 0; i < f.n; ++i)
					{
						cv[i] += e[0] * d[i];
						for (int j = 0; j < f.n; ++j) G[static_cast<size_t>(i) * f.n + j] += d[i] * d[j];
					}
				}
				f.G.push_back(G);
				f.cv.push_back(cv);
			}
			return f;
		}

		std::vector<RefIndependence::CellGram> Cells(const Fixture& f)
		{
			std::vector<RefIndependence::CellGram> out;
			for (const auto& g : f.G) out.push_back(RefIndependence::CellGram{ g.data(), f.n, static_cast<double>(f.px) });
			return out;
		}

		double BlindSingle(const Fixture& f, int j, RefIndependence::HatPool pool)
		{
			double s = 0.0;
			for (const auto& cg : Cells(f)) s += RefIndependence::SingleGain(cg, j, pool);
			return s;
		}

		// truth-informed single gain: w = clip(c / G_jj, 0, 1), c from the truth
		double OracleSingle(const Fixture& f, int j)
		{
			double s = 0.0;
			for (size_t c = 0; c < f.G.size(); ++c)
			{
				const double gjj = f.G[c][static_cast<size_t>(j) * f.n + j] / f.px, cc = f.cv[c][j] / f.px;
				if (!(gjj > 0.0) || cc <= 0.0) continue;
				const double w = (std::min)(1.0, cc / gjj);
				s += (2.0 * w * cc - w * w * gjj) * f.px;
			}
			return s;
		}

		// current e0 = 1.0 x source 0 + 0.2 noise; candidates: 1 independent (sigma 1.2), 2 near copy (0.8 x source 0 + 0.3),
		// 3 independent (sigma 1.0), 4 independent (sigma 1.5)
		Fixture MixedFixture()
		{
			return Make(64, 256, { { 1.0 }, { 0.0 }, { 0.8 }, { 0.0 }, { 0.0 } }, { 0.2, 1.2, 0.3, 1.0, 1.5 }, 1234u);
		}

		TEST_CLASS(TdV2RefIndependenceTests)
		{
		public:
			TEST_METHOD(RefIndependence_IndependentBeatsNearCopy)
			{
				const Fixture f = MixedFixture();
				// the near copy has the smallest difference energy ...
				double dNear = 0.0, dInd = 0.0;
				for (const auto& g : f.G) { dNear += g[1 * f.n + 1]; dInd += g[2 * f.n + 2]; }
				Assert::IsTrue(dNear < dInd, L"fixture: the near copy must have the smaller difference energy");
				// ... but the blind score ranks the independent sigma-1.0 candidate first, like the truth-informed gain
				int bBest = -1, oBest = -1;
				double bv = -1.0, ov = -1.0;
				for (int j = 0; j < f.n; ++j)
				{
					const double b = BlindSingle(f, j, RefIndependence::HatPool::Median), o = OracleSingle(f, j);
					if (b > bv) { bv = b; bBest = j; }
					if (o > ov) { ov = o; oBest = j; }
				}
				Assert::AreEqual(oBest, bBest, L"blind top-1 must equal the oracle top-1");
				Assert::AreEqual(2, bBest, L"the independent sigma-1.0 candidate (index 2) must rank first");
				Assert::IsTrue(BlindSingle(f, 1, RefIndependence::HatPool::Median) < BlindSingle(f, 2, RefIndependence::HatPool::Median),
				               L"the near copy must score below the independent candidate");
			}

			TEST_METHOD(RefIndependence_GreedyPicksIndependentPair)
			{
				const Fixture f = MixedFixture();
				const auto ord = RefIndependence::GreedyOrder(Cells(f), f.n, 2, RefIndependence::HatPool::Median);
				Assert::IsTrue(ord.size() == 2u, L"two references chosen");
				Assert::AreEqual(2, ord[0], L"first: the independent sigma-1.0 candidate");
				Assert::AreEqual(0, ord[1], L"second: the independent sigma-1.2 candidate, not the near copy");
			}

			TEST_METHOD(RefIndependence_MedianHatRobustToSharedPartner)
			{
				// candidates 0 and 1 share source 1 (variance 1); 2 and 3 are independent; e0 variance = 1.0 + 0.0
				const Fixture f = Make(64, 256, { { 1.0, 0.0 }, { 0.0, 1.0 }, { 0.0, 1.0 }, { 0.0, 0.0 }, { 0.0, 0.0 } },
				                       { 0.0, 0.3, 0.3, 1.0, 1.0 }, 99u);
				double mean = 0.0, med = 0.0;
				for (const auto& cg : Cells(f))
				{
					mean += RefIndependence::HatC(cg, 0, RefIndependence::HatPool::Mean);
					med += RefIndependence::HatC(cg, 0, RefIndependence::HatPool::Median);
				}
				mean /= f.cells; med /= f.cells;
				const double truth = 1.0; // E[e0^2]
				Assert::IsTrue(std::fabs(med - truth) < std::fabs(mean - truth), L"median hat must be closer to E[e0^2] than the mean hat");
				Assert::IsTrue(std::fabs(med - truth) < 0.15, L"median hat within 0.15 of E[e0^2]");
			}

			TEST_METHOD(RefIndependence_NoPartnerAbstains)
			{
				const Fixture f = Make(16, 256, { { 1.0 }, { 0.0 } }, { 0.0, 1.0 }, 7u);
				Assert::AreEqual(0.0, BlindSingle(f, 0, RefIndependence::HatPool::Mean), L"one candidate: no hat, gain 0");
				Assert::IsTrue(RefIndependence::GreedyOrder(Cells(f), f.n, 2, RefIndependence::HatPool::Mean).empty(), L"one candidate: empty order");
			}

			TEST_METHOD(RefIndependence_IdenticalReferencesEmptyOrder)
			{
				Fixture f;
				f.n = 3; f.cells = 4; f.px = 256;
				for (int c = 0; c < f.cells; ++c) { f.G.push_back(std::vector<double>(9, 0.0)); f.cv.push_back(std::vector<double>(3, 0.0)); }
				Assert::IsTrue(RefIndependence::GreedyOrder(Cells(f), f.n, 2, RefIndependence::HatPool::Median).empty(), L"zero differences: empty order");
			}
		};
	}
}
