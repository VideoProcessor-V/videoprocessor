// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

// Camera consumers, lane A (T6, T8 text part): texture restore's camera variants of the statistics header and the carry shader, and
// the camera-late status suffix. CPU only (ForTest accessors; the shader runs are TextureRestoreCameraGpuTests).
#include <VP-V/modules/repair/CameraLateStatus.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/tests/CameraShaderTextSupport.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(TextureRestoreCameraTests)
	{
	public:
		TEST_METHOD(BaseTextsHaveNoCameraTokenAndKeepTodaysVectorRead)
		{
			const std::string stats = TextureRestore::StatsHeaderTextForTest(false);
			const std::string carry = TextureRestore::CarryTextForTest(false);
			Assert::IsFalse(stats.empty());
			Assert::IsFalse(carry.empty());
			Assert::IsFalse(CameraShaderText::HasAnyCameraToken(stats), L"camera off: the statistics header is today's");
			Assert::IsFalse(CameraShaderText::HasAnyCameraToken(carry), L"camera off: the carry text is today's");
			Assert::IsTrue(CameraShaderText::Has(stats, "return f.z > 0.5 ? f.xy / to_field : vec2(0.0);"));
			Assert::IsTrue(CameraShaderText::Has(carry, "uv = (lp - f.xy) / to_field / float(TPX) - vec2(0.5);"));
		}

		TEST_METHOD(BaseTextsArePinnedToThePreCameraText)
		{
			const std::string stats = TextureRestore::StatsHeaderTextForTest(false);
			const std::string carry = TextureRestore::CarryTextForTest(false);
			Assert::AreEqual(size_t(1703), CameraShaderText::StrippedSize(stats), L"camera off: today's statistics header, same length as at dbbef8c07");
			Assert::IsTrue(0xe5a8ec7b9a0a919dULL == CameraShaderText::Fnv1a64(stats), L"camera off: byte-identical to the pre-camera header (and so the pass key)");
			Assert::AreEqual(size_t(944), CameraShaderText::StrippedSize(carry), L"camera off: today's carry text, same length as at dbbef8c07");
			Assert::IsTrue(0x58cc2c1419a1b4d8ULL == CameraShaderText::Fnv1a64(carry), L"camera off: byte-identical to the pre-camera carry text");
		}

		TEST_METHOD(CameraStatsHeaderBuiltDefinesTheAccessorBeforeUseAndReplacesTheRead)
		{
			const std::string stats = TextureRestore::StatsHeaderTextForTest(true);
			Assert::IsFalse(stats.empty(), L"an empty camera text means the variant did not build (a visible late)");
			const size_t def = stats.find("int camera_field_vector(");
			const size_t use = stats.find("= camera_field_vector(");
			Assert::IsTrue(def != std::string::npos && use != std::string::npos);
			Assert::IsTrue(def < use, L"the accessor is defined before the variant reads it");
			Assert::IsTrue(CameraShaderText::Has(stats, "#define camera_grid ivec2(camera_grid_w, camera_grid_h)"));
			Assert::IsTrue(CameraShaderText::Has(stats, "return ch == 3 ? vec2(0.0) : cv / to_field;"), L"Hold (3) = no vector");
			Assert::IsFalse(CameraShaderText::Has(stats, "return f.z > 0.5 ? f.xy / to_field : vec2(0.0);"), L"the measured read is replaced");
		}

		TEST_METHOD(CameraCarryTextBuiltDefinesTheAccessorBeforeUseAndReplacesTheRead)
		{
			const std::string carry = TextureRestore::CarryTextForTest(true);
			Assert::IsFalse(carry.empty());
			const size_t def = carry.find("int camera_field_vector(");
			const size_t use = carry.find("= camera_field_vector(");
			Assert::IsTrue(def != std::string::npos && use != std::string::npos);
			Assert::IsTrue(def < use);
			Assert::IsTrue(CameraShaderText::Has(carry, "    if (ch == 3)\n        return false;\n"), L"Hold (3) = no carry from the previous frame");
			Assert::IsTrue(CameraShaderText::Has(carry, "uv = (lp - cv) / to_field / float(TPX) - vec2(0.5);"));
			Assert::IsFalse(CameraShaderText::Has(carry, "uv = (lp - f.xy) / to_field / float(TPX) - vec2(0.5);"));
		}

		TEST_METHOD(CameraStatsTextKeepsTheRestOfTheBaseShader)
		{
			// the variant is the base with one replacement: the text just before the replaced read is carried over unchanged
			const std::string baseStats = CameraShaderText::StripCr(TextureRestore::StatsHeaderTextForTest(false));
			const std::string camStats = CameraShaderText::StripCr(TextureRestore::StatsHeaderTextForTest(true));
			const std::string read = "    return f.z > 0.5 ? f.xy / to_field : vec2(0.0);\n";
			const size_t at = baseStats.find(read);
			Assert::IsTrue(at != std::string::npos);
			const size_t from = at > 120 ? at - 120 : 0;
			Assert::IsTrue(camStats.find(baseStats.substr(from, at - from)) != std::string::npos,
				L"the text before the replaced read is carried over unchanged");
			Assert::IsTrue(camStats.size() > baseStats.size(), L"the camera text adds the header and the accessor read");
		}

		TEST_METHOD(CameraLateSuffixIsEmptyOnTimeAndWordedWhenLate)
		{
			using VpRepair::CameraLateLine;
			Assert::AreEqual(std::string(), VpRepair::CameraLateStatusText(CameraLateLine::TextureSuffix, false));
			Assert::AreEqual(std::string(", camera late (today's vectors)"), VpRepair::CameraLateStatusText(CameraLateLine::TextureSuffix, true));
		}
	};
}
