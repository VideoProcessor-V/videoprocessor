// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

// Camera consumers, lane A (T14): the rendered-warp VectorField pass's camera variant of the to-next body and its camera header.
// CPU only (ForTest accessors; the shader run is VectorFieldCameraGpuTests).
#include <VP-V/modules/motion/consumers/RenderedWarp.h>
#include <VP-V/tests/CameraShaderTextSupport.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(VectorFieldCameraTests)
	{
	public:
		TEST_METHOD(BaseBodyHasNoCameraTokenAndKeepsTodaysBranch)
		{
			const std::string base = DejudderRendered::FieldBodyTextForTest(false);
			Assert::IsFalse(base.empty());
			Assert::IsFalse(CameraShaderText::HasAnyCameraToken(base), L"camera off: the body is today's");
			Assert::IsTrue(CameraShaderText::Has(base, "if (!held && field_vector(rw_source(p), v)) {"));
		}

		TEST_METHOD(BaseBodyIsPinnedToThePreCameraText)
		{
			const std::string base = DejudderRendered::FieldBodyTextForTest(false);
			Assert::AreEqual(size_t(1205), CameraShaderText::StrippedSize(base), L"camera off: today's VectorField body, same length as at dbbef8c07");
			Assert::IsTrue(0xe07f21c9ccfa799aULL == CameraShaderText::Fnv1a64(base), L"camera off: byte-identical to the pre-camera body (and so the pass key)");
		}

		TEST_METHOD(CameraBodyBuiltAndNeverOverridesACutHold)
		{
			const std::string camera = DejudderRendered::FieldBodyTextForTest(true);
			Assert::IsFalse(camera.empty(), L"an empty camera body means the variant did not build (a visible late)");
			Assert::IsTrue(CameraShaderText::Has(camera, "camera_field_vector("));
			Assert::IsTrue(CameraShaderText::Has(camera, "if (texelFetch(frame_trust, ivec2(0), 0).r >= min_trusted_share)"),
				L"a cut (too few trusted blocks) holds the whole frame: the camera never overrides that");
			Assert::IsTrue(CameraShaderText::Has(camera, "if (!held && ch != 3) {"), L"Hold (3) = no vector = today's hold");
			Assert::IsFalse(CameraShaderText::Has(camera, "if (!held && field_vector(rw_source(p), v)) {"), L"the measured-only branch is replaced");
		}

		TEST_METHOD(CameraBodyDiffersFromBaseOnlyInTheToNextBranch)
		{
			const size_t changed = CameraShaderText::ChangedBaseBytes(DejudderRendered::FieldBodyTextForTest(false),
				DejudderRendered::FieldBodyTextForTest(true));
			Assert::IsTrue(changed > 0);
			Assert::IsTrue(changed < 360, L"only the one branch is replaced, the rest is today's shader");
		}

		TEST_METHOD(CameraHeaderDefinesTheGridAndTheAccessor)
		{
			const std::string header = DejudderRendered::CameraVectorsHeaderTextForTest();
			Assert::IsFalse(header.empty());
			Assert::IsTrue(CameraShaderText::Has(header, "#define camera_grid ivec2(camera_grid_w, camera_grid_h)"));
			Assert::IsTrue(CameraShaderText::Has(header, "int camera_field_vector(ivec2 blk, bool measured_trusted, vec2 m, out vec2 o)"));
		}
	};
}
