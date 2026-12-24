// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Red-Team GPU hook verification for shaders/vp_cam16_appearance.glsl (S2-B1, S2-H1, S2-H2, CT-H6):
// compiles and dispatches the real bundled PREOUTPUT shader through libplacebo (pl_mpv_user_shader_parse
// + pl_render_image into RGBA32F on WARP unless VP_TEST_GPU=hardware) and checks it against an
// independent CPU CAM16 reference with same-input negative controls.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/colour/appearance/AppearanceStage.h>
#include <VP-V/modules/colour/appearance/Cam16.h>
#include <VP-V/modules/colour/appearance/Cam16LutCache.h>
#include <VP-V/modules/colour/appearance/Cam16Uniforms.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveFrame.h>
#include <VP-V/modules/drive/led_compensation/LedSdrLiftMethods.h>
#include <VP-V/modules/drive/led_measure/LedMeasurementHook.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutStage.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/segments/OutputSegments.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		// ITU-R BT.2020-2 Table 4 CIE xy primaries (D65 white from DvMath::kD65).
		constexpr double kBt2020Red[2] = { 0.708, 0.292 };
		constexpr double kBt2020Green[2] = { 0.170, 0.797 };
		constexpr double kBt2020Blue[2] = { 0.131, 0.046 };

		inline pl_frame FloatRgbFrame(pl_tex texture, enum pl_color_primaries primaries, enum pl_color_transfer transfer)
		{
			pl_frame frame{};
			frame.num_planes = 1;
			frame.planes[0].texture = texture;
			frame.planes[0].components = 4;
			frame.planes[0].component_mapping[0] = 0;
			frame.planes[0].component_mapping[1] = 1;
			frame.planes[0].component_mapping[2] = 2;
			frame.planes[0].component_mapping[3] = 3;
			frame.repr.sys = PL_COLOR_SYSTEM_RGB;
			frame.repr.levels = PL_COLOR_LEVELS_FULL;
			frame.color.primaries = primaries;
			frame.color.transfer = transfer;
			return frame;
		}

		struct AppearanceHook
		{
			CustomHookChain::Chain chain;
			const pl_hook* hook = nullptr;

			explicit AppearanceHook(TargetLutGpuFixture& fixture)
				: chain({
					[](const std::string& name, std::string& source, std::string& reason)
					{
						source = LoadBundledShader(name.c_str());
						reason = "bundled shader not found";
						return !source.empty();
					},
					[&fixture](const std::string& source) -> const pl_hook*
					{
						return pl_mpv_user_shader_parse(fixture.Gpu(), source.data(), source.size());
					},
					[](const pl_hook*& h) { pl_mpv_user_shader_destroy(&h); } })
			{
				ConfiguredShaderRule rule;
				rule.name = "cam16_appearance";
				rule.filename = "vp_cam16_appearance.glsl";
				chain.Configure({ rule });
				CustomHookChain::TemplateValues values;
				values.outputWidth = values.outputHeight = 64;
				chain.Ensure(values);
				std::vector<const pl_hook*> hooks;
				chain.Collect(false, hooks);
				Assert::AreEqual(size_t{ 1 }, hooks.size(), L"libplacebo rejected vp_cam16_appearance.glsl");
				Assert::IsTrue((hooks[0]->stages & PL_HOOK_PRE_OUTPUT) != 0, L"vp_cam16_appearance.glsl must hook PREOUTPUT");
				hook = hooks[0];
			}
		};

		inline void ApplyParameters(const pl_hook* hook, const AppearanceStage::ParameterList& params)
		{
			Assert::IsFalse(params.empty(), L"AppearanceStage::Decide produced no shader parameters");
			for (const auto& p : params)
			{
				const std::wstring name(p.first, p.first + std::strlen(p.first));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, p.first, p.second),
					(L"SetHookParameter failed for " + name).c_str());
			}
		}

		// Renders a 1D strip of RGBA32F pixels (duplicated to 2 rows) through `hook` with identical source
		// and target colour spaces so libplacebo itself is identity and only the PREOUTPUT hook acts.
		inline std::vector<std::array<float, 3>> RenderFloatPixels(
			TargetLutGpuFixture& fixture,
			const pl_hook* hook,
			enum pl_color_primaries primaries,
			enum pl_color_transfer transfer,
			const std::vector<std::array<float, 3>>& pixels)
		{
			const int width = static_cast<int>(pixels.size());
			const int height = 2;
			Assert::IsTrue(width > 0);

			std::vector<float> rgba(static_cast<size_t>(width) * height * 4, 1.0f);
			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < width; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * width + x) * 4;
					rgba[idx + 0] = pixels[static_cast<size_t>(x)][0];
					rgba[idx + 1] = pixels[static_cast<size_t>(x)][1];
					rgba[idx + 2] = pixels[static_cast<size_t>(x)][2];
					rgba[idx + 3] = 1.0f;
				}
			}

			pl_gpu gpu = fixture.Gpu();
			pl_fmt format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(format, L"No host-readable RGBA32F render format is available");

			pl_tex_params sourceParams{};
			sourceParams.w = width;
			sourceParams.h = height;
			sourceParams.format = format;
			sourceParams.sampleable = true;
			sourceParams.initial_data = rgba.data();
			pl_tex source = pl_tex_create(gpu, &sourceParams);
			Assert::IsNotNull(source, L"Failed to create RGBA32F source texture");

			pl_tex_params targetParams{};
			targetParams.w = width;
			targetParams.h = height;
			targetParams.format = format;
			targetParams.renderable = true;
			targetParams.host_readable = true;
			pl_tex target = pl_tex_create(gpu, &targetParams);
			Assert::IsNotNull(target, L"Failed to create RGBA32F target texture");

			pl_frame image = FloatRgbFrame(source, primaries, transfer);
			pl_frame out = FloatRgbFrame(target, primaries, transfer);
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
			params.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
			params.output_fbo_float32 = true;
#endif
			if (hook)
			{
				params.hooks = &hook;
				params.num_hooks = 1;
			}
			Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params), L"pl_render_image failed");
			pl_gpu_finish(gpu);

			std::vector<float> downloaded(rgba.size(), 0.0f);
			pl_tex_transfer_params download{};
			download.tex = target;
			download.ptr = downloaded.data();
			Assert::IsTrue(pl_tex_download(gpu, &download), L"pl_tex_download failed");

			pl_tex_destroy(gpu, &target);
			pl_tex_destroy(gpu, &source);

			std::vector<std::array<float, 3>> result(static_cast<size_t>(width));
			for (int x = 0; x < width; ++x)
			{
				const size_t idx = static_cast<size_t>(x) * 4;
				result[static_cast<size_t>(x)] = { { downloaded[idx + 0], downloaded[idx + 1], downloaded[idx + 2] } };
			}
			return result;
		}

		inline std::array<double, 3> MulRowMajor3(const double m[9], const std::array<double, 3>& v)
		{
			return { {
				m[0] * v[0] + m[1] * v[1] + m[2] * v[2],
				m[3] * v[0] + m[4] * v[1] + m[5] * v[2],
				m[6] * v[0] + m[7] * v[1] + m[8] * v[2]
			} };
		}

		inline double FlareReference(double o, double f, double upper)
		{
			if (!(f > 0.0))
				return o;
			o = (std::max)(0.0, o);
			return (o * (o + f) / (o + 2.0 * f)) * ((upper + 2.0 * f) / (upper + f));
		}

		inline double Smoothstep(double edge0, double edge1, double x)
		{
			if (!(edge1 > edge0))
				return x >= edge1 ? 1.0 : 0.0;
			const double t = (std::min)(1.0, (std::max)(0.0, (x - edge0) / (edge1 - edge0)));
			return t * t * (3.0 - 2.0 * t);
		}

		// Independent CPU reference for the CAM16 appearance stage using Cam16::Forward / Inverse
		// and DvMath PQ / matrix maths directly. When `simulatePreFixSdrCeiling` is true, runs the
		// broken pre-fix baseline (upper = 1.0 gamut bisection + SDR-normalized flare) on the exact
		// same input pixel for in-test negative controls.
		inline std::array<double, 3> CpuReferenceAppearancePixel(
			const AppearanceStage::Inputs& in,
			const AppearanceStage::Decision& d,
			const std::array<double, 3>& rgbIn,
			double veilOverride = -1.0,
			bool simulatePreFixSdrCeiling = false,
			double huntScaleOverride = -1.0)
		{
			if (!(in.strength > 0.0))
				return rgbIn;

			const std::array<double, 3> rgbClean = { {
				std::isfinite(rgbIn[0]) ? rgbIn[0] : 0.0,
				std::isfinite(rgbIn[1]) ? rgbIn[1] : 0.0,
				std::isfinite(rgbIn[2]) ? rgbIn[2] : 0.0
			} };
			const std::array<double, 3> inRange = { {
				(std::min)(1.0, (std::max)(0.0, rgbClean[0])),
				(std::min)(1.0, (std::max)(0.0, rgbClean[1])),
				(std::min)(1.0, (std::max)(0.0, rgbClean[2]))
			} };
			const std::array<double, 3> excess = { {
				rgbClean[0] - inRange[0],
				rgbClean[1] - inRange[1],
				rgbClean[2] - inRange[2]
			} };
			const bool outside = excess[0] != 0.0 || excess[1] != 0.0 || excess[2] != 0.0;
			const bool allBelow = rgbClean[0] <= 0.0 && rgbClean[1] <= 0.0 && rgbClean[2] <= 0.0;
			const bool allAbove = rgbClean[0] >= 1.0 && rgbClean[1] >= 1.0 && rgbClean[2] >= 1.0;
			// W23-NEON-H3 (3ad95bc94): only wholly-BTB bypasses raw; wholly-WTW adapts (1,1,1) and adds excess for C0 corner continuity.
			if (outside && (allBelow || (simulatePreFixSdrCeiling && allAbove)))
				return rgbClean;

			const double refNits = d.referenceWhiteNits;
			const double screenNits = in.screenWhiteNits > 0.0 ? in.screenWhiteNits : refNits;
			const double veil = veilOverride >= 0.0 ? veilOverride : static_cast<double>(d.uniforms.veil);

			ExtendedRange::Transfer trc;
			trc.kind = static_cast<ExtendedRange::TransferKind>(in.transferKind);
			trc.param = static_cast<float>(in.transferParam);

			auto toRel = [&](double v) -> double
			{
				if (in.signalPq)
					return DvMath::NitsFromPq(v) / (std::max)(refNits, 1e-6);
				if (in.transferKind > 0)
					return ExtendedRange::ToLinear(trc, v);
				return std::pow((std::max)(v, 0.0), (std::max)(in.outputGamma, 1e-6));
			};
			auto fromRel = [&](double r) -> double
			{
				r = (std::max)(r, 0.0);
				if (in.signalPq)
					return DvMath::PqFromNits(r * (simulatePreFixSdrCeiling ? screenNits : refNits));
				if (in.transferKind > 0)
					return ExtendedRange::FromLinear(trc, r);
				return std::pow(r, 1.0 / (std::max)(in.outputGamma, 1e-6));
			};

			double fromXyz[9] = {};
			Assert::IsTrue(DvMath::Invert(in.rgbToXyz, fromXyz), L"Output primaries matrix must be invertible");

			Cam16::UniformInputs ui;
			ui.referenceWhiteNits = refNits;
			ui.screenWhiteNits = screenNits;
			ui.referenceSurround = Cam16::kSurroundDim;
			ui.screenSurround = d.room.surround;
			ui.veilNits = d.room.veilNits;
			ui.strength = in.strength;
			AppearanceStage::WhiteXyz(in.rgbToXyz, ui.whiteXyz);

			const Cam16::Prepared refPrep = Cam16::Prepare(Cam16::ReferenceConditions(ui));
			const Cam16::Prepared scrPrep = Cam16::Prepare(Cam16::ScreenConditions(ui));

			const std::array<double, 3> lin = { { toRel(inRange[0]), toRel(inRange[1]), toRel(inRange[2]) } };
			const std::array<double, 3> xyz100 = MulRowMajor3(in.rgbToXyz, { { lin[0] * 100.0, lin[1] * 100.0, lin[2] * 100.0 } });
			Cam16::Appearance jmh = Cam16::Forward(refPrep, { { xyz100[0], xyz100[1], xyz100[2] } });
			const double huntScale = huntScaleOverride >= 0.0 ? huntScaleOverride : d.huntScale;
			jmh.M *= huntScale;

			auto invLin = [&](double m) -> std::array<double, 3>
			{
				const Cam16::Vec3 outXyz = Cam16::Inverse(scrPrep, jmh.J, m, jmh.h);
				const std::array<double, 3> scaled = MulRowMajor3(fromXyz, { { outXyz[0], outXyz[1], outXyz[2] } });
				return { { scaled[0] * 0.01, scaled[1] * 0.01, scaled[2] * 0.01 } };
			};

			// POD2-H2 (432818710): Cam16::Inverse outputs XYZ_scr with Yw_scr = 100, which maps to refNits-relative units (not screenNits).
			const double upper = (!simulatePreFixSdrCeiling && in.signalPq) ? (10000.0 / (std::max)(refNits, 1e-6)) : 1.0;
			auto outOfRange = [upper](const std::array<double, 3>& c) -> bool
			{
				return !(c[0] >= -1e-4 && c[0] <= upper + 1e-4 &&
					c[1] >= -1e-4 && c[1] <= upper + 1e-4 &&
					c[2] >= -1e-4 && c[2] <= upper + 1e-4);
			};

			std::array<double, 3> outLin = invLin(jmh.M);
			if (outOfRange(outLin))
			{
				double lo = 0.0;
				double hi = jmh.M;
				bool foundInRange = !outOfRange(invLin(0.0));
				for (int i = 0; i < 6; ++i)
				{
					const double mid = 0.5 * (lo + hi);
					if (outOfRange(invLin(mid)))
						hi = mid;
					else
					{
						lo = mid;
						foundInRange = true;
					}
				}
				const std::array<double, 3> bisected = invLin(lo);
				const bool origFinite =
					std::isfinite(outLin[0]) && std::fabs(outLin[0]) <= 1e30 &&
					std::isfinite(outLin[1]) && std::fabs(outLin[1]) <= 1e30 &&
					std::isfinite(outLin[2]) && std::fabs(outLin[2]) <= 1e30;
				const bool bisFinite =
					std::isfinite(bisected[0]) && std::fabs(bisected[0]) <= 1e30 &&
					std::isfinite(bisected[1]) && std::fabs(bisected[1]) <= 1e30 &&
					std::isfinite(bisected[2]) && std::fabs(bisected[2]) <= 1e30;
				if (simulatePreFixSdrCeiling || (foundInRange && bisFinite))
				{
					outLin = bisected;
				}
				else if (origFinite && bisFinite)
				{
					// W6 fix B2 + T1-P1-1: when D < 1 at J ~ 100 makes even M = 0 (equi-energy E) leave [-1e-4, upper + 1e-4]^3,
					// blend C^0-continuously from bisected (e0 -> 1e-4+) toward outLin so peak white still reaches alpha = 1
					// (display-clipped outLin) while foundInRange -> !foundInRange transitions have zero discontinuity.
					auto oorExcess = [upper](const std::array<double, 3>& c) -> double
					{
						const double hiCh = (std::max)(c[0], (std::max)(c[1], c[2])) - upper;
						const double loCh = -(std::min)(c[0], (std::min)(c[1], c[2]));
						return (std::max)(0.0, (std::max)(hiCh, loCh));
					};
					const double e0 = oorExcess(bisected);
					const double e1 = oorExcess(outLin);
					const double alpha = (std::min)(1.0, (std::max)(0.0, (e0 - 1e-4) / (std::max)(e1 - 1e-4, 1e-12)));
					for (int c = 0; c < 3; ++c)
					{
						const double blended = bisected[c] + (outLin[c] - bisected[c]) * alpha;
						outLin[c] = (std::min)(upper, (std::max)(0.0, blended));
					}
				}
				else
				{
					const std::array<double, 3> zeroLin = { { 0.0, 0.0, 0.0 } };
					const std::array<double, 3>& src = origFinite ? outLin : (bisFinite ? bisected : zeroLin);
					for (int c = 0; c < 3; ++c)
						outLin[c] = (std::min)(upper, (std::max)(0.0, src[c]));
				}
			}

			const double veilRel = (!simulatePreFixSdrCeiling && in.signalPq) ? veil * (screenNits / (std::max)(refNits, 1e-6)) : veil;
			for (int c = 0; c < 3; ++c)
				outLin[c] = FlareReference(outLin[c], veilRel, upper);

			const double luma = in.rgbToXyz[3] * lin[0] + in.rgbToXyz[4] * lin[1] + in.rgbToXyz[5] * lin[2];
			const double knee = (std::min)(0.5, (std::max)(0.0, in.toeKnee));
			// W23-C2-S3-L2 (bff541a87): apx_knee is an SDR code fraction converted via apx_gamma even on PQ outputs.
			const double kneeRel = (!simulatePreFixSdrCeiling && in.signalPq) ? std::pow(knee, (std::max)(in.outputGamma, 1e-6)) : toRel(knee);
			const double toe = knee > 0.0 ? Smoothstep(0.0, kneeRel, luma) : 1.0;
			const double w = (std::min)(1.0, (std::max)(0.0, in.strength)) * toe;

			std::array<double, 3> res{};
			for (int c = 0; c < 3; ++c)
			{
				const double inScreen = (simulatePreFixSdrCeiling && in.signalPq) ? lin[c] * (refNits / (std::max)(screenNits, 1e-6)) : lin[c];
				res[c] = fromRel(inScreen + (outLin[c] - inScreen) * w) + excess[c];
			}
			return res;
		}

		inline double PqChromaSpread(const std::array<float, 3>& px)
		{
			const double mn = (std::min)(static_cast<double>(px[0]), (std::min)(static_cast<double>(px[1]), static_cast<double>(px[2])));
			const double mx = (std::max)(static_cast<double>(px[0]), (std::max)(static_cast<double>(px[1]), static_cast<double>(px[2])));
			return mx - mn;
		}

		inline double PqChromaSpread(const std::array<double, 3>& px)
		{
			const double mn = (std::min)(px[0], (std::min)(px[1], px[2]));
			const double mx = (std::max)(px[0], (std::max)(px[1], px[2]));
			return mx - mn;
		}

		inline double PqLinearLumaNits(const double rgbToXyz[9], const std::array<float, 3>& pq)
		{
			return rgbToXyz[3] * DvMath::NitsFromPq(pq[0]) +
				rgbToXyz[4] * DvMath::NitsFromPq(pq[1]) +
				rgbToXyz[5] * DvMath::NitsFromPq(pq[2]);
		}

		inline double PqLinearLumaNits(const double rgbToXyz[9], const std::array<double, 3>& pq)
		{
			return rgbToXyz[3] * DvMath::NitsFromPq(pq[0]) +
				rgbToXyz[4] * DvMath::NitsFromPq(pq[1]) +
				rgbToXyz[5] * DvMath::NitsFromPq(pq[2]);
		}

		inline std::array<float, 3> PqPixelFromNits(double rNits, double gNits, double bNits)
		{
			return { {
				static_cast<float>(DvMath::PqFromNits(rNits)),
				static_cast<float>(DvMath::PqFromNits(gNits)),
				static_cast<float>(DvMath::PqFromNits(bNits))
			} };
		}

		inline void AssertAllFinite(const std::vector<std::array<float, 3>>& pixels, const wchar_t* label)
		{
			for (size_t i = 0; i < pixels.size(); ++i)
			{
				for (int c = 0; c < 3; ++c)
				{
					Assert::IsTrue(std::isfinite(pixels[i][c]),
						(std::wstring(label) + L": non-finite value at pixel " + std::to_wstring(i) +
							L" ch " + std::to_wstring(c)).c_str());
				}
			}
		}
	}

	TEST_CLASS(AppearanceShaderGpuTests)
	{
	public:
		// S2-B1 + CT-H6: PQ HDR highlights above screen white must preserve their chroma (gamut ceiling
		// is 10000 / screenWhiteNits, never SDR 1.0) and must NEVER be boosted by flare when veil > 0.
		BEGIN_TEST_METHOD_ATTRIBUTE(PqHdrHighlightsPreserveChromaAndDoNotBoostUnderVeil)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PqHdrHighlightsPreserveChromaAndDoNotBoostUnderVeil)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			AppearanceHook apHook(fixture);

			// Saturated HDR highlights above screen white (100 nits) + diffuse white + mid-tones + black.
			// Pixel [0] (500, 80, 80) keeps Pass-2 Lit PQ chroma spread ~0.181 (generous headroom above 0.15).
			// Pixel [1] (1500, 150, 50) collapses under the pre-fix SDR ceiling (upper = 1.0) to monochrome
			// L ~ 3.300 (relative to 100-nit screen white), so SDR-normalized flare at f = 0.10 boosts it by
			// ((3.300 + 0.10) / (3.300 + 0.20)) * (1.20 / 1.10) ~ 1.0588 (+5.88%, cleanly clearing > 1.05).
			const std::vector<std::array<float, 3>> pqInputs = {
				PqPixelFromNits(500.0, 80.0, 80.0),      // [0] red highlight
				PqPixelFromNits(1500.0, 150.0, 50.0),    // [1] intense orange-red highlight (L ~ 3.300 -> +5.88% SDR flare boost)
				PqPixelFromNits(4000.0, 800.0, 200.0),   // [2] 4000-nit bright highlight (L ~ 11.801 -> +8.15% SDR flare boost)
				PqPixelFromNits(50.0, 200.0, 1000.0),    // [3] 1000-nit cyan-blue highlight
				PqPixelFromNits(100.0, 100.0, 100.0),    // [4] diffuse white (screen white)
				PqPixelFromNits(30.0, 10.0, 5.0),        // [5] dark saturated mid-tone
				PqPixelFromNits(60.0, 45.0, 25.0),       // [6] warm mid-tone
				{ { 0.0f, 0.0f, 0.0f } }                 // [7] exact black
			};
			constexpr size_t kHighlightCount = 4;

			// Pass 1: Cinema (dark surround, veil == 0).
			AppearanceStage::Inputs inDark;
			inDark.on = true;
			inDark.strength = 1.0;
			inDark.signalPq = true;
			inDark.sourceSdr = false;
			inDark.screenWhiteNits = 100.0;
			inDark.sdrTargetNits = 203.0;
			inDark.room.room = RoomLight::Room::Cinema;
			Assert::IsTrue(AppearanceStage::RgbToXyz(kBt2020Red, kBt2020Green, kBt2020Blue, DvMath::kD65, inDark.rgbToXyz));

			RoomLight::Smoother smootherDark;
			const AppearanceStage::Decision dDark = AppearanceStage::Decide(inDark, smootherDark);
			Assert::IsTrue(dDark.active);
			Assert::AreEqual(0.0f, dDark.uniforms.veil, 0.0f);
			ApplyParameters(apHook.hook, dDark.parameters);
			const auto gpuDark = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, pqInputs);
			AssertAllFinite(gpuDark, L"PQ Cinema pass");

			for (size_t i = 0; i < pqInputs.size(); ++i)
			{
				const std::array<double, 3> ref = CpuReferenceAppearancePixel(
					inDark, dDark, { { pqInputs[i][0], pqInputs[i][1], pqInputs[i][2] } });
				for (int c = 0; c < 3; ++c)
				{
					Assert::AreEqual(ref[c], static_cast<double>(gpuDark[i][c]), 2e-3,
						(L"PQ Cinema GPU vs CPU mismatch at pixel " + std::to_wstring(i) + L" ch " + std::to_wstring(c)).c_str());
				}
			}
			for (size_t i = 0; i < kHighlightCount; ++i)
			{
				const double spread = PqChromaSpread(gpuDark[i]);
				Assert::IsTrue(spread > 0.15,
					(L"PQ Cinema HDR highlight " + std::to_wstring(i) + L" lost chroma (spread=" + std::to_wstring(spread) + L")").c_str());
			}

			// Pass 2: Lit room via Room::Auto sensor record (average surround + veil > 0 through AppearanceStage::Decide).
			AppearanceStage::Inputs inLit = inDark;
			inLit.room.room = RoomLight::Room::Auto;
			inLit.room.reflectNitsPerLux = 0.01;
			inLit.room.maxBlackNits = 5.0;
			inLit.recordAvailable = true;
			inLit.record.valid = true;
			inLit.record.smoothedLux = 300.0;   // veilNits = 3.0 -> veil = 0.03

			RoomLight::Smoother smootherLit;
			const AppearanceStage::Decision dLit = AppearanceStage::Decide(inLit, smootherLit);
			Assert::IsTrue(dLit.active);
			Assert::IsTrue(dLit.uniforms.veil > 0.02f, L"Lit room must produce non-zero veil");
			ApplyParameters(apHook.hook, dLit.parameters);
			const auto gpuLit = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, pqInputs);
			AssertAllFinite(gpuLit, L"PQ Lit pass");

			for (size_t i = 0; i < pqInputs.size(); ++i)
			{
				const std::array<double, 3> ref = CpuReferenceAppearancePixel(
					inLit, dLit, { { pqInputs[i][0], pqInputs[i][1], pqInputs[i][2] } });
				for (int c = 0; c < 3; ++c)
				{
					Assert::AreEqual(ref[c], static_cast<double>(gpuLit[i][c]), 2e-3,
						(L"PQ Lit GPU vs CPU mismatch at pixel " + std::to_wstring(i) + L" ch " + std::to_wstring(c)).c_str());
				}
			}
			for (size_t i = 0; i < kHighlightCount; ++i)
			{
				const double spread = PqChromaSpread(gpuLit[i]);
				Assert::IsTrue(spread > 0.15,
					(L"PQ Lit HDR highlight " + std::to_wstring(i) + L" lost chroma (spread=" + std::to_wstring(spread) + L")").c_str());
				const double yDark = PqLinearLumaNits(inDark.rgbToXyz, gpuDark[i]);
				const double yLit = PqLinearLumaNits(inLit.rgbToXyz, gpuLit[i]);
				Assert::IsTrue(yLit <= yDark + 1e-2,
					(L"PQ Lit highlight " + std::to_wstring(i) + L" boosted above dark pass (yLit=" +
						std::to_wstring(yLit) + L" > yDark=" + std::to_wstring(yDark) + L")").c_str());
			}

			// Pass 3: Isolated flare check on GPU — hold all CAM16 viewing uniforms identical to Pass 1
			// and raise ONLY apx_veil to 0.10 so any SDR-normalized flare boost cannot be masked by surround.
			const double kIsolatedVeil = 0.10;
			ApplyParameters(apHook.hook, dDark.parameters);
			Assert::IsTrue(CustomHookChain::SetHookParameter(apHook.hook, "apx_veil", kIsolatedVeil));
			const auto gpuVeiled = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, pqInputs);
			AssertAllFinite(gpuVeiled, L"PQ isolated-veil pass");

			for (size_t i = 0; i < kHighlightCount; ++i)
			{
				const double yDark = PqLinearLumaNits(inDark.rgbToXyz, gpuDark[i]);
				const double yVeiled = PqLinearLumaNits(inDark.rgbToXyz, gpuVeiled[i]);
				// Allow 0.5% for rgba16f PREOUTPUT FBO quantization; broken SDR flare boosts [1]/[2] by +5.88%/+8.15%.
				Assert::IsTrue(yVeiled <= yDark * 1.005,
					(L"PQ isolated flare boosted HDR highlight " + std::to_wstring(i) + L" (yVeiled=" +
						std::to_wstring(yVeiled) + L" vs yDark=" + std::to_wstring(yDark) + L")").c_str());
				for (int c = 0; c < 3; ++c)
				{
					Assert::IsTrue(gpuVeiled[i][c] <= gpuDark[i][c] + 1e-3f,
						(L"PQ isolated flare boosted channel " + std::to_wstring(c) + L" of highlight " + std::to_wstring(i)).c_str());
				}
			}

			// Mandatory in-test negative control (exact same PQ highlight pixels):
			// the pre-fix shader baseline (upper = 1.0 bisection + SDR-normalized (1+2f)/(1+f) flare)
			// BOTH crushes 1500-nit & 4000-nit highlights to monochrome grey (< 0.01 PQ spread; L ~ 3.300 and L ~ 11.801)
			// AND boosts highlight luminance strictly above veil == 0 by > +5% (+5.88% and +8.15%) under veil = 0.10.
			for (const size_t idx : { size_t{ 1 }, size_t{ 2 } })
			{
				const std::array<double, 3> px = { { pqInputs[idx][0], pqInputs[idx][1], pqInputs[idx][2] } };
				const std::array<double, 3> brokenDark = CpuReferenceAppearancePixel(inDark, dDark, px, 0.0, true);
				const std::array<double, 3> brokenVeiled = CpuReferenceAppearancePixel(inDark, dDark, px, kIsolatedVeil, true);
				const double brokenSpread = PqChromaSpread(brokenDark);
				Assert::IsTrue(brokenSpread < 0.01,
					(L"Negative control expected pre-fix SDR ceiling to strip chroma to monochrome (spread=" +
						std::to_wstring(brokenSpread) + L")").c_str());
				const double yBrokenDark = PqLinearLumaNits(inDark.rgbToXyz, brokenDark);
				const double yBrokenVeiled = PqLinearLumaNits(inDark.rgbToXyz, brokenVeiled);
				Assert::IsTrue(yBrokenVeiled > yBrokenDark * 1.05,
					(L"Negative control expected pre-fix SDR flare to boost PQ highlight above veil==0 (veiled=" +
						std::to_wstring(yBrokenVeiled) + L" vs dark=" + std::to_wstring(yBrokenDark) + L")").c_str());
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// S2-H1 + CT-H6: SDR dim-screen adaptation, exact achromatic greys (atan(0,0) safety),
		// flare toe near-black monotonicity vs naive subtract-and-clip negative control,
		// wholly-BTB/WTW passthrough, and single-channel BTB/WTW excess preservation.
		BEGIN_TEST_METHOD_ATTRIBUTE(SdrDimAdaptationNeutralGreysVeilAndBtbWtwMatchCpuReference)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SdrDimAdaptationNeutralGreysVeilAndBtbWtwMatchCpuReference)
		{
			// S2-H1 non-vacuity guard: GLSL 4.60 §8.1 leaves atan(0.0, 0.0) undefined even when a
			// particular software driver (WARP) happens to return 0 instead of NaN; ap_forward must
			// explicitly guard atan(b, a) against a == 0 && b == 0.
			{
				const std::string glsl = LoadBundledShader("vp_cam16_appearance.glsl");
				Assert::IsFalse(glsl.empty(), L"vp_cam16_appearance.glsl is readable");
				const size_t fwdPos = glsl.find("vec3 ap_forward(");
				Assert::IsTrue(fwdPos != std::string::npos, L"ap_forward found");
				const size_t invPos = glsl.find("vec3 ap_inverse(", fwdPos);
				Assert::IsTrue(invPos != std::string::npos, L"ap_inverse found");
				const std::string fwdBody = glsl.substr(fwdPos, invPos - fwdPos);
				const size_t atanPos = fwdBody.find("atan(");
				Assert::IsTrue(atanPos != std::string::npos, L"S2-H1: ap_forward atan call not found");
				const size_t lineNl = fwdBody.rfind('\n', atanPos);
				const size_t stmtStart = (lineNl != std::string::npos) ? (lineNl + 1) : 0;
				const size_t prevNl = (lineNl != std::string::npos && lineNl > 0) ? fwdBody.rfind('\n', lineNl - 1) : std::string::npos;
				const size_t windowStart = (prevNl != std::string::npos) ? (prevNl + 1) : 0;
				const std::string stmtPrefix = fwdBody.substr(stmtStart, atanPos - stmtStart);
				const std::string atanWindow = fwdBody.substr(windowStart, atanPos - windowStart);
				const bool explicitZeroCheckOnAB =
					(atanWindow.find("a == 0.0") != std::string::npos && atanWindow.find("b == 0.0") != std::string::npos) ||
					(atanWindow.find("a != 0.0") != std::string::npos && atanWindow.find("b != 0.0") != std::string::npos);
				const bool guardsAtanCall = stmtPrefix.find('?') != std::string::npos ||
					atanWindow.find("if (") != std::string::npos ||
					atanWindow.find("if(") != std::string::npos;
				Assert::IsTrue(explicitZeroCheckOnAB && guardsAtanCall,
					L"S2-H1: ap_forward must explicitly guard atan(b, a) against a == 0.0 && b == 0.0");
			}

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			AppearanceHook apHook(fixture);

			// Dim-screen SDR (48 nits vs 100-nit reference), Dim surround via geometric-mid lux + real veil (~0.05)
			// so CAM16 degree-of-adaptation F matches the Dim reference and neutral greys remain achromatic.
			AppearanceStage::Inputs in;
			in.on = true;
			in.strength = 1.0;
			in.sourceSdr = true;
			in.signalPq = false;
			in.outputGamma = 2.4;
			in.screenWhiteNits = 48.0;
			in.room.room = RoomLight::Room::Auto;
			in.room.reflectNitsPerLux = 0.2;
			in.room.maxBlackNits = 5.0;
			in.recordAvailable = true;
			in.record.valid = true;
			const double midLux = std::sqrt((in.room.anchors.luxDark + AmbientAdapt::kLuxOffset) *
				(in.room.anchors.luxLit + AmbientAdapt::kLuxOffset)) - AmbientAdapt::kLuxOffset;
			in.record.smoothedLux = midLux;

			RoomLight::Smoother smoother;
			const AppearanceStage::Decision d = AppearanceStage::Decide(in, smoother);
			Assert::IsTrue(d.active);
			Assert::IsTrue(d.uniforms.veil > 0.04f, L"Veil must be well above near-black ramp levels");
			ApplyParameters(apHook.hook, d.parameters);

			// Build deterministic pixel strip with indexed regions.
			std::vector<std::array<float, 3>> pixels;
			const size_t idxGreyBegin = pixels.size();
			for (const float g : { 0.0f, 0.1f, 0.25f, 0.5f, 0.75f, 1.0f })
				pixels.push_back({ { g, g, g } });
			const size_t idxGreyEnd = pixels.size();

			const size_t idxColorBegin = pixels.size();
			pixels.push_back({ { 0.9f, 0.2f, 0.2f } });
			pixels.push_back({ { 0.2f, 0.85f, 0.2f } });
			pixels.push_back({ { 0.2f, 0.25f, 0.9f } });
			pixels.push_back({ { 0.15f, 0.8f, 0.85f } });
			pixels.push_back({ { 0.85f, 0.2f, 0.8f } });
			pixels.push_back({ { 0.85f, 0.8f, 0.15f } });
			const size_t idxColorEnd = pixels.size();

			const size_t idxRampBegin = pixels.size();
			for (int k = 1; k <= 16; ++k)
			{
				const float v = static_cast<float>(k) / 255.0f;
				pixels.push_back({ { v, v, v } });
			}
			const size_t idxRampEnd = pixels.size();

			// Exact fp16-representable dyadic BTB / WTW values so PREOUTPUT rgba16f FBO adds zero quantization error.
			const size_t idxWholeBtb = pixels.size();
			pixels.push_back({ { -0.0625f, -0.03125f, -0.015625f } });
			const size_t idxWholeWtw = pixels.size();
			pixels.push_back({ { 1.0625f, 1.03125f, 1.09375f } });

			const size_t idxSingleWtw = pixels.size();
			pixels.push_back({ { 1.0625f, 0.5f, 0.25f } });
			const size_t idxSingleWtwBase = pixels.size();
			pixels.push_back({ { 1.0f, 0.5f, 0.25f } });

			const size_t idxSingleBtb = pixels.size();
			pixels.push_back({ { -0.0625f, 0.5f, 0.25f } });
			const size_t idxSingleBtbBase = pixels.size();
			pixels.push_back({ { 0.0f, 0.5f, 0.25f } });

			const auto gpu = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24, pixels);
			AssertAllFinite(gpu, L"SDR dim-adaptation pass");

			// 1. Neutral greys: achromatic + CPU reference parity + exact black at 0.
			for (size_t i = idxGreyBegin; i < idxGreyEnd; ++i)
			{
				Assert::IsTrue(std::fabs(gpu[i][0] - gpu[i][1]) < 1e-3f && std::fabs(gpu[i][1] - gpu[i][2]) < 1e-3f,
					(L"Neutral grey " + std::to_wstring(i - idxGreyBegin) + L" drifted from achromatic").c_str());
				const std::array<double, 3> ref = CpuReferenceAppearancePixel(
					in, d, { { pixels[i][0], pixels[i][1], pixels[i][2] } });
				for (int c = 0; c < 3; ++c)
					Assert::AreEqual(ref[c], static_cast<double>(gpu[i][c]), 2e-3, L"Neutral grey GPU vs CPU mismatch");
			}
			for (int c = 0; c < 3; ++c)
				Assert::AreEqual(0.0, static_cast<double>(gpu[idxGreyBegin][c]), 1e-5, L"Exact black must remain 0");

			// 2. Saturated RGB / CMY: CPU reference parity + non-vacuity (adaptation actually moved colours).
			double maxColorMove = 0.0;
			for (size_t i = idxColorBegin; i < idxColorEnd; ++i)
			{
				const std::array<double, 3> ref = CpuReferenceAppearancePixel(
					in, d, { { pixels[i][0], pixels[i][1], pixels[i][2] } });
				for (int c = 0; c < 3; ++c)
				{
					Assert::AreEqual(ref[c], static_cast<double>(gpu[i][c]), 2e-3,
						(L"Saturated colour " + std::to_wstring(i - idxColorBegin) + L" GPU vs CPU mismatch").c_str());
					maxColorMove = (std::max)(maxColorMove, std::fabs(static_cast<double>(gpu[i][c]) - pixels[i][c]));
				}
			}
			Assert::IsTrue(maxColorMove > 0.01, L"SDR appearance adaptation must actively transform saturated colours");

			// 3. Near-black ramp 1/255 .. 16/255 under veil: strictly positive, strictly increasing, matches CPU.
			float prev = 0.0f;
			for (size_t i = idxRampBegin; i < idxRampEnd; ++i)
			{
				const std::array<double, 3> ref = CpuReferenceAppearancePixel(
					in, d, { { pixels[i][0], pixels[i][1], pixels[i][2] } });
				for (int c = 0; c < 3; ++c)
				{
					Assert::IsTrue(gpu[i][c] > 0.0f, L"Near-black level must not be crushed to zero under veil");
					Assert::AreEqual(ref[c], static_cast<double>(gpu[i][c]), 2e-3, L"Near-black ramp GPU vs CPU mismatch");
				}
				Assert::IsTrue(gpu[i][1] > prev,
					(L"Near-black ramp must be strictly increasing at step " + std::to_wstring(i - idxRampBegin + 1)).c_str());
				prev = gpu[i][1];
			}

			// Mandatory in-test negative control (exact same near-black ramp inputs):
			// naive subtract-and-clip max(o - f, 0) crushes every near-black level with o <= f to 0.0.
			{
				const double f = static_cast<double>(d.uniforms.veil);
				int crushedCount = 0;
				for (size_t i = idxRampBegin; i < idxRampEnd; ++i)
				{
					const std::array<double, 3> noVeil = CpuReferenceAppearancePixel(
						in, d, { { pixels[i][0], pixels[i][1], pixels[i][2] } }, 0.0, false);
					const double oLin = std::pow((std::max)(0.0, noVeil[1]), in.outputGamma);
					const double naiveDisplayed = (std::max)(oLin - f, 0.0);
					if (oLin <= f)
					{
						Assert::AreEqual(0.0, naiveDisplayed, 0.0, L"Naive subtract-and-clip crushes o <= f to 0");
						++crushedCount;
					}
				}
				Assert::IsTrue(crushedCount >= 8,
					L"Negative control must verify that naive subtract-and-clip crushes at least 8 near-black levels to 0");
			}

			// 4. Wholly-BTB passes through untouched within 1e-5; wholly-WTW adapts (1,1,1) + excess for C0 corner continuity (W23-NEON-H3).
			const std::array<double, 3> refWholeWtw = CpuReferenceAppearancePixel(
				in, d, { { pixels[idxWholeWtw][0], pixels[idxWholeWtw][1], pixels[idxWholeWtw][2] } });
			const std::array<double, 3> refWhite = CpuReferenceAppearancePixel(in, d, { { 1.0, 1.0, 1.0 } });
			// W6 fix B2 / SHOULD-2 & SHOULD-3 (triage S5):
			// The wholly-WTW pixel is the adapted white (same shader arithmetic as grey 1.0) plus its exact dyadic excess
			// (0.0625, 0.03125, 0.09375 = integer multiples of ulp16([1, 2)) = 2^-10). Checking GPU against GPU cancels
			// the CAM16 chain error, leaving only FBO storage rounding. Storage precision comes from the compile-time
			// libplacebo FBO capability (never inferred from SUT pixels):
			//   - Standard libplacebo (rgba16f): for any A >= 0.5 and dyadic excess k * 2^-10, |fl16(A + e) - fl16(A) - e|
			//     is bounded by ONE half-ULP of [1, 2) = 2^-11 = 4.883e-4 under BOTH RNE and RTZ (so a 1e-3 WTW clip fails
			//     on RNE hardware GPUs as well as RTZ WARP).
			//   - Beta libplacebo (rgba32f): halfUlp(wtw) + halfUlp(white) (~2^-22).
			const size_t idxWhite = idxGreyBegin + 5;   // the grey 1.0 pixel
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32) && defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
			static constexpr bool storedAsFp16 = false;
#else
			static constexpr bool storedAsFp16 = true;
#endif
			auto halfUlp = [](double v) -> double {
				const double a = std::fabs(v);
				if (!storedAsFp16)
					return a == 0.0 ? (0.5 * static_cast<double>(std::numeric_limits<float>::denorm_min())) : (2.0 * std::ldexp(a, -24));
				if (a == 0.0)
					return std::ldexp(1.0, -25);   // binary16 subnormal half-ULP = 0.5 * 2^-24 = 2^-25
				int e = 0;
				std::frexp(a, &e);                 // a in [2^(e-1), 2^e)
				return 0.5 * std::ldexp(1.0, (std::max)(e - 1, -14) - 10);
			};
			for (int c = 0; c < 3; ++c)
			{
				Assert::AreEqual(static_cast<double>(pixels[idxWholeBtb][c]), static_cast<double>(gpu[idxWholeBtb][c]), 1e-5,
					L"Wholly-BTB pixel must pass through unchanged");
				Assert::AreEqual(refWholeWtw[c], static_cast<double>(gpu[idxWholeWtw][c]), 2e-3,
					L"W23-NEON-H3: Wholly-WTW pixel must match adapted (1,1,1) + excess CPU reference (the stage's GPU-vs-CPU parity bar)");
				const double excess = static_cast<double>(pixels[idxWholeWtw][c]) - 1.0;
				Assert::AreEqual(excess, refWholeWtw[c] - refWhite[c], 1e-9,
					L"CPU reference form: the wholly-WTW pixel is the adapted white plus its exact excess");
				const double gpuExcess = static_cast<double>(gpu[idxWholeWtw][c]) - static_cast<double>(gpu[idxWhite][c]);
				const double bar = storedAsFp16
					? halfUlp(gpu[idxWholeWtw][c])
					: (halfUlp(gpu[idxWholeWtw][c]) + halfUlp(gpu[idxWhite][c]));
				char line[220];
				std::snprintf(line, sizeof line, "S5 WTW excess ch %d: GPU %.9f, expected %.9f, |diff| %.3g, derived bar %.3g (%s storage)\n",
					c, gpuExcess, excess, std::fabs(gpuExcess - excess), bar, storedAsFp16 ? "binary16" : "binary32");
				Logger::WriteMessage(line);
				Assert::IsTrue(std::fabs(gpuExcess - excess) <= bar,
					L"W23-NEON-H3: Wholly-WTW pixel must preserve its exact WTW excess over the adapted white (<= 2^-11 in binary16, catches 1e-3 clip on RNE and RTZ)");
			}
			// W6 fix B2 (waiver-full part 02 item 5, e69297000): an ANALYTIC peak-white case, independent of the CPU reference's
			// no-in-range-M fallback (which follows the display-clip rule; see CpuReferenceAppearancePixel). The reference white is
			// shown as the screen white: code (1, 1, 1) leaves the stage as (1, 1, 1) within the stage's parity bar, and neutral within
			// the achromatic bar of block 1. A guard that collapses near-white onto equi-energy E (the 916894755 defect: about
			// [1.020, 0.994, 0.989], a 2.6 % red cast) or clips it away fails here.
			for (int c = 0; c < 3; ++c)
			{
				Assert::AreEqual(1.0, static_cast<double>(gpu[idxWhite][c]), 2e-3, L"analytic peak white: code (1,1,1) stays (1,1,1)");
				Assert::AreEqual(1.0, refWhite[c], 2e-3, L"analytic peak white: the CPU reference agrees with the hand value");
			}
			Assert::IsTrue(std::fabs(gpu[idxWhite][0] - gpu[idxWhite][1]) < 1e-3f && std::fabs(gpu[idxWhite][1] - gpu[idxWhite][2]) < 1e-3f,
				L"analytic peak white stays neutral (no equi-energy cast)");

			// 5. Single-channel WTW and single-channel BTB preserve exact excess while adapting in-range channels identically.
			Assert::AreEqual(0.0625, static_cast<double>(gpu[idxSingleWtw][0] - gpu[idxSingleWtwBase][0]), 1e-3,
				L"Single-channel WTW excess must be preserved");
			Assert::AreEqual(static_cast<double>(gpu[idxSingleWtwBase][1]), static_cast<double>(gpu[idxSingleWtw][1]), 1e-3,
				L"Single-channel WTW must adapt in-range G identically to its in-range neighbour");
			Assert::AreEqual(static_cast<double>(gpu[idxSingleWtwBase][2]), static_cast<double>(gpu[idxSingleWtw][2]), 1e-3,
				L"Single-channel WTW must adapt in-range B identically to its in-range neighbour");

			Assert::AreEqual(-0.0625, static_cast<double>(gpu[idxSingleBtb][0] - gpu[idxSingleBtbBase][0]), 1e-3,
				L"Single-channel BTB excess must be preserved");
			Assert::AreEqual(static_cast<double>(gpu[idxSingleBtbBase][1]), static_cast<double>(gpu[idxSingleBtb][1]), 1e-3,
				L"Single-channel BTB must adapt in-range G identically to its in-range neighbour");
			Assert::AreEqual(static_cast<double>(gpu[idxSingleBtbBase][2]), static_cast<double>(gpu[idxSingleBtb][2]), 1e-3,
				L"Single-channel BTB must adapt in-range B identically to its in-range neighbour");

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// CT-H6: apx_strength = 0.0 must be bit-exact identity (<= 1e-6) on both SDR and PQ frames,
		// including BTB and WTW codes (with non-vacuity check that strength = 1.0 actively transforms the frame).
		BEGIN_TEST_METHOD_ATTRIBUTE(StrengthZeroIsBitExactIdentityOnSdrAndPq)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StrengthZeroIsBitExactIdentityOnSdrAndPq)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			AppearanceHook apHook(fixture);

			// Exact fp16-representable dyadic values covering BTB, black, mid-tones, saturated colours, white, and WTW.
			const std::vector<std::array<float, 3>> pixels = {
				{ { -0.0625f, -0.03125f, -0.015625f } },
				{ { 0.0f, 0.0f, 0.0f } },
				{ { 0.125f, 0.25f, 0.5f } },
				{ { 0.875f, 0.125f, 0.25f } },
				{ { 0.125f, 0.75f, 0.875f } },
				{ { 0.5f, 0.5f, 0.5f } },
				{ { 1.0f, 1.0f, 1.0f } },
				{ { 1.0625f, 0.5f, 0.25f } },
				{ { -0.0625f, 0.5f, 0.25f } },
				{ { 1.0625f, 1.03125f, 1.09375f } }
			};

			// Sub-case A: SDR BT.709 GAMMA24.
			{
				AppearanceStage::Inputs in;
				in.on = true;
				in.strength = 0.0;
				in.sourceSdr = true;
				in.signalPq = false;
				in.outputGamma = 2.4;
				in.screenWhiteNits = 48.0;
				in.room.room = RoomLight::Room::Cinema;

				RoomLight::Smoother s;
				const AppearanceStage::Decision d = AppearanceStage::Decide(in, s);
				Assert::IsFalse(d.active);
				ApplyParameters(apHook.hook, d.parameters);

				const auto outZero = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24, pixels);
				AssertAllFinite(outZero, L"SDR strength=0 pass");
				for (size_t i = 0; i < pixels.size(); ++i)
				{
					for (int c = 0; c < 3; ++c)
					{
						Assert::AreEqual(static_cast<double>(pixels[i][c]), static_cast<double>(outZero[i][c]), 1e-6,
							(L"SDR strength=0 changed pixel " + std::to_wstring(i) + L" ch " + std::to_wstring(c)).c_str());
					}
				}

				// Non-vacuity control: strength=1.0 on the exact same pixels must visibly transform in-range colours.
				Assert::IsTrue(CustomHookChain::SetHookParameter(apHook.hook, "apx_strength", 1.0));
				const auto outOne = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24, pixels);
				double maxDelta = 0.0;
				for (size_t i = 0; i < pixels.size(); ++i)
					for (int c = 0; c < 3; ++c)
						maxDelta = (std::max)(maxDelta, std::fabs(static_cast<double>(outOne[i][c]) - pixels[i][c]));
				Assert::IsTrue(maxDelta > 0.01, L"SDR non-vacuity control: strength=1.0 must transform the frame");
			}

			// Sub-case B: PQ BT.2020.
			{
				AppearanceStage::Inputs in;
				in.on = true;
				in.strength = 0.0;
				in.sourceSdr = false;
				in.signalPq = true;
				in.screenWhiteNits = 100.0;
				in.sdrTargetNits = 203.0;
				in.room.room = RoomLight::Room::Cinema;
				Assert::IsTrue(AppearanceStage::RgbToXyz(kBt2020Red, kBt2020Green, kBt2020Blue, DvMath::kD65, in.rgbToXyz));

				RoomLight::Smoother s;
				const AppearanceStage::Decision d = AppearanceStage::Decide(in, s);
				Assert::IsFalse(d.active);
				ApplyParameters(apHook.hook, d.parameters);

				const auto outZero = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, pixels);
				AssertAllFinite(outZero, L"PQ strength=0 pass");
				for (size_t i = 0; i < pixels.size(); ++i)
				{
					for (int c = 0; c < 3; ++c)
					{
						Assert::AreEqual(static_cast<double>(pixels[i][c]), static_cast<double>(outZero[i][c]), 1e-6,
							(L"PQ strength=0 changed pixel " + std::to_wstring(i) + L" ch " + std::to_wstring(c)).c_str());
					}
				}

				// Non-vacuity control: strength=1.0 on the exact same pixels must visibly transform in-range colours.
				Assert::IsTrue(CustomHookChain::SetHookParameter(apHook.hook, "apx_strength", 1.0));
				const auto outOne = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, pixels);
				double maxDelta = 0.0;
				for (size_t i = 0; i < pixels.size(); ++i)
					for (int c = 0; c < 3; ++c)
						maxDelta = (std::max)(maxDelta, std::fabs(static_cast<double>(outOne[i][c]) - pixels[i][c]));
				Assert::IsTrue(maxDelta > 0.01, L"PQ non-vacuity control: strength=1.0 must transform the frame");
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// S2-H1: ap_out_of_range must use a negated in-range conjunction !(c >= -1e-4 && c <= upper + 1e-4 && ...)
		// so any NaN channel produced by float32 ap_inverse overflow evaluates true and enters M-bisection rather
		// than silently bypassing bisection via IEEE-754 false < / > comparisons.
		BEGIN_TEST_METHOD_ATTRIBUTE(ApOutOfRangeCatchesInverseOverflowAndRejectsNanBypass)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ApOutOfRangeCatchesInverseOverflowAndRejectsNanBypass)
		{
			// (a) Structural check: ap_out_of_range in vp_cam16_appearance.glsl must use a negated in-range
			// conjunction over c.r, c.g, c.b rather than bare < / > comparisons (which return false on NaN).
			{
				const std::string glsl = LoadBundledShader("vp_cam16_appearance.glsl");
				Assert::IsFalse(glsl.empty(), L"vp_cam16_appearance.glsl is readable");
				const size_t oorPos = glsl.find("bool ap_out_of_range(");
				Assert::IsTrue(oorPos != std::string::npos, L"S2-H1: ap_out_of_range not found");
				const size_t openBrace = glsl.find('{', oorPos);
				const size_t closeBrace = openBrace != std::string::npos ? glsl.find('}', openBrace) : std::string::npos;
				Assert::IsTrue(openBrace != std::string::npos && closeBrace != std::string::npos, L"S2-H1: ap_out_of_range body malformed");
				const std::string oorBody = glsl.substr(openBrace, closeBrace - openBrace);
				const size_t retPos = oorBody.find("return");
				const size_t semiPos = retPos != std::string::npos ? oorBody.find(';', retPos) : std::string::npos;
				Assert::IsTrue(retPos != std::string::npos && semiPos != std::string::npos, L"S2-H1: ap_out_of_range return statement missing");
				const std::string retExpr = oorBody.substr(retPos, semiPos - retPos);
				const bool negatedInRange = retExpr.find("!(") != std::string::npos &&
					retExpr.find("c.r >=") != std::string::npos && retExpr.find("c.r <=") != std::string::npos &&
					retExpr.find("c.g >=") != std::string::npos && retExpr.find("c.g <=") != std::string::npos &&
					retExpr.find("c.b >=") != std::string::npos && retExpr.find("c.b <=") != std::string::npos &&
					retExpr.find("&&") != std::string::npos &&
					retExpr.find("||") == std::string::npos;
				Assert::IsTrue(negatedInRange,
					L"S2-H1: ap_out_of_range must use negated in-range conjunction !(c >= -1e-4 && c <= upper + 1e-4 && ...) instead of < || >");
			}

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			AppearanceHook apHook(fixture);

			constexpr double kMaxHuntScale = 4.0;   // valid //!MAXIMUM in vp_cam16_appearance.glsl

			// (b1) Real WARP GPU SDR BT.709 extreme overflow / float32 NaN trigger (dim 20-nit screen, 4x M):
			// Exact fp16 pixels [0] (0.6875, 0.125, 0.8125) and [1] (0.75, 0.0625, 0.875) push ap_inverse
			// cone responses far past +/-400 (ra/ga/ba ~ +10463/-29410/+169912 and +864/-2368/+13046),
			// overflowing float32 ap_uncompress to (+Inf, -Inf, +Inf) and producing exact (NaN, NaN, NaN)
			// in outLin prior to M-bisection.
			{
				AppearanceStage::Inputs inSdr;
				inSdr.on = true;
				inSdr.strength = 1.0;
				inSdr.sourceSdr = true;
				inSdr.signalPq = false;
				inSdr.outputGamma = 2.4;
				inSdr.screenWhiteNits = 20.0;
				inSdr.room.room = RoomLight::Room::Cinema;

				RoomLight::Smoother smootherSdr;
				const AppearanceStage::Decision dSdr = AppearanceStage::Decide(inSdr, smootherSdr);
				Assert::IsTrue(dSdr.active);
				ApplyParameters(apHook.hook, dSdr.parameters);
				Assert::IsTrue(CustomHookChain::SetHookParameter(apHook.hook, "apx_hunt_scale", kMaxHuntScale));

				const std::vector<std::array<float, 3>> sdrExtremes = {
					{ { 0.6875f, 0.125f, 0.8125f } },   // [0] float32 ap_inverse -> (NaN, NaN, NaN) before bisection
					{ { 0.75f, 0.0625f, 0.875f } },     // [1] float32 ap_inverse -> (NaN, NaN, NaN) before bisection
					{ { 1.0f, 0.0f, 1.0f } },           // [2] bright saturated magenta primary overflow
					{ { 1.0f, 0.0f, 0.0f } },           // [3] bright saturated red primary overflow
					{ { 0.0f, 0.0f, 1.0f } }            // [4] bright saturated blue primary overflow
				};

				const auto gpuSdr = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24, sdrExtremes);
				AssertAllFinite(gpuSdr, L"SDR ap_out_of_range overflow/NaN pass");
				for (size_t i = 0; i < sdrExtremes.size(); ++i)
				{
					const std::array<double, 3> ref = CpuReferenceAppearancePixel(
						inSdr, dSdr, { { sdrExtremes[i][0], sdrExtremes[i][1], sdrExtremes[i][2] } }, -1.0, false, kMaxHuntScale);
					for (int c = 0; c < 3; ++c)
					{
						Assert::IsTrue(gpuSdr[i][c] >= -1e-3f && gpuSdr[i][c] <= 1.0f + 1e-3f,
							(L"SDR bisected pixel " + std::to_wstring(i) + L" ch " + std::to_wstring(c) +
								L" escaped [0, 1] gamut (val=" + std::to_wstring(gpuSdr[i][c]) + L")").c_str());
						Assert::AreEqual(ref[c], static_cast<double>(gpuSdr[i][c]), 2e-3,
							(L"SDR overflow/NaN bisection GPU vs CPU mismatch at pixel " + std::to_wstring(i) +
								L" ch " + std::to_wstring(c)).c_str());
					}
				}
			}

			// (b2) Real WARP GPU PQ BT.2020 extreme overflow / float32 NaN trigger (dim 20-nit screen, 4x M):
			// Exact fp16 PQ pixels [0] (0.9453125, 0, 1) and [1] (0.9462890625, 0, 1) push ap_inverse
			// cone responses far past +/-400 (-4255/+10648/-41127 and +2059/-5003/+19320), producing exact
			// (NaN, NaN, NaN) in float32 outLin prior to M-bisection.
			{
				AppearanceStage::Inputs inPq;
				inPq.on = true;
				inPq.strength = 1.0;
				inPq.sourceSdr = false;
				inPq.signalPq = true;
				inPq.screenWhiteNits = 20.0;
				inPq.sdrTargetNits = 203.0;
				inPq.room.room = RoomLight::Room::Cinema;
				Assert::IsTrue(AppearanceStage::RgbToXyz(kBt2020Red, kBt2020Green, kBt2020Blue, DvMath::kD65, inPq.rgbToXyz));

				RoomLight::Smoother smootherPq;
				const AppearanceStage::Decision dPq = AppearanceStage::Decide(inPq, smootherPq);
				Assert::IsTrue(dPq.active);
				ApplyParameters(apHook.hook, dPq.parameters);
				Assert::IsTrue(CustomHookChain::SetHookParameter(apHook.hook, "apx_hunt_scale", kMaxHuntScale));

				const std::vector<std::array<float, 3>> pqExtremes = {
					{ { 0.9453125f, 0.0f, 1.0f } },      // [0] float32 ap_inverse -> (NaN, NaN, NaN) before bisection
					{ { 0.9462890625f, 0.0f, 1.0f } },   // [1] float32 ap_inverse -> (NaN, NaN, NaN) before bisection
					{ { 1.0f, 0.0f, 0.0f } }             // [2] 10000-nit pure BT.2020 red overflow
				};

				const auto gpuPq = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, pqExtremes);
				AssertAllFinite(gpuPq, L"PQ ap_out_of_range overflow/NaN pass");
				for (size_t i = 0; i < pqExtremes.size(); ++i)
				{
					const std::array<double, 3> ref = CpuReferenceAppearancePixel(
						inPq, dPq, { { pqExtremes[i][0], pqExtremes[i][1], pqExtremes[i][2] } }, -1.0, false, kMaxHuntScale);
					for (int c = 0; c < 3; ++c)
					{
						Assert::IsTrue(gpuPq[i][c] >= -1e-3f && gpuPq[i][c] <= 1.0f + 1e-3f,
							(L"PQ bisected pixel " + std::to_wstring(i) + L" ch " + std::to_wstring(c) +
								L" escaped [0, 1] PQ range (val=" + std::to_wstring(gpuPq[i][c]) + L")").c_str());
						Assert::AreEqual(ref[c], static_cast<double>(gpuPq[i][c]), 2e-3,
							(L"PQ overflow/NaN bisection GPU vs CPU mismatch at pixel " + std::to_wstring(i) +
								L" ch " + std::to_wstring(c)).c_str());
					}
				}
			}

			// (c) Mandatory in-test negative control: naive un-guarded min/max < || > and channel-wise < || >
			// silently return false on quiet_NaN (skipping M-bisection), while the negated in-range conjunction
			// !(c >= -1e-4 && c <= upper + 1e-4 && ...) returns true on NaN and false on in-range colours.
			{
				const double qnan = std::numeric_limits<double>::quiet_NaN();
				const std::array<double, 3> allNan = { { qnan, qnan, qnan } };
				const std::array<double, 3> oneNan = { { qnan, 0.5, 0.5 } };
				const std::array<double, 3> inRangePx = { { 0.5, 0.5, 0.5 } };
				for (const double upper : { 1.0, 10000.0 / 20.0 })
				{
					auto naiveMinMax = [upper](const std::array<double, 3>& c) -> bool
					{
						const double mn = (std::min)(c[0], (std::min)(c[1], c[2]));
						const double mx = (std::max)(c[0], (std::max)(c[1], c[2]));
						return mn < -1e-4 || mx > upper + 1e-4;
					};
					auto naiveChannelOr = [upper](const std::array<double, 3>& c) -> bool
					{
						return c[0] < -1e-4 || c[0] > upper + 1e-4 ||
							c[1] < -1e-4 || c[1] > upper + 1e-4 ||
							c[2] < -1e-4 || c[2] > upper + 1e-4;
					};
					auto negatedInRange = [upper](const std::array<double, 3>& c) -> bool
					{
						return !(c[0] >= -1e-4 && c[0] <= upper + 1e-4 &&
							c[1] >= -1e-4 && c[1] <= upper + 1e-4 &&
							c[2] >= -1e-4 && c[2] <= upper + 1e-4);
					};
					Assert::IsFalse(naiveMinMax(allNan), L"Negative control: naive min/max < || > silently returns false on all-NaN");
					Assert::IsFalse(naiveMinMax(oneNan), L"Negative control: naive min/max < || > silently returns false on single-NaN");
					Assert::IsFalse(naiveChannelOr(allNan), L"Negative control: naive channel < || > silently returns false on all-NaN");
					Assert::IsFalse(naiveChannelOr(oneNan), L"Negative control: naive channel < || > silently returns false on single-NaN");
					Assert::IsTrue(negatedInRange(allNan), L"Negated in-range conjunction must catch all-NaN as out-of-range");
					Assert::IsTrue(negatedInRange(oneNan), L"Negated in-range conjunction must catch single-NaN as out-of-range");
					Assert::IsFalse(negatedInRange(inRangePx), L"Negated in-range conjunction must accept valid in-range pixels");
				}
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// S2-H2: real compiled shaders/vp_cam16_appearance.glsl on WARP GPU must execute the
		// piecewise BT.1886 (apx_trc_kind = 1, apx_trc_param = b) and sRGB (apx_trc_kind = 2)
		// output transfers in ap_to_rel / ap_from_rel, matching the independent CPU CAM16 +
		// ExtendedRange::ToLinear/FromLinear reference within 2e-3 and diverging measurably
		// from pure power-law gamma 2.4 (transferKind = 0) on the exact same inputs.
		BEGIN_TEST_METHOD_ATTRIBUTE(Bt1886AndSrgbPiecewiseTransfersMatchCpuReferenceOnGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Bt1886AndSrgbPiecewiseTransfersMatchCpuReferenceOnGpu)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			AppearanceHook apHook(fixture);

			// Sub-case A: BT.1886 (1000:1 contrast target -> black offset b ~ 0.0596 > 0.05).
			{
				pl_color_space bt1886Target{};
				bt1886Target.primaries = PL_COLOR_PRIM_BT_709;
				bt1886Target.transfer = PL_COLOR_TRC_BT_1886;
				bt1886Target.hdr.min_luma = 0.1f;
				bt1886Target.hdr.max_luma = 100.0f;

				const ExtendedRange::OutputTransfer bt1886Trc = ExtendedRange::DescribeOutputTransfer(bt1886Target);
				Assert::IsTrue(bt1886Trc.supported, L"BT.1886 1000:1 output transfer must be supported");
				Assert::IsFalse(bt1886Trc.pq, L"BT.1886 output transfer must not set pq=true");
				Assert::AreEqual(static_cast<int>(ExtendedRange::TransferKind::Bt1886), bt1886Trc.kind,
					L"BT.1886 output transfer must report TransferKind::Bt1886 (1)");
				Assert::IsTrue(bt1886Trc.param > 0.05,
					L"1000:1 BT.1886 target must produce black offset b > 0.05");

				AppearanceStage::Inputs inBt;
				inBt.on = true;
				inBt.strength = 1.0;
				inBt.sourceSdr = true;
				inBt.signalPq = false;
				inBt.outputGamma = 2.4;
				inBt.screenWhiteNits = 48.0;
				inBt.room.room = RoomLight::Room::Cinema;
				inBt.transferSupported = bt1886Trc.supported;
				inBt.transferKind = bt1886Trc.kind;
				inBt.transferParam = bt1886Trc.param;

				RoomLight::Smoother smootherBt;
				const AppearanceStage::Decision dBt = AppearanceStage::Decide(inBt, smootherBt);
				Assert::IsTrue(dBt.active, L"BT.1886 appearance decision must be active");
				Assert::IsFalse(dBt.transferUnsupported);
				ApplyParameters(apHook.hook, dBt.parameters);

				const std::vector<std::array<float, 3>> btPixels = {
					{ { 0.02f, 0.02f, 0.02f } },
					{ { 0.05f, 0.05f, 0.05f } },
					{ { 0.08f, 0.08f, 0.08f } },
					{ { 0.12f, 0.12f, 0.12f } },
					{ { 0.25f, 0.25f, 0.25f } },
					{ { 0.50f, 0.50f, 0.50f } },
					{ { 0.08f, 0.04f, 0.02f } },
					{ { 0.70f, 0.22f, 0.14f } }
				};
				constexpr size_t kBtShadowCount = 7;

				const auto gpuBt = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_BT_1886, btPixels);
				AssertAllFinite(gpuBt, L"BT.1886 piecewise GPU pass");

				for (size_t i = 0; i < btPixels.size(); ++i)
				{
					const std::array<double, 3> ref = CpuReferenceAppearancePixel(
						inBt, dBt, { { btPixels[i][0], btPixels[i][1], btPixels[i][2] } });
					for (int c = 0; c < 3; ++c)
					{
						Assert::AreEqual(ref[c], static_cast<double>(gpuBt[i][c]), 2e-3,
							(L"BT.1886 GPU vs CPU mismatch at pixel " + std::to_wstring(i) +
								L" ch " + std::to_wstring(c)).c_str());
					}
				}

				// Mandatory in-test negative control (exact same inputs rendered with transferKind = 0,
				// pure power-law gamma = 2.4): proves ap_to_rel / ap_from_rel actually execute the
				// BT.1886 piecewise curve on GPU rather than falling back to pure power-law gamma 2.4.
				AppearanceStage::Inputs inPow = inBt;
				inPow.transferKind = static_cast<int>(ExtendedRange::TransferKind::Power);
				inPow.transferParam = 0.0;
				RoomLight::Smoother smootherPow;
				const AppearanceStage::Decision dPow = AppearanceStage::Decide(inPow, smootherPow);
				Assert::IsTrue(dPow.active);
				ApplyParameters(apHook.hook, dPow.parameters);

				const auto gpuPow = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24, btPixels);
				AssertAllFinite(gpuPow, L"BT.1886 negative-control pure power-2.4 GPU pass");

				double maxDelta = 0.0;
				double maxShadowDelta = 0.0;
				for (size_t i = 0; i < btPixels.size(); ++i)
				{
					const std::array<double, 3> refPow = CpuReferenceAppearancePixel(
						inPow, dPow, { { btPixels[i][0], btPixels[i][1], btPixels[i][2] } });
					for (int c = 0; c < 3; ++c)
					{
						Assert::AreEqual(refPow[c], static_cast<double>(gpuPow[i][c]), 2e-3,
							(L"BT.1886 negative-control power-2.4 GPU vs CPU mismatch at pixel " + std::to_wstring(i) +
								L" ch " + std::to_wstring(c)).c_str());
						const double delta = std::fabs(static_cast<double>(gpuBt[i][c]) - static_cast<double>(gpuPow[i][c]));
						maxDelta = (std::max)(maxDelta, delta);
						if (i < kBtShadowCount)
							maxShadowDelta = (std::max)(maxShadowDelta, delta);
					}
				}
				Assert::IsTrue(maxShadowDelta > 0.004,
					(L"Negative control: BT.1886 GPU output must diverge from pure power-2.4 on shadow pixels (maxShadowDelta=" +
						std::to_wstring(maxShadowDelta) + L")").c_str());
				Assert::IsTrue(maxDelta > 0.015,
					(L"Negative control: BT.1886 GPU output must diverge measurably from pure power-2.4 (maxDelta=" +
						std::to_wstring(maxDelta) + L")").c_str());
			}

			// Sub-case B: sRGB (IEC 61966-2-1 piecewise transfer, linear toe below 0.04045).
			{
				pl_color_space srgbTarget{};
				srgbTarget.primaries = PL_COLOR_PRIM_BT_709;
				srgbTarget.transfer = PL_COLOR_TRC_SRGB;

				const ExtendedRange::OutputTransfer srgbTrc = ExtendedRange::DescribeOutputTransfer(srgbTarget);
				Assert::IsTrue(srgbTrc.supported, L"sRGB output transfer must be supported");
				Assert::IsFalse(srgbTrc.pq, L"sRGB output transfer must not set pq=true");
				Assert::AreEqual(static_cast<int>(ExtendedRange::TransferKind::Srgb), srgbTrc.kind,
					L"sRGB output transfer must report TransferKind::Srgb (2)");
				Assert::AreEqual(0.0, srgbTrc.param, 0.0, L"sRGB output transfer param must be 0");

				AppearanceStage::Inputs inSrgb;
				inSrgb.on = true;
				inSrgb.strength = 1.0;
				inSrgb.sourceSdr = true;
				inSrgb.signalPq = false;
				inSrgb.outputGamma = 2.4;
				inSrgb.screenWhiteNits = 48.0;
				inSrgb.room.room = RoomLight::Room::Cinema;
				inSrgb.transferSupported = srgbTrc.supported;
				inSrgb.transferKind = srgbTrc.kind;
				inSrgb.transferParam = srgbTrc.param;

				RoomLight::Smoother smootherSrgb;
				const AppearanceStage::Decision dSrgb = AppearanceStage::Decide(inSrgb, smootherSrgb);
				Assert::IsTrue(dSrgb.active, L"sRGB appearance decision must be active");
				Assert::IsFalse(dSrgb.transferUnsupported);
				ApplyParameters(apHook.hook, dSrgb.parameters);

				const std::vector<std::array<float, 3>> srgbPixels = {
					{ { 0.015f, 0.015f, 0.015f } },
					{ { 0.03f, 0.03f, 0.03f } },
					{ { 0.04045f, 0.04045f, 0.04045f } },
					{ { 0.06f, 0.06f, 0.06f } },
					{ { 0.12f, 0.12f, 0.12f } },
					{ { 0.50f, 0.50f, 0.50f } },
					{ { 0.05f, 0.02f, 0.01f } },
					{ { 0.70f, 0.22f, 0.14f } }
				};
				constexpr size_t kSrgbToeShadowCount = 7;

				const auto gpuSrgb = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_SRGB, srgbPixels);
				AssertAllFinite(gpuSrgb, L"sRGB piecewise GPU pass");

				for (size_t i = 0; i < srgbPixels.size(); ++i)
				{
					const std::array<double, 3> ref = CpuReferenceAppearancePixel(
						inSrgb, dSrgb, { { srgbPixels[i][0], srgbPixels[i][1], srgbPixels[i][2] } });
					for (int c = 0; c < 3; ++c)
					{
						Assert::AreEqual(ref[c], static_cast<double>(gpuSrgb[i][c]), 2e-3,
							(L"sRGB GPU vs CPU mismatch at pixel " + std::to_wstring(i) +
								L" ch " + std::to_wstring(c)).c_str());
					}
				}

				// Mandatory in-test negative control (exact same inputs rendered with transferKind = 0,
				// pure power-law gamma = 2.4): proves the sRGB piecewise curve genuinely ran on GPU.
				AppearanceStage::Inputs inPow = inSrgb;
				inPow.transferKind = static_cast<int>(ExtendedRange::TransferKind::Power);
				inPow.transferParam = 0.0;
				RoomLight::Smoother smootherPow;
				const AppearanceStage::Decision dPow = AppearanceStage::Decide(inPow, smootherPow);
				Assert::IsTrue(dPow.active);
				ApplyParameters(apHook.hook, dPow.parameters);

				const auto gpuPow = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24, srgbPixels);
				AssertAllFinite(gpuPow, L"sRGB negative-control pure power-2.4 GPU pass");

				double maxDelta = 0.0;
				double maxToeShadowDelta = 0.0;
				for (size_t i = 0; i < srgbPixels.size(); ++i)
				{
					const std::array<double, 3> refPow = CpuReferenceAppearancePixel(
						inPow, dPow, { { srgbPixels[i][0], srgbPixels[i][1], srgbPixels[i][2] } });
					for (int c = 0; c < 3; ++c)
					{
						Assert::AreEqual(refPow[c], static_cast<double>(gpuPow[i][c]), 2e-3,
							(L"sRGB negative-control power-2.4 GPU vs CPU mismatch at pixel " + std::to_wstring(i) +
								L" ch " + std::to_wstring(c)).c_str());
						const double delta = std::fabs(static_cast<double>(gpuSrgb[i][c]) - static_cast<double>(gpuPow[i][c]));
						maxDelta = (std::max)(maxDelta, delta);
						if (i < kSrgbToeShadowCount)
							maxToeShadowDelta = (std::max)(maxToeShadowDelta, delta);
					}
				}
				Assert::IsTrue(maxToeShadowDelta > 0.007,
					(L"Negative control: sRGB GPU output must diverge from pure power-2.4 across the linear toe/shadows (maxToeShadowDelta=" +
						std::to_wstring(maxToeShadowDelta) + L")").c_str());
				Assert::IsTrue(maxDelta > 0.015,
					(L"Negative control: sRGB GPU output must diverge measurably from pure power-2.4 (maxDelta=" +
						std::to_wstring(maxDelta) + L")").c_str());
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// H3 (W23-C2-S3-L2, commit bff541a87): on PQ outputs (ap_pq == 1), apx_knee (sourced from boostKnee, an SDR
		// code fraction in [0..0.5]) must be converted to screen-relative linear light via pow(apx_knee, apx_gamma)
		// rather than ap_to_rel(apx_knee) (which previously treated apx_knee as a PQ code: at knee=0.45,
		// pow(0.45, 2.4)*100 = 14.73 nits whereas NitsFromPq(0.45) = 55.28 nits, a 3.75x mismatch!).
		// Executes shaders/vp_cam16_appearance.glsl on WARP under Room::Auto sensor veil (100 lux -> 1.0-nit veil,
		// Average surround) and contrasts against BOTH toeKnee=0.0 (unprotected full-veil GPU run) AND the compiled
		// pre-fix ap_to_rel(apx_knee) GPU shader variant on the exact same dark/shadow PQ pixels.
		BEGIN_TEST_METHOD_ATTRIBUTE(PqShadowToeConvertsKneeViaOutputGammaAndMatchesCpuReference)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PqShadowToeConvertsKneeViaOutputGammaAndMatchesCpuReference)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP GPU fixture");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);

			AppearanceHook apHook(fixture);

			// Compile pre-W23-C2-S3-L2 shader variant (ap_to_rel(apx_knee) on PQ) for same-input GPU negative control:
			std::string preFixSrc = LoadBundledShader("vp_cam16_appearance.glsl");
			Assert::IsFalse(preFixSrc.empty(), L"bundled vp_cam16_appearance.glsl required");
			preFixSrc.erase(std::remove(preFixSrc.begin(), preFixSrc.end(), '\r'), preFixSrc.end());
			const std::string postFixKneeLine = "float knee_rel = apx_pq > 0.5 ? ap_pow_pos(apx_knee, max(apx_gamma, 1e-6)) : ap_to_rel(apx_knee);";
			const size_t kneePos = preFixSrc.find(postFixKneeLine);
			Assert::IsTrue(kneePos != std::string::npos, L"W23-C2-S3-L2 knee_rel line not found in vp_cam16_appearance.glsl");
			preFixSrc.replace(kneePos, postFixKneeLine.size(), "float knee_rel = ap_to_rel(apx_knee);");
			const pl_hook* preFixHook = pl_mpv_user_shader_parse(fixture.Gpu(), preFixSrc.data(), preFixSrc.size());
			Assert::IsNotNull(preFixHook, L"libplacebo failed to parse pre-W23-C2-S3-L2 appearance shader variant");
			struct HookCleanup { const pl_hook* h; ~HookCleanup() { if (h) pl_mpv_user_shader_destroy(&h); } } preFixGuard{ preFixHook };

			// Set screenWhiteNits == sdrTargetNits == 100.0 with Room::Auto at 100 lux (veilNits == 1.0, Average surround):
			// at toeKnee = 0.45, post-fix gamma knee is pow(0.45, 2.4)*100 = 14.7267 nits, whereas pre-fix NitsFromPq(0.45) = 55.283 nits!
			AppearanceStage::Inputs inToe;
			inToe.on = true;
			inToe.signalPq = true;
			inToe.sourceSdr = false;
			inToe.screenWhiteNits = 100.0;
			inToe.sdrTargetNits = 100.0;
			inToe.outputGamma = 2.4;
			inToe.toeKnee = 0.45;
			inToe.strength = 1.0;
			inToe.room.room = RoomLight::Room::Auto;
			inToe.room.reflectNitsPerLux = 0.01;
			inToe.room.maxBlackNits = 1.0;
			inToe.record.valid = true;
			inToe.record.smoothedLux = 100.0;
			inToe.recordAvailable = true;
			inToe.atCut = true;
			Assert::IsTrue(AppearanceStage::RgbToXyz(kBt2020Red, kBt2020Green, kBt2020Blue, DvMath::kD65, inToe.rgbToXyz));

			RoomLight::Smoother smootherToe;
			const AppearanceStage::Decision dToe = AppearanceStage::Decide(inToe, smootherToe);
			Assert::IsTrue(dToe.active);
			Assert::AreEqual(1.0, dToe.room.veilNits, 1e-6, L"Room::Auto at 100 lux must resolve 1.0-nit screen veil");
			ApplyParameters(apHook.hook, dToe.parameters);
			ApplyParameters(preFixHook, dToe.parameters);

			const std::vector<std::array<float, 3>> pqPixels = {
				PqPixelFromNits(0.20, 0.20, 0.20),    // [0] deep shadow well inside both knees (toe ~ 0.0005, deltaVsNoToe ~ 0.0130)
				PqPixelFromNits(2.50, 2.50, 2.50),    // [1] peak shadow suppression inside 14.73-nit gamma knee (toe ~ 0.077, deltaVsNoToe ~ 0.0205)
				PqPixelFromNits(9.00, 9.00, 9.00),    // [2] mid-knee (post-fix toe ~ 0.665 vs pre-fix 0.071; deltaVsNoToe ~ 0.0066, deltaVsPreFix ~ 0.0131)
				PqPixelFromNits(12.0, 12.0, 12.0),    // [3] peak knee separation (post-fix toe ~ 0.911 vs pre-fix 0.121; deltaVsPreFix ~ 0.0157)
				PqPixelFromNits(20.0, 18.0, 15.0),    // [4] warm tone above 14.73-nit gamma knee (toe == 1.0) inside 55.28-nit PQ knee (deltaVsPreFix ~ 0.0122)
				PqPixelFromNits(25.0, 25.0, 25.0),    // [5] neutral above 14.73-nit gamma knee (toe == 1.0 vs pre-fix toe ~ 0.428; deltaVsPreFix ~ 0.0081)
				PqPixelFromNits(65.0, 65.0, 65.0),    // [6] above both 14.73-nit and 55.28-nit knees (all three agree)
			};

			const auto gpuToe = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, pqPixels);
			AssertAllFinite(gpuToe, L"PQ shadow-toe GPU pass (toeKnee=0.45)");
			const auto gpuPreFix = RenderFloatPixels(fixture, preFixHook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, pqPixels);
			AssertAllFinite(gpuPreFix, L"PQ shadow-toe pre-fix negative-control GPU pass");

			// Same-input GPU negative control 1: toeKnee = 0.0 (no shadow-toe protection -> full veil + surround crush in deep black).
			AppearanceStage::Inputs inNoToe = inToe;
			inNoToe.toeKnee = 0.0;
			RoomLight::Smoother smootherNoToe;
			const AppearanceStage::Decision dNoToe = AppearanceStage::Decide(inNoToe, smootherNoToe);
			Assert::IsTrue(dNoToe.active);
			ApplyParameters(apHook.hook, dNoToe.parameters);
			const auto gpuNoToe = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, pqPixels);
			AssertAllFinite(gpuNoToe, L"PQ shadow-toe negative-control GPU pass (toeKnee=0.0)");

			const double expectedKneeRel = std::pow(0.45, 2.4);
			const double brokenPreFixKneeRel = DvMath::NitsFromPq(0.45) / 100.0;
			std::vector<double> analyticalDeltaVsNoToe(pqPixels.size(), 0.0);
			std::vector<double> analyticalDeltaVsPreFix(pqPixels.size(), 0.0);
			for (size_t i = 0; i < pqPixels.size(); ++i)
			{
				const std::array<double, 3> refPostFix = CpuReferenceAppearancePixel(
					inToe, dToe, { { pqPixels[i][0], pqPixels[i][1], pqPixels[i][2] } }, /*veilOverride=*/-1.0, /*simulatePreFixSdrCeiling=*/false);
				for (int c = 0; c < 3; ++c)
				{
					Assert::AreEqual(refPostFix[c], static_cast<double>(gpuToe[i][c]), 2e-3,
						(L"W23-C2-S3-L2 GPU vs CPU reference mismatch at pixel " + std::to_wstring(i) +
							L" ch " + std::to_wstring(c)).c_str());
				}

				// Independent analytical Smoothstep check in linear screen-relative light between input and gpuNoToe:
				const double lumaRel = PqLinearLumaNits(inToe.rgbToXyz, pqPixels[i]) / 100.0;
				const double analyticalToe = Smoothstep(0.0, expectedKneeRel, lumaRel);
				const double preFixToe = Smoothstep(0.0, brokenPreFixKneeRel, lumaRel);
				for (int c = 0; c < 3; ++c)
				{
					const double inLin = DvMath::NitsFromPq(pqPixels[i][c]) / 100.0;
					const double fullLin = DvMath::NitsFromPq(gpuNoToe[i][c]) / 100.0;
					const double expectedPq = DvMath::PqFromNits((inLin + (fullLin - inLin) * analyticalToe) * 100.0);
					const double expectedPrePq = DvMath::PqFromNits((inLin + (fullLin - inLin) * preFixToe) * 100.0);
					Assert::AreEqual(expectedPq, static_cast<double>(gpuToe[i][c]), 2e-3,
						(L"Independent analytical Smoothstep(0, 0.45^2.4, Y) mismatch at pixel " + std::to_wstring(i)).c_str());
					Assert::AreEqual(expectedPrePq, static_cast<double>(gpuPreFix[i][c]), 2e-3,
						(L"Pre-fix GPU Smoothstep(0, NitsFromPq(0.45)/100, Y) mismatch at pixel " + std::to_wstring(i)).c_str());
					if (c == 0)
					{
						analyticalDeltaVsNoToe[i] = std::fabs(expectedPq - static_cast<double>(gpuNoToe[i][0]));
						analyticalDeltaVsPreFix[i] = std::fabs(expectedPq - expectedPrePq);
					}
				}
			}

			// Pixels [0], [1], [2] sit inside pow(0.45, 2.4)*100 = 14.73 nits -> toeKnee=0.45 suppresses veil/surround crush vs toeKnee=0.0
			// matching exact 3D BT.2020 CAM16 + ST.2084 analytical delta (~0.0130, ~0.0205, ~0.0066 PQ codes at 1.0-nit veil):
			for (const size_t idx : { size_t{ 0 }, size_t{ 1 }, size_t{ 2 } })
			{
				const double errVsNoToe = std::fabs(static_cast<double>(gpuToe[idx][0]) - static_cast<double>(gpuNoToe[idx][0]));
				Assert::IsTrue(errVsNoToe > 0.8 * analyticalDeltaVsNoToe[idx] && errVsNoToe > 0.005,
					(L"Negative control: toeKnee=0.45 must suppress veil/surround relative to toeKnee=0.0 at pixel " +
						std::to_wstring(idx) + L" (delta=" + std::to_wstring(errVsNoToe) + L")").c_str());
			}
			Assert::IsTrue(std::fabs(static_cast<double>(gpuToe[0][0]) - static_cast<double>(gpuNoToe[0][0])) > 0.011,
				L"Deep shadow [0] (0.20 nits) must separate > 0.011 PQ codes from unprotected toeKnee=0.0");
			Assert::IsTrue(std::fabs(static_cast<double>(gpuToe[1][0]) - static_cast<double>(gpuNoToe[1][0])) > 0.018,
				L"Peak shadow-toe [1] (2.50 nits) must separate > 0.018 PQ codes from unprotected toeKnee=0.0");

			// Pixels [2], [3], [4], [5] separate pow(0.45, 2.4)*100 = 14.73 nits from pre-fix NitsFromPq(0.45) = 55.28 nits
			// matching exact 3D BT.2020 CAM16 + ST.2084 analytical delta (~0.0131, ~0.0157, ~0.0122, ~0.0081 PQ codes):
			for (const size_t idx : { size_t{ 2 }, size_t{ 3 }, size_t{ 4 }, size_t{ 5 } })
			{
				const double errVsPreFix = std::fabs(static_cast<double>(gpuToe[idx][0]) - static_cast<double>(gpuPreFix[idx][0]));
				Assert::IsTrue(errVsPreFix > 0.8 * analyticalDeltaVsPreFix[idx] && errVsPreFix > 0.006,
					(L"Negative control: W23-C2-S3-L2 GPU output must diverge from pre-fix ap_to_rel(apx_knee) at pixel " +
						std::to_wstring(idx) + L" (delta=" + std::to_wstring(errVsPreFix) + L")").c_str());
			}
			Assert::IsTrue(std::fabs(static_cast<double>(gpuToe[2][0]) - static_cast<double>(gpuPreFix[2][0])) > 0.011,
				L"Mid-knee [2] (9.0 nits) must separate > 0.011 PQ codes from pre-fix ap_to_rel(apx_knee)");
			Assert::IsTrue(std::fabs(static_cast<double>(gpuToe[3][0]) - static_cast<double>(gpuPreFix[3][0])) > 0.014,
				L"Near-gamma-knee [3] (12.0 nits) must separate > 0.014 PQ codes from pre-fix ap_to_rel(apx_knee)");
			Assert::IsTrue(std::fabs(static_cast<double>(gpuToe[4][0]) - static_cast<double>(gpuPreFix[4][0])) > 0.011,
				L"Warm post-knee [4] (20/18/15 nits) must separate > 0.011 PQ codes from pre-fix ap_to_rel(apx_knee)");

			// Above the 14.73-nit gamma knee ([4], [5], [6]), toe_post == 1.0 so gpuToe matches gpuNoToe; at [6] (65 nits > 55.28 nits) gpuPreFix also agrees:
			Assert::AreEqual(static_cast<double>(gpuNoToe[4][0]), static_cast<double>(gpuToe[4][0]), 1e-3);
			Assert::AreEqual(static_cast<double>(gpuNoToe[5][0]), static_cast<double>(gpuToe[5][0]), 1e-3);
			Assert::AreEqual(static_cast<double>(gpuNoToe[6][0]), static_cast<double>(gpuToe[6][0]), 1e-3);
			Assert::AreEqual(static_cast<double>(gpuPreFix[6][0]), static_cast<double>(gpuToe[6][0]), 1e-3);

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// W4-6.6 (T2#3) Red-Team GPU verification for Cam16LutCache + shaders/vp_cam16_appearance.glsl:
		//  1. appearance = false (and strength = 0) allocates 0 GPU LUT textures/VRAM.
		//  2. Analytic vs 33^3 rgba32f certified tetrahedral 3D LUT sweep across SDR gamma, BT.1886, sRGB, and HDR ST.2084 PQ
		//     (neutral ramp, dense 6-simplex interior cube, deep shadow 0..0.05, gamut-bisected primaries, veil, toe, partial strength)
		//     meets <= 0.25 10-bit code neutral and <= 0.75 10-bit code full-cube bounds (p99 <= 0.25), while a same-input
		//     coarser 17^3 uncertified trilinear negative control violates > 2.0 codes!
		//  3. Exhaustive key invalidation matrix mutating every axis (screenWhiteNits, referenceWhiteNits, room/veil, strength,
		//     huntScale, toeKnee, signalPq, outputGamma, transferKind, transferParam, rgbToXyz BT.709->BT.2020, and Release()
		//     DeviceEpoch) increments Rebuilds() by 1 and matches fresh analytic (stale-cache negative control fails > 10 codes).
		//  4. BTB/WTW exact C^0 boundary continuity and visible fallback diagnostics when GPU / set_texture is unavailable.
		BEGIN_TEST_METHOD_ATTRIBUTE(Cam16Tetrahedral3dLutMeetsPrecisionBoundsInvalidatesEveryAxisAndPreservesBtbWtw)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Cam16Tetrahedral3dLutMeetsPrecisionBoundsInvalidatesEveryAxisAndPreservesBtbWtw)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);

			// 1. Default-OFF (appearance = false) & strength == 0 allocate 0 GPU LUT textures:
			{
				DvHostStage hostStage(
					{
						[](const std::string& name, std::string& src, std::string& why)
						{
							src = LoadBundledShader(name.c_str()); why = "missing"; return !src.empty();
						},
						[gpu](const std::string& src) -> const pl_hook* { return pl_mpv_user_shader_parse(gpu, src.data(), src.size()); },
						[](const pl_hook*& h) { pl_mpv_user_shader_destroy(&h); }
					},
					[](const char*, const std::string&) {},
					[](const char*) {});
				CustomHookChain::TemplateValues tmpl;
				tmpl.outputWidth = tmpl.outputHeight = 64;
				AppearanceStage::Inputs offIn;
				offIn.on = false;
				const AppearanceStage::Decision dOff = hostStage.PrepareAppearance(offIn, tmpl, 0, gpu);
				Assert::IsFalse(dOff.active);
				Assert::AreEqual(0ull, hostStage.AppearanceLut().Rebuilds(), L"appearance=false must perform 0 LUT builds");
				Assert::AreEqual(size_t{ 0 }, hostStage.AppearanceLut().VramBytes(), L"appearance=false must allocate 0 VRAM");
				Assert::IsNull(hostStage.AppearanceLut().Texture());

				AppearanceStage::Inputs zeroStrength = offIn;
				zeroStrength.on = true;
				zeroStrength.strength = 0.0;
				const AppearanceStage::Decision dZero = hostStage.PrepareAppearance(zeroStrength, tmpl, 0, gpu);
				Assert::IsFalse(dZero.active);
				Assert::AreEqual(0ull, hostStage.AppearanceLut().Rebuilds(), L"strength=0 must perform 0 LUT builds");
				Assert::AreEqual(size_t{ 0 }, hostStage.AppearanceLut().VramBytes());
				hostStage.ReleaseHooks();
			}

			// Extract the exact verbatim shader code of shaders/vp_cam16_appearance.glsl starting at #define AP_PQ_M1
			// and dispatch it into pure RGBA32F storage so FP16 PREOUTPUT FBO quantization never masks sub-code LUT error.
			const std::string fullShaderSrc = LoadBundledShader("vp_cam16_appearance.glsl");
			const size_t glslStart = fullShaderSrc.find("#define AP_PQ_M1");
			Assert::IsTrue(glslStart != std::string::npos, L"vp_cam16_appearance.glsl core #define AP_PQ_M1 not found");
			const std::string coreGlslHeader =
				"#define HOOKED_texOff(off) texelFetch(ap_in_px, ivec2(gl_GlobalInvocationID.x, 0), 0)\n" +
				fullShaderSrc.substr(glslStart);
			const char* const coreGlslBody = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.y == 0 && g.x < ap_px_count) {
    imageStore(ap_out_px, g, hook());
}
)GLSL";

			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE | PL_FMT_CAP_LINEAR));
			Assert::IsNotNull(fmt32, L"RGBA32F compute/sampleable format required");
			const float zeroDummy[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			pl_tex_params d3p{};
			d3p.w = 1; d3p.h = 1; d3p.d = 1; d3p.format = fmt32; d3p.sampleable = true; d3p.initial_data = zeroDummy;
			pl_tex dummy3d = pl_tex_create(gpu, &d3p);
			Assert::IsNotNull(dummy3d);

			auto evalShaderFp32 = [&](const AppearanceStage::ParameterList& params, pl_tex lutTex, float useLut,
				const std::vector<std::array<float, 3>>& pixels) -> std::vector<std::array<float, 3>>
			{
				const int count = static_cast<int>(pixels.size());
				std::vector<float> inRgba(static_cast<size_t>(count) * 4u, 1.0f);
				for (int i = 0; i < count; ++i)
				{
					inRgba[static_cast<size_t>(i) * 4u + 0] = pixels[static_cast<size_t>(i)][0];
					inRgba[static_cast<size_t>(i) * 4u + 1] = pixels[static_cast<size_t>(i)][1];
					inRgba[static_cast<size_t>(i) * 4u + 2] = pixels[static_cast<size_t>(i)][2];
				}
				pl_tex_params ip{};
				ip.w = count; ip.h = 1; ip.format = fmt32; ip.sampleable = true; ip.initial_data = inRgba.data();
				pl_tex inTex = pl_tex_create(gpu, &ip);
				pl_tex_params op{};
				op.w = count; op.h = 1; op.format = fmt32; op.storable = true; op.host_readable = true;
				pl_tex outTex = pl_tex_create(gpu, &op);
				Assert::IsNotNull(inTex);
				Assert::IsNotNull(outTex);

				std::vector<float> fvals(params.size());
				std::vector<pl_shader_var> vars;
				vars.reserve(params.size() + 2);
				for (size_t i = 0; i < params.size(); ++i)
				{
					fvals[i] = static_cast<float>(params[i].second);
					vars.push_back({ pl_var_float(params[i].first), &fvals[i], true });
				}
				vars.push_back({ pl_var_float("apx_use_lut"), &useLut, true });
				vars.push_back({ pl_var_int("ap_px_count"), &count, true });

				pl_shader_desc descs[3]{};
				descs[0].desc.name = "AP_LUT3D";
				descs[0].desc.type = PL_DESC_SAMPLED_TEX;
				descs[0].binding.object = lutTex ? lutTex : dummy3d;
				descs[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
				descs[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
				descs[1].desc.name = "ap_in_px";
				descs[1].desc.type = PL_DESC_SAMPLED_TEX;
				descs[1].binding.object = inTex;
				descs[1].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
				descs[1].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
				descs[2].desc.name = "ap_out_px";
				descs[2].desc.type = PL_DESC_STORAGE_IMG;
				descs[2].desc.access = PL_DESC_ACCESS_WRITEONLY;
				descs[2].binding.object = outTex;

				pl_custom_shader cs{};
				cs.description = "W4T2 CAM16 FP32 accuracy probe";
				cs.header = coreGlslHeader.c_str();
				cs.body = coreGlslBody;
				cs.descriptors = descs; cs.num_descriptors = 3;
				cs.variables = vars.data(); cs.num_variables = static_cast<int>(vars.size());
				cs.compute = true; cs.compute_group_size[0] = 64; cs.compute_group_size[1] = 1;

				pl_shader sh = pl_dispatch_begin(dispatch);
				Assert::IsTrue(pl_shader_custom(sh, &cs));
				pl_dispatch_compute_params cp{};
				cp.shader = &sh; cp.dispatch_size[0] = (count + 63) / 64; cp.dispatch_size[1] = 1; cp.dispatch_size[2] = 1;
				Assert::IsTrue(pl_dispatch_compute(dispatch, &cp));

				std::vector<float> outRgba(inRgba.size(), 0.0f);
				pl_tex_transfer_params dl{}; dl.tex = outTex; dl.ptr = outRgba.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &outTex);
				pl_tex_destroy(gpu, &inTex);

				std::vector<std::array<float, 3>> res(static_cast<size_t>(count));
				for (int i = 0; i < count; ++i)
					res[static_cast<size_t>(i)] = { { outRgba[i * 4 + 0], outRgba[i * 4 + 1], outRgba[i * 4 + 2] } };
				return res;
			};

			// Build comprehensive sweep set: 65 neutral ramp points + 32 deep-shadow points [0..0.05] +
			// 9^3 = 729 interior cube points hitting all 6 tetrahedral barycentric branches + gamut-bisected saturated primaries:
			std::vector<std::array<float, 3>> neutralSweep;
			for (int i = 0; i <= 64; ++i)
			{
				const float v = static_cast<float>(i) / 64.0f;
				neutralSweep.push_back({ { v, v, v } });
			}
			std::vector<std::array<float, 3>> cubeSweep;
			for (int i = 0; i <= 31; ++i)
			{
				const float s = 0.05f * static_cast<float>(i) / 31.0f;
				cubeSweep.push_back({ { s, s, s } });
				cubeSweep.push_back({ { s, 0.5f * s, 0.1f * s } });
			}
			const float grid9[9] = { 0.0f, 0.018f, 0.05f, 0.14f, 0.29f, 0.48f, 0.67f, 0.84f, 1.0f };
			for (float r : grid9)
				for (float g : grid9)
					for (float b : grid9)
						cubeSweep.push_back({ { r, g, b } });
			// Explicit non-grid points inside one cell exercising all 6 strict dr/dg/db orderings + saturated gamut boundary:
			const std::array<float, 3> sixOrders[12] = {
				{ { 0.525f, 0.515f, 0.505f } }, { { 0.525f, 0.505f, 0.515f } }, { { 0.515f, 0.505f, 0.525f } },
				{ { 0.505f, 0.515f, 0.525f } }, { { 0.505f, 0.525f, 0.515f } }, { { 0.515f, 0.525f, 0.505f } },
				{ { 1.0f, 0.0f, 0.0f } }, { { 0.0f, 1.0f, 0.0f } }, { { 0.0f, 0.0f, 1.0f } },
				{ { 0.98f, 0.02f, 0.01f } }, { { 0.02f, 0.96f, 0.03f } }, { { 0.03f, 0.02f, 0.97f } }
			};
			for (const auto& p : sixOrders)
				cubeSweep.push_back(p);

			// 2. Accuracy sweep across SDR pure gamma, SDR BT.1886, SDR sRGB, and HDR ST.2084 PQ:
			Cam16LutCache::Cache cache;
			for (int mode = 0; mode < 4; ++mode)
			{
				AppearanceStage::Inputs in;
				in.on = true;
				in.screenWhiteNits = 48.0;
				in.sourceSdr = (mode < 3);
				if (mode == 0)
				{
					// SDR gamma 2.2 + bright room flare + shadow toe
					in.outputGamma = 2.2;
					in.room.room = RoomLight::Room::Auto;
					in.room.reflectNitsPerLux = 0.005;
					in.room.maxBlackNits = 0.5;
					in.recordAvailable = true; in.record.valid = true; in.record.smoothedLux = 60.0; in.atCut = true;
					in.toeKnee = 0.25;
				}
				else if (mode == 1)
				{
					// SDR ITU-R BT.1886 (black offset b = 0.05)
					in.transferKind = 1;
					in.transferParam = 0.05;
					in.room.room = RoomLight::Room::Cinema;
				}
				else if (mode == 2)
				{
					// SDR IEC 61966-2-1 sRGB + partial strength 0.80
					in.transferKind = 2;
					in.strength = 0.80;
					in.room.room = RoomLight::Room::LivingLow;
				}
				else
				{
					// HDR ST.2084 PQ + BT.2020 + trim saturation cap
					in.signalPq = true;
					in.sdrTargetNits = 203.0;
					in.screenWhiteNits = 100.0;
					in.trimApplied = true;
					in.trimTargetNits = 203.0;
					in.trimSaturationGain = 1.30;
					in.room.room = RoomLight::Room::Cinema;
					Assert::IsTrue(AppearanceStage::RgbToXyz(kBt2020Red, kBt2020Green, kBt2020Blue, DvMath::kD65, in.rgbToXyz));
				}

				RoomLight::Smoother smoother;
				const AppearanceStage::Decision dec = AppearanceStage::Decide(in, smoother);
				Assert::IsTrue(dec.active);
				const unsigned long long prevRebuilds = cache.Rebuilds();
				pl_tex lut = cache.Ensure(gpu, dec.parameters);
				Assert::IsNotNull(lut, L"Cam16LutCache::Ensure failed to build 33^3 rgba32f LUT");
				Assert::AreEqual(prevRebuilds + 1ull, cache.Rebuilds());
				Assert::AreEqual(33, lut->params.w);
				Assert::AreEqual(33, lut->params.h);
				Assert::AreEqual(33, lut->params.d);
				Assert::IsTrue(lut->params.format->component_depth[0] >= 32, L"AP_LUT3D must be pure 32-bit FP32 rgba32f");
				Assert::AreEqual(static_cast<size_t>(33u * 33u * 33u * 16u), cache.VramBytes(),
					L"steady-state VRAM must be exact 33^3 * 16 B (scratch m_bake freed)");
				// Steady-state repeat Ensure does NOT rebuild:
				Assert::IsTrue(cache.Ensure(gpu, dec.parameters) == lut, L"steady-state Ensure must return cached 3D LUT texture");
				Assert::AreEqual(prevRebuilds + 1ull, cache.Rebuilds(), L"steady-state frame must incur 0 LUT rebuilds");

				const auto refNeutral = evalShaderFp32(dec.parameters, lut, 0.0f, neutralSweep);
				const auto lutNeutral = evalShaderFp32(dec.parameters, lut, 1.0f, neutralSweep);
				double maxNeutralCodes = 0.0;
				for (size_t i = 0; i < neutralSweep.size(); ++i)
					for (int c = 0; c < 3; ++c)
						maxNeutralCodes = (std::max)(maxNeutralCodes, std::fabs(static_cast<double>(lutNeutral[i][c]) - refNeutral[i][c]) * 1023.0);
				Assert::IsTrue(maxNeutralCodes <= 0.25,
					(L"mode " + std::to_wstring(mode) + L" neutral max error exceeded 0.25 10-bit code: " + std::to_wstring(maxNeutralCodes)).c_str());

				const auto refCube = evalShaderFp32(dec.parameters, lut, 0.0f, cubeSweep);
				const auto lutCube = evalShaderFp32(dec.parameters, lut, 1.0f, cubeSweep);
				std::vector<double> errs;
				errs.reserve(cubeSweep.size());
				double maxCubeCodes = 0.0;
				for (size_t i = 0; i < cubeSweep.size(); ++i)
				{
					double pxErr = 0.0;
					for (int c = 0; c < 3; ++c)
						pxErr = (std::max)(pxErr, std::fabs(static_cast<double>(lutCube[i][c]) - refCube[i][c]) * 1023.0);
					errs.push_back(pxErr);
					maxCubeCodes = (std::max)(maxCubeCodes, pxErr);
				}
				std::sort(errs.begin(), errs.end());
				const double p99Codes = errs[static_cast<size_t>(0.99 * static_cast<double>(errs.size() - 1))];
				Assert::IsTrue(maxCubeCodes <= 0.75,
					(L"mode " + std::to_wstring(mode) + L" full-cube max error exceeded 0.75 10-bit code: " + std::to_wstring(maxCubeCodes)).c_str());
				Assert::IsTrue(p99Codes <= 0.25,
					(L"mode " + std::to_wstring(mode) + L" p99 error exceeded 0.25 10-bit code: " + std::to_wstring(p99Codes)).c_str());

				// Mandatory same-input negative control on HDR PQ (mode == 3): uncertified coarser 17^3 trilinear LUT
				// evaluated on the EXACT same cubeSweep violates the 0.75-code precision bound (> 2.0 codes)!
				if (mode == 3)
				{
					const int kCoarse = 17;
					std::vector<std::array<float, 3>> knots;
					knots.reserve(kCoarse * kCoarse * kCoarse);
					for (int z = 0; z < kCoarse; ++z)
						for (int y = 0; y < kCoarse; ++y)
							for (int x = 0; x < kCoarse; ++x)
								knots.push_back({ { x / 16.0f, y / 16.0f, z / 16.0f } });
					const auto bakedKnots = evalShaderFp32(dec.parameters, nullptr, 0.0f, knots);
					auto trilinAt = [&](const std::array<float, 3>& p) -> std::array<double, 3>
					{
						const double sx = p[0] * 16.0, sy = p[1] * 16.0, sz = p[2] * 16.0;
						const int x0 = (std::min)(15, (std::max)(0, static_cast<int>(std::floor(sx))));
						const int y0 = (std::min)(15, (std::max)(0, static_cast<int>(std::floor(sy))));
						const int z0 = (std::min)(15, (std::max)(0, static_cast<int>(std::floor(sz))));
						const double fx = sx - x0, fy = sy - y0, fz = sz - z0;
						auto at = [&](int xi, int yi, int zi, int ch) -> double
						{
							return bakedKnots[(static_cast<size_t>(zi) * kCoarse + yi) * kCoarse + xi][ch];
						};
						std::array<double, 3> out{};
						for (int c = 0; c < 3; ++c)
						{
							const double c00 = at(x0, y0, z0, c) * (1.0 - fx) + at(x0 + 1, y0, z0, c) * fx;
							const double c10 = at(x0, y0 + 1, z0, c) * (1.0 - fx) + at(x0 + 1, y0 + 1, z0, c) * fx;
							const double c01 = at(x0, y0, z0 + 1, c) * (1.0 - fx) + at(x0 + 1, y0, z0 + 1, c) * fx;
							const double c11 = at(x0, y0 + 1, z0 + 1, c) * (1.0 - fx) + at(x0 + 1, y0 + 1, z0 + 1, c) * fx;
							out[c] = (c00 * (1.0 - fy) + c10 * fy) * (1.0 - fz) + (c01 * (1.0 - fy) + c11 * fy) * fz;
						}
						return out;
					};
					double worstTrilinearCodes = 0.0;
					for (size_t i = 0; i < cubeSweep.size(); ++i)
					{
						const auto approx = trilinAt(cubeSweep[i]);
						for (int c = 0; c < 3; ++c)
							worstTrilinearCodes = (std::max)(worstTrilinearCodes, std::fabs(approx[c] - refCube[i][c]) * 1023.0);
					}
					Assert::IsTrue(worstTrilinearCodes > 2.0,
						(L"Negative control: uncertified 17^3 trilinear LUT on PQ must violate > 2.0 codes (got " +
							std::to_wstring(worstTrilinearCodes) + L")").c_str());
				}
			}

			// 3. Exhaustive Key Invalidation Matrix + Stale-Cache Negative Control:
			{
				const std::vector<std::array<float, 3>> probePx = {
					{ { 0.15f, 0.15f, 0.15f } }, { { 0.65f, 0.35f, 0.20f } }, { { 0.25f, 0.70f, 0.85f } }, { { 0.90f, 0.90f, 0.90f } }
				};
				AppearanceStage::Inputs curIn;
				curIn.on = true;
				curIn.sourceSdr = false;
				curIn.sdrTargetNits = 100.0;
				curIn.screenWhiteNits = 48.0;
				curIn.strength = 1.0;
				curIn.outputGamma = 2.4;
				RoomLight::Smoother smBase;
				const AppearanceStage::Decision decBase = AppearanceStage::Decide(curIn, smBase);
				pl_tex baseLut = cache.Ensure(gpu, decBase.parameters);
				Assert::IsNotNull(baseLut);

				// Snapshot stale copy of baseLut before mutations to prove a stale cache violates accuracy:
				pl_tex_params stp{};
				stp.w = 33; stp.h = 33; stp.d = 33; stp.format = fmt32; stp.sampleable = true; stp.blit_dst = true;
				pl_tex staleLutCopy = pl_tex_create(gpu, &stp);
				Assert::IsNotNull(staleLutCopy);
				pl_tex_blit_params sbp{}; sbp.src = baseLut; sbp.dst = staleLutCopy;
				pl_tex_blit(gpu, &sbp);

				// P6-CAM16: strength and toeKnee are applied per pixel after the lookup (not baked): 0 rebuilds expected.
				auto checkAxisMutation = [&](const wchar_t* axisName, auto mutateFn, bool expectLargeStaleError,
					unsigned long long expectedRebuilds = 1ull)
				{
					mutateFn(curIn);
					RoomLight::Smoother sm;
					const AppearanceStage::Decision d = AppearanceStage::Decide(curIn, sm);
					Assert::IsTrue(d.active);
					if (expectLargeStaleError)
					{
						const auto freshRef = evalShaderFp32(d.parameters, nullptr, 0.0f, probePx);
						const auto staleOut = evalShaderFp32(d.parameters, staleLutCopy, 1.0f, probePx);
						double staleErrCodes = 0.0;
						for (size_t i = 0; i < probePx.size(); ++i)
							for (int c = 0; c < 3; ++c)
								staleErrCodes = (std::max)(staleErrCodes, std::fabs(static_cast<double>(staleOut[i][c]) - freshRef[i][c]) * 1023.0);
						Assert::IsTrue(staleErrCodes > 5.0,
							(std::wstring(L"Stale-cache negative control must fail > 5 codes on ") + axisName).c_str());
					}
					const unsigned long long before = cache.Rebuilds();
					pl_tex rebuilt = cache.Ensure(gpu, d.parameters);
					Assert::IsNotNull(rebuilt);
					Assert::AreEqual(before + expectedRebuilds, cache.Rebuilds(),
						(std::wstring(L"Mutating ") + axisName + L" must increment Rebuilds() by " +
							std::to_wstring(expectedRebuilds)).c_str());
					const auto ref = evalShaderFp32(d.parameters, rebuilt, 0.0f, probePx);
					const auto got = evalShaderFp32(d.parameters, rebuilt, 1.0f, probePx);
					for (size_t i = 0; i < probePx.size(); ++i)
						for (int c = 0; c < 3; ++c)
							Assert::IsTrue(std::fabs(static_cast<double>(got[i][c]) - ref[i][c]) * 1023.0 <= 0.75,
								(std::wstring(L"Rebuilt LUT mismatch after mutating ") + axisName).c_str());
				};

				checkAxisMutation(L"huntScale", [](AppearanceStage::Inputs& x) {
					x.trimApplied = true; x.trimTargetNits = 100.0; x.trimSaturationGain = 1.60;
				}, true);
				checkAxisMutation(L"screenWhiteNits", [](AppearanceStage::Inputs& x) { x.trimApplied = false; x.screenWhiteNits = 180.0; }, true);
				checkAxisMutation(L"referenceWhiteNits", [](AppearanceStage::Inputs& x) { x.sdrTargetNits = 203.0; }, true);
				checkAxisMutation(L"room surround/veil", [](AppearanceStage::Inputs& x) {
					x.room.room = RoomLight::Room::Auto; x.room.reflectNitsPerLux = 0.01; x.room.maxBlackNits = 0.8;
					x.recordAvailable = true; x.record.valid = true; x.record.smoothedLux = 80.0; x.atCut = true;
				}, false);
				checkAxisMutation(L"strength", [](AppearanceStage::Inputs& x) { x.strength = 0.65; }, false, 0ull);
				checkAxisMutation(L"toeKnee", [](AppearanceStage::Inputs& x) { x.toeKnee = 0.30; }, false, 0ull);
				checkAxisMutation(L"outputGamma", [](AppearanceStage::Inputs& x) { x.outputGamma = 2.2; }, true);
				checkAxisMutation(L"transferKind+Param (BT.1886)", [](AppearanceStage::Inputs& x) { x.transferKind = 1; x.transferParam = 0.04; }, true);
				checkAxisMutation(L"transferKind (sRGB)", [](AppearanceStage::Inputs& x) { x.transferKind = 2; x.transferParam = 0.0; }, true);
				checkAxisMutation(L"signalPq", [](AppearanceStage::Inputs& x) { x.signalPq = true; x.toeKnee = 0.0; x.strength = 1.0; x.room.room = RoomLight::Room::Cinema; }, true);
				checkAxisMutation(L"rgbToXyz (BT.709->BT.2020)", [](AppearanceStage::Inputs& x) {
					Assert::IsTrue(AppearanceStage::RgbToXyz(kBt2020Red, kBt2020Green, kBt2020Blue, DvMath::kD65, x.rgbToXyz));
				}, true);

				// DeviceEpoch invalidation via Release():
				const uint64_t epochBefore = cache.DeviceEpoch();
				const unsigned long long rebuildsBeforeRelease = cache.Rebuilds();
				cache.Release();
				Assert::AreEqual(epochBefore + uint64_t{ 1 }, cache.DeviceEpoch(), L"Release() must bump DeviceEpoch()");
				Assert::AreEqual(size_t{ 0 }, cache.VramBytes(), L"Release() must free all VRAM");
				RoomLight::Smoother smAfter;
				const AppearanceStage::Decision decAfter = AppearanceStage::Decide(curIn, smAfter);
				Assert::IsNotNull(cache.Ensure(gpu, decAfter.parameters));
				Assert::AreEqual(rebuildsBeforeRelease + 1ull, cache.Rebuilds(), L"Ensure after Release() must rebuild");

				pl_tex_destroy(gpu, &staleLutCopy);
			}

			// 4. BTB / WTW Exact C^0 Continuity + Hook Bind / Fallback Visibility:
			{
				AppearanceStage::Inputs in;
				in.on = true;
				in.sourceSdr = true;
				in.screenWhiteNits = 48.0;
				RoomLight::Smoother sm;
				const AppearanceStage::Decision dec = AppearanceStage::Decide(in, sm);
				pl_tex lut = cache.Ensure(gpu, dec.parameters);
				Assert::IsNotNull(lut);

				const std::vector<std::array<float, 3>> extPx = {
					{ { -0.08f, -0.04f, -0.01f } },   // [0] wholly BTB -> exact identity
					{ { 0.0f, 0.0f, 0.0f } },         // [1] exact black face
					{ { 0.9999f, 0.50f, 0.25f } },    // [2] inside x=1 face
					{ { 1.0000f, 0.50f, 0.25f } },    // [3] on x=1 face
					{ { 1.0001f, 0.50f, 0.25f } },    // [4] WTW just outside x=1 face
					{ { 1.1500f, 0.50f, 0.25f } },    // [5] WTW +0.15 excess on x=1 face
					{ { 1.0000f, 1.0000f, 1.0000f } },// [6] (1,1,1) white corner
					{ { 1.0001f, 1.0001f, 1.0001f } },// [7] WTW just past white corner
					{ { 1.2000f, 1.2000f, 1.2000f } } // [8] WTW +0.20 excess past white corner
				};
				const auto refExt = evalShaderFp32(dec.parameters, lut, 0.0f, extPx);
				const auto lutExt = evalShaderFp32(dec.parameters, lut, 1.0f, extPx);
				for (size_t i = 0; i < extPx.size(); ++i)
					for (int c = 0; c < 3; ++c)
						Assert::AreEqual(static_cast<double>(refExt[i][c]), static_cast<double>(lutExt[i][c]), 3e-4,
							(L"BTB/WTW LUT vs analytic mismatch at pixel " + std::to_wstring(i)).c_str());

				// Wholly BTB identity:
				for (int c = 0; c < 3; ++c)
					Assert::AreEqual(extPx[0][c], lutExt[0][c], 0.0f, L"wholly BTB pixel must pass bit-identical");
				// C^0 continuity across x=1 face and (1,1,1) corner + exact excess carry:
				Assert::IsTrue(std::fabs(lutExt[4][0] - lutExt[3][0]) <= 2e-4f && std::fabs(lutExt[3][0] - lutExt[2][0]) <= 3e-4f,
					L"WTW x=1 face must be C^0 continuous");
				Assert::AreEqual(0.15, static_cast<double>(lutExt[5][0]) - static_cast<double>(lutExt[3][0]), 1e-5,
					L"WTW +0.15 excess must carry linearly without clipping");
				Assert::IsTrue(std::fabs(lutExt[7][0] - lutExt[6][0]) <= 2e-4f, L"WTW (1,1,1) corner must be C^0 continuous");
				Assert::AreEqual(0.20, static_cast<double>(lutExt[8][0]) - static_cast<double>(lutExt[6][0]), 1e-5);

				// Visible fallback counters on invalid inputs & BindToHook:
				Cam16LutCache::Cache fbCache;
				Assert::IsNull(fbCache.Ensure(nullptr, dec.parameters));
				Assert::AreEqual(1ull, fbCache.LutFallbackCount());
				Assert::IsTrue(fbCache.LastFallbackReason().find("no GPU device") != std::string::npos);

				AppearanceHook apHook(fixture);
				const bool bound = cache.BindToHook(apHook.hook, lut);
				Assert::AreEqual(Cam16LutCache::SetTextureSupported(), bound);
				if (!bound)
				{
					Assert::IsTrue(cache.LutFallbackCount() >= 1ull);
					Assert::IsTrue(cache.LastFallbackReason().find("PL_VP_MPV_USER_SHADER_SET_TEXTURE") != std::string::npos);
				}
				else
				{
#ifdef PL_VP_MPV_USER_SHADER_SET_TEXTURE
					pl_mpv_user_shader_set_texture(apHook.hook, "AP_LUT3D", nullptr);
#endif
				}
			}

			cache.Release();
			pl_tex_destroy(gpu, &dummy3d);
			pl_dispatch_destroy(&dispatch);
		}

		// W4-SEAL-FIX (B-1 + H-1): OutputColourSegment::Collect must unbind AP_LUT3D when Cam16LutCache
		// releases its 3D LUT while the appearance hook remains alive (zero GPU UAF), AND DvHostStage::FinishAppearance
		// must visibly engage/release FallbackCatalog::AppearanceLut ("appearance: 3D LUT") and update AppearanceStatus!
		BEGIN_TEST_METHOD_ATTRIBUTE(W4SealB1H1Cam16LutUnbindsOnReleaseAndSurfacesAnalyticFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(W4SealB1H1Cam16LutUnbindsOnReleaseAndSurfacesAnalyticFallback)
		{
			// Catalog + plain-text coverage for "appearance: 3D LUT":
			const FallbackCatalog::Decision engagedDec = FallbackCatalog::AppearanceLut(true, "test fallback");
			Assert::IsTrue(engagedDec.engaged);
			Assert::AreEqual(std::string("appearance: 3D LUT"), engagedDec.id);
			Assert::IsTrue(std::string(FallbackPlainText::Sentence(engagedDec.id)).size() > 0);
			Assert::IsFalse(FallbackCatalog::AppearanceLut(false).engaged);

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);

			CustomHookChain::Loader loader;
			loader.read = [](const std::string& file, std::string& src, std::string&) {
				src = LoadBundledShader(file.c_str());
				return !src.empty();
			};
			loader.parse = [gpu](const std::string& src) {
				return pl_mpv_user_shader_parse(gpu, src.data(), src.size());
			};
			loader.destroy = [](const pl_hook*& h) {
				if (h) pl_mpv_user_shader_destroy(&h);
			};

			std::map<std::string, std::string> activeFallbacks;
			DvHostStage hostStage(
				loader,
				[&](const char* id, const std::string& reason) { activeFallbacks[id] = reason; },
				[&](const char* id) { activeFallbacks.erase(id); });

			CustomHookChain::Chain toneChain(loader), compChain(loader);
			LedDrive::MeasurementHook measureHook;
			CalibrationLutStage::Hook lutHook;
			OutputSegments::OutputColourSegment s2(toneChain, hostStage.TrimsHook(), measureHook, compChain, lutHook);
			PipelineSlots::Registry registry;

			AppearanceStage::Inputs in;
			in.on = true;
			in.sourceSdr = true;
			in.screenWhiteNits = 48.0;
			CustomHookChain::TemplateValues tv;
			tv.outputWidth = 16; tv.outputHeight = 16; tv.sourceWidth = 16; tv.sourceHeight = 16;

			const int W = 16, H = 16;
			std::vector<float> patch(static_cast<size_t>(W) * H * 4u, 1.0f);
			for (size_t i = 0; i < static_cast<size_t>(W) * H; ++i)
			{
				patch[i * 4 + 0] = 0.60f;
				patch[i * 4 + 1] = 0.45f;
				patch[i * 4 + 2] = 0.25f;
			}
			auto renderHook = [&](const pl_hook* h) -> std::vector<float> {
				const pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
					static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_BLITTABLE));
				Assert::IsNotNull(fmt);
				pl_tex_params tp{};
				tp.w = W; tp.h = H; tp.format = fmt; tp.sampleable = true; tp.renderable = true;
				tp.host_writable = true; tp.host_readable = true;
				pl_tex src = pl_tex_create(gpu, &tp);
				pl_tex dst = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(src); Assert::IsNotNull(dst);
				pl_tex_transfer_params up{}; up.tex = src; up.ptr = patch.data();
				Assert::IsTrue(pl_tex_upload(gpu, &up));
				pl_frame image = FloatRgbFrame(src, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				pl_frame target = FloatRgbFrame(dst, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				pl_render_params rp = pl_render_default_params;
				rp.hooks = &h;
				rp.num_hooks = 1;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &target, &rp));
				std::vector<float> out(patch.size(), 0.0f);
				pl_tex_transfer_params dl{}; dl.tex = dst; dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &dst);
				pl_tex_destroy(gpu, &src);
				return out;
			};

			// Frame 1: LUT baked and bound -> renders cleanly, no LUT fallback engaged.
			const AppearanceStage::Decision d1 = hostStage.PrepareAppearance(in, tv, 1, gpu);
			Assert::IsTrue(d1.active);
			Assert::IsNotNull(hostStage.AppearanceLut().Texture());
			OutputSegments::ColourFrame f1;
			f1.appearance = true;
			f1.appearanceParams = d1.parameters;
			f1.appearanceChain = &hostStage.AppearanceHook();
			f1.appearanceLut = &hostStage.AppearanceLut();
			std::vector<const pl_hook*> hooks;
			const OutputSegments::ColourCounts c1 = s2.Collect(f1, registry, hooks, [](size_t, PipelineSlots::Id) {});
			Assert::AreEqual(size_t{ 1 }, c1.appearance);
			const std::vector<float> outLut = renderHook(hooks[0]);
			hostStage.FinishAppearance(c1.appearance);
			if (Cam16LutCache::SetTextureSupported())
			{
				Assert::AreEqual(size_t{ 0 }, activeFallbacks.count("appearance: 3D LUT"),
					L"Bound LUT must NOT engage appearance: 3D LUT fallback");
				Assert::IsTrue(hostStage.AppearanceStatus().find("analytic fallback") == std::string::npos);
			}

			// Frame 2: Release() destroys m_lut while m_appearanceHook stays alive!
			// Collect() MUST unbind AP_LUT3D -> render succeeds with zero GPU UAF -> FinishAppearance engages fallback!
			hostStage.AppearanceLut().Release();
			Assert::IsNull(hostStage.AppearanceLut().Texture());
			hooks.clear();
			const OutputSegments::ColourCounts c2 = s2.Collect(f1, registry, hooks, [](size_t, PipelineSlots::Id) {});
			Assert::AreEqual(size_t{ 1 }, c2.appearance);
			const std::vector<float> outAnalytic = renderHook(hooks[0]);
			hostStage.FinishAppearance(c2.appearance);
			Assert::AreEqual(size_t{ 1 }, activeFallbacks.count("appearance: 3D LUT"),
				L"H-1: missing LUT must visibly engage FallbackCatalog::AppearanceLut");
			Assert::IsTrue(hostStage.AppearanceStatus().find("analytic fallback") != std::string::npos,
				L"H-1: AppearanceStatus must show analytic fallback");
			Assert::IsTrue(hostStage.AppearanceStatusShown().find("analytic fallback") != std::string::npos,
				L"H-1: AppearanceStatusShown (Ctrl+I) must show analytic fallback");
			for (int c = 0; c < 3; ++c)
				Assert::AreEqual(static_cast<double>(outAnalytic[c]), static_cast<double>(outLut[c]), 2e-3,
					L"Post-release analytic fallback must agree with Frame 1 LUT output");

			// Frame 3: PrepareAppearance rebuilds LUT -> Collect re-binds -> FinishAppearance RELEASES fallback!
			if (Cam16LutCache::SetTextureSupported())
			{
				const AppearanceStage::Decision d3 = hostStage.PrepareAppearance(in, tv, 2, gpu);
				Assert::IsTrue(d3.active);
				Assert::IsNotNull(hostStage.AppearanceLut().Texture());
				f1.appearanceParams = d3.parameters;
				hooks.clear();
				const OutputSegments::ColourCounts c3 = s2.Collect(f1, registry, hooks, [](size_t, PipelineSlots::Id) {});
				(void)renderHook(hooks[0]);
				hostStage.FinishAppearance(c3.appearance);
				Assert::AreEqual(size_t{ 0 }, activeFallbacks.count("appearance: 3D LUT"),
					L"H-1: recovered LUT bind must release FallbackCatalog::AppearanceLut");
				Assert::IsTrue(hostStage.AppearanceStatus().find("analytic fallback") == std::string::npos);
			}

			hostStage.ReleaseHooks();
			fixture.CaptureLog(nullptr);
			Assert::IsTrue(cleanLog.find("error") == std::string::npos && cleanLog.find("ERROR") == std::string::npos,
				L"libplacebo log must remain error-free across AP_LUT3D release/unbind/rebind");
		}

		// P-CAM16-FALLBACK (tests): an active appearance decision bakes the CAM16 3D LUT only where it can be bound.
		//  - Stable lane (no PL_VP_MPV_USER_SHADER_SET_TEXTURE): DvHostStage must NOT bake (Rebuilds() == 0, Texture() == nullptr,
		//    no VRAM) yet must record the capability reason (Cam16LutCache::kSetTextureUnavailableReason) so "appearance: 3D LUT"
		//    stays engaged with that reason and the status keeps its "[analytic fallback: ...]" suffix. c9a7 bakes there on every
		//    key change (PrepareAppearance -> Cache::Ensure), so Rebuilds() >= 1 and Texture() != nullptr fail it.
		//  - Fork lane (the TestBeta binary, patch 0004): unchanged; the LUT is baked, bound by Collect, no LUT fallback engaged.
		// The branch is chosen by the header this binary compiles against, i.e. the same lane as the DvHostStage under test.
		BEGIN_TEST_METHOD_ATTRIBUTE(Cam16LutBakesOnlyWhereSetTextureCanBindIt)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Cam16LutBakesOnlyWhereSetTextureCanBindIt)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();

			CustomHookChain::Loader loader;
			loader.read = [](const std::string& file, std::string& src, std::string&) {
				src = LoadBundledShader(file.c_str());
				return !src.empty();
			};
			loader.parse = [gpu](const std::string& src) {
				return pl_mpv_user_shader_parse(gpu, src.data(), src.size());
			};
			loader.destroy = [](const pl_hook*& h) {
				if (h) pl_mpv_user_shader_destroy(&h);
			};

			std::map<std::string, std::string> activeFallbacks;
			DvHostStage hostStage(
				loader,
				[&](const char* id, const std::string& reason) { activeFallbacks[id] = reason; },
				[&](const char* id) { activeFallbacks.erase(id); });

			CustomHookChain::Chain toneChain(loader), compChain(loader);
			LedDrive::MeasurementHook measureHook;
			CalibrationLutStage::Hook lutHook;
			OutputSegments::OutputColourSegment s2(toneChain, hostStage.TrimsHook(), measureHook, compChain, lutHook);
			PipelineSlots::Registry registry;

			AppearanceStage::Inputs in;
			in.on = true;
			in.sourceSdr = true;
			CustomHookChain::TemplateValues tv;
			tv.outputWidth = 16; tv.outputHeight = 16; tv.sourceWidth = 16; tv.sourceHeight = 16;
			const std::string lutId = FallbackCatalog::AppearanceLut(true).id;
			const std::string capability(Cam16LutCache::kSetTextureUnavailableReason);
			Assert::IsFalse(capability.empty(), L"the capability reason constant must not be empty");

			// Three active ticks with a new screen white each (a new LUT key each time: c9a7 bakes on every one on the stable lane).
			static const double kScreenWhiteNits[] = { 48.0, 80.0, 120.0 };
			for (size_t tick = 0; tick < sizeof(kScreenWhiteNits) / sizeof(kScreenWhiteNits[0]); ++tick)
			{
				in.screenWhiteNits = kScreenWhiteNits[tick];
				const AppearanceStage::Decision d = hostStage.PrepareAppearance(in, tv, tick + 1, gpu);
				Assert::IsTrue(d.active, L"appearance must be an active decision");
				OutputSegments::ColourFrame f;
				f.appearance = true;
				f.appearanceParams = d.parameters;
				f.appearanceChain = &hostStage.AppearanceHook();
				f.appearanceLut = &hostStage.AppearanceLut();
				std::vector<const pl_hook*> hooks;
				const OutputSegments::ColourCounts c = s2.Collect(f, registry, hooks, [](size_t, PipelineSlots::Id) {});
				Assert::AreEqual(size_t{ 1 }, c.appearance, L"the appearance hook must run (analytic or LUT)");
				hostStage.FinishAppearance(c.appearance);
				const Cam16LutCache::Cache& lut = hostStage.AppearanceLut();
#ifdef PL_VP_MPV_USER_SHADER_SET_TEXTURE
				Assert::IsTrue(Cam16LutCache::SetTextureSupported(), L"fork header: set_texture must be reported supported");
				Assert::IsTrue(lut.Rebuilds() >= 1ull, L"fork lane: the active decision must bake the LUT");
				Assert::IsNotNull(lut.Texture(), L"fork lane: the baked LUT must be available");
				Assert::IsTrue(lut.LastFallbackReason().empty(), L"fork lane: Collect must bind the LUT (no fallback reason)");
				Assert::AreEqual(size_t{ 0 }, activeFallbacks.count(lutId), L"fork lane: no appearance: 3D LUT fallback");
				Assert::IsTrue(hostStage.AppearanceStatus().find("analytic fallback") == std::string::npos);
#else
				Assert::IsFalse(Cam16LutCache::SetTextureSupported(), L"stable header: set_texture must be reported unsupported");
				Assert::AreEqual(0ull, lut.Rebuilds(), L"stable lane: a LUT that can never be bound must not be baked");
				Assert::IsNull(lut.Texture(), L"stable lane: no LUT texture");
				Assert::AreEqual(size_t{ 0 }, lut.VramBytes(), L"stable lane: no LUT VRAM");
				Assert::AreEqual(capability, lut.LastFallbackReason(), L"stable lane: the capability reason is recorded");
				Assert::AreEqual(size_t{ 1 }, activeFallbacks.count(lutId), L"stable lane: appearance: 3D LUT stays engaged (visible)");
				Assert::AreEqual(capability, activeFallbacks[lutId], L"stable lane: the engaged reason is the capability reason");
				Assert::IsTrue(hostStage.AppearanceStatus().find("[analytic fallback: " + capability + "]") != std::string::npos,
					L"stable lane: the appearance status keeps the analytic fallback suffix");
#endif
			}

			hostStage.ReleaseHooks();
		}

		// P7-18 (05-#25), rewritten by P6-APPEARANCE-TESTS (S05 N3 b): the 4-stage pipeline (display mapping BT.2390
		// PQ -> BT.1886, colour.appearance CAM16 with the room veil, drive.led_compensation, output.calibration_lut) on WARP,
		// every stage configured through the production path the host uses each frame:
		//   settings          VpvRendererSettings::PostLoad
		//   appearance        DvHostStage::PrepareAppearance (the room veil from appearance_room auto + the sensor record)
		//   target black      the owner's black (CF-C AMBIENT: ambient_adapt is retired, the render target black is the
		//                     owner's sdr_black_nits exactly; the compiled proof is AmbientRetiredTests) ->
		//                     LibplaceboRenderParameters::ApplyTargetLuminance (the host's target black)
		//   LED               LedDrive::DynamicDriveFrame::DecideFrame (gamma_boost configured, appearanceActive from the stage)
		//   hooks + uniforms  OutputSegments::OutputColourSegment::Collect (the only emitter of the S2 hooks and their parameters)
		// The LED is NON-identity: shadow_lift_ansi is a published DynamicDriveParams value, and the module's CompensationGain
		// (gain, veil) is substituted at the CompensationGain -> CompensationParams boundary because a live module needs a
		// projector loop; everything downstream of that boundary is production.
		// P (the owner configured gamma_boost, replaced by appearance) must render exactly like R (the owner did not: the
		// screen-brightness correction has one owner by construction).
		// Negative control (production code with a broken hand-off, it must violate the bar): the LED is handed "appearance
		// idle" (headroom applied twice: appearance + gamma boost). A live-LED control proves the LED stage is not an identity
		// in P. CF-C AMBIENT re-alignment: the ambient_adapt half (P also configured ambient_adapt; the "room veil applied
		// twice" negative control handed the ambient consumer "appearance idle") tested the retired key and is removed.
		// Bar (derived, not fitted): P and R may differ only in settings the coordination must absorb BEFORE any GPU stage; the
		// test asserts both exactly (render black == the owner's black, LED boost exponent == 1). Each render's quantising stages
		// are (1) libplacebo's intermediate FBO between hooks (FP16 or FP32 by lane), (2) the identity 17^3 LUT lookup, (3) the
		// final 10-bit code (lround(v x 1023)). A quantising stage can make two renders disagree (by at most 1 output LSB) only
		// when its input differs; with identical pixels and uniforms no stage input differs, so the bar is 0 stages x 1 LSB =
		// 0 codes. Renderer features that make two renders of one frame differ by themselves are off and not under test: peak
		// detection (its state carries across pl_render_image calls on the shared renderer), deband grain and dither (noise).
		// The old 2-code bar had no derivation.
		BEGIN_TEST_METHOD_ATTRIBUTE(FourStageColourLedLutVeilHeadroomConservation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FourStageColourLedLutVeilHeadroomConservation)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			pl_gpu gpu = fixture.Gpu();

			CustomHookChain::Loader loader;
			loader.read = [](const std::string& file, std::string& src, std::string& reason) {
				src = LoadBundledShader(file.c_str());
				reason = "bundled shader not found";
				return !src.empty();
			};
			loader.parse = [gpu](const std::string& src) {
				return pl_mpv_user_shader_parse(gpu, src.data(), src.size());
			};
			loader.destroy = [](const pl_hook*& h) {
				if (h) pl_mpv_user_shader_destroy(&h);
			};

			// Inputs (stated, not tuned): an HDR10 source, a 100-nit BT.1886 display with a 0.05-nit owner black, 40 lux.
			constexpr double kSdrTargetNits = 100.0;
			constexpr double kOwnerBlackNits = 0.05;
			constexpr double kRoomLux = 40.0;
			constexpr double kConfiguredGammaBoost = 2.6;   // exponent 2.4 / 2.6 on the BT.1886 output when it applies
			constexpr double kShadowLiftAnsi = 0.5;         // DynamicDriveParams::shadowLift (published)
			constexpr double kModuleGain = 1.25;            // LedDriveModule CompensationGain::gain (encoded domain)
			constexpr double kModuleVeil = 0.3;             // LedDriveModule CompensationGain::veil (scatter veil 0-1)
			constexpr int kBarCodes10 = 0;                  // derived above

			// Stage 4: calibration LUT stage with an exact 17^3 identity LUT (one instance, as the host's).
			const int lutN = 17;
			std::vector<float> identityLut(static_cast<size_t>(lutN) * lutN * lutN * 3u, 0.0f);
			for (int b = 0; b < lutN; ++b)
				for (int g = 0; g < lutN; ++g)
					for (int r = 0; r < lutN; ++r)
					{
						const size_t idx = (static_cast<size_t>((b * lutN + g) * lutN + r)) * 3u;
						identityLut[idx + 0] = static_cast<float>(r) / static_cast<float>(lutN - 1);
						identityLut[idx + 1] = static_cast<float>(g) / static_cast<float>(lutN - 1);
						identityLut[idx + 2] = static_cast<float>(b) / static_cast<float>(lutN - 1);
					}
			pl_custom_lut customLut{};
			customLut.signature = 0x4653;
			customLut.size[0] = customLut.size[1] = customLut.size[2] = lutN;
			customLut.data = identityLut.data();
			CalibrationLutStage::Hook lutStage;
			lutStage.SetLut(&customLut);

			PipelineSlots::Registry registry;
			registry.SetEnabled(PipelineSlots::Id::ColourAppearance, true);
			registry.SetEnabled(PipelineSlots::Id::DriveLedCompensation, true);
			registry.SetEnabled(PipelineSlots::Id::OutputCalibrationLut, true);
			Assert::IsTrue(registry.Runs(PipelineSlots::Id::ColourAppearance) && registry.Runs(PipelineSlots::Id::DriveLedCompensation) &&
				registry.Runs(PipelineSlots::Id::OutputCalibrationLut), L"premise: the three S2 slots run");

			// 32-step synthetic HDR10 PQ grey ramp (0.05..0.75 PQ: deep shadows to diffuse white).
			const int W = 32, H = 2;
			std::vector<float> ramp(static_cast<size_t>(W) * H * 4u, 1.0f);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					const float pq = 0.05f + 0.70f * static_cast<float>(x) / static_cast<float>(W - 1);
					const size_t idx = static_cast<size_t>(y * W + x) * 4u;
					ramp[idx + 0] = ramp[idx + 1] = ramp[idx + 2] = pq;
				}
			pl_frame sourceDesc = FloatRgbFrame(nullptr, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			sourceDesc.color.hdr.min_luma = 0.005f;
			sourceDesc.color.hdr.max_luma = 1000.0f;
			sourceDesc.crop = { 0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H) };
			pl_frame targetDesc = FloatRgbFrame(nullptr, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_BT_1886);
			targetDesc.crop = sourceDesc.crop;

			// Stage 1 + the S2 hooks in one pl_render_image, the target black as the host sets it.
			auto renderPipeline = [&](const std::vector<const pl_hook*>& hooks, double renderBlackNits) -> std::vector<int>
			{
				const pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
					static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_BLITTABLE));
				Assert::IsNotNull(fmt);
				pl_tex_params tp{};
				tp.w = W;
				tp.h = H;
				tp.format = fmt;
				tp.sampleable = true;
				tp.renderable = true;
				tp.host_writable = true;
				tp.host_readable = true;
				pl_tex src = pl_tex_create(gpu, &tp);
				pl_tex dst = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(src);
				Assert::IsNotNull(dst);
				pl_tex_transfer_params up{};
				up.tex = src;
				up.ptr = ramp.data();
				Assert::IsTrue(pl_tex_upload(gpu, &up));
				pl_frame image = sourceDesc;
				image.planes[0].texture = src;
				pl_frame target = targetDesc;
				target.planes[0].texture = dst;
				LibplaceboRenderParameters::ApplyTargetLuminance(false, static_cast<float>(kSdrTargetNits),
					static_cast<float>(renderBlackNits), target.color);
				pl_render_params rp = pl_render_default_params;
				rp.color_map_params = &pl_color_map_default_params;
				rp.peak_detect_params = nullptr;
				rp.deband_params = nullptr;
				rp.dither_params = nullptr;
				rp.error_diffusion = nullptr;
				rp.hooks = hooks.data();
				rp.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &target, &rp));
				std::vector<float> out(ramp.size(), 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = dst;
				dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &dst);
				pl_tex_destroy(gpu, &src);
				std::vector<int> codes10(W, 0);
				for (int x = 0; x < W; ++x)
				{
					const float v = std::max(0.0f, std::min(1.0f, out[static_cast<size_t>(x) * 4u]));
					codes10[x] = static_cast<int>(std::lround(v * 1023.0f));
				}
				return codes10;
			};

			struct FrameRun
			{
				std::vector<int> codes;
				bool appearanceActive = false;
				double veilNits = 0.0;
				double renderBlackNits = 0.0;
				double ledBoost = 0.0;
				bool boostReplacedListed = false;
				OutputSegments::ColourCounts counts;
			};
			// One frame the way the host runs it. ledSeesDecision false = the broken hand-off of the negative control (the LED
			// is told "appearance idle" while the pass acts); moduleLive false = the module's CompensationGain at identity.
			auto runFrame = [&](VpvRenderer::Fields s, double gammaBoost, bool ledSeesDecision, bool moduleLive) -> FrameRun
			{
				FrameRun run;
				(void)VpvRendererSettings::PostLoad(s, false);
				std::map<std::string, std::string> stageFallbacks;
				DvHostStage stage(loader,
					[&](const char* id, const std::string& reason) { stageFallbacks[id] = reason; },
					[&](const char* id) { stageFallbacks.erase(id); });
				CustomHookChain::TemplateValues tv;
				tv.outputWidth = W;
				tv.outputHeight = H;
				tv.sourceWidth = W;
				tv.sourceHeight = H;
				// The host's AppearanceStage::Inputs (CoreSegments.inl) from the settings and this frame's facts.
				AppearanceStage::Inputs in;
				in.on = s.appearance && registry.Runs(PipelineSlots::Id::ColourAppearance) && !s.pipelineOriginalPathway;
				in.strength = s.appearanceStrength;
				in.room.room = s.appearanceRoom == "auto" ? RoomLight::Room::Auto : RoomLight::Room::Cinema;
				in.room.reflectNitsPerLux = s.ambientScreenReflect;
				in.room.maxBlackNits = s.ambientMaxBlackNits;
				in.room.anchors.luxDark = s.ambientLuxDark;
				in.room.anchors.luxLit = s.ambientLuxLit;
				in.record.valid = true;
				in.record.smoothedLux = kRoomLux;
				in.recordAvailable = true;
				in.screenWhiteNits = s.appearanceScreenWhiteNits;
				in.sdrTargetNits = kSdrTargetNits;
				in.sourceSdr = false;
				const ExtendedRange::OutputTransfer trc = ExtendedRange::DescribeOutputTransfer(targetDesc.color);
				in.transferSupported = trc.supported;
				in.signalPq = trc.pq;
				in.transferKind = trc.kind;
				in.transferParam = trc.param;
				in.outputGamma = Vpv::LedSdrLift::DisplayGamma(targetDesc.color.transfer);
				(void)stage.PrepareAppearance(in, tv, 1, gpu);
				const bool active = stage.AppearanceDecision().active;
				run.appearanceActive = active;
				run.veilNits = stage.AppearanceDecision().room.veilNits;

				// The black it renders to: the owner's (CF-C AMBIENT: no ambient lift exists any more).
				run.renderBlackNits = kOwnerBlackNits;

				// The LED: published parameters, this frame's decision.
				std::shared_ptr<QueuedFrameStatistics::IObserver> observer;
				FallbackStatus::Registry ledFallbacks;
				LedDrive::DynamicDriveFrame drive(observer, ledFallbacks, loader);
				LedDrive::DynamicDriveParams published;
				published.gammaBoost = gammaBoost;
				published.shadowLift = kShadowLiftAnsi;
				drive.PublishParams(published);
				pl_render_params ledParams = pl_render_default_params;
				std::string sourceRange = "full";
				LedDrive::DynamicDriveFrameInputs din;
				din.image = &sourceDesc;
				din.target = &targetDesc;
				din.screen = &targetDesc;
				din.params = &ledParams;
				din.hookTemplates = &tv;
				din.sourceRange = &sourceRange;
				din.displayGamma = Vpv::LedSdrLift::DisplayGamma(targetDesc.color.transfer);
				din.appearanceActive = ledSeesDecision ? active : false;
				din.sourceSequence = 1;
				din.measureSlotRuns = registry.Runs(PipelineSlots::Id::DriveLedMeasure);
				din.compensationSlotRuns = registry.Runs(PipelineSlots::Id::DriveLedCompensation);
				OutputSegments::ColourFrame colour;
				drive.DecideFrame(din, colour);
				run.ledBoost = colour.compensation.boost;
				run.boostReplacedListed = ledFallbacks.Engaged(FallbackCatalog::GammaBoostReplaced(true).id);
				if (moduleLive)
				{
					colour.compensation.gain = kModuleGain;
					colour.compensation.veil = kModuleVeil;
				}
				colour.appearance = active;
				colour.appearanceParams = stage.AppearanceDecision().parameters;
				colour.appearanceChain = &stage.AppearanceHook();
				colour.appearanceLut = &stage.AppearanceLut();
				colour.calibrationLut = lutStage.Lut() != nullptr;

				CustomHookChain::Chain toneChain(loader);
				OutputSegments::OutputColourSegment s2(toneChain, stage.TrimsHook(), drive.Measurement(), drive.Compensation(), lutStage);
				std::vector<const pl_hook*> hooks;
				run.counts = s2.Collect(colour, registry, hooks, [](size_t, PipelineSlots::Id) {});
				drive.AfterCollect(din, run.counts.ledCompensation, run.counts.ledCompensationLoaded);
				stage.FinishAppearance(run.counts.appearance);
				run.codes = renderPipeline(hooks, run.renderBlackNits);
				stage.ReleaseHooks();
				drive.Release();
				return run;
			};
			auto maxCodeDiff = [&](const FrameRun& a, const FrameRun& b)
			{
				int diff = 0;
				for (int x = 0; x < W; ++x)
					diff = std::max(diff, std::abs(a.codes[x] - b.codes[x]));
				return diff;
			};

			// P: the owner's gamma_boost, replaced by an acting appearance (room auto, 40 lux).
			VpvRenderer::Fields owner;
			owner.appearance = true;
			owner.appearanceStrength = 1.0;
			owner.appearanceRoom = "auto";
			owner.appearanceScreenWhiteNits = 100.0;
			owner.pipelineOriginalPathway = false;
			// R: the same picture settings, gamma_boost never configured (one owner by construction).
			const VpvRenderer::Fields single = owner;

			const FrameRun p = runFrame(owner, kConfiguredGammaBoost, true, true);
			const FrameRun r = runFrame(single, 0.0, true, true);
			Assert::IsTrue(p.appearanceActive && r.appearanceActive, L"premise: appearance acts in both frames");
			Assert::IsTrue(p.veilNits > 0.0, L"premise: 40 lux in room auto gives a non-zero room veil");
			Assert::AreEqual(p.veilNits, r.veilNits, 0.0, L"premise: the same room veil in both");
			Assert::AreEqual(size_t{ 1 }, p.counts.appearance, L"S2 collected the appearance hook");
			Assert::AreEqual(size_t{ 1 }, p.counts.ledCompensation, L"S2 collected the (non-identity) LED hook");
			Assert::AreEqual(size_t{ 1 }, p.counts.lut, L"S2 collected the calibration LUT hook");
			Assert::AreEqual(1.0, p.ledBoost, 0.0, L"P: the replaced gamma boost leaves the LED exponent at exactly 1");
			Assert::IsTrue(p.boostReplacedListed, L"P: the replaced gamma boost is listed, never silent");
			const int conservation = maxCodeDiff(p, r);
			Assert::IsTrue(conservation <= kBarCodes10,
				(L"veil and headroom applied once: P vs R max diff " + std::to_wstring(conservation) + L" codes (bar 0)").c_str());

			// Live-LED control: the module at identity drops the LED pass; P must differ, or the LED proved nothing.
			const FrameRun pIdentityLed = runFrame(owner, kConfiguredGammaBoost, true, false);
			Assert::AreEqual(size_t{ 0 }, pIdentityLed.counts.ledCompensation, L"premise: an identity LED frame pushes no pass");
			const int ledEffect = maxCodeDiff(p, pIdentityLed);
			Assert::IsTrue(ledEffect > kBarCodes10,
				(L"control: the LED stage is not an identity in P; got " + std::to_wstring(ledEffect) + L" codes").c_str());

			// Negative control, the headroom applied twice: the LED is told "appearance idle", so the gamma boost runs too.
			const FrameRun boostTwice = runFrame(owner, kConfiguredGammaBoost, false, true);
			Assert::IsTrue(boostTwice.ledBoost != 1.0, L"premise: the given-back gamma boost is not an identity");
			const int boostTwiceDiff = maxCodeDiff(boostTwice, r);
			Assert::IsTrue(boostTwiceDiff > kBarCodes10,
				(L"negative control: headroom applied twice must violate the bar; got " + std::to_wstring(boostTwiceDiff)).c_str());

			lutStage.Release(fixture.Gpu());
			fixture.CaptureLog(nullptr);
			Assert::IsTrue(cleanLog.find("error") == std::string::npos && cleanLog.find("ERROR") == std::string::npos,
				L"4-stage WARP pipeline must run error-free");
		}

		// RA2-L1 / RA2-L2 (WARP GPU): Cam16LutCache::Cache::Ensure fills m_bakedProbes once on the first
		// kept slewed frame, hits on subsequent kept slewed frames, and clears HasBakedProbes() on re-bake
		// and on Release(). Includes same-sequence outputBits=0 negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(Ra2_CacheEnsureReusesBakedProbesOnSlewedFramesAndClearsOnRebakeAndRelease)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ra2_CacheEnsureReusesBakedProbesOnSlewedFramesAndClearsOnRebakeAndRelease)
		{
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"Ra2_CacheEnsureReusesBakedProbesOnSlewedFramesAndClearsOnRebakeAndRelease",
				fixture.Create(), "WARP D3D11 libplacebo device unavailable"))
				return;
			pl_gpu gpu = fixture.Gpu();

			AppearanceStage::Inputs in;
			in.on = true;
			in.strength = 1.0;
			in.room.room = RoomLight::Room::Auto;
			in.room.reflectNitsPerLux = 0.01;
			in.room.maxBlackNits = 1.0;
			in.room.anchors.luxDark = 8.0;
			in.room.anchors.luxLit = 20.0;
			in.record.valid = true;
			in.recordAvailable = true;
			in.screenWhiteNits = 48.0;
			in.sdrTargetNits = 100.0;
			in.sourceSdr = true;
			in.transferSupported = true;
			in.signalPq = false;
			in.transferKind = 0;
			in.outputGamma = 2.4;

			RoomLight::Smoother smoother;
			std::vector<AppearanceStage::ParameterList> frames;
			const double dt = 1.0 / 60.0;
			for (int i = 0; i < 6; ++i)
			{
				in.now = i * dt;
				if (i == 0)
					in.record.smoothedLux = 10.0;
				else if (i == 4)
					in.record.smoothedLux = 14.0;
				else
					in.record.smoothedLux = 40.0;
				in.atCut = (i == 4);
				const AppearanceStage::Decision dec = AppearanceStage::Decide(in, smoother);
				Assert::IsTrue(dec.active, L"precondition: slewed room decision must be active");
				frames.push_back(dec.parameters);
			}

			Cam16LutCache::Cache cache;
			const uint64_t ep = cache.DeviceEpoch();
			Assert::IsFalse(Cam16LutCache::KeyEqual(
				Cam16LutCache::KeyFromParameters(frames[0], ep),
				Cam16LutCache::KeyFromParameters(frames[1], ep)),
				L"precondition: frame 1 must slew baked uniforms relative to frame 0");

			// Frame 0: initial bake -> HasBakedProbes() is false, fills == 0, hits == 0.
			pl_tex lut0 = cache.Ensure(gpu, frames[0], false, 10);
			Assert::IsNotNull(lut0, L"frame 0 bake must succeed on WARP");
			Assert::AreEqual(1ull, cache.Rebuilds());
			Assert::AreEqual(0ull, cache.Keeps());
			Assert::IsFalse(cache.HasBakedProbes(), L"initial bake must not populate baked probes yet");
			Assert::AreEqual(0ull, cache.BakedProbeFills());
			Assert::AreEqual(0ull, cache.BakedProbeHits());

			// Exact repeat of frame 0 short-circuits on KeyEqual without populating probes.
			Assert::IsTrue(cache.Ensure(gpu, frames[0], false, 10) == lut0);
			Assert::IsFalse(cache.HasBakedProbes(), L"exact key hit must not populate baked probes");
			Assert::AreEqual(0ull, cache.BakedProbeFills());
			Assert::AreEqual(0ull, cache.BakedProbeHits());

			// First slewed kept frame: populates m_bakedProbes once (fills == 1, hits == 0).
			Assert::IsTrue(cache.Ensure(gpu, frames[1], false, 10) == lut0,
				L"frame 1 small slew must keep baked LUT");
			Assert::AreEqual(1ull, cache.Rebuilds());
			Assert::AreEqual(1ull, cache.Keeps());
			Assert::IsTrue(cache.HasBakedProbes(), L"first slewed kept frame must populate baked probes");
			Assert::AreEqual(1ull, cache.BakedProbeFills());
			Assert::AreEqual(0ull, cache.BakedProbeHits());

			// Second kept slewed frame: reuses cached probes (fills stays 1, hits increments to 1).
			Assert::IsTrue(cache.Ensure(gpu, frames[2], false, 10) == lut0,
				L"frame 2 small slew must keep baked LUT");
			Assert::AreEqual(1ull, cache.Rebuilds());
			Assert::AreEqual(2ull, cache.Keeps());
			Assert::IsTrue(cache.HasBakedProbes());
			Assert::AreEqual(1ull, cache.BakedProbeFills());
			Assert::AreEqual(1ull, cache.BakedProbeHits());

			// Third kept slewed frame: hits increments to 2, fills stays 1.
			Assert::IsTrue(cache.Ensure(gpu, frames[3], false, 10) == lut0,
				L"frame 3 small slew must keep baked LUT");
			Assert::AreEqual(1ull, cache.Rebuilds());
			Assert::AreEqual(3ull, cache.Keeps());
			Assert::AreEqual(1ull, cache.BakedProbeFills());
			Assert::AreEqual(2ull, cache.BakedProbeHits());

			// In-test negative control: exact same frames with outputBits = 0 (unbounded/unknown depth)
			// must re-bake every slewed frame with 0 keeps and 0 probe hits.
			Cam16LutCache::Cache unkeptCache;
			for (size_t i = 0; i < 4; ++i)
			{
				Assert::IsNotNull(unkeptCache.Ensure(gpu, frames[i], false, 0));
			}
			Assert::AreEqual(4ull, unkeptCache.Rebuilds(),
				L"negative control: outputBits=0 must re-bake on every slewed frame");
			Assert::AreEqual(0ull, unkeptCache.Keeps(),
				L"negative control: outputBits=0 must never keep slewed frames");
			Assert::IsFalse(unkeptCache.HasBakedProbes(),
				L"negative control: re-baking frames leave HasBakedProbes == false");
			Assert::AreEqual(0ull, unkeptCache.BakedProbeHits());
			unkeptCache.Release();

			// Cut at frame 4 forces a re-bake and clears HasBakedProbes().
			pl_tex lut1 = cache.Ensure(gpu, frames[4], true, 10);
			Assert::IsNotNull(lut1, L"cut frame 4 re-bake must succeed");
			Assert::AreEqual(2ull, cache.Rebuilds(), L"cut frame 4 must re-bake");
			Assert::IsFalse(cache.HasBakedProbes(), L"re-bake must clear stale baked probes");
			Assert::AreEqual(1ull, cache.BakedProbeFills());
			Assert::AreEqual(2ull, cache.BakedProbeHits());

			// Next slewed frame after cut refills probes (fills == 2) before Release() clears them.
			Assert::IsTrue(cache.Ensure(gpu, frames[5], false, 10) == lut1,
				L"frame 5 small slew after cut must keep lut1");
			Assert::IsTrue(cache.HasBakedProbes(), L"frame 5 must repopulate baked probes");
			Assert::AreEqual(2ull, cache.BakedProbeFills());
			Assert::AreEqual(2ull, cache.BakedProbeHits());

			// Release() must clear HasBakedProbes() and bump DeviceEpoch().
			const uint64_t epochBeforeRelease = cache.DeviceEpoch();
			cache.Release();
			Assert::IsFalse(cache.HasBakedProbes(), L"Release() must clear HasBakedProbes()");
			Assert::IsNull(cache.Texture(), L"Release() must clear cached LUT texture");
			Assert::AreEqual(epochBeforeRelease + 1ull, cache.DeviceEpoch(),
				L"Release() must bump DeviceEpoch()");
		}

		// T2-P0-1 / T2-P1-1 / T4-P0-2: lost-device Ensure(nullptr) clears dangling handles and VramBytes() without UAF,
		// 2-device D3D11 recreate bumps DeviceEpoch(), 4-thread concurrent reader/Ensure access is race-free, and
		// PQ 2,324..10,000-nit non-knot + upper-face f=(1,0.5,1) + veil/toeKnee/partial-strength AP_LUT3D probes match analytic.
		BEGIN_TEST_METHOD_ATTRIBUTE(T4_Cam16LutLostDeviceRecreateThreadSafetyAndPqUpperFaceProbes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T4_Cam16LutLostDeviceRecreateThreadSafetyAndPqUpperFaceProbes)
		{
			AppearanceStage::Inputs inPq;
			inPq.on = true;
			inPq.signalPq = true;
			inPq.sourceSdr = false;
			inPq.sdrTargetNits = 203.0;
			inPq.screenWhiteNits = 100.0;
			inPq.strength = 0.82;
			inPq.toeKnee = 0.25;
			inPq.room.room = RoomLight::Room::Auto;
			inPq.room.reflectNitsPerLux = 0.01;
			inPq.room.maxBlackNits = 1.0;
			inPq.recordAvailable = true;
			inPq.record.valid = true;
			inPq.record.smoothedLux = 60.0;
			inPq.atCut = true;
			Assert::IsTrue(AppearanceStage::RgbToXyz(kBt2020Red, kBt2020Green, kBt2020Blue, DvMath::kD65, inPq.rgbToXyz));
			RoomLight::Smoother smPq;
			const AppearanceStage::Decision decPq = AppearanceStage::Decide(inPq, smPq);
			Assert::IsTrue(decPq.active);

			// 1. Lost-device Ensure(nullptr) after active bake + 2-device D3D11 recreate without UAF:
			{
				Cam16LutCache::Cache lostCache;
				{
					TargetLutGpuFixture dev1;
					if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
						"T4_Cam16LutLostDeviceRecreateThreadSafetyAndPqUpperFaceProbes",
						dev1.Create(), "WARP D3D11 libplacebo device unavailable"))
						return;
					Assert::IsNotNull(lostCache.Ensure(dev1.Gpu(), decPq.parameters, false, 10));
					Assert::AreEqual(static_cast<size_t>(33u * 33u * 33u * 16u), lostCache.VramBytes());
					const uint64_t ep1 = lostCache.DeviceEpoch();
					// Simulate lost device: dev1 is about to be destroyed without Release(); Ensure(nullptr) must forget handles!
					Assert::IsNull(lostCache.Ensure(nullptr, decPq.parameters, false, 10));
					Assert::AreEqual(size_t{ 0 }, lostCache.VramBytes(), L"Ensure(nullptr) must zero VramBytes() immediately");
					Assert::IsNull(lostCache.Texture());
					Assert::AreEqual(ep1 + 1ull, lostCache.DeviceEpoch(), L"Ensure(nullptr) after active GPU must bump DeviceEpoch()");
				}
				// dev1 is now destroyed; Release() and subsequent recreate on dev2 must not dereference dead dev1 handles:
				TargetLutGpuFixture dev2;
				Assert::IsTrue(dev2.Create());
				struct ScopedCacheRelease
				{
					Cam16LutCache::Cache* c = nullptr;
					~ScopedCacheRelease() { if (c) c->Release(); }
				} lostCacheGuard{ &lostCache };
				const uint64_t epBeforeDev2 = lostCache.DeviceEpoch();
				Assert::IsNotNull(lostCache.Ensure(dev2.Gpu(), decPq.parameters, false, 10));
				Assert::AreEqual(epBeforeDev2, lostCache.DeviceEpoch());
				Assert::AreEqual(2ull, lostCache.Rebuilds());

				// 2. 4-thread concurrent reader + fallback stress smoke test on Cache mutex:
				Cam16LutCache::Cache mtCache;
				std::atomic<bool> startFlag{ false };
				std::vector<std::thread> workers;
				for (int t = 0; t < 4; ++t)
				{
					workers.emplace_back([&, t]() {
						while (!startFlag.load(std::memory_order_acquire))
							std::this_thread::yield();
						for (int it = 0; it < 200; ++it)
						{
							if ((t + it) % 2 == 0)
								(void)mtCache.Ensure(nullptr, decPq.parameters, false, 10);
							else
								mtCache.RecordFallback("concurrent fallback reason check");
							const std::string reason = mtCache.LastFallbackReason();
							const std::string suffix = mtCache.StatusSuffix();
							Assert::IsTrue(reason.empty() || reason.find("LUT") != std::string::npos || reason.find("concurrent") != std::string::npos);
							(void)suffix;
							(void)mtCache.VramBytes();
							(void)mtCache.DeviceEpoch();
						}
					});
				}
				startFlag.store(true, std::memory_order_release);
				for (auto& w : workers)
					w.join();
				Assert::IsTrue(mtCache.LutFallbackCount() >= 400ull);

				// 3. PQ 2,324..10,000-nit non-knot + upper-face f=(1.0, 0.5, 1.0) + veil/toeKnee/partial-strength AP_LUT3D probes:
				pl_gpu gpu = dev2.Gpu();
				struct ScopedPlDispatch
				{
					pl_dispatch dp = nullptr;
					~ScopedPlDispatch() { if (dp) pl_dispatch_destroy(&dp); }
				} dispatchGuard{ pl_dispatch_create(dev2.Log(), gpu) };
				pl_dispatch dispatch = dispatchGuard.dp;
				Assert::IsNotNull(dispatch);
				const std::string fullShaderSrc = LoadBundledShader("vp_cam16_appearance.glsl");
				const size_t glslStart = fullShaderSrc.find("#define AP_PQ_M1");
				Assert::IsTrue(glslStart != std::string::npos);
				const std::string coreGlslHeader =
					"#define HOOKED_texOff(off) texelFetch(ap_in_px, ivec2(gl_GlobalInvocationID.x, 0), 0)\n" +
					fullShaderSrc.substr(glslStart);
				const char* const coreGlslBody = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.y == 0 && g.x < ap_px_count) {
    imageStore(ap_out_px, g, hook());
}
)GLSL";
				const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));
				Assert::IsNotNull(fmt32);

				std::vector<std::array<float, 3>> hiProbes = {
					PqPixelFromNits(2324.0, 2324.0, 2324.0),
					PqPixelFromNits(3500.0, 2800.0, 2400.0),
					PqPixelFromNits(6000.0, 4500.0, 3100.0),
					PqPixelFromNits(9200.0, 8800.0, 8500.0),
					PqPixelFromNits(10000.0, 10000.0, 10000.0),
					{ { 1.0f, 30.5f / 32.0f, 1.0f } },   // upper-face f = (1.0, 0.5, 1.0) in cell (31, 30, 31)
					{ { 30.5f / 32.0f, 1.0f, 1.0f } },   // upper-face f = (0.5, 1.0, 1.0) in cell (30, 31, 31)
					{ { 1.0f, 1.0f, 30.5f / 32.0f } },   // upper-face f = (1.0, 1.0, 0.5) in cell (31, 31, 30)
					PqPixelFromNits(4.0, 3.0, 2.5),      // inside toeKnee + veil + partial strength
					PqPixelFromNits(45.0, 30.0, 20.0)
				};
				pl_tex lutTex = lostCache.Ensure(gpu, decPq.parameters, false, 10);
				Assert::IsNotNull(lutTex);

				auto evalProbes = [&](float useLut) -> std::vector<std::array<float, 3>> {
					const int count = static_cast<int>(hiProbes.size());
					std::vector<float> inRgba(static_cast<size_t>(count) * 4u, 1.0f);
					for (int i = 0; i < count; ++i)
					{
						inRgba[static_cast<size_t>(i) * 4u + 0] = hiProbes[static_cast<size_t>(i)][0];
						inRgba[static_cast<size_t>(i) * 4u + 1] = hiProbes[static_cast<size_t>(i)][1];
						inRgba[static_cast<size_t>(i) * 4u + 2] = hiProbes[static_cast<size_t>(i)][2];
					}
					pl_tex_params ip{}; ip.w = count; ip.h = 1; ip.format = fmt32; ip.sampleable = true; ip.initial_data = inRgba.data();
					pl_tex_params op{}; op.w = count; op.h = 1; op.format = fmt32; op.storable = true; op.host_readable = true;
					struct ScopedPlTex
					{
						pl_gpu g = nullptr;
						pl_tex t = nullptr;
						~ScopedPlTex() { if (g && t) pl_tex_destroy(g, &t); }
					};
					ScopedPlTex inTexGuard{ gpu, pl_tex_create(gpu, &ip) };
					ScopedPlTex outTexGuard{ gpu, pl_tex_create(gpu, &op) };
					pl_tex inTex = inTexGuard.t;
					pl_tex outTex = outTexGuard.t;
					Assert::IsNotNull(inTex);
					Assert::IsNotNull(outTex);
					std::vector<float> fvals(decPq.parameters.size());
					std::vector<pl_shader_var> vars;
					vars.reserve(decPq.parameters.size() + 2);
					for (size_t i = 0; i < decPq.parameters.size(); ++i)
					{
						fvals[i] = static_cast<float>(decPq.parameters[i].second);
						vars.push_back({ pl_var_float(decPq.parameters[i].first), &fvals[i], true });
					}
					vars.push_back({ pl_var_float("apx_use_lut"), &useLut, true });
					vars.push_back({ pl_var_int("ap_px_count"), &count, true });
					pl_shader_desc descs[3]{};
					descs[0].desc.name = "AP_LUT3D"; descs[0].desc.type = PL_DESC_SAMPLED_TEX; descs[0].binding.object = lutTex;
					descs[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP; descs[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
					descs[1].desc.name = "ap_in_px"; descs[1].desc.type = PL_DESC_SAMPLED_TEX; descs[1].binding.object = inTex;
					descs[1].binding.address_mode = PL_TEX_ADDRESS_CLAMP; descs[1].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
					descs[2].desc.name = "ap_out_px"; descs[2].desc.type = PL_DESC_STORAGE_IMG;
					descs[2].desc.access = PL_DESC_ACCESS_WRITEONLY; descs[2].binding.object = outTex;
					pl_custom_shader cs{};
					cs.description = "T4 PQ upper-face LUT accuracy probe";
					cs.header = coreGlslHeader.c_str(); cs.body = coreGlslBody;
					cs.descriptors = descs; cs.num_descriptors = 3;
					cs.variables = vars.data(); cs.num_variables = static_cast<int>(vars.size());
					cs.compute = true; cs.compute_group_size[0] = 64; cs.compute_group_size[1] = 1;
					pl_shader sh = pl_dispatch_begin(dispatch);
					Assert::IsTrue(pl_shader_custom(sh, &cs));
					pl_dispatch_compute_params cp{}; cp.shader = &sh; cp.dispatch_size[0] = 1; cp.dispatch_size[1] = 1; cp.dispatch_size[2] = 1;
					Assert::IsTrue(pl_dispatch_compute(dispatch, &cp));
					std::vector<float> outRgba(inRgba.size(), 0.0f);
					pl_tex_transfer_params dl{}; dl.tex = outTex; dl.ptr = outRgba.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					std::vector<std::array<float, 3>> res(static_cast<size_t>(count));
					for (int i = 0; i < count; ++i)
						res[static_cast<size_t>(i)] = { { outRgba[i * 4 + 0], outRgba[i * 4 + 1], outRgba[i * 4 + 2] } };
					return res;
				};

				const auto refHi = evalProbes(0.0f);
				const auto lutHi = evalProbes(1.0f);
				AssertAllFinite(lutHi, L"T4 PQ upper-face LUT pass");
				for (size_t i = 0; i < hiProbes.size(); ++i)
					for (int c = 0; c < 3; ++c)
						Assert::IsTrue(std::fabs(static_cast<double>(lutHi[i][c]) - refHi[i][c]) * 1023.0 <= 0.75,
							(L"T4 PQ upper-face LUT vs analytic exceeded 0.75 code at probe " + std::to_wstring(i)).c_str());
			}
		}

		// T1-P1-1 / T1-P0-1 / T1-P0-2: C^0-continuous !foundInRange highlight gamut-bisection blend across
		// SDR BT.709 yellow highlights and HDR PQ BT.2020 golden-flame highlights (eliminating > 300-code cliffs
		// while preserving peak-white neutrality < 1e-3f), plus live vp_cam16_appearance.glsl (apx_use_lut = 0)
		// projective-pole and ba > 400.1 parity with baked kBakeHeaderGlsl.
		BEGIN_TEST_METHOD_ATTRIBUTE(T1_P1_1_HighlightGamutBisectionC0ContinuityAndLiveBakePoleParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(T1_P1_1_HighlightGamutBisectionC0ContinuityAndLiveBakePoleParity)
		{
			std::string cleanLog;
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"T1_P1_1_HighlightGamutBisectionC0ContinuityAndLiveBakePoleParity",
				fixture.Create(), "WARP D3D11 libplacebo device unavailable"))
				return;
			struct ScopedLogCapture
			{
				TargetLutGpuFixture* fx = nullptr;
				~ScopedLogCapture() { if (fx) fx->CaptureLog(nullptr); }
			} logGuard{ &fixture };
			fixture.CaptureLog(&cleanLog);
			pl_gpu gpu = fixture.Gpu();
			AppearanceHook apHook(fixture);

			// 1. SDR BT.709 yellow highlight ramp (1.0, 1.0, b) for b = 0.688..0.700 on dim 48-nit screen with veil > 0:
			{
				AppearanceStage::Inputs inSdr;
				inSdr.on = true;
				inSdr.strength = 1.0;
				inSdr.sourceSdr = true;
				inSdr.signalPq = false;
				inSdr.outputGamma = 2.4;
				inSdr.screenWhiteNits = 48.0;
				inSdr.room.room = RoomLight::Room::Auto;
				inSdr.room.reflectNitsPerLux = 0.04;
				inSdr.room.maxBlackNits = 1.0;
				inSdr.recordAvailable = true;
				inSdr.record.valid = true;
				inSdr.record.smoothedLux = 5.0;
				RoomLight::Smoother smSdr;
				const AppearanceStage::Decision dSdr = AppearanceStage::Decide(inSdr, smSdr);
				Assert::IsTrue(dSdr.active && dSdr.uniforms.veil > 0.0f);
				ApplyParameters(apHook.hook, dSdr.parameters);

				const std::vector<std::array<float, 3>> sdrRamp = {
					{ { 1.0f, 1.0f, 0.688f } },
					{ { 1.0f, 1.0f, 0.690f } },
					{ { 1.0f, 1.0f, 0.692f } },
					{ { 1.0f, 1.0f, 0.694f } },
					{ { 1.0f, 1.0f, 0.695f } },
					{ { 1.0f, 1.0f, 0.696f } },
					{ { 1.0f, 1.0f, 0.700f } }
				};
				const auto outSdr = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24, sdrRamp);
				AssertAllFinite(outSdr, L"T1-P1-1 SDR yellow highlight ramp");
				for (size_t i = 0; i < sdrRamp.size(); ++i)
				{
					const auto ref = CpuReferenceAppearancePixel(inSdr, dSdr, { { sdrRamp[i][0], sdrRamp[i][1], sdrRamp[i][2] } });
					for (int c = 0; c < 3; ++c)
						Assert::AreEqual(ref[c], static_cast<double>(outSdr[i][c]), 2e-3);
					if (i > 0)
					{
						for (int c = 0; c < 3; ++c)
						{
							const double stepCodes = std::fabs(static_cast<double>(outSdr[i][c]) - outSdr[i - 1][c]) * 1023.0;
							Assert::IsTrue(stepCodes <= 15.0,
								(L"T1-P1-1 SDR yellow highlight cliff at step " + std::to_wstring(i) +
									L" ch " + std::to_wstring(c) + L": " + std::to_wstring(stepCodes) + L" codes").c_str());
						}
					}
				}

				// Peak white (1, 1, 1) under matched-Dim 48-nit screen with veil > 0 stays neutral (< 1e-3f):
				AppearanceStage::Inputs inDim = inSdr;
				inDim.room.reflectNitsPerLux = 0.2;
				inDim.room.maxBlackNits = 5.0;
				inDim.record.smoothedLux = std::sqrt((inDim.room.anchors.luxDark + AmbientAdapt::kLuxOffset) *
					(inDim.room.anchors.luxLit + AmbientAdapt::kLuxOffset)) - AmbientAdapt::kLuxOffset;
				RoomLight::Smoother smDim;
				const AppearanceStage::Decision dDim = AppearanceStage::Decide(inDim, smDim);
				ApplyParameters(apHook.hook, dDim.parameters);
				const auto outWhite = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24,
					{ { { 1.0f, 1.0f, 1.0f } } });
				Assert::IsTrue(std::fabs(outWhite[0][0] - outWhite[0][1]) < 1e-3f &&
					std::fabs(outWhite[0][1] - outWhite[0][2]) < 1e-3f &&
					std::fabs(outWhite[0][0] - 1.0f) < 2e-3f,
					L"T1-P1-1 peak white (1,1,1) must remain neutral (< 1e-3f) without equi-energy cast");
			}

			// 2. HDR PQ BT.2020 golden-flame ramp across 7350..7500 nits (ref = 100, scr = 48, dark):
			{
				AppearanceStage::Inputs inPq;
				inPq.on = true;
				inPq.strength = 1.0;
				inPq.signalPq = true;
				inPq.sourceSdr = false;
				inPq.sdrTargetNits = 100.0;
				inPq.screenWhiteNits = 48.0;
				inPq.room.room = RoomLight::Room::Cinema;
				Assert::IsTrue(AppearanceStage::RgbToXyz(kBt2020Red, kBt2020Green, kBt2020Blue, DvMath::kD65, inPq.rgbToXyz));
				RoomLight::Smoother smPq;
				const AppearanceStage::Decision dPq = AppearanceStage::Decide(inPq, smPq);
				Assert::IsTrue(dPq.active);
				ApplyParameters(apHook.hook, dPq.parameters);

				static const double kFlameNits[] = { 7350.0, 7380.0, 7410.0, 7440.0, 7460.0, 7470.0, 7485.0, 7500.0 };
				std::vector<std::array<float, 3>> pqRamp;
				for (const double n : kFlameNits)
					pqRamp.push_back(PqPixelFromNits(n, 0.75 * n, 0.10 * n));
				const auto outPq = RenderFloatPixels(fixture, apHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ, pqRamp);
				AssertAllFinite(outPq, L"T1-P1-1 PQ golden-flame highlight ramp");
				for (size_t i = 0; i < pqRamp.size(); ++i)
				{
					const auto ref = CpuReferenceAppearancePixel(inPq, dPq, { { pqRamp[i][0], pqRamp[i][1], pqRamp[i][2] } });
					for (int c = 0; c < 3; ++c)
						Assert::AreEqual(ref[c], static_cast<double>(outPq[i][c]), 2e-3);
					if (i > 0)
					{
						for (int c = 0; c < 3; ++c)
						{
							const double stepCodes = std::fabs(static_cast<double>(outPq[i][c]) - outPq[i - 1][c]) * 1023.0;
							Assert::IsTrue(stepCodes <= 15.0,
								(L"T1-P1-1 PQ golden-flame cliff at step " + std::to_wstring(i) +
									L" ch " + std::to_wstring(c) + L": " + std::to_wstring(stepCodes) + L" codes").c_str());
						}
					}
				}
			}

			// 3. Live vp_cam16_appearance.glsl (apx_use_lut = 0) in RGBA32F compute vs baked kBakeHeaderGlsl on
			// projective-pole (signed_den <= 0) and ba > 400.1 extreme knots (20-nit dark screen, apx_hunt_scale = 4.0):
			{
				struct ScopedPlDispatch
				{
					pl_dispatch dp = nullptr;
					~ScopedPlDispatch() { if (dp) pl_dispatch_destroy(&dp); }
				} dispatchGuard{ pl_dispatch_create(fixture.Log(), gpu) };
				pl_dispatch dispatch = dispatchGuard.dp;
				Assert::IsNotNull(dispatch);
				struct ScopedPlTex
				{
					pl_gpu g = nullptr;
					pl_tex t = nullptr;
					~ScopedPlTex() { if (g && t) pl_tex_destroy(g, &t); }
				};
				const std::string fullShaderSrc = LoadBundledShader("vp_cam16_appearance.glsl");
				const size_t glslStart = fullShaderSrc.find("#define AP_PQ_M1");
				Assert::IsTrue(glslStart != std::string::npos);
				const std::string coreGlslHeader =
					"#define HOOKED_texOff(off) texelFetch(ap_in_px, ivec2(gl_GlobalInvocationID.x, 0), 0)\n" +
					fullShaderSrc.substr(glslStart);
				const char* const coreGlslBody = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < ap_px_count) {
    if (g.y == 0) {
        imageStore(ap_out_px, g, hook());
    } else if (g.y == 1) {
        ivec3 knotIdx = clamp(ivec3(round(HOOKED_texOff(0).rgb * 32.0)), ivec3(0), ivec3(32));
        imageStore(ap_out_px, g, texelFetch(AP_LUT3D, knotIdx, 0));
    }
}
)GLSL";
				const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));
				Assert::IsNotNull(fmt32);

				AppearanceStage::Inputs inPole;
				inPole.on = true;
				inPole.strength = 1.0;
				inPole.signalPq = true;
				inPole.sourceSdr = false;
				inPole.sdrTargetNits = 100.0;
				inPole.screenWhiteNits = 20.0;
				inPole.room.room = RoomLight::Room::Cinema;
				Assert::IsTrue(AppearanceStage::RgbToXyz(kBt2020Red, kBt2020Green, kBt2020Blue, DvMath::kD65, inPole.rgbToXyz));
				RoomLight::Smoother smPole;
				AppearanceStage::Decision dPole = AppearanceStage::Decide(inPole, smPole);
				for (auto& kv : dPole.parameters)
					if (std::string(kv.first) == "apx_hunt_scale")
						kv.second = 4.0;

				Cam16LutCache::Cache poleCache;
				struct ScopedCacheRelease
				{
					Cam16LutCache::Cache* c = nullptr;
					~ScopedCacheRelease() { if (c) c->Release(); }
				} poleCacheGuard{ &poleCache };
				pl_tex lutTex = poleCache.Ensure(gpu, dPole.parameters, false, 10);
				Assert::IsNotNull(lutTex);

				static const int kKnots[][3] = {
					{ 0, 0, 32 },    // projective-pole crossing (signed_den < 0)
					{ 16, 0, 32 },   // projective-pole crossing (signed_den < 0)
					{ 24, 0, 32 },   // projective-pole crossing (signed_den < 0)
					{ 30, 0, 32 },   // ba = 3719.7 > 400.1 decompression asymptote
					{ 31, 0, 32 }    // ba = 484.2 > 400.1 decompression asymptote
				};
				const int count = static_cast<int>(sizeof(kKnots) / sizeof(kKnots[0]));
				std::vector<float> inRgba(static_cast<size_t>(count) * 4u, 1.0f);
				for (int i = 0; i < count; ++i)
				{
					inRgba[static_cast<size_t>(i) * 4u + 0] = static_cast<float>(kKnots[i][0]) / 32.0f;
					inRgba[static_cast<size_t>(i) * 4u + 1] = static_cast<float>(kKnots[i][1]) / 32.0f;
					inRgba[static_cast<size_t>(i) * 4u + 2] = static_cast<float>(kKnots[i][2]) / 32.0f;
				}
				pl_tex_params ip{}; ip.w = count; ip.h = 1; ip.format = fmt32; ip.sampleable = true; ip.initial_data = inRgba.data();
				pl_tex_params op{}; op.w = count; op.h = 2; op.format = fmt32; op.storable = true; op.host_readable = true;
				ScopedPlTex inTexGuard{ gpu, pl_tex_create(gpu, &ip) };
				ScopedPlTex outTexGuard{ gpu, pl_tex_create(gpu, &op) };
				pl_tex inTex = inTexGuard.t;
				pl_tex outTex = outTexGuard.t;
				Assert::IsNotNull(inTex);
				Assert::IsNotNull(outTex);
				float useLutZero = 0.0f;
				std::vector<float> fvals(dPole.parameters.size());
				std::vector<pl_shader_var> vars;
				vars.reserve(dPole.parameters.size() + 2);
				for (size_t i = 0; i < dPole.parameters.size(); ++i)
				{
					fvals[i] = static_cast<float>(dPole.parameters[i].second);
					vars.push_back({ pl_var_float(dPole.parameters[i].first), &fvals[i], true });
				}
				vars.push_back({ pl_var_float("apx_use_lut"), &useLutZero, true });
				vars.push_back({ pl_var_int("ap_px_count"), &count, true });
				pl_shader_desc descs[3]{};
				descs[0].desc.name = "AP_LUT3D"; descs[0].desc.type = PL_DESC_SAMPLED_TEX; descs[0].binding.object = lutTex;
				descs[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP; descs[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
				descs[1].desc.name = "ap_in_px"; descs[1].desc.type = PL_DESC_SAMPLED_TEX; descs[1].binding.object = inTex;
				descs[1].binding.address_mode = PL_TEX_ADDRESS_CLAMP; descs[1].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
				descs[2].desc.name = "ap_out_px"; descs[2].desc.type = PL_DESC_STORAGE_IMG;
				descs[2].desc.access = PL_DESC_ACCESS_WRITEONLY; descs[2].binding.object = outTex;
				pl_custom_shader cs{};
				cs.description = "T1-P0-1/2 live vs baked pole & asymptote parity";
				cs.header = coreGlslHeader.c_str(); cs.body = coreGlslBody;
				cs.descriptors = descs; cs.num_descriptors = 3;
				cs.variables = vars.data(); cs.num_variables = static_cast<int>(vars.size());
				cs.compute = true; cs.compute_group_size[0] = 32; cs.compute_group_size[1] = 2;
				pl_shader sh = pl_dispatch_begin(dispatch);
				Assert::IsTrue(pl_shader_custom(sh, &cs));
				pl_dispatch_compute_params cp{}; cp.shader = &sh; cp.dispatch_size[0] = 1; cp.dispatch_size[1] = 1; cp.dispatch_size[2] = 1;
				Assert::IsTrue(pl_dispatch_compute(dispatch, &cp));
				std::vector<float> outRgba(static_cast<size_t>(count) * 2u * 4u, 0.0f);
				pl_tex_transfer_params dl{}; dl.tex = outTex; dl.ptr = outRgba.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));

				for (int i = 0; i < count; ++i)
				{
					const auto cpuRef = CpuReferenceAppearancePixel(inPole, dPole,
						{ { inRgba[i * 4 + 0], inRgba[i * 4 + 1], inRgba[i * 4 + 2] } }, -1.0, false, 4.0);
					for (int c = 0; c < 3; ++c)
					{
						const float liveVal = outRgba[static_cast<size_t>(i) * 4u + static_cast<size_t>(c)];
						const float bakedVal = outRgba[static_cast<size_t>(count + i) * 4u + static_cast<size_t>(c)];
						Assert::IsTrue(std::isfinite(liveVal) && std::isfinite(bakedVal),
							L"live vp_cam16_appearance.glsl and baked kBakeHeaderGlsl must both stay finite on pole/asymptote knots");
						Assert::AreEqual(static_cast<double>(bakedVal), static_cast<double>(liveVal), 1e-4,
							L"live vp_cam16_appearance.glsl (apx_use_lut=0) must match baked kBakeHeaderGlsl on pole/asymptote knots");
						Assert::AreEqual(cpuRef[c], static_cast<double>(liveVal), 2e-3);
					}
				}

				// 4. Upstream non-finite RGB firewall (qNaN, +Inf, -Inf) on both live (apx_use_lut=0) and LUT (apx_use_lut=1) paths:
				const float qnanF = std::numeric_limits<float>::quiet_NaN();
				const float pinfF = std::numeric_limits<float>::infinity();
				const float ninfF = -std::numeric_limits<float>::infinity();
				const float nonFiniteIn[12] = {
					qnanF, 0.50f, 0.50f, 0.73f,
					pinfF, 0.25f, ninfF, 0.42f,
					ninfF, ninfF, ninfF, 0.91f
				};
				const int nfCount = 3;
				pl_tex_params nfIp{}; nfIp.w = nfCount; nfIp.h = 1; nfIp.format = fmt32; nfIp.sampleable = true; nfIp.initial_data = nonFiniteIn;
				pl_tex_params nfOp{}; nfOp.w = nfCount; nfOp.h = 2; nfOp.format = fmt32; nfOp.storable = true; nfOp.host_readable = true;
				ScopedPlTex nfInTexGuard{ gpu, pl_tex_create(gpu, &nfIp) };
				ScopedPlTex nfOutTexGuard{ gpu, pl_tex_create(gpu, &nfOp) };
				pl_tex nfInTex = nfInTexGuard.t;
				pl_tex nfOutTex = nfOutTexGuard.t;
				Assert::IsTrue(nfInTex != nullptr && nfOutTex != nullptr);
				for (const float useLutFlag : { 0.0f, 1.0f })
				{
					float useLutCur = useLutFlag;
					std::vector<pl_shader_var> nfVars;
					nfVars.reserve(dPole.parameters.size() + 2);
					for (size_t i = 0; i < dPole.parameters.size(); ++i)
						nfVars.push_back({ pl_var_float(dPole.parameters[i].first), &fvals[i], true });
					nfVars.push_back({ pl_var_float("apx_use_lut"), &useLutCur, true });
					nfVars.push_back({ pl_var_int("ap_px_count"), const_cast<int*>(&nfCount), true });
					pl_shader_desc nfDescs[3] = { descs[0], descs[1], descs[2] };
					nfDescs[1].binding.object = nfInTex;
					nfDescs[2].binding.object = nfOutTex;
					pl_custom_shader nfCs = cs;
					nfCs.description = "upstream non-finite RGB firewall check";
					nfCs.descriptors = nfDescs;
					nfCs.variables = nfVars.data();
					nfCs.num_variables = static_cast<int>(nfVars.size());
					pl_shader nfSh = pl_dispatch_begin(dispatch);
					Assert::IsTrue(pl_shader_custom(nfSh, &nfCs));
					pl_dispatch_compute_params nfCp{}; nfCp.shader = &nfSh; nfCp.dispatch_size[0] = 1; nfCp.dispatch_size[1] = 1; nfCp.dispatch_size[2] = 1;
					Assert::IsTrue(pl_dispatch_compute(dispatch, &nfCp));
					float nfOut[24] = {};
					pl_tex_transfer_params nfDl{}; nfDl.tex = nfOutTex; nfDl.ptr = nfOut;
					Assert::IsTrue(pl_tex_download(gpu, &nfDl));
					for (int i = 0; i < nfCount; ++i)
					{
						const auto expected = CpuReferenceAppearancePixel(inPole, dPole,
							{ { nonFiniteIn[i * 4 + 0], nonFiniteIn[i * 4 + 1], nonFiniteIn[i * 4 + 2] } }, -1.0, false, 4.0);
						for (int c = 0; c < 3; ++c)
						{
							const float got = nfOut[i * 4 + c];
							Assert::IsTrue(std::isfinite(got), L"ap_sanitize_finite3 must block non-finite RGB channels");
							Assert::AreEqual(expected[c], static_cast<double>(got), 2e-3);
						}
						Assert::AreEqual(nonFiniteIn[i * 4 + 3], nfOut[i * 4 + 3], 1e-6f, L"alpha channel must remain untouched");
					}
				}
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// Deep Sweep A-#4 (WARP GPU): vp_cam16_appearance.glsl with apx_use_lut = 1.0 and an unbound
		// 1x1x1 AP_LUT3D placeholder must fall back to the exact analytic path (apx_use_lut = 0.0)
		// instead of reading out-of-bounds texels.
		BEGIN_TEST_METHOD_ATTRIBUTE(A4_Unbound1x1x1LutFallsBackToAnalyticPath)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(A4_Unbound1x1x1LutFallsBackToAnalyticPath)
		{
			std::string cleanLog;
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"A4_Unbound1x1x1LutFallsBackToAnalyticPath",
				fixture.Create(), "WARP D3D11 libplacebo device unavailable"))
				return;
			struct ScopedLogCapture
			{
				TargetLutGpuFixture* fx = nullptr;
				~ScopedLogCapture() { if (fx) fx->CaptureLog(nullptr); }
			} logGuard{ &fixture };
			fixture.CaptureLog(&cleanLog);

			pl_gpu gpu = fixture.Gpu();
			Assert::IsTrue(gpu->limits.max_tex_3d_dim >= 1, L"GPU must support 3D textures for AP_LUT3D");

			struct ScopedPlDispatch
			{
				pl_dispatch dp = nullptr;
				~ScopedPlDispatch() { if (dp) pl_dispatch_destroy(&dp); }
			} dispatchGuard{ pl_dispatch_create(fixture.Log(), gpu) };
			pl_dispatch dispatch = dispatchGuard.dp;
			Assert::IsNotNull(dispatch);

			struct ScopedPlTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				~ScopedPlTex() { if (g && t) pl_tex_destroy(g, &t); }
			};

			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32);

			const std::string fullShaderSrc = LoadBundledShader("vp_cam16_appearance.glsl");
			const size_t glslStart = fullShaderSrc.find("#define AP_PQ_M1");
			Assert::IsTrue(glslStart != std::string::npos);
			const std::string coreGlslHeader =
				"#define HOOKED_texOff(off) texelFetch(ap_in_px, ivec2(gl_GlobalInvocationID.x, 0), 0)\n" +
				fullShaderSrc.substr(glslStart);
			const char* const coreGlslBody = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < ap_px_count && g.y == 0)
    imageStore(ap_out_px, g, hook());
)GLSL";

			AppearanceStage::Inputs in;
			in.on = true;
			in.strength = 1.0;
			in.signalPq = true;
			in.sourceSdr = false;
			in.sdrTargetNits = 100.0;
			in.screenWhiteNits = 48.0;
			in.room.room = RoomLight::Room::Cinema;
			Assert::IsTrue(AppearanceStage::RgbToXyz(kBt2020Red, kBt2020Green, kBt2020Blue, DvMath::kD65, in.rgbToXyz));
			RoomLight::Smoother sm;
			const AppearanceStage::Decision dec = AppearanceStage::Decide(in, sm);
			Assert::IsTrue(dec.active);

			const float zeroTexel[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			pl_tex_params stubParams{};
			stubParams.w = 1;
			stubParams.h = 1;
			stubParams.d = 1;
			stubParams.format = fmt32;
			stubParams.sampleable = true;
			stubParams.initial_data = zeroTexel;
			ScopedPlTex stubLutGuard{ gpu, pl_tex_create(gpu, &stubParams) };
			Assert::IsNotNull(stubLutGuard.t, L"1x1x1 placeholder AP_LUT3D creation must succeed");

			static constexpr int kCount = 3;
			const float inRgba[kCount * 4] = {
				0.50f, 0.35f, 0.20f, 1.00f,
				0.70f, 0.70f, 0.70f, 0.65f,
				0.25f, 0.55f, 0.85f, 0.40f
			};
			pl_tex_params ip{};
			ip.w = kCount; ip.h = 1; ip.format = fmt32; ip.sampleable = true; ip.initial_data = inRgba;
			pl_tex_params op{};
			op.w = kCount; op.h = 1; op.format = fmt32; op.storable = true; op.host_readable = true;
			ScopedPlTex inTexGuard{ gpu, pl_tex_create(gpu, &ip) };
			ScopedPlTex outTexGuard{ gpu, pl_tex_create(gpu, &op) };
			Assert::IsTrue(inTexGuard.t != nullptr && outTexGuard.t != nullptr);

			std::vector<float> fvals(dec.parameters.size());
			for (size_t i = 0; i < dec.parameters.size(); ++i)
				fvals[i] = static_cast<float>(dec.parameters[i].second);

			auto runPass = [&](float useLutFlag) -> std::array<float, kCount * 4>
			{
				int count = kCount;
				float useLut = useLutFlag;
				std::vector<pl_shader_var> vars;
				vars.reserve(dec.parameters.size() + 2);
				for (size_t i = 0; i < dec.parameters.size(); ++i)
					vars.push_back({ pl_var_float(dec.parameters[i].first), &fvals[i], true });
				vars.push_back({ pl_var_float("apx_use_lut"), &useLut, true });
				vars.push_back({ pl_var_int("ap_px_count"), &count, true });

				pl_shader_desc descs[3]{};
				descs[0].desc.name = "AP_LUT3D";
				descs[0].desc.type = PL_DESC_SAMPLED_TEX;
				descs[0].binding.object = stubLutGuard.t;
				descs[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
				descs[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
				descs[1].desc.name = "ap_in_px";
				descs[1].desc.type = PL_DESC_SAMPLED_TEX;
				descs[1].binding.object = inTexGuard.t;
				descs[1].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
				descs[1].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
				descs[2].desc.name = "ap_out_px";
				descs[2].desc.type = PL_DESC_STORAGE_IMG;
				descs[2].desc.access = PL_DESC_ACCESS_WRITEONLY;
				descs[2].binding.object = outTexGuard.t;

				pl_custom_shader cs{};
				cs.description = "A-#4 unbound 1x1x1 AP_LUT3D fallback parity";
				cs.header = coreGlslHeader.c_str();
				cs.body = coreGlslBody;
				cs.descriptors = descs;
				cs.num_descriptors = 3;
				cs.variables = vars.data();
				cs.num_variables = static_cast<int>(vars.size());
				cs.compute = true;
				cs.compute_group_size[0] = 32;
				cs.compute_group_size[1] = 1;

				pl_shader sh = pl_dispatch_begin(dispatch);
				Assert::IsTrue(pl_shader_custom(sh, &cs));
				pl_dispatch_compute_params cp{};
				cp.shader = &sh;
				cp.dispatch_size[0] = 1; cp.dispatch_size[1] = 1; cp.dispatch_size[2] = 1;
				Assert::IsTrue(pl_dispatch_compute(dispatch, &cp));

				std::array<float, kCount * 4> out{};
				pl_tex_transfer_params dl{};
				dl.tex = outTexGuard.t;
				dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				return out;
			};

			const auto analyticOut = runPass(0.0f);
			const auto unboundLutOut = runPass(1.0f);
			for (int i = 0; i < kCount; ++i)
			{
				// Negative control: prove analytic output is clearly non-zero so a 0-filled 1x1x1 read fails loudly.
				const float maxAnalytic = (std::max)(analyticOut[i * 4 + 0],
					(std::max)(analyticOut[i * 4 + 1], analyticOut[i * 4 + 2]));
				Assert::IsTrue(std::isfinite(maxAnalytic) && maxAnalytic > 0.05f,
					L"premise: analytic output for non-zero input must be finite and > 0.05");
				for (int c = 0; c < 3; ++c)
				{
					const float ref = analyticOut[i * 4 + c];
					const float got = unboundLutOut[i * 4 + c];
					Assert::IsTrue(std::isfinite(got), L"unbound 1x1x1 AP_LUT3D output must stay finite");
					Assert::AreEqual(ref, got, 1e-5f,
						L"A-#4: apx_use_lut=1.0 with 1x1x1 AP_LUT3D must match analytic apx_use_lut=0.0");
				}
				Assert::AreEqual(inRgba[i * 4 + 3], unboundLutOut[i * 4 + 3], 1e-6f,
					L"alpha channel must remain untouched");
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}
	};
}
