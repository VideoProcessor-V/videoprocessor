// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-CAM16-FALLBACK (tests): CPU unit tests for SoakFallbackJudge.h, the intent judgement the Virtual HDMI soak uses in
// Phases 3b and 6d ("Appearance / DV trims ran without a shader fallback"). Headings are built with the production
// formatter (FallbackStatus::Format) and catalog builders (FallbackCatalog, PicturePrecision), so the inputs have the
// renderer's exact shape. Every pass case has a same-shape negative control.

#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/colour/appearance/Cam16LutCache.h>
#include <VP-V/modules/scaling/output/PicturePrecision.h>
#include <VP-V/tests/harness/SoakFallbackJudge.h>

#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SoakFallbackJudgeTest
{
	namespace
	{
		FallbackStatus::Entry ToEntry(const FallbackCatalog::Decision& d)
		{
			Assert::IsTrue(d.engaged, L"test input must be an engaged catalog decision");
			FallbackStatus::Entry e;
			e.id = d.id;
			e.reason = d.reason;
			return e;
		}

		std::string Heading(const std::vector<FallbackCatalog::Decision>& decisions)
		{
			std::vector<FallbackStatus::Entry> entries;
			for (const FallbackCatalog::Decision& d : decisions)
				entries.push_back(ToEntry(d));
			return FallbackStatus::Format(entries);
		}

		std::string Capability() { return std::string(Cam16LutCache::kSetTextureUnavailableReason); }

		// The renderer-reported lane facts, built by the production classifier.
		FallbackCatalog::Decision StableLanePrecision() { return PicturePrecision::Precision(false, false, 1); }
		FallbackCatalog::Decision BetaSettingOffPrecision() { return PicturePrecision::Precision(false, true, 0); }

		// The other Cam16LutCache reasons (Cam16LutCache.cpp Ensure): real defects, never exempt.
		const char* const kDefectReasons[] = {
			"CAM16 3D LUT fallback: bake pass 1 failed",
			"CAM16 3D LUT fallback: certification pass 2 failed",
			"CAM16 3D LUT fallback: rgba32f 3D storage texture unavailable",
		};
	}

	TEST_CLASS(SoakFallbackJudgeTests)
	{
	public:
		TEST_METHOD(CapabilityLutFallbackOnStableLanePassesAndStaysListed)
		{
			const std::string heading = Heading({ StableLanePrecision(), FallbackCatalog::AppearanceLut(true, Capability()) });
			Assert::IsTrue(SoakFallbackJudge::RendererReportsStableLane(heading), L"the stable-lane precision entry is the lane fact");
			const SoakFallbackJudge::Verdict v = SoakFallbackJudge::JudgeAppearanceAndTrims(heading, true, Capability(), true);
			Assert::IsTrue(v.pass, (L"capability fallback on the stable lane must pass: " + std::wstring(v.offending.begin(), v.offending.end())).c_str());
			Assert::IsTrue(v.capabilityFallbackListed, L"the exempt entry must be reported as listed (visible)");
			Assert::IsTrue(v.offending.empty());
		}

		TEST_METHOD(DefectLutReasonsFailEvenOnStableLane)
		{
			for (const char* reason : kDefectReasons)
			{
				const std::string heading = Heading({ StableLanePrecision(), FallbackCatalog::AppearanceLut(true, reason) });
				Assert::IsTrue(SoakFallbackJudge::RendererReportsStableLane(heading));
				const SoakFallbackJudge::Verdict v = SoakFallbackJudge::JudgeAppearanceAndTrims(heading, true, Capability(), true);
				Assert::IsFalse(v.pass, (L"3D LUT defect must fail: " + std::wstring(reason, reason + std::strlen(reason))).c_str());
				Assert::IsFalse(v.capabilityFallbackListed);
				Assert::IsTrue(v.offending.find(reason) != std::string::npos, L"the offending text names the failing entry");
			}
			// The catalog's own default 3D LUT reason (no reason recorded) is not the capability either.
			const std::string defaulted = Heading({ StableLanePrecision(), FallbackCatalog::AppearanceLut(true) });
			Assert::IsFalse(SoakFallbackJudge::JudgeAppearanceAndTrims(defaulted, true, Capability(), true).pass);
		}

		TEST_METHOD(CapabilityReasonFailsWhenRendererIsNotStableLane)
		{
			const SoakFallbackJudge::Verdict forced =
				SoakFallbackJudge::JudgeAppearanceAndTrims(Heading({ FallbackCatalog::AppearanceLut(true, Capability()) }), false, Capability(), true);
			Assert::IsFalse(forced.pass, L"capability reason on a fork-lane renderer must fail");
			Assert::IsFalse(forced.capabilityFallbackListed);

			// The lane is derived from the renderer's heading: a Beta lane (fbo_float32 off by hand) or no precision entry is not stable.
			const std::string beta = Heading({ BetaSettingOffPrecision(), FallbackCatalog::AppearanceLut(true, Capability()) });
			Assert::IsFalse(SoakFallbackJudge::RendererReportsStableLane(beta), L"the Beta lane's precision reason is not the stable lane");
			const bool betaStable = SoakFallbackJudge::RendererReportsStableLane(beta);
			Assert::IsFalse(SoakFallbackJudge::JudgeAppearanceAndTrims(beta, betaStable, Capability(), true).pass);
			const std::string bare = Heading({ FallbackCatalog::AppearanceLut(true, Capability()) });
			Assert::IsFalse(SoakFallbackJudge::RendererReportsStableLane(bare), L"no precision entry: no lane evidence");
		}

		TEST_METHOD(ShaderMissingFailsOnEveryLane)
		{
			const std::string heading = Heading({ StableLanePrecision(), FallbackCatalog::AppearanceShader(true) });
			Assert::IsFalse(SoakFallbackJudge::JudgeAppearanceAndTrims(heading, true, Capability(), true).pass, L"Colour appearance must fail");
			Assert::IsFalse(SoakFallbackJudge::JudgeAppearanceAndTrims(heading, false, Capability(), false).pass);
			// Alongside the exempt capability entry it still fails, and the capability entry is still seen.
			const std::string both = Heading({ StableLanePrecision(), FallbackCatalog::AppearanceLut(true, Capability()),
				FallbackCatalog::AppearanceShader(true) });
			const SoakFallbackJudge::Verdict v = SoakFallbackJudge::JudgeAppearanceAndTrims(both, true, Capability(), true);
			Assert::IsFalse(v.pass);
			Assert::IsTrue(v.capabilityFallbackListed);
		}

		TEST_METHOD(DvTrimsFailsWhenJudgedAndIsOutOfScopeOtherwise)
		{
			// Production DV fallback IDs ("Dolby Vision trims", "DV tone mapping") and legacy "DV trims" fail when judgeDvTrims == true.
			const char* const kProductionDvIds[] = {
				"Dolby Vision trims",
				"DV tone mapping",
				"DV trims",
			};
			for (const char* dvId : kProductionDvIds)
			{
				FallbackCatalog::Decision dv;
				dv.id = dvId;
				dv.engaged = true;
				dv.reason = "dynamic trim stage bypassed";
				const std::string heading = Heading({ StableLanePrecision(), dv });
				Assert::IsFalse(SoakFallbackJudge::JudgeAppearanceAndTrims(heading, true, Capability(), true).pass,
					L"production DV fallback ID must fail when judgeDvTrims == true");
				Assert::IsTrue(SoakFallbackJudge::JudgeAppearanceAndTrims(heading, true, Capability(), false).pass,
					L"non-.glsl DV fallback stays out of scope when judgeDvTrims == false");
			}

			// Shader-load failures for .glsl hooks fail unconditionally, even when judgeDvTrims == false.
			const char* const kShaderFailReasons[] = {
				"shaders\\Dolby Vision trims.glsl did not load",
				"shaders\\DV trims.glsl did not load",
				"shaders\\SDR tone shape.glsl did not load",
			};
			for (const char* reason : kShaderFailReasons)
			{
				FallbackCatalog::Decision trims;
				trims.id = "Dolby Vision trims";
				trims.engaged = true;
				trims.reason = reason;
				const std::string heading = Heading({ StableLanePrecision(), trims });
				Assert::IsFalse(SoakFallbackJudge::JudgeAppearanceAndTrims(heading, true, Capability(), true).pass,
					L"DV/SDR .glsl shader-load failure must fail when judgeDvTrims == true");
				Assert::IsFalse(SoakFallbackJudge::JudgeAppearanceAndTrims(heading, true, Capability(), false).pass,
					L"DV/SDR .glsl shader-load failure must fail unconditionally even when judgeDvTrims == false");
			}
		}

		TEST_METHOD(OtherAppearanceEntriesStillFail)
		{
			const std::vector<FallbackCatalog::Decision> others = {
				FallbackCatalog::AppearanceCalibrationLut(true),
				FallbackCatalog::AppearanceOutputTransfer(true),
				FallbackCatalog::AppearanceL11Reference(true),
				FallbackCatalog::GammaBoostReplaced(true),
			};
			for (const FallbackCatalog::Decision& d : others)
			{
				const std::string heading = Heading({ StableLanePrecision(), FallbackCatalog::AppearanceLut(true, Capability()), d });
				const SoakFallbackJudge::Verdict v = SoakFallbackJudge::JudgeAppearanceAndTrims(heading, true, Capability(), false);
				Assert::IsFalse(v.pass, (L"appearance entry must fail: " + std::wstring(d.id.begin(), d.id.end())).c_str());
				Assert::IsTrue(v.offending.find(d.id) != std::string::npos);
			}
		}

		TEST_METHOD(ExemptionNeedsTheExactCapabilityReasonOnTheExactEntry)
		{
			// A second 3D LUT entry with a defect reason is not hidden by the exempt one (merged headings may repeat ids).
			std::vector<FallbackStatus::Entry> entries = { ToEntry(StableLanePrecision()), ToEntry(FallbackCatalog::AppearanceLut(true, Capability())),
				ToEntry(FallbackCatalog::AppearanceLut(true, kDefectReasons[0])) };
			Assert::IsFalse(SoakFallbackJudge::JudgeAppearanceAndTrims(FallbackStatus::Format(entries), true, Capability(), true).pass);
			// The capability text with anything appended is not the capability.
			const std::string extended = Heading({ StableLanePrecision(), FallbackCatalog::AppearanceLut(true, Capability() + "; bake pass 1 failed") });
			Assert::IsFalse(SoakFallbackJudge::JudgeAppearanceAndTrims(extended, true, Capability(), true).pass);
			// The capability reason under another id is not exempt.
			FallbackCatalog::Decision wrongId = FallbackCatalog::AppearanceCalibrationLut(true);
			wrongId.reason = Capability();
			Assert::IsFalse(SoakFallbackJudge::JudgeAppearanceAndTrims(Heading({ StableLanePrecision(), wrongId }), true, Capability(), true).pass);
			// An empty capability reason exempts nothing.
			const std::string defaulted = Heading({ StableLanePrecision(), FallbackCatalog::AppearanceLut(true) });
			Assert::IsFalse(SoakFallbackJudge::JudgeAppearanceAndTrims(defaulted, true, std::string(), true).pass);
		}

		TEST_METHOD(CleanHeadingsPassAndParseKeepsNestedReasons)
		{
			const std::string none = FallbackStatus::Format({});
			const SoakFallbackJudge::Verdict v = SoakFallbackJudge::JudgeAppearanceAndTrims(none, false, Capability(), true);
			Assert::IsTrue(v.pass);
			Assert::IsFalse(v.capabilityFallbackListed);
			Assert::IsTrue(SoakFallbackJudge::ParseHeading(none).empty());

			// Unrelated entries (incl. "; " and nested parentheses in a reason) neither fail nor hide anything.
			FallbackCatalog::Decision nested;
			nested.id = "output scaling";
			nested.engaged = true;
			nested.reason = "libplacebo main scaler alone (adaptive upscale failed; retry (later))";
			const std::string heading = Heading({ StableLanePrecision(), nested, FallbackCatalog::AppearanceLut(true, Capability()) });
			const std::vector<SoakFallbackJudge::Entry> parsed = SoakFallbackJudge::ParseHeading(heading);
			Assert::AreEqual(size_t{ 3 }, parsed.size());
			Assert::AreEqual(nested.reason, parsed[1].reason);
			Assert::AreEqual(Capability(), parsed[2].reason, L"the capability reason's own parentheses survive parsing");
			Assert::IsTrue(SoakFallbackJudge::JudgeAppearanceAndTrims(heading, true, Capability(), true).pass);
		}

		TEST_METHOD(AnalyticFallbackSuffixMustCarryTheCapabilityReason)
		{
			const std::string status = "appearance on: room dim, strength 0.70";
			const std::vector<std::string> shown = { "frame 4", status + " [analytic fallback: " + Capability() + "] (replaces the gamma boost)" };
			Assert::IsTrue(SoakFallbackJudge::LogShowsAnalyticAppearanceFallback(shown, Capability()));
			// Negative controls: no suffix, another reason in the suffix, the suffix outside an appearance status, empty reason.
			Assert::IsFalse(SoakFallbackJudge::LogShowsAnalyticAppearanceFallback({ status }, Capability()));
			const std::vector<std::string> other = { status + " [analytic fallback: " + std::string(kDefectReasons[1]) + "]" };
			Assert::IsFalse(SoakFallbackJudge::LogShowsAnalyticAppearanceFallback(other, Capability()));
			const std::vector<std::string> elsewhere = { "dither: [analytic fallback: " + Capability() + "]" };
			Assert::IsFalse(SoakFallbackJudge::LogShowsAnalyticAppearanceFallback(elsewhere, Capability()));
			Assert::IsFalse(SoakFallbackJudge::LogShowsAnalyticAppearanceFallback(shown, std::string()));
		}
	};
}
