// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/identity/shared/BitDepthForensics.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace BitDepthForensicsTestNs
{
	using namespace SourceIdentity::Forensics;

	struct DetRng
	{
		uint32_t state;
		explicit DetRng(uint32_t seed) : state(seed) {}
		double Uniform()
		{
			state = state * 1664525u + 1013904223u;
			return static_cast<double>(state >> 8) / 16777216.0;
		}
		int Int(int lo, int hiInclusive)
		{
			return lo + static_cast<int>(Uniform() * static_cast<double>(hiInclusive - lo + 1)) % (hiInclusive - lo + 1);
		}
		double Normal()
		{
			const double u1 = (std::max)(1e-12, Uniform());
			return std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * kPi * Uniform());
		}
	};

	static std::vector<double> MakeField(int w, int h, uint32_t seed)
	{
		DetRng rng(seed);
		std::vector<double> img(static_cast<size_t>(w) * static_cast<size_t>(h));
		for (int y = 0; y < h; ++y)
		{
			const double ny = static_cast<double>(y) / static_cast<double>(h);
			for (int x = 0; x < w; ++x)
			{
				const double nx = static_cast<double>(x) / static_cast<double>(w);
				double v = 0.08 + 0.78 * (0.65 * nx + 0.35 * ny) +
					0.06 * std::sin(2.0 * kPi * 3.0 * nx) * std::cos(2.0 * kPi * 2.0 * ny);
				if (x > w / 2 && y > h / 2)
					v += 0.03 * std::sin(2.0 * kPi * 21.0 * nx + 17.0 * ny) + 0.002 * rng.Normal();
				img[static_cast<size_t>(y) * w + x] = (std::max)(0.0, (std::min)(1.0, v));
			}
		}
		return img;
	}

	static void AccumulatePlane(const std::vector<uint16_t>& p, int w, int h, uint32_t (&hist)[1024], SmoothLatticeInput& lat)
	{
		std::memset(hist, 0, sizeof(hist));
		lat = SmoothLatticeInput{};
		for (int y = 1; y + 1 < h; ++y)
		{
			const size_t row = static_cast<size_t>(y) * w;
			for (int x = 1; x + 1 < w; ++x)
			{
				const int c = p[row + x];
				if (c >= 0 && c < 1024)
				{
					++hist[c];
					if (c != 0 && c != 16 && c != 64 && c != 940 && c != 1023)
						++lat.msbLsbTable[(c >> 8) & 3][c & 3];
				}
				const int d1x = std::abs(static_cast<int>(p[row + x + 1]) - c);
				const int gy0 = std::abs(static_cast<int>(p[row + w + x]) - static_cast<int>(p[row - w + x]));
				const int gy1 = std::abs(static_cast<int>(p[row + w + x + 1]) - static_cast<int>(p[row - w + x + 1]));
				if (d1x >= 1 && d1x <= 8 && gy0 <= 4 && gy1 <= 4)
					++lat.d1Counts[d1x - 1];
			}
		}
	}

	TEST_CLASS(BitDepthForensicsTests)
	{
	public:
		TEST_METHOD(PositivePathways_And_500SeedNegativeControls)
		{
			const int W = 640, H = 360;
			const auto base = MakeField(W, H, 1001u);
			uint32_t hist[1024];
			SmoothLatticeInput lat;

			std::vector<uint16_t> pZero(base.size()), pMsb(base.size()), pUnorm(base.size()), pGrain10(base.size());
			DetRng rng(909u);
			for (size_t i = 0; i < base.size(); ++i)
			{
				pZero[i] = static_cast<uint16_t>((16 + static_cast<int>(std::lround(base[i] * 219.0))) << 2);
				const uint32_t x8 = static_cast<uint32_t>(std::lround(base[i] * 255.0));
				pMsb[i] = static_cast<uint16_t>((x8 << 2) | (x8 >> 6));
				pUnorm[i] = static_cast<uint16_t>((x8 * 1023u + 127u) / 255u);
				pGrain10[i] = static_cast<uint16_t>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(64.0 + base[i] * 876.0 + 8.0 * rng.Normal())))));
			}
			pZero[12345] = 501u;
			AccumulatePlane(pZero, W, H, hist, lat);
			Assert::IsTrue(EvaluateCombBank(hist).detected);

			AccumulatePlane(pMsb, W, H, hist, lat);
			const auto cbMsb = EvaluateCombBank(hist);
			Assert::IsTrue(cbMsb.detected && cbMsb.origin == BitDepthOrigin::EightBitMsbRep);
			Assert::IsTrue(EvaluateSmoothStepLattice(lat, cbMsb.effectiveRungs).msbRepDetected);

			AccumulatePlane(pUnorm, W, H, hist, lat);
			const auto cbU = EvaluateCombBank(hist);
			Assert::IsTrue(cbU.detected && std::fabs(cbU.quantStepCodes - (1023.0 / 255.0)) < 0.01);

			for (uint32_t seed = 1; seed <= 500; ++seed)
			{
				DetRng cgRng(seed * 7919u);
				uint32_t cgHist[1024] = {};
				for (int k = 0; k < 20; ++k)
					cgHist[cgRng.Int(65, 939)] += static_cast<uint32_t>(500000.0 / (k + 1.0));
				Assert::IsFalse(EvaluateCombBank(cgHist).detected);
			}

			AccumulatePlane(pGrain10, W, H, hist, lat);
			const auto cbG = EvaluateCombBank(hist);
			const auto slG = EvaluateSmoothStepLattice(lat, cbG.effectiveRungs);
			Assert::IsFalse(cbG.detected || slG.stepDetected || slG.msbRepDetected);
		}
	};
} // namespace BitDepthForensicsTestNs
} // namespace Tests
