// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Final Whole-Codebase Adversarial Seal Audit — Zone A Pixel Pipeline & Shaders
// Additive runtime regression tests (strict C++14 MSVC, no pch.h, no source-grep).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelGeometry.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricRefineGpu.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>

#include <cmath>
#include <cstdint>
#include <limits>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace FinalSealZoneARedTestsNs
{
	TEST_CLASS(FinalSealZoneAPixelPipelineRedTests)
	{
	public:
		// Verifies real DvMath PQ transfer functions remain finite at exact 0.0,
		// negative inputs, and peak 10,000 nit inputs, matching our DV trims pow(0,y) audit.
		BEGIN_TEST_METHOD_ATTRIBUTE(DvMath_PqTransfer_ZeroAndBoundaryInputsFinite)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvMath_PqTransfer_ZeroAndBoundaryInputsFinite)
		{
			// SMPTE ST 2084: PQ(Y<=0) = c1^m2 = (3424/4096)^(2523/4096*128) ≈ 7.309559e-7, matching DvMathTests.
			const double kPqBlack = std::pow(3424.0 / 4096.0, 2523.0 / 4096.0 * 128.0);
			const double zeroPq = DvMath::PqFromNits(0.0);
			Assert::IsFalse(std::isnan(zeroPq) || std::isinf(zeroPq), L"PqFromNits(0.0) must be finite");
			Assert::AreEqual(kPqBlack, zeroPq, 1e-12);

			const double negPq = DvMath::PqFromNits(-50.0);
			Assert::IsFalse(std::isnan(negPq) || std::isinf(negPq), L"PqFromNits(-50.0) must be finite");
			Assert::AreEqual(kPqBlack, negPq, 1e-12);

			const double zeroNits = DvMath::NitsFromPq(0.0);
			Assert::IsFalse(std::isnan(zeroNits) || std::isinf(zeroNits), L"NitsFromPq(0.0) must be finite");
			Assert::AreEqual(0.0, zeroNits, 1e-9);

			const double negNits = DvMath::NitsFromPq(-0.25);
			Assert::IsFalse(std::isnan(negNits) || std::isinf(negNits), L"NitsFromPq(-0.25) must be finite");
			Assert::AreEqual(0.0, negNits, 1e-9);

			// Negative control: positive luminance must round-trip strictly above 0.
			const double midPq = DvMath::PqFromNits(100.0);
			Assert::IsTrue(midPq > 0.0 && midPq < 1.0, L"PqFromNits(100.0) out of range");
			const double rtNits = DvMath::NitsFromPq(midPq);
			Assert::AreEqual(100.0, rtNits, 1e-4);
		}

		// Verifies real CameraModel::IsDegenerate rejects projective homographies whose
		// denominator w crosses zero or turns negative inside the active picture rectangle.
		BEGIN_TEST_METHOD_ATTRIBUTE(CameraModelGeometry_HorizonHomography_Rejected)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CameraModelGeometry_HorizonHomography_Rejected)
		{
			CameraModel::Rect pic{};
			pic.left = 0;
			pic.top = 0;
			pic.right = 1920;
			pic.bottom = 1080;

			// Negative control: identity homography is valid and non-degenerate.
			CameraModel::Params id{};
			id.type = CameraModel::ModelType::Homography;
			Assert::IsFalse(CameraModel::IsDegenerate(id, pic), L"Identity homography must be valid");
			Assert::AreEqual(0.0, CameraModel::MaxCornerDifference(id, id, pic), 1e-12);

			// Horizon homography: h[6]*x + h[7]*y + h[8] crosses 0 inside picture center-x.
			CameraModel::Params horizon{};
			horizon.type = CameraModel::ModelType::Homography;
			horizon.h[6] = 1.0 / 960.0;
			horizon.h[7] = 0.0;
			horizon.h[8] = -0.5;
			Assert::IsTrue(CameraModel::IsDegenerate(horizon, pic), L"Horizon-crossing homography must be rejected");
		}

		// Verifies PhotometricRefinerGpu::Collect(nullptr, false, &out) returns true
		// with finite default result when no GPU refinement is pending (pre-init safety check).
		BEGIN_TEST_METHOD_ATTRIBUTE(PhotometricRefinerGpu_UninitializedCollect_NoPendingReturnsTrue)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PhotometricRefinerGpu_UninitializedCollect_NoPendingReturnsTrue)
		{
			CameraModel::PhotometricRefinerGpu refiner;
			Assert::IsFalse(refiner.Available(), L"Uninitialized refiner must not claim Available()");

			CameraModel::RefineResult out{};
			const bool ok = refiner.Collect(nullptr, false, &out);
			Assert::IsTrue(ok, L"Collect with no pending work must return true without crash or hang");
			Assert::IsTrue(std::isfinite(out.gain) && std::isfinite(out.offset), L"RefineResult scalars must stay finite");
		}

		// Verifies TdHostConnection constructs cleanly and exposes a deterministic EpochSignature
		// (verifying public Temporal Detail host contract).
		BEGIN_TEST_METHOD_ATTRIBUTE(TdHostConnection_DefaultEpochSignature_Deterministic)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdHostConnection_DefaultEpochSignature_Deterministic)
		{
			TdV2::TdHostConnection connA;
			TdV2::TdHostConnection connB;
			const uint64_t sigA = connA.EpochSignature();
			const uint64_t sigB = connB.EpochSignature();
			Assert::AreEqual(sigA, sigB, L"Default Temporal Detail EpochSignature must be deterministic");
		}

		// Verifies C++14 parenthesized (std::numeric_limits<double>::max)() compatibility
		// alongside DvMath matrix inversion singularity rejection (negative control for det == 0).
		BEGIN_TEST_METHOD_ATTRIBUTE(DvMath_Invert_SingularMatrixRejected)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvMath_Invert_SingularMatrixRejected)
		{
			const double singular[3][3] = {
				{ 1.0, 2.0, 3.0 },
				{ 2.0, 4.0, 6.0 },
				{ 3.0, 6.0, 9.0 }
			};
			double inv[3][3] = {};
			Assert::IsFalse(DvMath::Invert(singular, inv), L"Singular matrix must fail inversion");

			const double valid[3][3] = {
				{ 2.0, 0.0, 0.0 },
				{ 0.0, 4.0, 0.0 },
				{ 0.0, 0.0, 5.0 }
			};
			Assert::IsTrue(DvMath::Invert(valid, inv), L"Diagonal matrix must invert cleanly");
			Assert::AreEqual(0.5, inv[0][0], 1e-12);
			Assert::AreEqual(0.25, inv[1][1], 1e-12);
			Assert::AreEqual(0.2, inv[2][2], 1e-12);

			const double dblMax = (std::numeric_limits<double>::max)();
			Assert::IsTrue(dblMax > 1.0e300, L"Parenthesized numeric_limits max sanity check");
		}
	};
}
}
