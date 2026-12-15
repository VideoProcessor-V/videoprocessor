// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Paired CPU + GPU regression tests for Deep-Dive Pack 05 Scaling & Shader fixes:
//   - 05/05 (scaling.geometry): SourceGeometrySet NaN/negative reference guards.
//   - 05/06 (scaling.output): NlsMaskMapping comma-locale + trailing-garbage rejection,
//     AdaptiveDownscale shipping-default residualGrainGuard=true without P10g (T3-AUD-03),
//     and AdaptiveDownscale 2-GPU recreate without Release preserving fresh bound P10g (T3-AUD-08).
//   - 05/09 (shaders): SSimSuperRes 1-axis & mixed-axis (SCAL-SH-01), SSimDownscaler mixed-axis NaN
//     and linear-light HDR FP16 noise stability (SCAL-SH-02/04), vp_NLS & vp_NLSPlus active-range clamping (SCAL-SH-03/05/06).
//   - 05/10 (scaling.shared): HybridBlend GLSL NaN/Inf guards reconciled with Wave-2 + ScalerGeometry/ScalerPass crop rejection.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <VP-V/modules/scaling/geometry/SourceGeometrySet.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/modules/scaling/output/NlsMaskMapping.h>
#include <VP-V/modules/scaling/shared/HybridBlend.h>
#include <VP-V/modules/scaling/shared/ScalerGeometry.h>
#include <VP-V/modules/scaling/shared/ScalerPass.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdProduct.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleStage.h>

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <limits>
#include <locale>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		struct Pack05ScopedLogCapture
		{
			TargetLutGpuFixture& fx;
			Pack05ScopedLogCapture(TargetLutGpuFixture& f, std::string* dst) : fx(f) { fx.CaptureLog(dst); }
			~Pack05ScopedLogCapture() { fx.CaptureLog(nullptr); }
		};

		std::vector<const pl_hook*> LoadShaderRule(CustomHookChain::Chain& chain, const char* name, const char* filename, int w = 128, int h = 64)
		{
			ConfiguredShaderRule r;
			r.name = name;
			r.filename = filename;
			chain.Configure({ r });
			CustomHookChain::TemplateValues tv;
			tv.outputWidth = w;
			tv.outputHeight = h;
			chain.Ensure(tv);
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			return hooks;
		}

		struct Pack05ScalingTexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			~Pack05ScalingTexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		};

		struct Pack05ScopedCommaLocale
		{
			int prevThreadMode = -1;
			std::string prevCLocale;
			std::locale prevCppLocale;
			bool active = false;

			Pack05ScopedCommaLocale()
			{
				prevThreadMode = _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
				if (const char* cur = std::setlocale(LC_NUMERIC, nullptr))
					prevCLocale = cur;
				prevCppLocale = std::locale();
				const char* tags[] = { "de-DE", "fr-FR", "de_DE.UTF-8", "fr_FR.UTF-8", "German_Germany.1252", "French_France.1252" };
				for (const char* tag : tags)
				{
					if (!std::setlocale(LC_NUMERIC, tag))
						continue;
					const std::lconv* lc = std::localeconv();
					if (!lc || !lc->decimal_point || lc->decimal_point[0] != ',')
						continue;
					try { std::locale::global(std::locale(tag)); }
					catch (...) { continue; }
					active = true;
					break;
				}
			}

			~Pack05ScopedCommaLocale()
			{
				try { std::locale::global(prevCppLocale); } catch (...) {}
				if (!prevCLocale.empty())
					std::setlocale(LC_NUMERIC, prevCLocale.c_str());
				if (prevThreadMode != -1)
					_configthreadlocale(prevThreadMode);
			}
		};
	}

	TEST_CLASS(Pack05ScalingRegressionTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(SourceGeometrySetAndNlsMaskMappingLocaleAndBoundsGuards)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SourceGeometrySetAndNlsMaskMappingLocaleAndBoundsGuards)
		{
			// 05/05 (T3-06): SourceGeometrySet handles NaN, +/-Inf, and negative ratios/dimensions cleanly.
			{
				using namespace Scaling::GeometrySet;
				const double qn = std::numeric_limits<double>::quiet_NaN();
				const double inf = std::numeric_limits<double>::infinity();
				const DetectMask all = DefaultDetectMask();
				Assert::IsNull(RecogniseParked(qn, 0.5, 3840, 2160, all));
				Assert::IsNull(RecogniseParked(inf, 0.5, 3840, 2160, all));
				Assert::IsNull(RecogniseParked(-inf, 0.5, 3840, 2160, all));
				Assert::IsNull(RecogniseParked(0.5, -0.5, -3840, 2160, all));
			}

			// 05/06 (T3-01): NlsMaskMapping::Number / FromParameters must ignore active comma decimal locale
			// and reject trailing garbage ("0.45px") or non-finite values.
			{
				Pack05ScopedCommaLocale comma;
				if (comma.active)
				{
					// Negative control: confirm C snprintf & C++ ostringstream actually emit comma in this locale.
					char buf[32] = {};
					std::snprintf(buf, sizeof(buf), "%.2f", 1.25);
					Assert::IsTrue(std::string(buf).find(',') != std::string::npos, L"negative control: C locale uses comma");
					std::ostringstream oss;
					oss << 1.25;
					Assert::IsTrue(oss.str().find(',') != std::string::npos, L"negative control: C++ locale uses comma");
				}
				std::map<std::string, std::string> p = {
					{ "strength", "0.45" },
					{ "curve", "2.5" },
					{ "geometry", "1" },
					{ "center_protection", "0.35" },
					{ "bad_garbage", "0.45px" },
					{ "bad_nan", "NaN" }
				};
				double v = 0.0;
				Assert::IsTrue(NlsMaskMapping::Number(p, "strength", v));
				Assert::AreEqual(0.45, v, 1e-6, L"NlsMaskMapping::Number must parse dot decimals under comma locale");
				Assert::IsFalse(NlsMaskMapping::Number(p, "bad_garbage", v), L"Trailing garbage must be rejected");
				Assert::IsFalse(NlsMaskMapping::Number(p, "bad_nan", v), L"NaN text must be rejected");
				const NlsMaskMapping::Mapping m = NlsMaskMapping::FromParameters(p, 1.33, false, false);
				Assert::IsTrue(m.valid);
				Assert::AreEqual(2.5, m.curve, 1e-6);
				Assert::AreEqual(0.35, m.xProtect, 1e-6);
			}

			// 05/10: ScalerGeometry::IntegerWindow stays finite & >= 1 on NaN/Inf/huge bounds.
			{
				const float qn = std::numeric_limits<float>::quiet_NaN();
				const float inf = std::numeric_limits<float>::infinity();
				const auto wNan = ScalerGeometry::IntegerWindow(qn, 100.0f);
				Assert::IsTrue(wNan.size >= 1);
				const auto wInf = ScalerGeometry::IntegerWindow(-inf, inf);
				Assert::IsTrue(wInf.size >= 1);
				const auto wHuge = ScalerGeometry::IntegerWindow(0.0f, 1e20f);
				Assert::IsTrue(wHuge.size >= 1);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(HybridBlendGlslNanGuardsAndScalerPassInvalidCropRejectionGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HybridBlendGlslNanGuardsAndScalerPassInvalidCropRejectionGpu)
		{
			// 05/10 reconciled with Wave-2: verify hb_weight, hb_edge_ramp, hb_grain_block, and hb_physics_motion_factor
			// stay 100% finite on GPU under NaN/+Inf/-Inf/1e30 inputs, and ScalerPass::Module visibly refuses inverted crops.
			std::string cleanLog;
			TargetLutGpuFixture fx;
			Assert::IsTrue(fx.Create());
			Pack05ScopedLogCapture lg(fx, &cleanLog);
			pl_gpu gpu = fx.Gpu();
			pl_dispatch dp = pl_dispatch_create(fx.Log(), gpu);
			struct DpGuard { pl_dispatch d; ~DpGuard() { if (d) pl_dispatch_destroy(&d); } } dg{ dp };

			// 1. Dispatch GLSL compute pass evaluating all reconciled HybridBlend helpers on NaN/+Inf/1e30 inputs.
			const std::string header =
				std::string(HybridBlend::WeightGlsl()) +
				HybridBlend::EdgeRampGlsl() +
				HybridBlend::GrainBlockGlsl() +
				HybridBlend::PhysicsMotionAndGatesGlsl();
			const char* body = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= 4 || p.y >= 1) return;
float qn = uintBitsToFloat(0x7fc00000u);
float inf = uintBitsToFloat(0x7f800000u);
float out0 = hb_weight(qn, inf, qn, 1.0);
float out1 = hb_edge_ramp(0.5, -2e38, 2e38);
float out2 = hb_grain_block(4.0, 0.5, 2.0, qn, inf);
float out3 = hb_physics_motion_factor(true, 0.0, 1e25, 1.0, 0.25, 0.5, 0.5);
imageStore(out_img, p, vec4(out0, out1, out2, out3));
)GLSL";
			pl_tex_params tp{};
			tp.w = 4; tp.h = 1; tp.format = pl_find_named_fmt(gpu, "rgba32f");
			tp.storable = true; tp.host_readable = true; tp.blit_src = true;
			Pack05ScalingTexGuard outTex{ gpu, pl_tex_create(gpu, &tp) };
			Assert::IsNotNull(outTex.tex);
			const pl_shader_desc desc[1] = { VpvGpu::Storage("out_img", outTex.tex) };
			Assert::IsTrue(VpvGpu::Pass(dp, "Pack05 HybridBlend NaN/Inf GPU guard", header, body, desc, 1, nullptr, 0, 1, 1, 0, 4, 1));
			pl_gpu_finish(gpu);
			float got[16] = {};
			pl_tex_transfer_params xp{}; xp.tex = outTex.tex; xp.ptr = got;
			Assert::IsTrue(pl_tex_download(gpu, &xp));
			for (int i = 0; i < 4; ++i)
				Assert::IsTrue(std::isfinite(got[i]), L"HybridBlend GLSL helpers must stay finite on NaN/Inf/1e38");
			Assert::AreEqual(0.0f, got[0], 1e-6f, L"hb_weight(NaN, Inf, NaN, 1) -> 0");
			Assert::AreEqual(1.0f, got[1], 1e-6f, L"hb_edge_ramp span overflow -> 1 (alias-safe)");
			Assert::AreEqual(0.0f, got[2], 1e-6f, L"hb_grain_block(NaN floor, Inf scale) -> 0");
			Assert::AreEqual(0.25f, got[3], 1e-5f, L"hb_physics_motion_factor(disc=1e25 -> d*d Inf -> so=0) -> motionFloor");

			// 2. ScalerPass::Module visibly refuses inverted explicit source crop rectangle.
			std::vector<float> srcPx(32 * 32 * 4, 0.5f);
			pl_tex_params sp{}; sp.w = 32; sp.h = 32; sp.format = pl_find_named_fmt(gpu, "rgba32f");
			sp.sampleable = true; sp.initial_data = srcPx.data();
			Pack05ScalingTexGuard srcTex{ gpu, pl_tex_create(gpu, &sp) };
			ScalerPass::Module scaler;
			struct ScGuard { pl_gpu g; ScalerPass::Module& s; ~ScGuard() { s.Release(g); } } scg{ gpu, scaler };
			ScalerPass::Source badSrc{ srcTex.tex, 20.0f, 10.0f, 10.0f, 20.0f }; // inverted x1 < x0
			ScalerPass::Settings ss;
			pl_tex scaledOut = nullptr;
			Assert::IsFalse(scaler.Apply(gpu, dp, badSrc, 64, 64, ss, scaledOut), L"Inverted source crop must be rejected");
			Assert::IsFalse(scaler.LastError().empty(), L"ScalerPass rejection must populate LastError()");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AdaptiveDownscaleShippingDefaultResidualHoldWithoutP10gStabilizesShimmerGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AdaptiveDownscaleShippingDefaultResidualHoldWithoutP10gStabilizesShimmerGpu)
		{
			// T3-AUD-03: Under shipping defaults (residualGrainGuard = true, grainFloor = 0.40f) with NO P10g
			// (SetGrainLevel unbound) and NO grainMap (useMap = false), temporal residual hold MUST actually
			// stabilize frame-to-frame shimmer (rather than evaluating grainy = 1.0 -> 0% hold!).
			std::string cleanLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			Pack05ScopedLogCapture lg(fixture, &cleanLog);
			pl_gpu gpu = fixture.Gpu();

			const int width = 128, height = 64, ow = width * 3 / 2, oh = height * 3 / 2;
			static const char doubler[] =
				"//!HOOK LUMA\n"
				"//!BIND HOOKED\n"
				"//!WIDTH HOOKED.w 2 *\n"
				"//!HEIGHT HOOKED.h 2 *\n"
				"//!WHEN OUTPUT.h HOOKED.h / 1.300 >\n"
				"//!DESC test nearest luma doubler\n"
				"vec4 hook() { return HOOKED_tex((floor(HOOKED_pos * HOOKED_size) + 0.5) / HOOKED_size); }\n";
			const pl_hook* cnn = pl_mpv_user_shader_parse(gpu, doubler, sizeof(doubler) - 1);
			Assert::IsNotNull(cnn);
			struct HookGuard { const pl_hook* h; ~HookGuard() { if (h) pl_mpv_user_shader_destroy(&h); } } hg{ cnn };

			pl_fmt rgba16 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rgba16);

			std::vector<float> fvec(size_t((width + 15) / 16) * ((height + 15) / 16) * 4, 0.0f);
			for (size_t i = 0; i < fvec.size(); i += 4) fvec[i + 2] = 1.0f;
			pl_tex_params fp{};
			fp.w = (width + 15) / 16; fp.h = (height + 15) / 16;
			fp.format = pl_find_named_fmt(gpu, "rgba32f"); fp.sampleable = true; fp.initial_data = fvec.data();
			Pack05ScalingTexGuard fieldTex{ gpu, pl_tex_create(gpu, &fp) };
			const float trustVal[4] = { 1.0f, 1.0f, 0.0f, 1.0f };
			pl_tex_params tp1{}; tp1.w = 1; tp1.h = 1; tp1.format = fp.format; tp1.sampleable = true; tp1.initial_data = trustVal;
			Pack05ScalingTexGuard trustTex{ gpu, pl_tex_create(gpu, &tp1) };
			Assert::IsTrue(fieldTex.tex && trustTex.tex);

			auto frameOf = [&](int f) {
				return MakeDejudderFrame(width, height,
					[f](int x, int y) {
						return static_cast<uint16_t>((DejudderTexture(x, y) * 7 + DejudderTexture(x, y, 2000u + static_cast<unsigned>(f))) / 8);
					},
					[](int, int, int) { return static_cast<uint16_t>(32768); });
			};
			auto render = [&](const DejudderFrame& frame, std::vector<const pl_hook*> hooks) {
				DejudderGpuPlanes planes;
				UploadDejudderFrame(gpu, frame, planes);
				pl_tex_params tp{}; tp.w = ow; tp.h = oh; tp.format = rgba16; tp.renderable = true; tp.host_readable = true;
				Pack05ScalingTexGuard target{ gpu, pl_tex_create(gpu, &tp) };
				pl_frame image{};
				image.num_planes = 2;
				image.planes[0].texture = planes.planes.luma; image.planes[0].components = 1; image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				image.planes[1].texture = planes.planes.chroma; image.planes[1].components = 2;
				image.planes[1].component_mapping[0] = PL_CHANNEL_CB; image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				image.repr.sys = PL_COLOR_SYSTEM_BT_709; image.repr.levels = PL_COLOR_LEVELS_FULL;
				image.color.primaries = PL_COLOR_PRIM_BT_709; image.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);
				pl_frame t = TargetLutGpuFixture::MakeRgbFrame(target.tex);
				t.repr.levels = PL_COLOR_LEVELS_FULL; t.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_render_params params = pl_render_fast_params;
				params.dither_params = nullptr; params.error_diffusion = nullptr; params.sigmoid_params = nullptr;
				params.disable_linear_scaling = true; params.upscaler = &pl_filter_ewa_lanczossharp; params.antiringing_strength = 0.5f;
				params.hooks = hooks.empty() ? nullptr : hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &t, &params));
				pl_gpu_finish(gpu);
				std::vector<uint16_t> px(size_t(ow) * oh * 4);
				pl_tex_transfer_params d{}; d.tex = target.tex; d.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				return px;
			};

			const int frames = 8;
			std::vector<std::vector<uint16_t>> faithfulSeq;
			for (int f = 0; f < frames; ++f)
				faithfulSeq.push_back(render(frameOf(f), {}));
			auto runCase = [&](bool stabilise) {
				AdaptiveDownscale::Module mod;
				struct ModGuard { AdaptiveDownscale::Module& m; ~ModGuard() { m.Release(); } } mg{ mod };
				// Shipping defaults: residualGrainGuard = true, grainFloor = 0.40f, NO SetGrainLevel, grainMap = false!
				AdaptiveDownscale::Settings st{};
				Assert::IsTrue(st.residualGrainGuard, L"Confirm shipping default residualGrainGuard == true");
				Assert::AreEqual(0.40f, st.grainFloor, 1e-6f, L"Confirm shipping default grainFloor == 0.40f");
				st.grainMap = false;
				st.grainLo = 1000.0f; st.grainHi = 2000.0f;
				st.grainSmoothMs = 0.0f;
				st.cnnResidualStabilise = stabilise;
				std::vector<std::vector<uint16_t>> outs;
				for (int f = 0; f < frames; ++f)
				{
					mod.SetFrame(st, static_cast<uint64_t>(700 + f), 1.0f / 24.0f);
					AdaptiveDownscale::Upscale up;
					up.on = true; up.wBase = 1.0f; up.nativeHeight = static_cast<float>(height);
					mod.SetUpscale(up);
					mod.ClearGrainLevel(); // P10g intentionally UNBOUND
					AdaptiveDownscale::Motion m;
					m.field = fieldTex.tex; m.frameTrust = trustTex.tex; m.minTrustedShare = 0.25f;
					m.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
					mod.SetMotion(m);
					outs.push_back(render(frameOf(f), { mod.Measure(), cnn, mod.Blend() }));
				}
				return std::make_pair(std::move(outs), mod.StabilisedFrames());
			};

			auto residualFlickerRms = [&](const std::vector<std::vector<uint16_t>>& seq) {
				double sumSq = 0.0; size_t n = 0;
				for (size_t f = 2; f < seq.size(); ++f)
					for (int y = 8; y < oh - 8; ++y)
						for (int x = 8; x < ow - 8; ++x)
						{
							const size_t i = (size_t(y) * ow + x) * 4;
							const double rCur = static_cast<double>(seq[f][i]) - static_cast<double>(faithfulSeq[f][i]);
							const double rPrev = static_cast<double>(seq[f - 1][i]) - static_cast<double>(faithfulSeq[f - 1][i]);
							const double d = rCur - rPrev;
							sumSq += d * d; ++n;
						}
				return std::sqrt(sumSq / static_cast<double>(n));
			};

			const auto offRun = runCase(false);
			const auto onRun = runCase(true);
			Assert::IsTrue(onRun.second >= static_cast<unsigned long long>(frames - 1), L"StabilisedFrames must advance");
			const double rmsOff = residualFlickerRms(offRun.first);
			const double rmsOn = residualFlickerRms(onRun.first);
			Assert::IsTrue(rmsOff > 10.0, L"Negative control: unstabilised CNN residual has real temporal shimmer");
			Assert::IsTrue(rmsOn < 0.70 * rmsOff,
				L"T3-AUD-03: shipping-default residualGrainGuard=true without bound P10g must genuinely hold shimmer (not 0% hold)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AdaptiveDownscaleGpuRecreateWithoutReleasePreservesFreshBoundP10gGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AdaptiveDownscaleGpuRecreateWithoutReleasePreservesFreshBoundP10gGpu)
		{
			// T3-AUD-08: Run Frame 1 on Device A, destroy Device A WITHOUT calling mod.Release(),
			// then bind fresh Device B P10g texture (as Stage::Register does) BEFORE Frame 1 on Device B:
			// ForgetGpuHandles(true) must clear Device A handles while preserving Device B's fresh P10g binding.
			TargetLutGpuFixture devB;
			AdaptiveDownscale::Module mod;
			bool modOnDevB = false;
			struct ModGuard { AdaptiveDownscale::Module& m; bool& onB; ~ModGuard() { if (onB) m.Release(); } } mg{ mod, modOnDevB };

			const int w = 64, h = 64, ow = 96, oh = 96;
			auto renderOnDevice = [&](TargetLutGpuFixture& fx, uint64_t seq, bool bindP10g) {
				pl_gpu gpu = fx.Gpu();
				const DejudderFrame frame = MakeDejudderFrame(w, h,
					[](int x, int y) { return DejudderTexture(x, y); },
					[](int, int, int) { return static_cast<uint16_t>(32768); });
				DejudderGpuPlanes planes;
				UploadDejudderFrame(gpu, frame, planes);

				Pack05ScalingTexGuard p10gTex{ gpu, nullptr };
				if (bindP10g)
				{
					std::vector<float> p10gData(size_t(w / 16) * (h / 16) * 4, 0.0f);
					for (size_t i = 0; i < p10gData.size(); i += 4) p10gData[i] = 2.0f;
					pl_tex_params gp{}; gp.w = w / 16; gp.h = h / 16; gp.format = pl_find_named_fmt(gpu, "rgba32f");
					gp.sampleable = true; gp.initial_data = p10gData.data();
					p10gTex.tex = pl_tex_create(gpu, &gp);
					Assert::IsNotNull(p10gTex.tex);
				}

				AdaptiveDownscale::Settings st{};
				st.grainMap = false;
				mod.SetFrame(st, seq, 1.0f / 24.0f);
				AdaptiveDownscale::Upscale up;
				up.on = true; up.wBase = 1.0f; up.nativeHeight = float(h); up.nativeWidth = float(w);
				mod.SetUpscale(up);
				if (bindP10g)
				{
					AdaptiveDownscale::GrainLevelSource gl;
					gl.level = p10gTex.tex;
					gl.sourceCrop = { 0.0f, 0.0f, float(w), float(h) };
					gl.blockPx = 16;
					mod.SetGrainLevel(gl);
				}
				else
				{
					mod.ClearGrainLevel();
				}

				pl_fmt rgba16 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				pl_tex_params tp{}; tp.w = ow; tp.h = oh; tp.format = rgba16; tp.renderable = true; tp.host_readable = true;
				Pack05ScalingTexGuard target{ gpu, pl_tex_create(gpu, &tp) };
				pl_frame image{};
				image.num_planes = 2;
				image.planes[0].texture = planes.planes.luma; image.planes[0].components = 1; image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				image.planes[1].texture = planes.planes.chroma; image.planes[1].components = 2;
				image.planes[1].component_mapping[0] = PL_CHANNEL_CB; image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				image.repr.sys = PL_COLOR_SYSTEM_BT_709; image.repr.levels = PL_COLOR_LEVELS_FULL;
				image.color.primaries = PL_COLOR_PRIM_BT_709; image.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);
				pl_frame t = TargetLutGpuFixture::MakeRgbFrame(target.tex);
				t.repr.levels = PL_COLOR_LEVELS_FULL; t.color.transfer = PL_COLOR_TRC_BT_1886;
				const pl_hook* hooks[2] = { mod.Measure(), mod.Blend() };
				pl_render_params rp = pl_render_fast_params;
				rp.disable_linear_scaling = true;
				rp.hooks = hooks; rp.num_hooks = 2;
				Assert::IsTrue(pl_render_image(fx.Renderer(), &image, &t, &rp));
				pl_gpu_finish(gpu);
			};

			// Frame 1 on Device A (destroyed without calling mod.Release()!).
			// Construct Device B while Device A is still alive to prevent Windows heap ABA address reuse
			// (gpuB == gpuA would hide the cross-device recreate and crash inside ScalerPass::Polar).
			{
				TargetLutGpuFixture devA;
				Assert::IsTrue(devA.Create());
				renderOnDevice(devA, 1u, true);
				Assert::IsTrue(mod.PublishedGrainUsed());
				Assert::IsTrue(devB.Create());
				Assert::IsTrue(devB.Gpu() != devA.Gpu(),
					L"Device B must have a distinct pl_gpu handle from live Device A");
			}
			// Frame 1 on fresh Device B with freshly bound Device B P10g texture:
			modOnDevB = true;
			renderOnDevice(devB, 2u, true);
			Assert::IsTrue(mod.PublishedGrainUsed(),
				L"T3-AUD-08: Freshly bound Device B P10g must NOT be wiped by ForgetGpuHandles() on Frame 1 after GPU recreate");
			// T-01: release mod while devB's pl_gpu is still alive (outer ModGuard::Release() becomes a no-op).
			mod.Release();
			modOnDevB = false;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Pack05ShadersSSimMixedAxisHdrAndNlsActiveRangeGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Pack05ShadersSSimMixedAxisHdrAndNlsActiveRangeGpu)
		{
			// 05/09 (SCAL-SH-01..06): Verify SSimSuperRes.glsl, SSimDownscaler.glsl, vp_NLS.glsl, and vp_NLSPlus.glsl on GPU.
			std::string cleanLog;
			TargetLutGpuFixture fx;
			Assert::IsTrue(fx.Create());
			Pack05ScopedLogCapture lg(fx, &cleanLog);
			pl_gpu gpu = fx.Gpu();

			auto renderRgba32f = [&](int sw, int sh, int dw, int dh, const std::vector<float>& srcPx,
				const std::vector<const pl_hook*>& hooks, bool linearScaling) {
				pl_tex_params sp{}; sp.w = sw; sp.h = sh; sp.format = pl_find_named_fmt(gpu, "rgba32f");
				sp.sampleable = true; sp.initial_data = srcPx.data();
				Pack05ScalingTexGuard sTex{ gpu, pl_tex_create(gpu, &sp) };
				pl_tex_params dp{}; dp.w = dw; dp.h = dh; dp.format = sp.format;
				dp.renderable = true; dp.host_readable = true; dp.blit_src = true;
				Pack05ScalingTexGuard dTex{ gpu, pl_tex_create(gpu, &dp) };
				Assert::IsTrue(sTex.tex && dTex.tex);
				pl_frame src = TargetLutGpuFixture::MakeRgbFrame(sTex.tex);
				pl_frame dst = TargetLutGpuFixture::MakeRgbFrame(dTex.tex);
				src.repr.levels = dst.repr.levels = PL_COLOR_LEVELS_FULL;
				src.color.transfer = dst.color.transfer = linearScaling ? PL_COLOR_TRC_LINEAR : PL_COLOR_TRC_BT_1886;
				pl_render_params rp = pl_render_fast_params;
				rp.disable_linear_scaling = !linearScaling;
				rp.dither_params = nullptr; rp.error_diffusion = nullptr; rp.sigmoid_params = nullptr;
				rp.hooks = hooks.empty() ? nullptr : hooks.data();
				rp.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fx.Renderer(), &src, &dst, &rp));
				pl_gpu_finish(gpu);
				std::vector<float> out(size_t(dw) * dh * 4, 0.0f);
				pl_tex_transfer_params xp{}; xp.tex = dTex.tex; xp.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &xp));
				return out;
			};

			// 1. SCAL-SH-01: SSimSuperRes 1-axis width-only upscale (128x64 -> 192x64) & mixed-axis (192x64 -> 64x96)
			{
				CustomHookChain::Chain chain(SigmaLoader(fx));
				const auto srHooks = LoadShaderRule(chain, "ssim_sr", "SSimSuperRes.glsl", 192, 64);
				Assert::AreEqual(size_t{ 1 }, srHooks.size(), L"SSimSuperRes.glsl must load cleanly");
				std::vector<float> px1(128 * 64 * 4, 0.5f);
				for (int y = 0; y < 64; ++y)
					for (int x = 0; x < 128; ++x)
						px1[(size_t(y) * 128 + x) * 4] = (x >= 64) ? 0.8f : 0.2f;
				const auto out1Axis = renderRgba32f(128, 64, 192, 64, px1, srHooks, false);
				for (float v : out1Axis) Assert::IsTrue(std::isfinite(v), L"SCAL-SH-01: SSimSuperRes 1-axis width-only upscale must stay finite");

				std::vector<float> pxMix(192 * 64 * 4, 0.4f);
				const auto outMix = renderRgba32f(192, 64, 64, 96, pxMix, srHooks, false);
				for (float v : outMix) Assert::IsTrue(std::isfinite(v), L"SCAL-SH-01: SSimSuperRes mixed-axis must produce 0 NaN");
				Assert::AreEqual(uint64_t{ 0 }, static_cast<uint64_t>(pl_renderer_get_errors(fx.Renderer()).errors), L"SCAL-SH-01: SSimSuperRes must not trip PL_RENDER_ERR_HOOKS");
			}

			// 2. SCAL-SH-02 & SCAL-SH-04: SSimDownscaler mixed-axis down+up (192x48 -> 128x144) & linear-light HDR 1000-nit flat patch
			{
				CustomHookChain::Chain chain(SigmaLoader(fx));
				const auto dsHooks = LoadShaderRule(chain, "ssim_ds", "SSimDownscaler.glsl", 128, 144);
				Assert::AreEqual(size_t{ 1 }, dsHooks.size(), L"SSimDownscaler.glsl must load cleanly");
				std::vector<float> pxMix(192 * 48 * 4, 0.5f);
				for (int y = 0; y < 48; ++y)
					for (int x = 0; x < 192; ++x)
					{
						const float v = ((x >= 96) ? 0.85f : 0.15f);
						const size_t o = (size_t(y) * 192 + x) * 4;
						pxMix[o] = pxMix[o + 1] = pxMix[o + 2] = v; pxMix[o + 3] = 1.0f;
					}
				const auto outMix = renderRgba32f(192, 48, 128, 144, pxMix, dsHooks, false);
				for (size_t i = 0; i < outMix.size(); i += 4)
				{
					Assert::IsTrue(std::isfinite(outMix[i]), L"SCAL-SH-02: SSimDownscaler mixed-axis must produce 0 NaN/Inf");
					Assert::IsTrue(outMix[i] >= -0.05f && outMix[i] <= 1.10f, L"SCAL-SH-02: SSimDownscaler mixed-axis must stay bounded (no 25000x blowup)");
				}
				// HDR linear-light 1000-nit flat patch (Y_lin = 4.93 +/- 0.002 FP16 ULP perturbation)
				std::vector<float> pxHdr(128 * 64 * 4, 1.0f);
				for (int y = 0; y < 64; ++y)
					for (int x = 0; x < 128; ++x)
					{
						const float jitter = (((x * 13 + y * 7) & 1) ? 0.002f : -0.002f);
						const size_t o = (size_t(y) * 128 + x) * 4;
						pxHdr[o] = pxHdr[o + 1] = pxHdr[o + 2] = 4.93f + jitter;
					}
				const auto outHdr = renderRgba32f(128, 64, 64, 32, pxHdr, dsHooks, true);
				double mean = 0.0, sq = 0.0; int cnt = 0;
				for (int y = 4; y < 28; ++y)
					for (int x = 4; x < 60; ++x) { mean += outHdr[(size_t(y) * 64 + x) * 4]; ++cnt; }
				mean /= cnt;
				for (int y = 4; y < 28; ++y)
					for (int x = 4; x < 60; ++x) { const double d = outHdr[(size_t(y) * 64 + x) * 4] - mean; sq += d * d; }
				const double stdDev = std::sqrt(sq / cnt);
				Assert::IsTrue(stdDev <= 0.01, L"SCAL-SH-04: SSimDownscaler must not amplify 1000-nit HDR FP16 noise (stdDev <= 0.01)");
			}

			// 3. SCAL-SH-03/05/06: vp_NLS.glsl & vp_NLSPlus.glsl letterbox active_lo/active_hi prevents bar bleed & bar glow
			auto readRepoShader = [](const char* fileName) -> std::string {
				std::string path = __FILE__;
				std::replace(path.begin(), path.end(), '/', '\\');
				const size_t pos = path.rfind("\\src\\");
				Assert::IsTrue(pos != std::string::npos);
				path.resize(pos + 1);
				path += "shaders\\";
				path += fileName;
				std::ifstream in(path, std::ios::binary);
				Assert::IsTrue(in.is_open(), L"Open repo shader file");
				return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			};
			const std::map<std::string, std::string> nlsTemplates = {
				{ "strength", "1.0" },
				{ "curve", "2.0" },
				{ "geometry", "0.0" },
				{ "center_protection", "0.5" },
				{ "axis_balance", "0.0" },
				{ "max_center_zoom", "1.1" },
				{ "horizontal_center_protection", "0.5" },
				{ "vertical_center_protection", "0.5" }
			};
			for (const char* shaderFile : { "vp_NLS.glsl", "vp_NLSPlus.glsl" })
			{
				std::string src = readRepoShader(shaderFile);
				std::string tmplReason;
				Assert::IsTrue(CustomHookChain::ApplyTemplates(src, CustomHookChain::TemplateValues{}, nlsTemplates, tmplReason),
					L"T-02: vp_NLS / vp_NLSPlus template expansion must succeed");
				Assert::IsTrue(src.find("{{") == std::string::npos,
					L"T-02: vp_NLS / vp_NLSPlus must have zero unexpanded template tokens");
				const pl_hook* h = pl_mpv_user_shader_parse(gpu, src.c_str(), src.size());
				Assert::IsNotNull(h, L"vp_NLS / vp_NLSPlus shader must parse cleanly");
				struct NlsHookGuard { const pl_hook* p; ~NlsHookGuard() { if (p) pl_mpv_user_shader_destroy(&p); } } nhg{ h };
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "stretch_ratio", 1.25));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "warp_axis", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "sampling", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "active_lo", 0.25));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "active_hi", 0.75));
				const int W = 256, H = 144;
				std::vector<float> lb(size_t(W) * H * 4, 0.0f);
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						const bool act = (y >= 36 && y < 108);
						const size_t o = (size_t(y) * W + x) * 4;
						lb[o] = lb[o + 1] = lb[o + 2] = act ? 1.0f : 0.0f; lb[o + 3] = 1.0f;
					}
				cleanLog.clear();
				const auto outNls = renderRgba32f(W, H, W, H, lb, { h }, false);
				const pl_render_errors errs = pl_renderer_get_errors(fx.Renderer());
				Assert::AreEqual(uint64_t{ 0 }, static_cast<uint64_t>(errs.errors),
					L"T-02: vp_NLS / vp_NLSPlus must compile and execute without render errors");
				Assert::AreEqual(0, errs.num_disabled_hooks,
					L"T-02: vp_NLS / vp_NLSPlus hook must not be disabled");
				Assert::IsTrue(cleanLog.empty(),
					L"T-02: vp_NLS / vp_NLSPlus render must emit zero error/warning logs");
				auto nlsMapClassic = [](double u, double ratio) {
					const double c = u * 2.0 - 1.0;
					const double r = std::fabs(c);
					const double mr = ratio * r - (ratio - 1.0) * r * r;
					return (c < 0.0 ? -mr : mr) * 0.5 + 0.5;
				};
				int topActiveRow = -1, botActiveRow = -1;
				for (int y = 0; y < H; ++y)
				{
					const double m = nlsMapClassic((static_cast<double>(y) + 0.5) / static_cast<double>(H), 1.25);
					if (m >= 0.25 && m <= 0.75)
					{
						if (topActiveRow < 0) topActiveRow = y;
						botActiveRow = y;
					}
				}
				Assert::IsTrue(topActiveRow > 36 && botActiveRow < 107 && topActiveRow < botActiveRow,
					L"SCAL-SH-03: warped active band must shift inward under stretch_ratio=1.25");
				for (int x = 16; x < W - 16; ++x)
				{
					Assert::AreEqual(0.0f, outNls[(size_t(topActiveRow - 1) * W + x) * 4], 1e-3f, L"SCAL-SH-05: top bar must stay 0.0 (no ringing glow)");
					Assert::AreEqual(0.0f, outNls[(size_t(botActiveRow + 1) * W + x) * 4], 1e-3f, L"SCAL-SH-05: bottom bar must stay 0.0 (no ringing glow)");
					Assert::IsTrue(outNls[(size_t(topActiveRow) * W + x) * 4] >= 0.98f, L"SCAL-SH-03: top active border must not bleed black bar");
					Assert::IsTrue(outNls[(size_t(botActiveRow) * W + x) * 4] >= 0.98f, L"SCAL-SH-03: bottom active border must not bleed black bar");
				}
				// T-02 positive control: verify non-zero nonlinear warp displacement on a vertical ramp inside active bounds.
				std::vector<float> ramp(size_t(W) * H * 4, 0.0f);
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						const float v = (y >= 36 && y < 108) ? (static_cast<float>(y - 36) / 71.0f) : 0.0f;
						const size_t o = (size_t(y) * W + x) * 4;
						ramp[o] = ramp[o + 1] = ramp[o + 2] = v; ramp[o + 3] = 1.0f;
					}
				const auto outRamp = renderRgba32f(W, H, W, H, ramp, { h }, false);
				float maxWarpDiff = 0.0f;
				for (int y = 40; y < 104; ++y)
					maxWarpDiff = (std::max)(maxWarpDiff, std::fabs(outRamp[(size_t(y) * W + W / 2) * 4] - ramp[(size_t(y) * W + W / 2) * 4]));
				Assert::IsTrue(maxWarpDiff > 1e-2f,
					L"T-02: vp_NLS / vp_NLSPlus must produce non-zero nonlinear warp displacement");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AdaptiveDownscaleStaleHandlesRebasedVelocityAndSuperResOneAxisGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AdaptiveDownscaleStaleHandlesRebasedVelocityAndSuperResOneAxisGpu)
		{
			using namespace AdaptiveDownscale;
			using F = TargetLutGpuFixture;
			using G = Pack05ScalingTexGuard;
			auto mkT = [](pl_gpu g, int w, int h, const float* d, bool dst = false) {
				pl_tex_params p{}; p.w = w; p.h = h; p.format = pl_find_named_fmt(g, "rgba32f");
				p.sampleable = !dst; p.renderable = p.host_readable = dst; p.initial_data = d;
				pl_tex t = pl_tex_create(g, &p); Assert::IsNotNull(t); return t;
			};
			auto draw = [&](F& f, int sw, int sh, int dw, int dh, const std::vector<float>& px,
				const std::vector<const pl_hook*>& hk, bool nearUp = false) {
				pl_gpu g = f.Gpu();
				G sT{ g, mkT(g, sw, sh, px.data()) }, dT{ g, mkT(g, dw, dh, nullptr, true) };
				pl_frame s = F::MakeRgbFrame(sT.tex), d = F::MakeRgbFrame(dT.tex);
				s.repr.levels = d.repr.levels = PL_COLOR_LEVELS_FULL;
				s.color.transfer = d.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_render_params rp = pl_render_fast_params; rp.disable_linear_scaling = true;
				if (nearUp) rp.upscaler = &pl_filter_nearest;
				rp.hooks = hk.empty() ? nullptr : hk.data(); rp.num_hooks = int(hk.size());
				Assert::IsTrue(pl_render_image(f.Renderer(), &s, &d, &rp)); pl_gpu_finish(g);
				std::vector<float> out(size_t(dw) * dh * 4, 0.0f);
				pl_tex_transfer_params xp{}; xp.tex = dT.tex; xp.ptr = out.data();
				Assert::IsTrue(pl_tex_download(g, &xp)); return out;
			};
			auto pat = [](int w, int h, auto fn) {
				std::vector<float> b(size_t(w) * h * 4, 1.0f);
				for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
					const float v = fn(x, y); const size_t o = (size_t(y) * w + x) * 4; b[o] = b[o + 1] = b[o + 2] = v;
				}
				return b;
			};
			const auto e64 = pat(64, 64, [](int x, int) { return x < 32 ? 0.2f : 0.8f; });
			{
				F dvs[3];
				for (int k = 0; k < 3; ++k) Assert::IsTrue(dvs[k].Create());
				Module mod; struct MG { Module& m; ~MG() { m.Release(); } } mg{ mod };
				std::vector<float> gd(64, 2.0f);
				for (int k = 0; k < 3; ++k) {
					F& dv = dvs[k];
					auto step = [&](uint64_t seq, int d, bool bg, bool ex) {
						G pg{ dv.Gpu(), bg ? mkT(dv.Gpu(), 4, 4, gd.data()) : nullptr };
						Settings st{}; st.grainMap = false; mod.SetFrame(st, seq, 1.0f / 24.0f);
						Upscale up; up.on = d > 64; up.nativeWidth = up.nativeHeight = 64.0f; mod.SetUpscale(up);
						if (bg) { GrainLevelSource gl; gl.level = pg.tex; gl.sourceCrop = { 0, 0, 64, 64 }; mod.SetGrainLevel(gl); }
						if (ex) draw(dv, 64, 64, d, d, e64, { mod.Measure(), mod.Blend() });
					};
					step(uint64_t(k * 2 + 1), 96, k == 0, true); Assert::AreEqual(k == 0, mod.PublishedGrainUsed());
					step(uint64_t(k * 2 + 2), k == 0 ? 64 : 96, true, k != 1); Assert::AreEqual(k == 2, mod.Active());
					Assert::AreEqual(0ull, mod.Failures());
				}
			}
			std::string log; F fx; Assert::IsTrue(fx.Create()); Pack05ScopedLogCapture lg(fx, &log);
			auto phys = [&](float cs, float vx) {
				Module m; struct MG { Module& m; ~MG() { m.Release(); } } mg{ m };
				const int b = int(cs) / 16; std::vector<float> fv(size_t(b) * b * 4, 0.0f);
				for (size_t i = 0; i < fv.size(); i += 4) { fv[i] = vx; fv[i + 2] = 1.0f; }
				const float td[4] = { 1, 1, 0, 1 };
				G fl{ fx.Gpu(), mkT(fx.Gpu(), b, b, fv.data()) }, tr{ fx.Gpu(), mkT(fx.Gpu(), 1, 1, td) };
				Settings st{}; st.grainMap = st.cnnResidualStabilise = false; st.grainFloor = 1.0f;
				st.edgeLo = 1000.0f; st.edgeHi = 2000.0f; st.motionStrength = 1.0f; st.motionSpeedLo = 50.0f; st.motionSpeedHi = 100.0f;
				m.SetFrame(st, 1, 1.0f / 24.0f);
				Upscale up; up.on = true; up.nativeWidth = up.nativeHeight = 64.0f; m.SetUpscale(up);
				Motion mo; mo.field = fl.tex; mo.frameTrust = tr.tex; mo.sourceCrop = { 0, 0, cs, cs };
				mo.physicsPhase = true; mo.shutterDuty = 0.0f; m.SetMotion(mo);
				const auto r = draw(fx, 64, 64, 96, 96, e64, { m.Measure(), m.Blend() }, true);
				Assert::AreEqual(0ull, m.Failures()); return r;
			};
			const auto oR = phys(128, 1.0f), oH = phys(64, 0.5f), oI = phys(64, 1.0f);
			float dH = 0, dI = 0;
			for (size_t i = 0; i < oR.size(); i += 4) { dH = (std::max)(dH, std::fabs(oR[i] - oH[i])); dI = (std::max)(dI, std::fabs(oR[i] - oI[i])); }
			Assert::IsTrue(dH <= 1e-4f && dI > 0.05f);

			CustomHookChain::Chain ch(SigmaLoader(fx));
			const auto sr = LoadShaderRule(ch, "sr1d", "SSimSuperRes.glsl", 48, 32);
			const auto pW = pat(32, 32, [](int x, int y) { return y < 16 ? ((y & 1) ? 0.8f : 0.2f) : (x >= 16 ? 0.8f : 0.2f); });
			const auto pH = pat(32, 32, [](int x, int y) { return x < 16 ? ((x & 1) ? 0.8f : 0.2f) : (y >= 16 ? 0.8f : 0.2f); });
			const auto sW = draw(fx, 32, 32, 48, 32, pW, sr), bW = draw(fx, 32, 32, 48, 32, pW, {}), sH = draw(fx, 32, 32, 32, 48, pH, sr);
			float mS = 0, mT = 0;
			// D3D11 R16G16B16A16_FLOAT intermediate FBOs truncate toward zero (1 FP16 ULP at 0.8 = 2^-11 = 4.88e-4);
			// pre-fix 1-axis SSimSuperRes MN(0.334,0.333) rings by ~0.1314 (>260x above 5e-4).
			for (int y = 0; y < 32; ++y) for (int x = 0; x < 48; ++x) {
				const size_t ow = (size_t(y) * 48 + x) * 4, oh = (size_t(x) * 32 + y) * 4;
				if (y < 12) { const float ev = (y & 1) ? 0.8f : 0.2f; Assert::AreEqual(ev, sW[ow], 5e-4f); Assert::AreEqual(ev, sH[oh], 5e-4f); }
				if (y >= 20) mS = (std::max)(mS, std::fabs(sW[ow] - bW[ow]));
				mT = (std::max)(mT, std::fabs(sW[ow] - sH[oh]));
			}
			Assert::IsTrue(mS > 0.005f && mT <= 1e-5f);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LinearHdrPhysicsPhasePqEncodingAndResidualGrainGuardBranches)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LinearHdrPhysicsPhasePqEncodingAndResidualGrainGuardBranches)
		{
			// AUD04-G03: Compile and dispatch AD_PHYSICS_LINEAR perceptual PQ encoding on a real PQ HDR
			// RGBA32F scene linearized by libplacebo (disable_linear_scaling = false -> PRE_KERNEL / POST_KERNEL
			// see PL_COLOR_TRC_LINEAR with orig_color == PL_COLOR_TRC_PQ, so GuardTransfer selects rs_trc == 1.0 PQ
			// and linear-light HDR [0.002, 0.008] dark toe + [10.0, 40.0] bright specular stay unclipped) across BOTH
			// residualGrainGuard = false (!guard && usePhysicsLinear -> dedicated needRsCode uniform injection)
			// and residualGrainGuard = true, plus quantStepNorm = 0.0f unset fallback.
			TargetLutGpuFixture fx;
			Assert::IsTrue(fx.Create(), L"WARP device required");
			pl_gpu gpu = fx.Gpu();
			std::string log;
			Pack05ScopedLogCapture logCap(fx, &log);

			pl_color_space pqColor{};
			pqColor.primaries = PL_COLOR_PRIM_BT_2020;
			pqColor.transfer = PL_COLOR_TRC_PQ;
			pqColor.hdr.min_luma = PL_COLOR_HDR_BLACK;
			pqColor.hdr.max_luma = 10000.0f;
			const AdaptiveDownscale::GuardTransferParams pqTransfer = AdaptiveDownscale::GuardTransfer(pqColor);
			Assert::AreEqual(1.0f, pqTransfer.mode, 1e-6f, L"PQ GuardTransfer must select mode 1 (ST 2084)");

			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rgba32f, L"RGBA32F format required");

			// Direct 128x128 -> 96x96 downscale (SAMPLER_DOWN -> use_linear = true -> PL_COLOR_TRC_LINEAR at PRE_KERNEL/POST_KERNEL)
			// without a MAIN 2x user hook crop mismatch; faithfulOrtho = true selects orthogonal Lanczos r3 (avoids upstream
			// libplacebo polar antiring (c + 0.1)^32 float32 overflow on linear HDR highlights > ~13.8 / ~2800 nits).
			const int sw = 128, sh = 128, dw = 96, dh = 96;
			std::vector<float> sceneData(static_cast<size_t>(sw) * sh * 4, 1.0f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
				{
					const float stripe = ((x / 8) & 1) ? 1.0f : 0.0f;
					const double linearVal = (y < sh / 2)
						? (0.002 + 0.006 * stripe)
						: (10.0 + 30.0 * stripe);
					const float pqVal = static_cast<float>(AdaptiveDownscale::GuardCode(pqTransfer, linearVal));
					const size_t o = (static_cast<size_t>(y) * sw + x) * 4;
					sceneData[o + 0] = pqVal;
					sceneData[o + 1] = pqVal;
					sceneData[o + 2] = pqVal;
					sceneData[o + 3] = 1.0f;
				}

			auto makeTex = [&](int w, int h, const float* init, bool hostReadable) -> pl_tex
			{
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = rgba32f;
				tp.sampleable = true;
				tp.renderable = true;
				tp.host_readable = hostReadable;
				tp.initial_data = init;
				return pl_tex_create(gpu, &tp);
			};

			Pack05ScalingTexGuard srcTex{ gpu, makeTex(sw, sh, sceneData.data(), false) };
			Pack05ScalingTexGuard dstTex{ gpu, makeTex(dw, dh, nullptr, true) };
			const int bw = sw / 16, bh = sh / 16;
			std::vector<float> fieldData(static_cast<size_t>(bw) * bh * 4, 0.0f);
			for (size_t i = 0; i < fieldData.size(); i += 4)
			{
				fieldData[i + 0] = 1.5f;
				fieldData[i + 2] = 1.0f;
			}
			const float trustData[4] = { 1.0f, 1.0f, 0.0f, 1.0f };
			Pack05ScalingTexGuard fieldTex{ gpu, makeTex(bw, bh, fieldData.data(), false) };
			Pack05ScalingTexGuard trustTex{ gpu, makeTex(1, 1, trustData, false) };
			Assert::IsTrue(srcTex.tex && dstTex.tex && fieldTex.tex && trustTex.tex);

			auto runCase = [&](bool residualGuard, float qNorm) -> std::vector<float>
			{
				AdaptiveDownscale::Module mod;
				struct ModGuard { AdaptiveDownscale::Module& m; ~ModGuard() { m.Release(); } } mg{ mod };
				mod.SetCutSource([](uint64_t, uint64_t) {
					AdaptiveDownscale::CutVerdict v;
					v.state = AdaptiveDownscale::CutVerdict::State::Known;
					v.cut = false;
					return v;
				});

				AdaptiveDownscale::Settings st{};
				st.grainMap = false;
				st.faithfulOrtho = true;
				st.cnnResidualStabilise = true;
				st.residualGrainGuard = residualGuard;
				st.float32Picture = true;
				st.motionStrength = 1.0f;
				st.motionSpeedLo = 10.0f;
				st.motionSpeedHi = 80.0f;

				std::vector<float> out(static_cast<size_t>(dw) * dh * 4, 0.0f);
				for (uint64_t seq = 1; seq <= 2; ++seq)
				{
					mod.SetFrame(st, seq, 1.0f / 24.0f);
					AdaptiveDownscale::Motion mo;
					mo.field = fieldTex.tex;
					mo.frameTrust = trustTex.tex;
					mo.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
					mo.physicsPhase = true;
					mo.shutterDuty = 0.5f;
					mo.quantStepNorm = qNorm;
					mod.SetMotion(mo);

					pl_frame s = TargetLutGpuFixture::MakeRgbFrame(srcTex.tex);
					s.repr.levels = PL_COLOR_LEVELS_FULL;
					s.color = pqColor;
					pl_frame d = TargetLutGpuFixture::MakeRgbFrame(dstTex.tex);
					d.repr.levels = PL_COLOR_LEVELS_FULL;
					d.color = pqColor;

					const pl_hook* hooks[2] = { mod.Measure(), mod.Blend() };
					pl_render_params rp = pl_render_fast_params;
					rp.downscaler = &pl_filter_hermite;
					rp.color_map_params = nullptr;
					rp.peak_detect_params = nullptr;
					rp.disable_linear_scaling = false;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
					rp.fbo_float32 = true;
#endif
					rp.dither_params = nullptr;
					rp.error_diffusion = nullptr;
					rp.sigmoid_params = nullptr;
					rp.hooks = hooks;
					rp.num_hooks = 2;
					pl_renderer_reset_errors(fx.Renderer(), nullptr);
					Assert::IsTrue(pl_render_image(fx.Renderer(), &s, &d, &rp));
					const pl_render_errors errs = pl_renderer_get_errors(fx.Renderer());
					Assert::IsTrue(errs.errors == 0 && errs.num_disabled_hooks == 0,
						L"AD_PHYSICS_LINEAR shader must execute with zero render errors or disabled hooks");
					pl_gpu_finish(gpu);
					Assert::AreEqual(0ull, mod.Failures());
				}
				pl_tex_transfer_params xp{};
				xp.tex = dstTex.tex;
				xp.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &xp));
				for (size_t i = 0; i < out.size(); i += 4)
					for (int c = 0; c < 3; ++c)
					{
						Assert::IsTrue(std::isfinite(out[i + c]), L"AD_PHYSICS_LINEAR PQ output must be finite");
						out[i + c] = static_cast<float>(AdaptiveDownscale::GuardLinear(pqTransfer, out[i + c]));
					}
				return out;
			};

			const std::vector<float> outNoGuard = runCase(false, 1.0f / 219.0f);
			const std::vector<float> outWithGuard = runCase(true, 1.0f / 219.0f);
			const std::vector<float> outZeroQuant = runCase(false, 0.0f);
			Assert::IsTrue(log.find("[err]") == std::string::npos, L"libplacebo log must contain zero [err] lines");

			auto verifyHdrScene = [&](const std::vector<float>& px)
			{
				float toeMin = 1e9f, toeMax = -1e9f, specMin = 1e9f, specMax = -1e9f;
				for (int y = 0; y < dh; ++y)
					for (int x = 0; x < dw; ++x)
					{
						const size_t o = (static_cast<size_t>(y) * dw + x) * 4;
						for (int c = 0; c < 3; ++c)
							Assert::IsTrue(std::isfinite(px[o + c]), L"AD_PHYSICS_LINEAR output must be finite");
						if (y >= 4 && y < dh / 2 - 6)
						{
							toeMin = (std::min)(toeMin, px[o]);
							toeMax = (std::max)(toeMax, px[o]);
						}
						else if (y >= dh / 2 + 6 && y < dh - 4)
						{
							specMin = (std::min)(specMin, px[o]);
							specMax = (std::max)(specMax, px[o]);
						}
					}
				Assert::IsTrue(toeMin >= 0.001f && toeMax <= 0.012f && (toeMax - toeMin) > 0.002f,
					L"dark HDR toe [0.002, 0.008] must remain preserved and uncollapsed");
				wchar_t specMsg[160] = {};
				swprintf_s(specMsg, L"bright HDR specular [10.0, 40.0] must remain finite and preserved (specMin=%.4f specMax=%.4f)",
					specMin, specMax);
				Assert::IsTrue(specMin >= 5.0f && specMax <= 48.0f && (specMax - specMin) > 10.0f, specMsg);
			};
			verifyHdrScene(outNoGuard);
			verifyHdrScene(outWithGuard);
			verifyHdrScene(outZeroQuant);

			// AdaptiveDownscale.cpp:954 forces fs.quantStep = 0.0f on PL_COLOR_TRC_LINEAR regardless of motion.quantStepNorm.
			float maxLinearQuantFallbackDiff = 0.0f;
			for (size_t i = 0; i < outNoGuard.size(); i += 4)
				maxLinearQuantFallbackDiff = (std::max)(maxLinearQuantFallbackDiff, std::fabs(outNoGuard[i] - outZeroQuant[i]));
			Assert::IsTrue(maxLinearQuantFallbackDiff <= 1e-6f,
				L"PL_COLOR_TRC_LINEAR must force faithfulScaler quantStep fallback to 0.0f");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(StageRegisterQuantStepNormLimitedVsFullRangeRatio)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StageRegisterQuantStepNormLimitedVsFullRangeRatio)
		{
			// AUD04-G03: CPU verification of AdaptiveDownscaleStage::Stage::Register scaling quantStepNorm
			// and sigmaGradFloor by 876.0 on studio-limited P13 sources vs 1023.0 on full-range P13 sources
			// (exact ratio 1023.0 / 876.0).
			struct LocalMemoDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* targetHost = nullptr;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				const char* Name() const override { return "test.pack05_quant_step_memo"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
					const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					Vpv::Skeleton::FrameMemo fm;
					if (h == targetHost && memo)
					{
						fm.memo = memo;
						fm.host = h;
						fm.seq = seq;
					}
					return fm;
				}
			};

			int hostTag = 0;
			struct ScopedHubCleanup
			{
				const void* host;
				explicit ScopedHubCleanup(const void* h) : host(h) {}
				~ScopedHubCleanup()
				{
					Vpv::Hub::ForgetCurrentFrame(host);
					Vpv::Hub::ResetThisThreadFrameForTesting();
					Vpv::Capture::SourcePlanes::Forget(host);
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			} cleanup(&hostTag);

			const float kQuantStepCodes = 4.0f;
			SourceIdentity::Record idRec{};
			idRec.flags = SourceIdentity::kFlagConsensusOn;
			idRec.seq = 1;
			idRec.maxAgeUs = 1000000;
			idRec.bitDepthOrigin = 1;
			idRec.quantStepCodes = kQuantStepCodes;
			const SourceIdentity::Packed idPacked = SourceIdentity::Pack(idRec);

			auto memo = std::make_shared<VpSkeleton::SkeletonMemo>();
			memo->SetHost(&hostTag);
			memo->SetRenderThread(std::this_thread::get_id());
			memo->SetGpuDispatcherPresent(false);
			memo->SetGpuBudget(false, 0);

			VpSkeleton::OwnerFill idFill;
			idFill.fill = [idPacked](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out)
			{
				out.bytes.assign(idPacked.bytes, idPacked.bytes + sizeof(idPacked.bytes));
				return true;
			};
			Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kSourceIdentity, VpSkeleton::AcquireForm::Cpu,
				"input/source_analysis/identity", idFill) == VpSkeleton::SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			LocalMemoDemand* demand = new LocalMemoDemand();
			demand->targetHost = &hostTag;
			demand->memo = memo;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(demand));

			pl_fmt_t fakeFmt{};
			fakeFmt.name = "r16";
			pl_tex_t fakeLuma{};
			fakeLuma.params.w = 1920;
			fakeLuma.params.h = 1080;
			fakeLuma.params.format = &fakeFmt;

			AdaptiveDownscale::Settings st{};
			st.grainMap = false;

			auto runStageForLevels = [&](uint64_t seq, enum pl_color_levels levels, AdaptiveDownscale::Module& mod)
			{
				Vpv::Capture::SourcePlaneSet sp{};
				sp.seq = seq;
				sp.generation = 1;
				sp.planes = 1;
				sp.tex[0] = &fakeLuma;
				sp.components[0] = 1;
				sp.repr.sys = PL_COLOR_SYSTEM_BT_709;
				sp.repr.levels = levels;
				sp.repr.bits.color_depth = 10;
				sp.repr.bits.sample_depth = 16;
				sp.fullRange = (levels == PL_COLOR_LEVELS_FULL);
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, sp));

				RendererExtension::FrameContext fc{};
				fc.host = &hostTag;
				fc.phase = RendererExtension::FramePhase::Begin;
				fc.seq = static_cast<int64_t>(seq);
				Vpv::Hub::RecordCurrentFrame(fc);

				AdaptiveDownscaleStage::Stage stage(mod);
				AdaptiveDownscaleStage::Host host;
				host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
				host.bitrate = [](double& q) { q = 1.0; return false; };
				host.nlsMapping = []() { return NlsMaskMapping::Mapping(); };
				host.ssimInChain = []() { return true; };
				host.motion = []() { return AdaptiveDownscaleStage::MotionSource(); };
				host.publishStatus = []() {};

				AdaptiveDownscaleStage::Frame frame{};
				frame.adaptiveDownscale = true;
				frame.adaptive = &st;
				frame.lowBitrateOff = true;
				frame.ssimBitrateAware = false;
				frame.sourceSequence = seq;
				frame.nominalSourceRateHz = 24.0;
				frame.sourceCrop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
				frame.targetCrop = { 0.0f, 0.0f, 1280.0f, 720.0f };
				frame.vectorsRun = false;

				double weight = 1.0;
				bool grainWanted = false, noSsim = false;
				AdaptiveDownscaleStage::SharedState shared{ weight, grainWanted, noSsim };
				std::vector<const pl_hook*> hooks;
				stage.Register(frame, host, shared, hooks);
				Assert::AreEqual(size_t(2), hooks.size());
			};

			AdaptiveDownscale::Module modLimited, modFull;
			runStageForLevels(101, PL_COLOR_LEVELS_LIMITED, modLimited);
			runStageForLevels(102, PL_COLOR_LEVELS_FULL, modFull);

			const float expectedQuantLimited = static_cast<float>(static_cast<double>(kQuantStepCodes) / 876.0);
			const float expectedSigmaLimited = static_cast<float>(std::sqrt(1.5) * (static_cast<double>(kQuantStepCodes) / (876.0 * std::sqrt(12.0))));
			const float expectedQuantFull = static_cast<float>(static_cast<double>(kQuantStepCodes) / 1023.0);
			const float expectedSigmaFull = static_cast<float>(std::sqrt(1.5) * (static_cast<double>(kQuantStepCodes) / (1023.0 * std::sqrt(12.0))));
			Assert::AreEqual(1023.0 / 876.0, static_cast<double>(expectedQuantLimited) / static_cast<double>(expectedQuantFull), 1e-6);

			auto buildRefGen = [&](uint64_t seq, float qNorm, float sFloor) -> uint64_t
			{
				AdaptiveDownscale::Module ref;
				ref.SetUpscale(AdaptiveDownscale::Upscale());
				ref.SetFrame(st, seq, 1.0f / 24.0f);
				ref.SetSourceDownscales(true);
				AdaptiveDownscale::Motion m;
				m.quantStepNorm = qNorm;
				m.sigmaGradFloor = sFloor;
				ref.SetMotion(m);
				return ref.StateGeneration();
			};

			Assert::AreEqual(buildRefGen(101, expectedQuantLimited, expectedSigmaLimited), modLimited.StateGeneration(),
				L"limited-range P13 source must scale quantStepNorm and sigmaGradFloor by 1/876.0");
			Assert::AreEqual(buildRefGen(102, expectedQuantFull, expectedSigmaFull), modFull.StateGeneration(),
				L"full-range P13 source must scale quantStepNorm and sigmaGradFloor by 1/1023.0");
			Assert::AreNotEqual(modLimited.StateGeneration(), modFull.StateGeneration(),
				L"limited-range (876) and full-range (1023) StateGeneration hashes must diverge");
		}
	};
}
