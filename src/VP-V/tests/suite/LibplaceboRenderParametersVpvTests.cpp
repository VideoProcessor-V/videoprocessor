// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// VP-V tests split out of Bill's LibplaceboRenderParametersTests.cpp by tools/m2/move_tests.py.
#include "pch.h"
#include "CppUnitTest.h"

#include "ConfigFile.h"
#include "RendererProfileConfig.h"
#include "QualityProfileMigration.h"
#include <vprenderer/LibplaceboRenderParameters.h>
#include <VP-V/modules/colour/VpvRenderParameters.h>

#include <Windows.h>

#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <VP-V/tests/support/VpvTestText.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace LibplaceboRenderParameters;

namespace
{
	using VpvTestSupport::Wide;   // W6 fix B2: the one VP-V copy (tests/support/VpvTestText.h)

	template<typename T>
	const T* NativeData(const char* exportName)
	{
		const bool preloaded = GetModuleHandleW(L"libplacebo-388.dll") != nullptr;
		HMODULE module = preloaded
			? GetModuleHandleW(L"libplacebo-388.dll")
			: LoadLibraryW(L"libplacebo-388.dll");
		struct ScopedModule
		{
			HMODULE handle = nullptr;
			bool unload = false;
			~ScopedModule() { if (unload && handle) FreeLibrary(handle); }
		} moduleGuard{ module, !preloaded };
		Assert::IsTrue(module != nullptr,
			L"The test project must load the libplacebo runtime.");
		const T* data = reinterpret_cast<const T*>(
			GetProcAddress(module, exportName));
		Assert::IsTrue(data != nullptr,
			Wide(std::string("Missing libplacebo data export: ") + exportName).c_str());
		static std::map<std::string, T> copiedExports;
		auto it = copiedExports.find(exportName);
		if (it == copiedExports.end())
			it = copiedExports.emplace(exportName, *data).first;
		else
			it->second = *data;
		return &it->second;
	}

	void BuildOrFail(const Settings& settings, bool hasDisplayLut,
		Projection& projection)
	{
		std::string error;
		Assert::IsTrue(Build(settings, hasDisplayLut, projection, error),
			Wide(error).c_str());
	}

	void AssertSameData(const void* expected, const void* actual, size_t size,
		const wchar_t* message)
	{
		Assert::AreEqual(0, std::memcmp(expected, actual, size), message);
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(LibplaceboRenderParametersTestsVpv)
	{
	public:

        // FL35 merge check (RC3): the owner runs static HDR->SDR with LLDV doing
        // the dynamic mapping. With peak_detection off and every tuning key on
        // Auto, nothing is dynamic and the static curve's constants are exactly
        // libplacebo's defaults: RC3's tuning changes nothing until a key is set.
        TEST_METHOD(PeakDetectionOffWithTuningAtAutoKeepsTheStaticCurve)
        {
            Settings settings;
            settings.peakDetection = PeakDetection::Off;
            Projection projection;
            BuildOrFail(settings, false, projection);
            Assert::IsTrue(projection.renderParams.peak_detect_params == nullptr);
            const auto* defaults = NativeData<pl_color_map_params>("pl_color_map_default_params");
            AssertSameData(&defaults->tone_constants, &projection.colorMapParams.tone_constants,
                sizeof(defaults->tone_constants), L"Auto tuning must keep libplacebo's tone constants");
        }

		TEST_METHOD(SaturationOffsetProjectsToColorAdjustmentOnlyWhenNonZero)
		{
			Settings settings;

			Projection neutral;
			pl_color_adjustment neutralAdj{};
			{
				Vpv::RenderParameters::Overrides ov;
				ov.active = true;
				ov.saturation = 0;
				ov.colorAdjustmentStorage = &neutralAdj;
				std::string error;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(settings, false, ov, neutral, error),
					Wide(error).c_str());
			}
			Assert::IsTrue(neutral.renderParams.color_adjustment == nullptr,
				L"Saturation 0 must leave libplacebo's colour adjustment untouched");

			Projection boosted;
			pl_color_adjustment boostedAdj{};
			{
				Vpv::RenderParameters::Overrides ov;
				ov.active = true;
				ov.saturation = 5;
				ov.colorAdjustmentStorage = &boostedAdj;
				std::string error;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(settings, false, ov, boosted, error),
					Wide(error).c_str());
			}
			Assert::IsTrue(boosted.renderParams.color_adjustment == &boostedAdj);
			Assert::AreEqual(1.05f, boostedAdj.saturation, 1e-6f);
			Assert::AreEqual(pl_color_adjustment_neutral.brightness, boostedAdj.brightness);
			Assert::AreEqual(pl_color_adjustment_neutral.contrast, boostedAdj.contrast);
			Assert::AreEqual(pl_color_adjustment_neutral.hue, boostedAdj.hue);
			Assert::AreEqual(pl_color_adjustment_neutral.gamma, boostedAdj.gamma);

			Projection grey;
			pl_color_adjustment greyAdj{};
			{
				Vpv::RenderParameters::Overrides ov;
				ov.active = true;
				ov.saturation = -100;
				ov.colorAdjustmentStorage = &greyAdj;
				std::string error;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(settings, false, ov, grey, error),
					Wide(error).c_str());
			}
			Assert::IsTrue(grey.renderParams.color_adjustment == &greyAdj);
			Assert::AreEqual(0.0f, greyAdj.saturation, 1e-6f);

			// Original-pathway negative control: originalPathway == true must leave Bill's colour adjustment
			// byte-identical to Bill's unmodified Build() (PL_RENDER_DEFAULTS sets &pl_color_adjustment_neutral)
			// and never bind VP-V's originalAdj storage even when saturation != 0.
			Projection billBaseline;
			BuildOrFail(settings, false, billBaseline);
			Projection original;
			pl_color_adjustment originalAdj{};
			{
				Vpv::RenderParameters::Overrides ov;
				ov.active = true;
				ov.originalPathway = true;
				ov.saturation = 25;
				ov.colorAdjustmentStorage = &originalAdj;
				std::string error;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(settings, false, ov, original, error),
					Wide(error).c_str());
			}
			Assert::IsTrue(original.renderParams.color_adjustment == billBaseline.renderParams.color_adjustment,
				L"Original pathway must match Bill's unmodified color_adjustment pointer even when saturation != 0");
			Assert::IsTrue(original.renderParams.color_adjustment != &originalAdj,
				L"Original pathway must never redirect color_adjustment into VP-V override storage");
			if (original.renderParams.color_adjustment != nullptr)
			{
				Assert::AreEqual(pl_color_adjustment_neutral.saturation,
					original.renderParams.color_adjustment->saturation, 1e-6f);
			}
		}

		// SW-COLOUR SCO-O-7 contract (sw-colour-spec.md): no thread_local fallback. With saturation != 0 and
		// Overrides::colorAdjustmentStorage == nullptr the post-build returns false with
		// error == "saturation needs colour adjustment storage" (the existing build-failure path, visible), instead of
		// pointing renderParams.color_adjustment into the calling thread's TLS.
		// Fails at e25669215: ApplyPostBuild/BuildWithOverrides return true (the TLS fallback).
		// Negative controls: storage given -> true and the adjustment lives in that storage; saturation 0 needs no storage
		// (true, no adjustment); the Original pathway ignores the overrides (true, untouched) even without storage.
		TEST_METHOD(SaturationWithoutColourAdjustmentStorageIsRefusedVisibly)
		{
			const std::string expectedError = "saturation needs colour adjustment storage";
			// The post-build alone ("upscaler": no libplacebo filter export is read).
			{
				Vpv::RenderParameters::Overrides ov;
				ov.active = true;
				ov.saturation = 25;
				ov.colorAdjustmentStorage = nullptr;
				pl_render_params renderParams{};
				pl_deband_params debandParams{};
				std::string error;
				Assert::IsFalse(Vpv::RenderParameters::ApplyPostBuild("upscaler", ov, renderParams, debandParams, error),
					L"SCO-O-7: saturation without storage is refused, not served from thread-local storage");
				Assert::AreEqual(expectedError, error);
			}
			// The whole build (Bill's Build + the post-build) propagates the refusal.
			{
				Settings settings;
				Projection projection;
				Vpv::RenderParameters::Overrides ov;
				ov.active = true;
				ov.saturation = -40;
				std::string error;
				Assert::IsFalse(Vpv::RenderParameters::BuildWithOverrides(settings, false, ov, projection, error),
					L"SCO-O-7: BuildWithOverrides reports the refusal");
				Assert::AreEqual(expectedError, error);
			}
			// Negative control: storage given -> accepted, the adjustment lives in the caller's storage.
			{
				pl_color_adjustment storage{};
				Vpv::RenderParameters::Overrides ov;
				ov.active = true;
				ov.saturation = 25;
				ov.colorAdjustmentStorage = &storage;
				pl_render_params renderParams{};
				pl_deband_params debandParams{};
				std::string error;
				Assert::IsTrue(Vpv::RenderParameters::ApplyPostBuild("upscaler", ov, renderParams, debandParams, error),
					Wide(error).c_str());
				Assert::IsTrue(renderParams.color_adjustment == &storage);
				Assert::AreEqual(1.25f, storage.saturation, 1e-6f);
			}
			// Negative control: saturation 0 needs no storage.
			{
				Vpv::RenderParameters::Overrides ov;
				ov.active = true;
				ov.saturation = 0;
				pl_render_params renderParams{};
				pl_deband_params debandParams{};
				std::string error;
				Assert::IsTrue(Vpv::RenderParameters::ApplyPostBuild("upscaler", ov, renderParams, debandParams, error),
					Wide(error).c_str());
				Assert::IsTrue(renderParams.color_adjustment == nullptr);
			}
			// Negative control: the Original pathway ignores the overrides, storage or not.
			{
				Vpv::RenderParameters::Overrides ov;
				ov.active = true;
				ov.originalPathway = true;
				ov.saturation = 25;
				pl_render_params renderParams{};
				pl_deband_params debandParams{};
				std::string error;
				Assert::IsTrue(Vpv::RenderParameters::ApplyPostBuild("upscaler", ov, renderParams, debandParams, error),
					Wide(error).c_str());
				Assert::IsTrue(renderParams.color_adjustment == nullptr);
			}
		}

		TEST_METHOD(ChromaUpscalerAndOutputFloat32OverridesRespectVpvAndOriginalPathways)
		{
			const bool wasPreloaded = GetModuleHandleW(L"libplacebo-388.dll") != nullptr;
			HMODULE plModule = wasPreloaded
				? GetModuleHandleW(L"libplacebo-388.dll")
				: LoadLibraryW(L"libplacebo-388.dll");
			struct PlGuard
			{
				HMODULE m = nullptr;
				bool freeOnExit = false;
				~PlGuard() { if (freeOnExit && m) FreeLibrary(m); }
			} plGuard{ plModule, !wasPreloaded };
			Assert::IsNotNull(plModule, L"libplacebo-388.dll must be loadable");

			auto filterExport = [&](const char* name) -> const pl_filter_config* {
				const auto* ptr = reinterpret_cast<const pl_filter_config*>(GetProcAddress(plModule, name));
				Assert::IsNotNull(ptr, Wide(std::string("missing filter export ") + name).c_str());
				return ptr;
			};

			const pl_filter_config* const catmullPtr = filterExport("pl_filter_catmull_rom");
			const pl_filter_config* const nearestPtr = filterExport("pl_filter_nearest");
			const pl_filter_config* const bicubicPtr = filterExport("pl_filter_bicubic");
			const pl_filter_config* const lanczosPtr = filterExport("pl_filter_lanczos");
			const pl_filter_config* const lanczos4SharpestPtr = filterExport("pl_filter_ewa_lanczos4sharpest");
			const pl_filter_config* const ewaSharpPtr = filterExport("pl_filter_ewa_lanczossharp");

			Vpv::RenderParameters::Overrides activeOv;
			activeOv.active = true;
			activeOv.originalPathway = false;

			// 1. "auto" -> Catmull-Rom chroma upscaler and output_fbo_float32 == true (disable_fbos == 0).
			{
				Settings s;
				s.chromaUpscaler = "auto";
				Projection p;
				std::string err;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(s, false, activeOv, p, err), Wide(err).c_str());
				Assert::IsTrue(p.renderParams.plane_upscaler == catmullPtr);
				Assert::IsTrue(p.renderParams.output_fbo_float32);
				Assert::IsFalse(p.renderParams.disable_fbos);
			}

			// 2. "upscaler" -> plane_upscaler == nullptr (libplacebo reuses renderParams.upscaler).
			{
				Settings s;
				s.upscaler = "lanczos";
				s.chromaUpscaler = "upscaler";
				Projection p;
				std::string err;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(s, false, activeOv, p, err), Wide(err).c_str());
				Assert::IsTrue(p.renderParams.upscaler == lanczosPtr);
				Assert::IsNull(p.renderParams.plane_upscaler);
				Assert::IsTrue(p.renderParams.output_fbo_float32);
			}

			// 3. "none" -> BuildWithOverrides succeeds without Bill Build failure and clears plane_upscaler == nullptr;
			//    "nearest" -> &pl_filter_nearest; named filter -> matching libplacebo export.
			{
				Settings sNone;
				sNone.chromaUpscaler = "none";
				Projection pNone;
				std::string err;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(sNone, false, activeOv, pNone, err), Wide(err).c_str());
				Assert::IsNull(pNone.renderParams.plane_upscaler);
				Assert::IsTrue(pNone.renderParams.output_fbo_float32);

				Settings sNearest;
				sNearest.chromaUpscaler = "nearest";
				Projection pNearest;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(sNearest, false, activeOv, pNearest, err), Wide(err).c_str());
				Assert::IsTrue(pNearest.renderParams.plane_upscaler == nearestPtr);

				Settings sNamed;
				sNamed.chromaUpscaler = "ewa_lanczos4sharpest";
				Projection pNamed;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(sNamed, false, activeOv, pNamed, err), Wide(err).c_str());
				Assert::IsTrue(pNamed.renderParams.plane_upscaler == lanczos4SharpestPtr);
			}

			// 4. Negative controls: originalPathway == true and active == false preserve Bill's untouched Build().
			{
				Settings s;
				s.chromaUpscaler = "bicubic";
				Projection bill;
				BuildOrFail(s, false, bill);

				Vpv::RenderParameters::Overrides origOv;
				origOv.active = true;
				origOv.originalPathway = true;
				Projection origProj;
				std::string err;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(s, false, origOv, origProj, err), Wide(err).c_str());
				Assert::IsTrue(origProj.renderParams.plane_upscaler == bicubicPtr);
				Assert::AreEqual(bill.renderParams.output_fbo_float32, origProj.renderParams.output_fbo_float32);
				Assert::IsFalse(origProj.renderParams.output_fbo_float32);

				Vpv::RenderParameters::Overrides inactiveOv;
				inactiveOv.active = false;
				Projection inactiveProj;
				Assert::IsTrue(Vpv::RenderParameters::BuildWithOverrides(s, false, inactiveOv, inactiveProj, err), Wide(err).c_str());
				Assert::IsTrue(inactiveProj.renderParams.plane_upscaler == bicubicPtr);
				Assert::IsFalse(inactiveProj.renderParams.output_fbo_float32);
			}

			// 5. ApplyBillChromaUpscaler parity across "none", "nearest", "bicubic", and default fallback.
			{
				pl_render_params rp{};
				rp.plane_upscaler = bicubicPtr;
				std::string err;
				Assert::IsTrue(Vpv::RenderParameters::ApplyBillChromaUpscaler("none", rp, err), Wide(err).c_str());
				Assert::IsNull(rp.plane_upscaler);

				Assert::IsTrue(Vpv::RenderParameters::ApplyBillChromaUpscaler("nearest", rp, err), Wide(err).c_str());
				Assert::IsTrue(rp.plane_upscaler == nearestPtr);

				Assert::IsTrue(Vpv::RenderParameters::ApplyBillChromaUpscaler("bicubic", rp, err), Wide(err).c_str());
				Assert::IsTrue(rp.plane_upscaler == bicubicPtr);

				Assert::IsTrue(Vpv::RenderParameters::ApplyBillChromaUpscaler("auto", rp, err), Wide(err).c_str());
				Assert::IsTrue(rp.plane_upscaler == ewaSharpPtr);
			}
		}

		TEST_METHOD(ApplyDisplayBitDepthOverridePreservesFloat16AndLeavesIntegerSurfaces)
		{
			// 16-bit float swapchain surface (R16G16B16A16_FLOAT): Bill's ApplyDisplayBitDepth("8" / "10")
			// quantizes color_depth to 8 / 10, and VP-V's ApplyDisplayBitDepthOverride restores 16 / shift 0.
			for (const char* depthStr : { "8", "10" })
			{
				pl_color_repr repr16{};
				repr16.bits.sample_depth = 16;
				repr16.bits.color_depth = 16;
				repr16.bits.bit_shift = 0;
				ApplyDisplayBitDepth(depthStr, repr16);
				Assert::AreEqual(std::strcmp(depthStr, "8") == 0 ? 8 : 10, repr16.bits.color_depth);
				Vpv::RenderParameters::ApplyDisplayBitDepthOverride(depthStr, repr16);
				Assert::AreEqual(16, repr16.bits.sample_depth);
				Assert::AreEqual(16, repr16.bits.color_depth);
				Assert::AreEqual(0, repr16.bits.bit_shift);
			}

			// Integer 10-bit surface: "8" keeps color_depth == 8 (shift 2), "10" keeps color_depth == 10 (shift 0).
			{
				pl_color_repr repr10{};
				repr10.bits.sample_depth = 10;
				repr10.bits.color_depth = 10;
				repr10.bits.bit_shift = 0;
				ApplyDisplayBitDepth("8", repr10);
				Assert::AreEqual(8, repr10.bits.color_depth);
				Assert::AreEqual(2, repr10.bits.bit_shift);
				Vpv::RenderParameters::ApplyDisplayBitDepthOverride("8", repr10);
				Assert::AreEqual(8, repr10.bits.color_depth);
				Assert::AreEqual(2, repr10.bits.bit_shift);

				ApplyDisplayBitDepth("10", repr10);
				Vpv::RenderParameters::ApplyDisplayBitDepthOverride("10", repr10);
				Assert::AreEqual(10, repr10.bits.color_depth);
				Assert::AreEqual(0, repr10.bits.bit_shift);
			}

			// Negative control: "auto" is a strict no-op even when sample_depth >= 16.
			{
				pl_color_repr reprAuto{};
				reprAuto.bits.sample_depth = 16;
				reprAuto.bits.color_depth = 12;
				reprAuto.bits.bit_shift = 4;
				Vpv::RenderParameters::ApplyDisplayBitDepthOverride("auto", reprAuto);
				Assert::AreEqual(12, reprAuto.bits.color_depth);
				Assert::AreEqual(4, reprAuto.bits.bit_shift);
			}
		}
	};
}
