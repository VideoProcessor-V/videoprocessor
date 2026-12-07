// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave A T-A1 (SW-SCALE S-8) Red-Team pure-CPU tests for Vpv::RendererHost NLS active-range
// helpers (ComputeNlsActiveRange, SetNlsActiveRange, and KnownNlsMapping for vp_NLS / vp_NLSPlus).
// Zero GPU device creation; zero "Gpu" token in test class/method names.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef VC_EXTRALEAN
#define VC_EXTRALEAN
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <afxwin.h>
#include "CppUnitTest.h"

#include <VP-V/modules/control/skeleton/RendererHostHelpers.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace NlsActiveRangePolicyTestsNs
{
	namespace
	{
		constexpr float kTol = 1e-6f;

		std::map<std::string, std::string> ClassicNlsParams()
		{
			return {
				{ "strength", "0.85" },
				{ "curve", "2.0" },
				{ "geometry", "1" },
				{ "center_protection", "0.35" },
			};
		}

		std::map<std::string, std::string> PlusNlsParams()
		{
			return {
				{ "strength", "0.85" },
				{ "curve", "2.0" },
				{ "geometry", "1" },
				{ "axis_balance", "0.40" },
				{ "max_center_zoom", "1.08" },
				{ "horizontal_center_protection", "0.35" },
				{ "vertical_center_protection", "0.25" },
			};
		}

		std::map<std::string, std::string> SupersetNlsParams()
		{
			std::map<std::string, std::string> merged = ClassicNlsParams();
			for (const auto& kv : PlusNlsParams())
				merged[kv.first] = kv.second;
			return merged;
		}

		void AssertMappingsEqual(const NlsMaskMapping::Mapping& expected,
			const NlsMaskMapping::Mapping& actual, const wchar_t* context)
		{
			Assert::AreEqual(expected.valid, actual.valid, context);
			Assert::AreEqual(expected.xScale, actual.xScale, 1e-12, context);
			Assert::AreEqual(expected.yScale, actual.yScale, 1e-12, context);
			Assert::AreEqual(expected.curve, actual.curve, 1e-12, context);
			Assert::AreEqual(expected.geometry, actual.geometry, context);
			Assert::AreEqual(expected.xProtect, actual.xProtect, 1e-12, context);
			Assert::AreEqual(expected.yProtect, actual.yProtect, 1e-12, context);
		}
	}

	TEST_CLASS(NlsActiveRangePolicyTests)
	{
	public:
		TEST_METHOD(ComputeNlsActiveRangeFullRasterLetterboxAndPillarboxExactWithAxisFlipControl)
		{
			// 2.39:1 4K letterbox: top=276, bottom=1884, H=2160, verticalWarp=true.
			const float expectedLbLo = static_cast<float>(276.0 / 2160.0);
			const float expectedLbHi = static_cast<float>(1884.0 / 2160.0);

			float lo = -1.0f;
			float hi = -1.0f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 0, 276, 3840, 1884, 3840, 2160, true, lo, hi);
			Assert::AreEqual(expectedLbLo, lo, kTol, L"letterbox vertical warp activeLo must equal 276/2160");
			Assert::AreEqual(expectedLbHi, hi, kTol, L"letterbox vertical warp activeHi must equal 1884/2160");

			// Explicit full-raster renderImage.crop overload must agree bit-for-bit.
			float loCrop = -1.0f;
			float hiCrop = -1.0f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 0, 276, 3840, 1884, 3840, 2160, true,
				0.0f, 0.0f, 3840.0f, 2160.0f, loCrop, hiCrop);
			Assert::AreEqual(lo, loCrop, 0.0f, L"full-raster crop overload activeLo must match 9-arg overload");
			Assert::AreEqual(hi, hiCrop, 0.0f, L"full-raster crop overload activeHi must match 9-arg overload");

			// Same-input negative control (axis flip): horizontal warp on a letterbox-only rect
			// spans the full horizontal raster [0, 3840] -> must return (0.0, 1.0).
			float loFlip = 0.25f;
			float hiFlip = 0.75f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 0, 276, 3840, 1884, 3840, 2160, false, loFlip, hiFlip);
			Assert::AreEqual(0.0f, loFlip, 0.0f, L"negative control: letterbox rect with verticalWarp=false must not clamp X lo");
			Assert::AreEqual(1.0f, hiFlip, 0.0f, L"negative control: letterbox rect with verticalWarp=false must not clamp X hi");

			// 4:3 1080p pillarbox: left=240, right=1680, W=1920, verticalWarp=false.
			const float expectedPbLo = static_cast<float>(240.0 / 1920.0);
			const float expectedPbHi = static_cast<float>(1680.0 / 1920.0);
			lo = -1.0f;
			hi = -1.0f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 240, 0, 1680, 1080, 1920, 1080, false, lo, hi);
			Assert::AreEqual(expectedPbLo, lo, kTol, L"pillarbox horizontal warp activeLo must equal 240/1920");
			Assert::AreEqual(expectedPbHi, hi, kTol, L"pillarbox horizontal warp activeHi must equal 1680/1920");

			// Same-input negative control (axis flip): vertical warp on a pillarbox-only rect
			// spans the full vertical raster [0, 1080] -> must return (0.0, 1.0).
			loFlip = 0.25f;
			hiFlip = 0.75f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 240, 0, 1680, 1080, 1920, 1080, true, loFlip, hiFlip);
			Assert::AreEqual(0.0f, loFlip, 0.0f, L"negative control: pillarbox rect with verticalWarp=true must not clamp Y lo");
			Assert::AreEqual(1.0f, hiFlip, 0.0f, L"negative control: pillarbox rect with verticalWarp=true must not clamp Y hi");

			// Combined windowbox rect: verticalWarp strictly selects Y vs X bounds.
			float loV = 0.0f, hiV = 1.0f, loH = 0.0f, hiH = 1.0f;
			Vpv::RendererHost::ComputeNlsActiveRange(true, 240, 276, 3600, 1884, 3840, 2160, true, loV, hiV);
			Vpv::RendererHost::ComputeNlsActiveRange(true, 240, 276, 3600, 1884, 3840, 2160, false, loH, hiH);
			Assert::AreEqual(static_cast<float>(276.0 / 2160.0), loV, kTol, L"windowbox verticalWarp=true selects top/H");
			Assert::AreEqual(static_cast<float>(1884.0 / 2160.0), hiV, kTol, L"windowbox verticalWarp=true selects bottom/H");
			Assert::AreEqual(static_cast<float>(240.0 / 3840.0), loH, kTol, L"windowbox verticalWarp=false selects left/W");
			Assert::AreEqual(static_cast<float>(3600.0 / 3840.0), hiH, kTol, L"windowbox verticalWarp=false selects right/W");
			Assert::IsTrue(std::fabs(loV - loH) > 0.05f, L"windowbox vertical vs horizontal ranges must be distinct");

			// Out-of-bounds trusted coordinates clamp cleanly to [0, size].
			Vpv::RendererHost::ComputeNlsActiveRange(true, -50, 276, 4000, 2500, 3840, 2160, true, lo, hi);
			Assert::AreEqual(static_cast<float>(276.0 / 2160.0), lo, kTol, L"out-of-bounds bottom clamps hi to 1.0 without altering top");
			Assert::AreEqual(1.0f, hi, 0.0f, L"out-of-bounds bottom clamps hi to 1.0");
		}

		TEST_METHOD(ComputeNlsActiveRangeProjectsRenderImageCropWithoutDoubleClamping)
		{
			// Trusted active picture is 2.39:1 letterbox {0, 276, 3840, 1884} on 3840x2160.
			const float fullLo = static_cast<float>(276.0 / 2160.0);
			const float fullHi = static_cast<float>(1884.0 / 2160.0);

			// Same-input negative control: uncropped full raster {0, 0, 3840, 2160} produces non-trivial bounds.
			float lo = 0.0f, hi = 1.0f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 0, 276, 3840, 1884, 3840, 2160, true,
				0.0f, 0.0f, 3840.0f, 2160.0f, lo, hi);
			Assert::AreEqual(fullLo, lo, kTol, L"negative control: uncropped raster must clamp top bar");
			Assert::AreEqual(fullHi, hi, kTol, L"negative control: uncropped raster must clamp bottom bar");
			Assert::IsTrue(lo > 0.10f && hi < 0.90f, L"negative control bounds must be strictly interior");

			// 1. Already cropped to active picture {0, 276, 3840, 1884} -> (0.0, 1.0), zero double-clamping.
			lo = 0.2f;
			hi = 0.8f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 0, 276, 3840, 1884, 3840, 2160, true,
				0.0f, 276.0f, 3840.0f, 1884.0f, lo, hi);
			Assert::AreEqual(0.0f, lo, 0.0f, L"already-cropped active picture must yield activeLo == 0.0 (no double-clamp)");
			Assert::AreEqual(1.0f, hi, 0.0f, L"already-cropped active picture must yield activeHi == 1.0 (no double-clamp)");

			// 2. Partial subtitle-bar crop {0, 276, 3840, 2000}: top bar removed, 116 px of bottom bar remain.
			//    Active picture spans [276, 1884] inside crop [276, 2000] (span 1724) -> (0.0, 1608/1724).
			lo = -1.0f;
			hi = -1.0f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 0, 276, 3840, 1884, 3840, 2160, true,
				0.0f, 276.0f, 3840.0f, 2000.0f, lo, hi);
			Assert::AreEqual(0.0f, lo, 0.0f, L"partial bottom-subtitle crop must keep top edge at 0.0");
			Assert::AreEqual(static_cast<float>(1608.0 / 1724.0), hi, kTol,
				L"partial bottom-subtitle crop must clamp only the remaining bottom bar (1608/1724)");

			// 3. Symmetric horizontal partial crop on pillarbox {240, 0, 1680, 1080} on 1920x1080:
			//    crop {120, 0, 1680, 1080} (span 1560) leaves 120 px of left bar -> (120/1560, 1.0).
			lo = -1.0f;
			hi = -1.0f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 240, 0, 1680, 1080, 1920, 1080, false,
				120.0f, 0.0f, 1680.0f, 1080.0f, lo, hi);
			Assert::AreEqual(static_cast<float>(120.0 / 1560.0), lo, kTol,
				L"partial left-bar horizontal crop must clamp only the remaining left bar (120/1560)");
			Assert::AreEqual(1.0f, hi, 0.0f, L"partial left-bar horizontal crop must keep right edge at 1.0");

			// 4. Zoomed strictly inside active picture {0, 400, 3840, 1700} -> (0.0, 1.0).
			lo = 0.3f;
			hi = 0.7f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 0, 276, 3840, 1884, 3840, 2160, true,
				0.0f, 400.0f, 3840.0f, 1700.0f, lo, hi);
			Assert::AreEqual(0.0f, lo, 0.0f, L"zoomed-in crop inside active picture must yield activeLo == 0.0");
			Assert::AreEqual(1.0f, hi, 0.0f, L"zoomed-in crop inside active picture must yield activeHi == 1.0");

			// 5. Empty, zero, inverted, NaN, and Inf crops cleanly fall back to full raster [0, size].
			const float nan = std::numeric_limits<float>::quiet_NaN();
			const float inf = std::numeric_limits<float>::infinity();
			struct BadCrop { float y0; float y1; const wchar_t* label; };
			const BadCrop badCrops[] = {
				{ 0.0f,    0.0f,    L"empty zero crop" },
				{ 500.0f,  500.0f,  L"zero-height crop" },
				{ 1884.0f, 276.0f,  L"inverted crop" },
				{ nan,     2160.0f, L"NaN cropY0" },
				{ 0.0f,    nan,     L"NaN cropY1" },
				{ -inf,    2160.0f, L"-Inf cropY0" },
				{ 0.0f,    inf,     L"+Inf cropY1" },
			};
			for (const BadCrop& bc : badCrops)
			{
				lo = -1.0f;
				hi = -1.0f;
				Vpv::RendererHost::ComputeNlsActiveRange(
					true, 0, 276, 3840, 1884, 3840, 2160, true,
					0.0f, bc.y0, 3840.0f, bc.y1, lo, hi);
				Assert::AreEqual(fullLo, lo, kTol, bc.label);
				Assert::AreEqual(fullHi, hi, kTol, bc.label);
			}
		}

		TEST_METHOD(ComputeNlsActiveRangeResetsStaleOutputsOnUntrustedInvalidOrDisjointInputs)
		{
			// Positive control: valid trusted picture overwrites pre-filled stale outputs with real bounds.
			float lo = 0.23f;
			float hi = 0.77f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 0, 276, 3840, 1884, 3840, 2160, true,
				0.0f, 0.0f, 3840.0f, 2160.0f, lo, hi);
			Assert::AreEqual(static_cast<float>(276.0 / 2160.0), lo, kTol, L"positive control must overwrite stale lo");
			Assert::AreEqual(static_cast<float>(1884.0 / 2160.0), hi, kTol, L"positive control must overwrite stale hi");

			auto expectReset = [](bool available, int l, int t, int r, int b, int w, int h,
				bool vert, float cx0, float cy0, float cx1, float cy1, const wchar_t* label)
			{
				float outLo = 0.23f;
				float outHi = 0.77f;
				Vpv::RendererHost::ComputeNlsActiveRange(
					available, l, t, r, b, w, h, vert, cx0, cy0, cx1, cy1, outLo, outHi);
				Assert::AreEqual(0.0f, outLo, 0.0f, label);
				Assert::AreEqual(1.0f, outHi, 0.0f, label);
			};

			// Untrusted picture (available == false), even with otherwise valid coordinates.
			expectReset(false, 0, 276, 3840, 1884, 3840, 2160, true,
				0.0f, 0.0f, 3840.0f, 2160.0f, L"!trustedAvailable must reset stale outputs to (0, 1)");

			// Invalid raster dimensions.
			expectReset(true, 0, 276, 3840, 1884, 0, 2160, true,
				0.0f, 0.0f, 3840.0f, 2160.0f, L"rasterW == 0 must reset stale outputs");
			expectReset(true, 0, 276, 3840, 1884, 3840, 0, true,
				0.0f, 0.0f, 3840.0f, 2160.0f, L"rasterH == 0 must reset stale outputs");
			expectReset(true, 0, 276, 3840, 1884, -3840, 2160, false,
				0.0f, 0.0f, 3840.0f, 2160.0f, L"negative rasterW must reset stale outputs");
			expectReset(true, 0, 276, 3840, 1884, 3840, -2160, true,
				0.0f, 0.0f, 3840.0f, 2160.0f, L"negative rasterH must reset stale outputs");

			// Inverted or zero-span trusted rect.
			expectReset(true, 0, 1884, 3840, 276, 3840, 2160, true,
				0.0f, 0.0f, 3840.0f, 2160.0f, L"inverted vertical trusted rect must reset stale outputs");
			expectReset(true, 0, 500, 3840, 500, 3840, 2160, true,
				0.0f, 0.0f, 3840.0f, 2160.0f, L"zero-height trusted rect must reset stale outputs");
			expectReset(true, 1680, 0, 240, 1080, 1920, 1080, false,
				0.0f, 0.0f, 1920.0f, 1080.0f, L"inverted horizontal trusted rect must reset stale outputs");
			expectReset(true, 960, 0, 960, 1080, 1920, 1080, false,
				0.0f, 0.0f, 1920.0f, 1080.0f, L"zero-width trusted rect must reset stale outputs");

			// Disjoint crop & trusted rect (crop strictly inside top bar, bottom bar, or touching at one edge).
			expectReset(true, 0, 276, 3840, 1884, 3840, 2160, true,
				0.0f, 0.0f, 3840.0f, 200.0f, L"disjoint top-bar crop must reset stale outputs to (0, 1)");
			expectReset(true, 0, 276, 3840, 1884, 3840, 2160, true,
				0.0f, 1920.0f, 3840.0f, 2160.0f, L"disjoint bottom-bar crop must reset stale outputs to (0, 1)");
			expectReset(true, 0, 276, 3840, 1884, 3840, 2160, true,
				0.0f, 0.0f, 3840.0f, 276.0f, L"zero-overlap touching crop must reset stale outputs to (0, 1)");

			// 9-arg overload also clears stale values when untrusted.
			lo = 0.23f;
			hi = 0.77f;
			Vpv::RendererHost::ComputeNlsActiveRange(false, 0, 276, 3840, 1884, 3840, 2160, true, lo, hi);
			Assert::AreEqual(0.0f, lo, 0.0f, L"9-arg overload must reset stale lo when !trustedAvailable");
			Assert::AreEqual(1.0f, hi, 0.0f, L"9-arg overload must reset stale hi when !trustedAvailable");
		}

		TEST_METHOD(SetNlsActiveRangeUpdatesOnlyFloatActiveParamsAndSanitizesInvalidBounds)
		{
			pl_var_data stretchData{}; stretchData.f = 1.33f;
			pl_var_data axisData{};    axisData.f = 1.0f;
			pl_var_data sampData{};    sampData.f = 1.0f;
			pl_var_data loData{};      loData.f = 0.0f;
			pl_var_data hiData{};      hiData.f = 1.0f;
			pl_var_data intLoData{};   intLoData.i = 42;
			pl_var_data unnamedData{}; unnamedData.f = 9.5f;

			pl_hook_par pars[8] = {};
			pars[0].name = "stretch_ratio"; pars[0].type = PL_VAR_FLOAT; pars[0].data = &stretchData;
			pars[1].name = "warp_axis";     pars[1].type = PL_VAR_FLOAT; pars[1].data = &axisData;
			pars[2].name = "sampling";      pars[2].type = PL_VAR_FLOAT; pars[2].data = &sampData;
			pars[3].name = "active_lo";     pars[3].type = PL_VAR_FLOAT; pars[3].data = &loData;
			pars[4].name = "active_hi";     pars[4].type = PL_VAR_FLOAT; pars[4].data = &hiData;
			pars[5].name = "active_lo";     pars[5].type = PL_VAR_SINT;  pars[5].data = &intLoData;
			pars[6].name = nullptr;         pars[6].type = PL_VAR_FLOAT; pars[6].data = &unnamedData;
			pars[7].name = "active_hi";     pars[7].type = PL_VAR_FLOAT; pars[7].data = nullptr;

			pl_hook hook{};
			hook.parameters = pars;
			hook.num_parameters = 8;

			auto assertUnrelatedUntouched = [&]()
			{
				Assert::AreEqual(1.33f, stretchData.f, 0.0f, L"stretch_ratio must remain untouched");
				Assert::AreEqual(1.0f, axisData.f, 0.0f, L"warp_axis must remain untouched");
				Assert::AreEqual(1.0f, sampData.f, 0.0f, L"sampling must remain untouched");
				Assert::AreEqual(42, intLoData.i, L"non-float PL_VAR_SINT active_lo must remain untouched");
				Assert::AreEqual(9.5f, unnamedData.f, 0.0f, L"unnamed parameter must remain untouched");
			};

			// Valid interior update (proves writes actually take effect).
			Vpv::RendererHost::SetNlsActiveRange(&hook, 0.125f, 0.875f);
			Assert::AreEqual(0.125f, loData.f, 0.0f, L"valid active_lo must be written");
			Assert::AreEqual(0.875f, hiData.f, 0.0f, L"valid active_hi must be written");
			assertUnrelatedUntouched();

			// Partial out-of-range inputs clamp cleanly to [0, 1].
			Vpv::RendererHost::SetNlsActiveRange(&hook, -0.25f, 0.75f);
			Assert::AreEqual(0.0f, loData.f, 0.0f, L"negative active_lo clamps to 0.0");
			Assert::AreEqual(0.75f, hiData.f, 0.0f, L"in-range active_hi preserved when lo clamped");
			Vpv::RendererHost::SetNlsActiveRange(&hook, 0.25f, 1.50f);
			Assert::AreEqual(0.25f, loData.f, 0.0f, L"in-range active_lo preserved when hi clamped");
			Assert::AreEqual(1.0f, hiData.f, 0.0f, L"excessive active_hi clamps to 1.0");
			assertUnrelatedUntouched();

			// NaN / Inf / inverted / equal / collapsed out-of-range inputs sanitize to (0.0, 1.0),
			// actively overwriting stale valid values (0.2, 0.8).
			const float nan = std::numeric_limits<float>::quiet_NaN();
			const float inf = std::numeric_limits<float>::infinity();
			struct BadRange { float lo; float hi; const wchar_t* label; };
			const BadRange badRanges[] = {
				{ nan,    0.8f,  L"NaN lo" },
				{ 0.2f,   nan,   L"NaN hi" },
				{ -inf,   0.8f,  L"-Inf lo" },
				{ 0.2f,   inf,   L"+Inf hi" },
				{ 0.8f,   0.2f,  L"inverted bounds (0.8, 0.2)" },
				{ 0.5f,   0.5f,  L"equal bounds (0.5, 0.5)" },
				{ -0.5f, -0.1f,  L"both negative bounds collapse -> sanitize to (0, 1)" },
				{ 1.2f,   1.8f,  L"both > 1 bounds collapse -> sanitize to (0, 1)" },
			};
			for (const BadRange& br : badRanges)
			{
				Vpv::RendererHost::SetNlsActiveRange(&hook, 0.2f, 0.8f);
				Assert::AreEqual(0.2f, loData.f, 0.0f, L"pre-condition: stale lo armed");
				Assert::AreEqual(0.8f, hiData.f, 0.0f, L"pre-condition: stale hi armed");

				Vpv::RendererHost::SetNlsActiveRange(&hook, br.lo, br.hi);
				Assert::AreEqual(0.0f, loData.f, 0.0f, br.label);
				Assert::AreEqual(1.0f, hiData.f, 0.0f, br.label);
				assertUnrelatedUntouched();
			}

			// Safe no-ops on null hook, null parameters array, and hooks without active_lo/active_hi (e.g. Bill's NLS.glsl).
			Vpv::RendererHost::SetNlsActiveRange(nullptr, 0.2f, 0.8f);

			pl_hook nullParsHook{};
			nullParsHook.parameters = nullptr;
			nullParsHook.num_parameters = 4;
			Vpv::RendererHost::SetNlsActiveRange(&nullParsHook, 0.2f, 0.8f);

			pl_var_data billStretch{}; billStretch.f = 1.25f;
			pl_var_data billAxis{};    billAxis.f = 0.0f;
			pl_hook_par billPars[2] = {};
			billPars[0].name = "stretch_ratio"; billPars[0].type = PL_VAR_FLOAT; billPars[0].data = &billStretch;
			billPars[1].name = "warp_axis";     billPars[1].type = PL_VAR_FLOAT; billPars[1].data = &billAxis;
			pl_hook billHook{};
			billHook.parameters = billPars;
			billHook.num_parameters = 2;
			Vpv::RendererHost::SetNlsActiveRange(&billHook, 0.15f, 0.85f);
			Assert::AreEqual(1.25f, billStretch.f, 0.0f, L"NLS.glsl-like hook stretch_ratio untouched");
			Assert::AreEqual(0.0f, billAxis.f, 0.0f, L"NLS.glsl-like hook warp_axis untouched");
		}

		TEST_METHOD(KnownNlsMappingAcceptsVpNlsVariantsCaseInsensitivelyAndRejectsUnknown)
		{
			const auto classicParams = ClassicNlsParams();
			const auto plusParams = PlusNlsParams();
			const auto supersetParams = SupersetNlsParams();

			// Reference baselines from NLS.glsl (plus=false) and NLSPlus.glsl (plus=true).
			for (bool verticalWarp : { false, true })
			{
				ConfiguredShaderRule billClassic;
				billClassic.filename = "shaders\\NLS.glsl";
				const auto refClassic = Vpv::RendererHost::KnownNlsMapping(billClassic, classicParams, 1.33, verticalWarp);
				Assert::IsTrue(refClassic.valid, L"NLS.glsl baseline must be valid");

				ConfiguredShaderRule billPlus;
				billPlus.filename = "shaders\\NLSPlus.glsl";
				const auto refPlus = Vpv::RendererHost::KnownNlsMapping(billPlus, plusParams, 1.33, verticalWarp);
				Assert::IsTrue(refPlus.valid, L"NLSPlus.glsl baseline must be valid");

				// vp_NLS.glsl variants (bare, forward slash, backslash, mixed/upper case) -> plus=false.
				const char* classicNames[] = {
					"vp_NLS.glsl",
					"shaders/vp_NLS.glsl",
					"C:\\Shaders\\VP_NLS.GLSL",
					"shaders\\Vp_Nls.Glsl",
				};
				for (const char* path : classicNames)
				{
					ConfiguredShaderRule r;
					r.filename = path;
					const auto got = Vpv::RendererHost::KnownNlsMapping(r, classicParams, 1.33, verticalWarp);
					AssertMappingsEqual(refClassic, got, L"vp_NLS.glsl must match NLS.glsl mapping (plus=false)");
				}

				// vp_NLSPlus.glsl variants (bare, forward slash, backslash, mixed/upper case) -> plus=true.
				const char* plusNames[] = {
					"vp_NLSPlus.glsl",
					"shaders/vp_NLSPlus.glsl",
					"C:\\Shaders\\VP_NLSPLUS.GLSL",
					"shaders\\Vp_NlsPlus.Glsl",
				};
				for (const char* path : plusNames)
				{
					ConfiguredShaderRule r;
					r.filename = path;
					const auto got = Vpv::RendererHost::KnownNlsMapping(r, plusParams, 1.33, verticalWarp);
					AssertMappingsEqual(refPlus, got, L"vp_NLSPlus.glsl must match NLSPlus.glsl mapping (plus=true)");
				}
			}

			// Schema discrimination control: vp_NLS requires classic params (center_protection),
			// vp_NLSPlus requires plus params (axis_balance + horizontal/vertical center protection).
			ConfiguredShaderRule vpClassic;
			vpClassic.filename = "vp_NLS.glsl";
			Assert::IsFalse(Vpv::RendererHost::KnownNlsMapping(vpClassic, plusParams, 1.33, false).valid,
				L"vp_NLS.glsl (plus=false) must reject plus-only parameter map missing center_protection");

			ConfiguredShaderRule vpPlus;
			vpPlus.filename = "vp_NLSPlus.glsl";
			Assert::IsFalse(Vpv::RendererHost::KnownNlsMapping(vpPlus, classicParams, 1.33, false).valid,
				L"vp_NLSPlus.glsl (plus=true) must reject classic-only parameter map missing axis_balance");

			// Negative controls: unknown shader names must be rejected even with a complete superset parameter map.
			const char* unknownNames[] = {
				"",
				"shaders\\CustomNls.glsl",
				"shaders\\vp_NLS2.glsl",
				"shaders\\vp_NLS.glsl.bak",
				"shaders\\NLS_custom.glsl",
				"shaders\\my_vp_NLS.glsl",
			};
			for (const char* path : unknownNames)
			{
				ConfiguredShaderRule r;
				r.filename = path;
				Assert::IsFalse(Vpv::RendererHost::KnownNlsMapping(r, supersetParams, 1.33, false).valid,
					L"negative control: unknown shader name must return invalid mapping");
				Assert::IsFalse(Vpv::RendererHost::KnownNlsMapping(r, supersetParams, 1.33, true).valid,
					L"negative control: unknown shader name must return invalid mapping (vertical)");
			}
		}
	};
}
