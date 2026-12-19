// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Track M2 Deep-Dive Adversarial Red-Team Tests (Scaling, Grain Separation, Deband, Repair).
// Strictly additive; NOT registered in VideoProcessor-Test.vcxproj.items.props here to avoid
// parallel .props merge conflicts across M1-M4.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/scaling/chroma_upscale/ChromaCfl.h>
#include <VP-V/modules/scaling/rebase/KernelInverse.h>
#include <VP-V/modules/scaling/shared/KernelTable.h>
#include <VP-V/modules/scaling/shared/ScalerPassFixed.h>

#include <cmath>
#include <limits>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(DeepDiveM2ScalingGrainRepairRedTests)
	{
	public:
		// M2-S-02: ChromaUpscale::Upsample must clamp invalid colorDepth (<= 0 or > 16)
		// so flat luma/chroma patches never produce NaN via eps == 0 (0/0) or float32 +Inf overflow on GPU.
		BEGIN_TEST_METHOD_ATTRIBUTE(ChromaCflInvalidColorDepthDoesNotProduceNaN)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChromaCflInvalidColorDepthDoesNotProduceNaN)
		{
			const int W = 16;
			const int H = 16;
			const int cw = 8;
			const int ch = 8;
			GrainSplit::Plane Y(W, H, 0.5);
			GrainSplit::Plane Cb(cw, ch, 0.5);
			GrainSplit::Plane Cr(cw, ch, 0.5);
			ChromaUpscale::ActiveRect full;

			const ChromaUpscale::Result rZero =
				ChromaUpscale::Upsample(Y, Cb, Cr, 0.0, 0.0, full, 0, static_cast<double>(H));
			Assert::IsTrue(rZero.cb.w == W && rZero.cb.h == H, L"Expected upsampled Cb dimensions");
			for (size_t i = 0; i < rZero.cb.v.size(); ++i)
			{
				Assert::IsTrue(std::isfinite(rZero.cb.v[i]), L"Cb must be finite when colorDepth == 0");
				Assert::IsTrue(std::isfinite(rZero.cr.v[i]), L"Cr must be finite when colorDepth == 0");
			}

			const ChromaUpscale::Result rHuge =
				ChromaUpscale::Upsample(Y, Cb, Cr, 0.0, 0.0, full, 100, static_cast<double>(H));
			Assert::IsTrue(rHuge.cb.w == W && rHuge.cb.h == H, L"Expected upsampled Cb dimensions (100-bit)");
			for (size_t i = 0; i < rHuge.cb.v.size(); ++i)
			{
				Assert::IsTrue(std::isfinite(rHuge.cb.v[i]), L"Cb must be finite when colorDepth == 100");
				Assert::IsTrue(std::isfinite(rHuge.cr.v[i]), L"Cr must be finite when colorDepth == 100");
			}
		}

		// M2-S-03: ScalerKernels::Phase must return a finite unit impulse (not NaN) when
		// the 1-D kernel weight sum is zero (e.g. polar EwaLanczosSharp).
		BEGIN_TEST_METHOD_ATTRIBUTE(KernelTablePhaseZeroSumReturnsFiniteUnitImpulse)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(KernelTablePhaseZeroSumReturnsFiniteUnitImpulse)
		{
			ScalerKernels::Spec ewa;
			ewa.kind = ScalerKernels::Kind::EwaLanczosSharp;
			ewa.radius = 0;
			ewa.blur = 1.0;

			const ScalerKernels::PhaseTaps p = ScalerKernels::Phase(ewa, 0.25);
			Assert::IsTrue(!p.taps.empty(), L"Phase taps must be non-empty");
			double sum = 0.0;
			for (size_t i = 0; i < p.taps.size(); ++i)
			{
				Assert::IsTrue(std::isfinite(p.taps[i]), L"Tap weight must be finite (pre-fix emitted NaN)");
				sum += static_cast<double>(p.taps[i]);
			}
			Assert::IsTrue(std::fabs(sum - 1.0) < 1e-6, L"Fallback unit impulse taps must sum to 1.0");
		}

		// M2-S-05: ScalerPass::FixedQ14::ClampRange must guarantee lo <= hi even when cL == cR.
		BEGIN_TEST_METHOD_ATTRIBUTE(ScalerPassFixedClampRangeMaintainsOrderedBounds)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ScalerPassFixedClampRangeMaintainsOrderedBounds)
		{
			int lo = -1;
			int hi = -1;
			ScalerPass::FixedQ14::ClampRange(4, 2, 8, 4, 4, 16, lo, hi);
			Assert::IsTrue(lo <= hi, L"ClampRange active branch must keep lo <= hi (pre-fix gave 4 > 3)");

			ScalerPass::FixedQ14::ClampRange(10, 2, 8, 16, 16, 16, lo, hi);
			Assert::IsTrue(lo <= hi, L"ClampRange right-bar branch must keep lo <= hi");
		}

		// M2-S-07: KernelInverse::FitTile must reject odd tile dimension n per its header contract.
		BEGIN_TEST_METHOD_ATTRIBUTE(KernelInverseFitTileRejectsOddDimension)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(KernelInverseFitTileRejectsOddDimension)
		{
			const int oddN = 65; // > 2 * margin (64), odd
			std::vector<float> tile(static_cast<size_t>(oddN) * static_cast<size_t>(oddN), 0.5f);
			const KernelInverse::TileFit fit = KernelInverse::FitTile(tile.data(), oddN, oddN, 1023);
			Assert::AreEqual(-1, fit.best, L"FitTile must reject odd n (pre-fix truncated to m=32)");
		}

		// M2-G-04: BandFromBase::HalfSigma must return 0.0 (not NaN) for |sigma| < 0.5,
		// and BandFromBase::Blur must return the input unchanged for +Inf sigma.
		BEGIN_TEST_METHOD_ATTRIBUTE(BandFromBaseGuardsSubHalfAndInfiniteSigma)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BandFromBaseGuardsSubHalfAndInfiniteSigma)
		{
			const double hs = VpUnit::BandFromBase::HalfSigma(0.4);
			Assert::IsTrue(std::isfinite(hs), L"HalfSigma(0.4) must not return NaN");
			Assert::AreEqual(0.0, hs, 1e-12, L"HalfSigma(0.4) must clamp negative sqrt argument to 0.0");

			const std::vector<double> input(4, 0.25);
			const double infSigma = std::numeric_limits<double>::infinity();
			const std::vector<double> out = VpUnit::BandFromBase::Blur(input, 2, 2, infSigma);
			Assert::AreEqual(input.size(), out.size(), L"Blur(+Inf) must return input unchanged");
			for (size_t i = 0; i < input.size(); ++i)
			{
				Assert::AreEqual(input[i], out[i], 1e-12, L"Blur(+Inf) element mismatch");
			}
		}
	};
}
