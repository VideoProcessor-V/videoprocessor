// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

// Camera consumers, lane A (T10, T12 text part): the debander's camera variant of the hold shader, and the camera-late status
// suffix. CPU only (the texts are checked through the ForTest accessors; the shader run is VpDebanderCameraGpuTests).
#include <VP-V/modules/repair/CameraLateStatus.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/tests/CameraShaderTextSupport.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(VpDebanderCameraTests)
	{
	public:
		TEST_METHOD(BaseBodyHasNoCameraTokenAndKeepsTodaysVectorRead)
		{
			const std::string base = VpDebander::BodyTextForTest(false);
			Assert::IsFalse(base.empty());
			Assert::IsFalse(CameraShaderText::HasAnyCameraToken(base), L"camera off: the shader text is today's");
			Assert::IsTrue(CameraShaderText::Has(base, "vec2 prev = (lp - f.xy) / to_field;"), L"today's vector read");
			Assert::IsTrue(CameraShaderText::Has(base, "if (f.z > 0.5 && m < thr) {"));
		}

		TEST_METHOD(BaseBodyIsPinnedToThePreCameraText)
		{
			const std::string base = VpDebander::BodyTextForTest(false);
			Assert::AreEqual(size_t(4432), CameraShaderText::StrippedSize(base), L"camera off: today's deband hold body, same length as at dbbef8c07");
			Assert::IsTrue(0x08cb97246caf7752ULL == CameraShaderText::Fnv1a64(base), L"camera off: byte-identical to the pre-camera body (and so the pass key)");
		}

		TEST_METHOD(CameraBodyBuiltAndReadsTheSharedAccessor)
		{
			const std::string camera = VpDebander::BodyTextForTest(true);
			Assert::IsFalse(camera.empty(), L"an empty camera body means the variant did not build (a visible late)");
			Assert::IsTrue(CameraShaderText::Has(camera, "camera_field_vector("), L"the shared accessor");
			Assert::IsTrue(CameraShaderText::Has(camera, "if (ch != 3 && m < thr) {"), L"Hold (3) = no hold, as an untrusted block");
			Assert::IsTrue(CameraShaderText::Has(camera, "vec2 prev = (lp - cv) / to_field;"), L"the camera vector replaces the measured one");
			Assert::IsFalse(CameraShaderText::Has(camera, "(lp - f.xy) / to_field"), L"the measured read is gone from the variant");
		}

		TEST_METHOD(CameraBodyDiffersFromBaseOnlyInTheVectorRead)
		{
			const size_t changed = CameraShaderText::ChangedBaseBytes(VpDebander::BodyTextForTest(false), VpDebander::BodyTextForTest(true));
			Assert::IsTrue(changed > 0, L"the variant must differ");
			Assert::IsTrue(changed < 260, L"only the small vector-read region is replaced, the rest is today's shader");
		}

		TEST_METHOD(CameraHeaderDefinesTheGridAndTheAccessor)
		{
			const std::string header = VpDebander::CameraHeaderTextForTest();
			Assert::IsFalse(header.empty());
			Assert::IsTrue(CameraShaderText::Has(header, "#define camera_grid ivec2(camera_grid_w, camera_grid_h)"));
			Assert::IsTrue(CameraShaderText::Has(header, "int camera_field_vector(ivec2 blk, bool measured_trusted, vec2 m, out vec2 o)"));
			Assert::IsTrue(CameraShaderText::Has(header, "camera_enabled == 0"), L"step 0: today's behaviour when the camera is not enabled");
		}

		TEST_METHOD(CameraLateSuffixIsEmptyOnTimeAndWordedWhenLate)
		{
			using VpRepair::CameraLateLine;
			Assert::AreEqual(std::string(), VpRepair::CameraLateStatusText(CameraLateLine::DebandSuffix, false),
				L"on time: the line reads as before the camera existed");
			Assert::AreEqual(std::string("; camera late, today's vectors"), VpRepair::CameraLateStatusText(CameraLateLine::DebandSuffix, true));
		}
	};
}
