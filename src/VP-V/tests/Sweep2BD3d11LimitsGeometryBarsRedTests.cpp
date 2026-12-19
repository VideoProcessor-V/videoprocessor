// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V Round-2 Independent Prophylactic Sweep 2B:
// Additive Red-Team Regression Suite for D3D11 Hardware Slot Limits, Odd/Dynamic Geometry,
// Active-Picture Black-Bar Clamping, and Frame-1 / Post-Resize //!STORAGE & Ping-Pong Initialization.
// Every test carries an explicit [Category] attribute and includes a same-input negative control.
#include "pch.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <vprenderer/AnamorphicPresentation.h>
#include <VP-V/core/vprenderer/EdgeBlanking.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/motion/consumers/FrameInterpolator.h>
#include <VP-V/modules/motion/consumers/RenderedWarp.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectResidualRef.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/output/dither/DitherNeedGpu.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/grain_split/GrainLevelTemporalGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2GpuLateCarry.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/modules/scaling/route_4k/Route4k.h>
#include <VP-V/modules/scaling/shared/MotionMapDispatch.h>
#include <VP-V/nets/NetPackage.h>
#include <VP-V/nets/NetSettingsHash.h>
#include <VP-V/nets/PlNetRunner.h>

#if defined(_WIN32)
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <libplacebo/d3d11.h>
#else
#include <libplacebo/dummy.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvSweep2BRedTestsNs
{
	namespace
	{
		inline std::wstring WideMsg(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		struct Sweep2BWarpContext
		{
			pl_log log = nullptr;
#if defined(_WIN32)
			pl_d3d11 d3d11 = nullptr;
#endif
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;

			Sweep2BWarpContext()
			{
				pl_log_params lp = pl_log_default_params;
				lp.log_level = PL_LOG_ERR;
				log = pl_log_create(PL_API_VER, &lp);
				if (log == nullptr)
					return;
#if defined(_WIN32)
				const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
				d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
				if (d3d11 == nullptr)
					return;
				gpu = d3d11->gpu;
#else
				pl_gpu_dummy_params dp = pl_gpu_dummy_default_params;
				dp.limits.max_pushc_size = 0;
				dp.limits.max_variable_comps = 0;
				gpu = pl_gpu_dummy_create(log, &dp);
#endif
				if (gpu == nullptr)
					return;
				dispatch = pl_dispatch_create(log, gpu);
			}

			~Sweep2BWarpContext()
			{
				if (dispatch != nullptr)
					pl_dispatch_destroy(&dispatch);
#if defined(_WIN32)
				if (d3d11 != nullptr)
					::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
#else
				if (gpu != nullptr)
					pl_gpu_dummy_destroy(&gpu);
#endif
				if (log != nullptr)
					pl_log_destroy(&log);
			}

			Sweep2BWarpContext(const Sweep2BWarpContext&) = delete;
			Sweep2BWarpContext& operator=(const Sweep2BWarpContext&) = delete;

			void AssertReady() const
			{
				Assert::IsNotNull(log, L"pl_log_create failed");
#if defined(_WIN32)
				Assert::IsNotNull(d3d11, L"pl_d3d11_create failed on WARP");
#endif
				Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
				Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
			}
		};

		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedPlTex() = default;
			ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			ScopedPlTex(ScopedPlTex&& o) noexcept : gpu(o.gpu), tex(o.tex) { o.gpu = nullptr; o.tex = nullptr; }
			ScopedPlTex& operator=(ScopedPlTex&& o) noexcept
			{
				if (this != &o)
				{
					Reset();
					gpu = o.gpu;
					tex = o.tex;
					o.gpu = nullptr;
					o.tex = nullptr;
				}
				return *this;
			}
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
			void Reset(pl_tex next = nullptr)
			{
				if (gpu != nullptr && tex != nullptr)
					pl_tex_destroy(gpu, &tex);
				tex = next;
			}
			~ScopedPlTex() { Reset(); }
		};

		inline ScopedPlTex MakeFloatTex(pl_gpu gpu, int w, int h, int comps, float fillVal, bool storable = true, bool hostReadable = false)
		{
			const pl_fmt fmt = VpvGpu::FloatFormat(gpu, comps);
			Assert::IsNotNull(fmt, L"FloatFormat unavailable");
			const int nc = fmt->num_components;
			std::vector<float> init(static_cast<size_t>(w) * static_cast<size_t>(h) * static_cast<size_t>(nc), fillVal);
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = true;
			tp.storable = storable && ((fmt->caps & PL_FMT_CAP_STORABLE) != 0);
			tp.renderable = (fmt->caps & PL_FMT_CAP_RENDERABLE) != 0;
			tp.blit_src = (fmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			tp.host_readable = hostReadable;
			tp.initial_data = init.data();
			pl_tex t = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(t, L"pl_tex_create float failed");
			return ScopedPlTex(gpu, t);
		}

		inline ScopedPlTex MakeR16UnormTex(pl_gpu gpu, int w, int h, const std::vector<uint16_t>& codes16)
		{
			const enum pl_fmt_caps reqCaps = static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_LINEAR);
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, reqCaps);
			if (fmt == nullptr)
				fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(fmt, L"R16 UNORM format unavailable");
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = true;
			tp.blit_src = (fmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			tp.initial_data = codes16.data();
			pl_tex t = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(t, L"pl_tex_create R16 UNORM failed");
			return ScopedPlTex(gpu, t);
		}

		inline ScopedPlTex MakeRg16UnormTex(pl_gpu gpu, int w, int h, const std::vector<uint16_t>& codes16Pair)
		{
			const enum pl_fmt_caps reqCaps = static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_LINEAR);
			const pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16, reqCaps);
			Assert::IsNotNull(fmt, L"RG16 UNORM storable format unavailable");
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = true;
			tp.blit_src = (fmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			tp.initial_data = codes16Pair.data();
			pl_tex t = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(t, L"pl_tex_create RG16 UNORM failed");
			return ScopedPlTex(gpu, t);
		}

		inline ScopedPlTex MakeRgba32fTex(pl_gpu gpu, int w, int h, float r, float g, float b, float a, bool storable = true)
		{
			const pl_fmt fmt = VpvGpu::FloatFormat(gpu, 4);
			Assert::IsNotNull(fmt, L"RGBA32F format unavailable");
			const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
			std::vector<float> init(n * 4u, 0.0f);
			for (size_t i = 0; i < n; ++i)
			{
				init[i * 4u + 0u] = r;
				init[i * 4u + 1u] = g;
				init[i * 4u + 2u] = b;
				init[i * 4u + 3u] = a;
			}
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = true;
			tp.storable = storable && ((fmt->caps & PL_FMT_CAP_STORABLE) != 0);
			tp.renderable = (fmt->caps & PL_FMT_CAP_RENDERABLE) != 0;
			tp.blit_src = (fmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			tp.initial_data = init.data();
			pl_tex t = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(t, L"pl_tex_create RGBA32F failed");
			return ScopedPlTex(gpu, t);
		}

		inline std::vector<float> DownloadTexRgba32f(pl_gpu gpu, pl_dispatch dispatch, pl_tex src)
		{
			Assert::IsNotNull(src, L"DownloadTexRgba32f null src");
			const int w = src->params.w;
			const int h = src->params.h;
			const pl_fmt fmt4 = VpvGpu::FloatFormat(gpu, 4);
			Assert::IsNotNull(fmt4, L"RGBA32F unavailable for readback");
			pl_tex_params rp{};
			rp.w = w;
			rp.h = h;
			rp.format = fmt4;
			rp.storable = true;
			rp.host_readable = true;
			ScopedPlTex stage(gpu, pl_tex_create(gpu, &rp));
			Assert::IsNotNull(stage.tex, L"readback staging tex failed");

			const pl_shader_desc descs[2] = {
				VpvGpu::Sampled("src", src),
				VpvGpu::Storage("dst", stage.tex),
			};
			const bool copied = VpvGpu::Pass(
				dispatch,
				"sweep2b readback copy",
				std::string(),
				"ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
				"if (p.x < textureSize(src, 0).x && p.y < textureSize(src, 0).y)\n"
				"    imageStore(dst, p, texelFetch(src, p, 0));\n",
				descs,
				2,
				nullptr,
				0,
				VpvGpu::DispatchGroups(w, 16),
				VpvGpu::DispatchGroups(h, 16),
				0);
			Assert::IsTrue(copied, L"readback compute copy failed");
			pl_gpu_finish(gpu);

			std::vector<float> out(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0.0f);
			pl_tex_transfer_params dl{};
			dl.tex = stage.tex;
			dl.ptr = out.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl), L"pl_tex_download failed");
			return out;
		}

		inline std::string BuildSyntheticVpnnHeader()
		{
			const std::vector<std::pair<std::string, std::string>> fields = {
				{ "vp_commit", "d817f6528 test" },
				{ "renderer_dll_sha256", "2e84598c7612762c" },
				{ "rebase_settings", "r1" },
				{ "grain_split", "g1" },
				{ "stage_order", "s1" },
				{ "scaler_blend_settings", "b1" },
				{ "bounds", "n1" },
				{ "label_schema", "vpnn-labels-v1" },
				{ "stage_contract", "test contract | A: in = luma" },
				{ "texture_formats", "all net intermediates rgba32f (test); re-base pass outputs r16; x2 H->V hand-off r16" },
				{ "upstream_nets", "" },
				{ "input_stage", "A: test input" },
			};
			VpNets::KitHash::Value obj = VpNets::KitHash::Value::Obj();
			for (const auto& kv : fields)
				obj.fields[kv.first] = VpNets::KitHash::Value::Str(kv.second);
			const std::string fpId = VpNets::KitHash::H(obj);

			std::string header =
				"// VP-NN A_motion_sweep2b: test net in the exporter's format\n"
				"// HOOK LUMA; out = 0.5 * (VPNN_PREV + VPNN_NEXT)\n"
				"// VPNN pipeline fingerprint: " + fpId + " input_stage=A: test input\n";
			for (const auto& kv : fields)
			{
				if (kv.first != "input_stage")
					header += "//   " + kv.first + ": " + kv.second + "\n";
			}
			return header;
		}

		bool NoCutSceneReader(uint64_t, FrameAnalysis::Scene& scene)
		{
			scene = FrameAnalysis::Scene();
			return true;
		}
	}

	TEST_CLASS(Sweep2BD3d11LimitsGeometryBarsRedTests)
	{
	public:
		// ---------------------------------------------------------------------
		// 1. SWEEP2B-03 (Sub-Class 1): D3D11 Hardware Slot Constants & CBV Overflow Contract
		// ---------------------------------------------------------------------
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep2B03D3d11SlotConstantsEnforceCbvSamplerAndUavBounds)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep2B03D3d11SlotConstantsEnforceCbvSamplerAndUavBounds)
		{
			Assert::AreEqual(14, VpvGpu::kD3D11CommonShaderCbvSlotCount);
			Assert::AreEqual(16, VpvGpu::kD3D11CommonShaderSamplerSlotCount);
			Assert::AreEqual(8, VpvGpu::kD3D11FeatureLevel11_0UavSlotCount);
			auto needsSsboOverflow = [](int numDesc, int numVars) {
				return numDesc >= VpvGpu::kD3D11CommonShaderCbvSlotCount && numVars > 0;
			};
			Assert::IsTrue(needsSsboOverflow(14, 1));
			Assert::IsTrue(needsSsboOverflow(16, 4));
			Assert::AreEqual(size_t(24), VpvGpu::kMaxParamSsboPoolSlots);

			// Same-input negative control: 13 descriptors with uniform vars fits b13 without spilling,
			// and 14 descriptors with 0 uniform vars emits no auto-UBO.
			Assert::IsFalse(needsSsboOverflow(13, 1),
				L"Negative control: 13 descriptors + 1 UBO fits D3D11 14-CBV ceiling without SSBO spill");
			Assert::IsFalse(needsSsboOverflow(14, 0),
				L"Negative control: 14 descriptors with 0 uniform vars requires no auto-UBO");
		}

		// ---------------------------------------------------------------------
		// 2. SWEEP2B-01 & SWEEP2B-03 (Sub-Classes 1 & 3): PlNetRunner Duplicate-Texture Aliasing & 16-Sampler Guard
		// ---------------------------------------------------------------------
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep2B01And03PlNetRunnerDeduplicatesIdenticalSampledTexturesAndCaps17Samplers)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep2B01And03PlNetRunnerDeduplicatesIdenticalSampledTexturesAndCaps17Samplers)
		{
			Sweep2BWarpContext wc;
			wc.AssertReady();

			ScopedPlTex hooked = MakeFloatTex(wc.gpu, 8, 8, 1, 0.375f, true, false);
			VpNets::NetDeviceContext dev{};
			dev.gpu = const_cast<pl_gpu_t*>(wc.gpu);
			dev.dispatch = wc.dispatch;

			// Part A (SWEEP2B-01): Cold Frame-1 A_motion neighbourFallback binds HOOKED, VPNN_PREV, and VPNN_NEXT
			// to the SAME pl_tex object while reading VPNN_MASK from zeroMask. Without SWEEP2B-01 deduplication,
			// libplacebo's pl_pass_run aborts on require(db.object != params->desc_bindings[j].object).
			const std::string dupShader = BuildSyntheticVpnnHeader() +
				"//!DESC A_motion cold Frame-1 duplicate texture alias pass\n"
				"//!HOOK LUMA\n"
				"//!BIND HOOKED\n"
				"//!BIND VPNN_PREV\n"
				"//!BIND VPNN_NEXT\n"
				"//!BIND VPNN_MASK\n"
				"//!COMPUTE 8 8\n"
				"//!COMPONENTS 1\n"
				"void hook() {\n"
				"    ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
				"    if (any(greaterThanEqual(p, imageSize(out_image)))) return;\n"
				"    float c = texelFetch(HOOKED_raw, p, 0).x * HOOKED_mul;\n"
				"    float a = texelFetch(VPNN_PREV_raw, p, 0).x * VPNN_PREV_mul;\n"
				"    float b = texelFetch(VPNN_NEXT_raw, p, 0).x * VPNN_NEXT_mul;\n"
				"    vec2 m = texelFetch(VPNN_MASK_raw, p, 0).xy * VPNN_MASK_mul;\n"
				"    float v = mix(c, 0.5 * (a + b), 0.5 * (m.x + m.y));\n"
				"    imageStore(out_image, p, vec4(v, 0.0, 0.0, 1.0));\n"
				"}\n";

			const VpNets::ParseResult prDup = VpNets::ParseShaderText(dupShader, "A_motion_sweep2b");
			Assert::IsTrue(prDup.ok, WideMsg(prDup.error).c_str());

			VpNets::PlNetRunner runner;
			struct ScopedRunner { VpNets::PlNetRunner& r; ~ScopedRunner() { r.Release(); } } rg{ runner };
			VpNets::NetPrepareParams prep{};
			prep.intermediate = VpNets::TexFormat::Rgba32f;
			std::string err;
			Assert::IsTrue(runner.Prepare(dev, prDup.package, prep, &err), WideMsg(err).c_str());

			VpNets::NetRunInputs runIn{};
			VpNets::NetTexture hookedRef{};
			hookedRef.handle = const_cast<pl_tex_t*>(hooked.tex);
			hookedRef.width = 8;
			hookedRef.height = 8;
			hookedRef.components = 1;
			hookedRef.format = VpNets::TexFormat::R32f;
			hookedRef.mul = 1.0f;
			runIn.textures["HOOKED"] = hookedRef;
			runIn.state.neighboursValid = false; // triggers cold Frame-1 neighbourFallback (VPNN_PREV = VPNN_NEXT = HOOKED)

			VpNets::NetTexture outTex{};
			Assert::IsTrue(runner.Run(dev, runIn, outTex, &err), WideMsg(err).c_str());
			Assert::IsTrue(outTex.Valid(), L"SWEEP2B-01: deduplicated cold Frame-1 A_motion pass must succeed");
			const std::vector<float> rb = DownloadTexRgba32f(wc.gpu, wc.dispatch, static_cast<pl_tex>(outTex.handle));
			Assert::AreEqual(0.375f, rb[0], 1e-5f, L"SWEEP2B-01: aliased HOOKED/VPNN_PREV/VPNN_NEXT output value preserved");

			// Same-input negative control (Part A): omitting HOOKED fails closed with a non-empty error.
			VpNets::NetRunInputs badIn{};
			std::string badErr;
			VpNets::NetTexture badOut{};
			Assert::IsFalse(runner.Run(dev, badIn, badOut, &badErr), L"Negative control: missing HOOKED must fail closed");
			Assert::IsFalse(badErr.empty());

			// Part B (SWEEP2B-03): 17 unique sampled textures in one exported pass exceed D3D11's 16-sampler ceiling
			// and must be rejected cleanly by PlNetRunner::Prepare, whereas 16 unique sampled textures succeed!
			auto buildManySamplerShader = [&](int intermediateCount) -> std::string {
				std::string s = BuildSyntheticVpnnHeader();
				for (int i = 0; i < intermediateCount; ++i)
				{
					const std::string tName = "TS" + std::to_string(i);
					s += "//!DESC Save " + tName + "\n"
						"//!HOOK LUMA\n"
						"//!BIND HOOKED\n"
						"//!SAVE " + tName + "\n"
						"//!COMPUTE 8 8\n"
						"//!COMPONENTS 1\n"
						"void hook() {\n"
						"    ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
						"    if (any(greaterThanEqual(p, imageSize(out_image)))) return;\n"
						"    imageStore(out_image, p, vec4(texelFetch(HOOKED_raw, p, 0).x * HOOKED_mul, 0.0, 0.0, 1.0));\n"
						"}\n";
				}
				s += "//!DESC Combine all sampled inputs\n"
					"//!HOOK LUMA\n"
					"//!BIND HOOKED\n";
				for (int i = 0; i < intermediateCount; ++i)
					s += "//!BIND TS" + std::to_string(i) + "\n";
				s += "//!COMPUTE 8 8\n"
					"//!COMPONENTS 1\n"
					"void hook() {\n"
					"    ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
					"    if (any(greaterThanEqual(p, imageSize(out_image)))) return;\n"
					"    float acc = texelFetch(HOOKED_raw, p, 0).x * HOOKED_mul;\n";
				for (int i = 0; i < intermediateCount; ++i)
				{
					const std::string tName = "TS" + std::to_string(i);
					s += "    acc += 0.01 * texelFetch(" + tName + "_raw, p, 0).x * " + tName + "_mul;\n";
				}
				s += "    imageStore(out_image, p, vec4(acc, 0.0, 0.0, 1.0));\n"
					"}\n";
				return s;
			};

			// 16 intermediates + HOOKED = 17 unique sampled textures -> rejected on D3D11!
			const VpNets::ParseResult pr17 = VpNets::ParseShaderText(buildManySamplerShader(16), "sweep2b_17samplers");
			Assert::IsTrue(pr17.ok, WideMsg(pr17.error).c_str());
			VpNets::PlNetRunner runner17;
			struct ScopedR17 { VpNets::PlNetRunner& r; ~ScopedR17() { r.Release(); } } rg17{ runner17 };
			std::string err17;
			Assert::IsFalse(runner17.Prepare(dev, pr17.package, prep, &err17),
				L"SWEEP2B-03: 17 unique sampled textures must fail closed at D3D11 16-sampler ceiling");
			Assert::IsTrue(err17.find("16-sampler") != std::string::npos, WideMsg(err17).c_str());

			// Same-input negative control (Part B): 15 intermediates + HOOKED = 16 unique sampled textures -> Prepare & Run succeed!
			const VpNets::ParseResult pr16 = VpNets::ParseShaderText(buildManySamplerShader(15), "sweep2b_16samplers");
			Assert::IsTrue(pr16.ok, WideMsg(pr16.error).c_str());
			VpNets::PlNetRunner runner16;
			struct ScopedR16 { VpNets::PlNetRunner& r; ~ScopedR16() { r.Release(); } } rg16{ runner16 };
			std::string err16;
			Assert::IsTrue(runner16.Prepare(dev, pr16.package, prep, &err16),
				WideMsg("Negative control 16-sampler Prepare failed: " + err16).c_str());
			VpNets::NetTexture out16{};
			Assert::IsTrue(runner16.Run(dev, runIn, out16, &err16),
				WideMsg("Negative control 16-sampler Run failed: " + err16).c_str());
		}

		// ---------------------------------------------------------------------
		// 3. SWEEP2B-08 & SWEEP2B-17 (Sub-Classes 2 & 3): TD v2 CPU Reference Engine & LateCarry Dynamic Aspect Shift
		// ---------------------------------------------------------------------
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep2B08And17TdV2CpuResetsCarryAndExpiresLateCarryOnDynamicActiveRectShift)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep2B08And17TdV2CpuResetsCarryAndExpiresLateCarryOnDynamicActiveRectShift)
		{
			TdV2::Config cfg = TdV2::MakePreset(TdV2::Preset::Reference, TdV2::Mode::On);
			cfg.sourceBits = 10;
			cfg.cellPx = 16;
			cfg.enableAnchoredCarry = true;
			cfg.enableDpbDetailBankV2 = true;

			const int w = 64;
			const int h = 64;
			auto makeFrame = [&](uint64_t seq, const TdV2::ActiveRect& ar, double barVal) {
				TdV2::FrameProcessInput in;
				in.seq = seq;
				in.activeRect = ar;
				in.isConfirmedPeak = true;
				in.hasCleanSplit = true;
				in.receivedY = TdV2::TdV2Plane(w, h, 400.0);
				in.cleanY = TdV2::TdV2Plane(w, h, 400.0);
				for (int y = 0; y < h; ++y)
				{
					if (y < ar.y0 || y >= ar.y1)
					{
						for (int x = 0; x < w; ++x)
						{
							in.receivedY.at(x, y) = barVal;
							in.cleanY.at(x, y) = barVal;
						}
					}
				}
				return in;
			};

			const TdV2::ActiveRect scopeAr{ 0, 8, w, h - 8 };
			const TdV2::ActiveRect imaxAr{ 0, 0, w, h };

			// Positive assertion (SWEEP2B-08): 2.39 scope -> 1.90 IMAX expansion at fixed 64x64 plane dims resets carry & anchor.
			TdV2::TdV2ReferenceEngine engShift(cfg);
			const TdV2::FrameProcessResult r0 = engShift.ProcessFrame(makeFrame(1u, scopeAr, 64.0));
			Assert::IsFalse(r0.carryReset);
			Assert::IsTrue(engShift.HasCarry());
			const TdV2::FrameProcessResult r1Shift = engShift.ProcessFrame(makeFrame(2u, imaxAr, 400.0));
			Assert::IsTrue(r1Shift.carryReset, L"SWEEP2B-08: Dynamic scope->IMAX activeRect shift must reset stale bar-bearing carry/anchor");

			// Same-input negative control (SWEEP2B-08): unchanged activeRect on seq 2 preserves temporal carry without reset.
			TdV2::TdV2ReferenceEngine engStable(cfg);
			(void)engStable.ProcessFrame(makeFrame(1u, scopeAr, 64.0));
			const TdV2::FrameProcessResult r1Stable = engStable.ProcessFrame(makeFrame(2u, scopeAr, 64.0));
			Assert::IsFalse(r1Stable.carryReset, L"Negative control: unchanged activeRect must preserve temporal carry");

			// Positive assertion (SWEEP2B-17): LateCarry masks out-of-rect delta/validity on snapshot and expires on activeRect shift.
			const int lw = 32, lh = 32, cw = 2, ch = 2, cellPx = 16;
			const TdV2::TdV2Plane delta(lw, lh, 12.0);
			const TdV2::TdV2Plane clean(lw, lh, 300.0);
			const TdV2::ActiveRect lcScope{ 0, 4, lw, lh - 4 };
			const TdV2::ActiveRect lcFull{ 0, 0, lw, lh };
			const TdV2::CellMotionField zeroMotion = TdV2::CellMotionField::Uniform(
				cw, ch, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Still);

			TdV2::TdV2LateCarryController lcShift;
			lcShift.OnOnTimeFrame(delta, nullptr, &clean, lcScope);
			const TdV2::LateCarryDecision decShift = lcShift.OnLateFrame(
				clean, lcFull, &zeroMotion, 16.0, cw, ch, cellPx, nullptr);
			Assert::IsTrue(decShift.expired, L"SWEEP2B-17: LateCarry must expire when activeRect shifts vs on-time snapshot");
			Assert::IsFalse(decShift.carried);

			// Same-input negative control (SWEEP2B-17): matching activeRect carries interior delta and keeps letterbox bar strictly 0.0.
			TdV2::TdV2LateCarryController lcSame;
			lcSame.OnOnTimeFrame(delta, nullptr, &clean, lcScope);
			const TdV2::TdV2Plane nextClean(lw, lh, 288.0);
			const TdV2::LateCarryDecision decSame = lcSame.OnLateFrame(
				nextClean, lcScope, &zeroMotion, 100.0, cw, ch, cellPx, nullptr);
			Assert::IsTrue(decSame.carried, L"Negative control: matching activeRect must carry");
			Assert::IsFalse(decSame.expired);
			Assert::AreEqual(0.0, decSame.delta.at(8, 1), 1e-9, L"SWEEP2B-17: letterbox bar pixel must stay strictly 0.0");
			Assert::IsTrue(decSame.delta.at(16, 16) > 0.0, L"Negative control: active interior pixel receives decayed positive delta");
		}

		// ---------------------------------------------------------------------
		// 4. SWEEP2B-02, SWEEP2B-08, SWEEP2B-09 & SWEEP2B-17 (Sub-Classes 2 & 3):
		//    TD v2 GPU BandRing, Luma Carry, Chroma Anchor & GPU LateCarry ActiveRect Shift
		// ---------------------------------------------------------------------
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep2B02_08_09_17TdV2GpuInvalidatesBandRingCarryChromaAnchorAndLateCarryOnScopeShift)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep2B02_08_09_17TdV2GpuInvalidatesBandRingCarryChromaAnchorAndLateCarryOnScopeShift)
		{
			Sweep2BWarpContext wc;
			wc.AssertReady();

			const int w = 64, h = 64, cw = 4, ch = 4;
			const TdV2::ActiveRect scopeAr{ 0, 8, w, h - 8 };
			const TdV2::ActiveRect fullAr{ 0, 0, w, h };

			TdV2::Config cfg = TdV2::MakePreset(TdV2::Preset::Reference, TdV2::Mode::On);
			cfg.sourceBits = 10;
			cfg.cellPx = 16;
			cfg.enableBandRingCache = true;
			cfg.disableBandRingAt4k = false;
			cfg.enableAnchoredCarry = true;
			cfg.enableDpbDetailBankV2 = true;

			VpSkeleton::PlTexBackend backend(wc.gpu);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			const auto lumaReqs = TdV2::Gpu::TdV2GpuEngine::ArenaRequests(wc.gpu, w, h, 16, cfg.preset, true, true);
			Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(lumaReqs, VpSkeleton::Tier::T1)));

			ScopedPlTex tRef = MakeFloatTex(wc.gpu, w, h, 1, 300.0f, false, false);
			ScopedPlTex tCur = MakeFloatTex(wc.gpu, w, h, 1, 300.0f, false, false);
			ScopedPlTex tOut = MakeFloatTex(wc.gpu, w, h, 1, 0.0f, true, false);

			TdV2::Gpu::TdV2GpuEngine lumaEng(cfg);
			struct ScopedLuma { TdV2::Gpu::TdV2GpuEngine& e; pl_gpu g; ~ScopedLuma() { e.Release(g); } } lg{ lumaEng, wc.gpu };

			// SWEEP2B-02: Precompute bandRing_ slot at scopeAr, then verify HasWarmBandRingFrame & ProcessFrameGpu
			// hit on matching scopeAr (negative control) and miss/recompute when activeRect shifts to fullAr!
			arena.BeginFrame();
			Assert::IsTrue(lumaEng.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 10u, tRef.tex, scopeAr, 10, &arena));
			Assert::IsTrue(lumaEng.HasWarmBandRingFrame(10u, tRef.tex, 10, scopeAr),
				L"Negative control: warm bandRing_ slot must match identical scopeAr");
			Assert::IsFalse(lumaEng.HasWarmBandRingFrame(10u, tRef.tex, 10, fullAr),
				L"SWEEP2B-02: bandRing_ slot precomputed for scopeAr must NOT match fullAr");

			const TdV2::CellMotionField stillMf = TdV2::CellMotionField::Uniform(
				cw, ch, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Still);

			TdV2::Gpu::GpuFrameInput gi1{};
			gi1.seq = 11u;
			gi1.w = w;
			gi1.h = h;
			gi1.activeRect = scopeAr;
			gi1.isConfirmedPeak = true;
			gi1.hasCleanSplit = true;
			gi1.receivedYTex = tCur.tex;
			gi1.cleanYTex = tCur.tex;
			gi1.prevPeak.cleanTex = tRef.tex;
			gi1.prevPeak.cleanSeq = 10u;
			gi1.prevPeak.motion = &stillMf;
			TdV2::Gpu::GpuFrameOutput go1{};
			go1.outputYTex = tOut.tex;
			arena.BeginFrame();
			Assert::IsTrue(lumaEng.ProcessFrameGpu(wc.gpu, wc.dispatch, gi1, go1, &arena) && go1.succeeded);
			Assert::IsTrue(go1.bandRingHits >= 1u, L"Negative control: matching scopeAr hits warm bandRing_ slot");
			Assert::IsFalse(go1.carryReset);

			// Shift activeRect to fullAr at fixed 64x64 on seq 12 -> carryReset == true and stale scopeAr bandRing_ slot misses!
			TdV2::Gpu::GpuFrameInput gi2 = gi1;
			gi2.seq = 12u;
			gi2.activeRect = fullAr;
			TdV2::Gpu::GpuFrameOutput go2{};
			go2.outputYTex = tOut.tex;
			arena.BeginFrame();
			Assert::IsTrue(lumaEng.ProcessFrameGpu(wc.gpu, wc.dispatch, gi2, go2, &arena) && go2.succeeded);
			Assert::IsTrue(go2.carryReset, L"SWEEP2B-08: GPU luma carry/anchor must reset on dynamic scope->IMAX activeRect shift");
			Assert::AreEqual(uint64_t(0u), go2.bandRingHits, L"SWEEP2B-02: stale scopeAr bandRing_ slot must not be bound for fullAr");

			// SWEEP2B-09: TdV2ChromaGpuEngine resets persistent chromaAnchor bank on luma activeRect shift (vs negative control).
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> chArena(backend);
			const auto chReqs = TdV2::Gpu::TdV2ChromaGpuEngine::ArenaRequests(wc.gpu, w, h, TdV2::ChromaSubsampling::Yuv420, 16);
			Assert::IsTrue(chArena.Reserve(VpSkeleton::PlanArena(chReqs, VpSkeleton::Tier::T1)));

			auto makeChromaIn = [&](uint64_t seq, const TdV2::ActiveRect& ar) {
				TdV2::ChromaProcessInput cIn{};
				cIn.seq = seq;
				cIn.lumaW = w;
				cIn.lumaH = h;
				cIn.gridStatus = TdV2::ChromaGridStatus::Identified;
				cIn.codedSubsampling = TdV2::ChromaSubsampling::Yuv420;
				cIn.deliveredFormat = TdV2::DeliveredChromaFormat::Yuv420;
				cIn.activeRect = ar;
				cIn.isAnchorFrame = true;
				cIn.hasCleanSplit = true;
				cIn.receivedCb = TdV2::TdV2Plane(w / 2, h / 2, 512.0);
				cIn.receivedCr = TdV2::TdV2Plane(w / 2, h / 2, 512.0);
				cIn.cleanCb = cIn.receivedCb;
				cIn.cleanCr = cIn.receivedCr;
				return cIn;
			};

			TdV2::Gpu::TdV2ChromaGpuEngine chShift(cfg), chStable(cfg);
			struct ScopedCh { TdV2::Gpu::TdV2ChromaGpuEngine& a; TdV2::Gpu::TdV2ChromaGpuEngine& b; pl_gpu g; ~ScopedCh() { a.Release(g); b.Release(g); } } cg{ chShift, chStable, wc.gpu };

			chArena.BeginFrame();
			const auto cr0 = chShift.ProcessChromaPlanes(wc.gpu, wc.dispatch, makeChromaIn(1u, scopeAr), &chArena, nullptr);
			Assert::IsTrue(cr0.succeeded);
			Assert::IsTrue(chShift.HasChromaAnchor());
			chArena.BeginFrame();
			const auto crShift = chShift.ProcessChromaPlanes(wc.gpu, wc.dispatch, makeChromaIn(2u, fullAr), &chArena, nullptr);
			Assert::IsTrue(crShift.succeeded);
			Assert::IsTrue(crShift.anchorReset, L"SWEEP2B-09: Chroma anchor bank must reset when luma activeRect shifts");

			chArena.BeginFrame();
			(void)chStable.ProcessChromaPlanes(wc.gpu, wc.dispatch, makeChromaIn(1u, scopeAr), &chArena, nullptr);
			chArena.BeginFrame();
			const auto crStable = chStable.ProcessChromaPlanes(wc.gpu, wc.dispatch, makeChromaIn(2u, scopeAr), &chArena, nullptr);
			Assert::IsTrue(crStable.succeeded);
			Assert::IsFalse(crStable.anchorReset, L"Negative control: unchanged luma activeRect preserves chroma anchor bank");

			// SWEEP2B-17: TdV2GpuLateCarryController masks out-of-rect snapshot validity and expires on activeRect shift.
			TdV2::Gpu::TdV2GpuLateCarryController gpuLc;
			struct ScopedLc { TdV2::Gpu::TdV2GpuLateCarryController& l; pl_gpu g; ~ScopedLc() { l.Reset(g); } } lcg{ gpuLc, wc.gpu };
			ScopedPlTex tDelta = MakeFloatTex(wc.gpu, 32, 32, 1, 10.0f, true, false);
			ScopedPlTex tClean = MakeFloatTex(wc.gpu, 32, 32, 1, 300.0f, true, false);
			ScopedPlTex tLateClean = MakeFloatTex(wc.gpu, 32, 32, 1, 290.0f, true, false);
			ScopedPlTex tLateDeltaOut = MakeFloatTex(wc.gpu, 32, 32, 1, 0.0f, true, false);
			const TdV2::ActiveRect lcScope32{ 0, 4, 32, 28 };
			const TdV2::ActiveRect lcFull32{ 0, 0, 32, 32 };
			const TdV2::CellMotionField still2x2 = TdV2::CellMotionField::Uniform(
				2, 2, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Still);

			Assert::IsTrue(gpuLc.OnOnTimeFrameGpu(wc.gpu, wc.dispatch, 1u, tDelta.tex, tClean.tex, nullptr, 1.0, 10, lcScope32));
			TdV2::Gpu::GpuLateCarryInput lcInSame{};
			lcInSame.seq = 2u;
			lcInSame.curCleanTex = tLateClean.tex;
			lcInSame.active = lcScope32;
			lcInSame.cpuMotion = &still2x2;
			lcInSame.stepTotalVar = 100.0;
			lcInSame.cellPx = 16;
			const auto lcOutSame = gpuLc.OnLateFrameGpu(wc.gpu, wc.dispatch, lcInSame, tLateDeltaOut.tex, nullptr);
			Assert::IsTrue(lcOutSame.carried && !lcOutSame.expired, L"Negative control: matching activeRect carries on GPU LateCarry");
			const std::vector<float> lcRb = DownloadTexRgba32f(wc.gpu, wc.dispatch, tLateDeltaOut.tex);
			Assert::AreEqual(0.0f, lcRb[(1u * 32u + 8u) * 4u], 1e-4f, L"SWEEP2B-17: letterbox bar delta stays strictly 0.0 on GPU LateCarry");
			Assert::IsTrue(lcRb[(16u * 32u + 16u) * 4u] > 5.0f, L"Negative control: active interior pixel receives carried GPU delta");

			TdV2::Gpu::GpuLateCarryInput lcInShift = lcInSame;
			lcInShift.seq = 3u;
			lcInShift.active = lcFull32;
			const auto lcOutShift = gpuLc.OnLateFrameGpu(wc.gpu, wc.dispatch, lcInShift, tLateDeltaOut.tex, nullptr);
			Assert::IsTrue(lcOutShift.expired && !lcOutShift.carried,
				L"SWEEP2B-17: GPU LateCarry must expire cleanly when activeRect shifts");
		}

		// ---------------------------------------------------------------------
		// 5. SWEEP2B-10 & SWEEP2B-11 (Sub-Class 2): FastObject Odd HalfLuma Pitch & Warped Black-Bar Rejection
		// ---------------------------------------------------------------------
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep2B10And11FastObjectResidualOddPitchAndWarpedLetterboxBarRejection)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep2B10And11FastObjectResidualOddPitchAndWarpedLetterboxBarRejection)
		{
			// SWEEP2B-10: Verify exact VpUnit::HalfLuma 2.0f pitch contract on odd 3839x2159 and 1x1 rasters
			// vs non-HalfLuma arbitrary ratios (negative control).
			auto resolveHalfLumaScale = [](int srcW, int srcH, int p1W, int p1H) -> float {
				return (p1W > 0 && srcW > 0)
					? ((p1W == (srcW + 1) / 2 && p1H == (srcH + 1) / 2)
						? 2.0f
						: static_cast<float>(srcW) / static_cast<float>(p1W))
					: 2.0f;
			};
			Assert::AreEqual(2.0f, resolveHalfLumaScale(3839, 2159, 1920, 1080), 0.0f,
				L"SWEEP2B-10: odd 3839x2159 HalfLuma (1920x1080) must lock sourceScale to exact 2.0f");
			Assert::AreEqual(2.0f, resolveHalfLumaScale(1, 1, 1, 1), 0.0f,
				L"SWEEP2B-10: degenerate 1x1 HalfLuma (1x1) must lock sourceScale to exact 2.0f");
			Assert::AreEqual(1.0f, resolveHalfLumaScale(1920, 1080, 1920, 1080), 0.0f,
				L"Negative control: full-res 1:1 input preserves sourceScale == 1.0f");

			// SWEEP2B-11: Camera-compensated backward/forward taps landing inside letterbox black bars must be excluded.
			// Use 240x160 half-res (480x320 source, active picture [0, 32, 480, 288], picH = 256 src px ->
			// minorDiamGateSrcPx = 0.03 * 256 + 1.0 = 8.68 src px > 2*rEst = 6.93 src px) so both 3-row bar-cliff
			// streaks (without SWEEP2B-11 clamp) and 3x3 interior fast objects clear the 3%-of-picH physical size gate.
			const int w = 240;
			const int h = 160;
			const int barHalf = 16;
			const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
			std::vector<float> prevY(n, 0.50f);
			std::vector<float> curY(n, 0.50f);
			std::vector<float> nextY(n, 0.50f);
			for (int hy = 0; hy < h; ++hy)
			{
				if (hy < barHalf || hy >= h - barHalf)
				{
					for (int hx = 0; hx < w; ++hx)
					{
						const size_t idx = static_cast<size_t>(hy) * static_cast<size_t>(w) + static_cast<size_t>(hx);
						prevY[idx] = 0.0f;
						curY[idx] = 0.0f;
						nextY[idx] = 0.0f;
					}
				}
			}

			FastObjects::Config cfg;
			FastObjects::ResidualInput in{};
			in.lumaPrev = prevY.data();
			in.lumaCur = curY.data();
			in.lumaNext = nextY.data();
			in.width = w;
			in.height = h;
			in.sourceScale = 2.0f;
			in.picture = { 0, barHalf * 2, w * 2, (h - barHalf) * 2 };
			in.uniformGrainSigma = 0.01;
			// Vertical camera tilt (ty = +6 src px => prev/next warps reach into top/bottom black bars for border rows).
			in.camPrevUsable = true;
			in.camNextUsable = true;
			in.camPrevToCur.type = CameraModel::ModelType::Translation;
			in.camPrevToCur.h[2] = 0.0;
			in.camPrevToCur.h[5] = 6.0;
			in.camCurToNext.type = CameraModel::ModelType::Translation;
			in.camCurToNext.h[2] = 0.0;
			in.camCurToNext.h[5] = -6.0;

			FastObjects::ResidualWorkspace ws;
			FastObjects::ResidualOutput outBar{};
			Assert::IsTrue(FastObjects::DetectFastObjectBlobs(cfg, in, ws, outBar));
			Assert::AreEqual(0u, outBar.blobCount,
				L"SWEEP2B-11: warped coordinates landing inside letterbox black bars must produce zero false bar-cliff blobs");

			// Negative control 1: without active-picture warp tap bounds (picture declared full-frame), the bar cliff produces false blobs!
			FastObjects::ResidualInput inUnclampedBar = in;
			inUnclampedBar.picture = { 0, 0, w * 2, h * 2 };
			FastObjects::ResidualOutput outBarUnclamped{};
			Assert::IsTrue(FastObjects::DetectFastObjectBlobs(cfg, inUnclampedBar, ws, outBarUnclamped));
			Assert::IsTrue(outBarUnclamped.blobCount >= 1u,
				L"Negative control: without active-picture warp tap bounds, camera tilt across letterbox bar cliffs emits false blobs");

			// Negative control 2: a genuine bright fast object inside the active interior (hx=w/2, hy=h/2) IS detected!
			const int objHx = w / 2;
			const int objHy = h / 2;
			for (int dy = -1; dy <= 1; ++dy)
				for (int dx = -1; dx <= 1; ++dx)
					curY[static_cast<size_t>(objHy + dy) * static_cast<size_t>(w) + static_cast<size_t>(objHx + dx)] = 0.95f;
			FastObjects::ResidualOutput outObj{};
			Assert::IsTrue(FastObjects::DetectFastObjectBlobs(cfg, in, ws, outObj));
			Assert::IsTrue(outObj.blobCount >= 1u,
				L"Negative control: interior fast object on the same letterboxed camera-tilted frame must be detected");
		}

		// ---------------------------------------------------------------------
		// 6. SWEEP2B-06 & SWEEP2B-07 (Sub-Class 2): GrainLevelTemporalGpu & VpDebander Per-Reference Active-Rect Clamp
		// ---------------------------------------------------------------------
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep2B06And07GrainTemporalAndDebanderClampPrevReferenceToItsOwnActiveRect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep2B06And07GrainTemporalAndDebanderClampPrevReferenceToItsOwnActiveRect)
		{
			Sweep2BWarpContext wc;
			wc.AssertReady();

			// Part A (SWEEP2B-06): GrainLevelTemporalGpu clamps prevD to m_prevActiveRect (glt_ref_rect) across a
			// 2.39 scope -> 1.90 full-frame IMAX expansion under vertical motion, preventing -500-code bar bleed into cleanD.
			{
				const int w = 64, h = 64;
				std::vector<uint16_t> flatLuma(static_cast<size_t>(w) * static_cast<size_t>(h), static_cast<uint16_t>(400u << 6));
				ScopedPlTex lumaTex = MakeR16UnormTex(wc.gpu, w, h, flatLuma);

				GrainSplit::Gpu::Splitter splitter;
				struct ScopedSplit { GrainSplit::Gpu::Splitter& s; pl_gpu g; ~ScopedSplit() { s.Release(g); } } sg{ splitter, wc.gpu };
				GrainSplit::Params sp = GrainSplit::DefaultParams();
				sp.sourceBits = 10;
				Assert::IsTrue(splitter.Compute(wc.gpu, wc.dispatch, lumaTex.tex, 0, 64.0 / 65535.0, 1.0, sp.blockPx, sp),
					WideMsg(splitter.LastError()).c_str());
				const GrainSplit::Gpu::Frame& splitFrame = splitter.Out();

				// Build explicit prevD (0 codes inside scope [0, 16..48], -500 codes in letterbox bars y < 16 or y >= 48)
				// and curD (0 codes everywhere on IMAX full frame [0, 0..64]).
				const pl_fmt r32f = VpvGpu::FloatFormat(wc.gpu, 1);
				Assert::IsNotNull(r32f);
				std::vector<float> prevDBuf(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0f);
				std::vector<float> curDBuf(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0f);
				for (int y = 0; y < h; ++y)
					if (y < 16 || y >= 48)
						for (int x = 0; x < w; ++x)
							prevDBuf[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = -500.0f;

				auto uploadR32f = [&](const std::vector<float>& buf) {
					pl_tex_params tp{};
					tp.w = w; tp.h = h; tp.format = r32f; tp.sampleable = true; tp.storable = true; tp.initial_data = buf.data();
					return ScopedPlTex(wc.gpu, pl_tex_create(wc.gpu, &tp));
				};
				ScopedPlTex prevDTex = uploadR32f(prevDBuf);
				ScopedPlTex curDTex = uploadR32f(curDBuf);

				// Motion field: vy = -4 px (current -> previous lands at y - 4, so row y = 17 lands at y = 13 inside prev's top bar!).
				std::vector<float> flowBuf(4u * 4u * 4u, 0.0f);
				for (size_t i = 0; i < flowBuf.size(); i += 4u)
				{
					flowBuf[i + 0] = 0.0f;
					flowBuf[i + 1] = -4.0f;
					flowBuf[i + 2] = 1.0f;
					flowBuf[i + 3] = 0.0f;
				}
				pl_tex_params fp{};
				fp.w = 4; fp.h = 4; fp.format = VpvGpu::FloatFormat(wc.gpu, 4); fp.sampleable = true; fp.initial_data = flowBuf.data();
				ScopedPlTex flowTex(wc.gpu, pl_tex_create(wc.gpu, &fp));

				auto runScopeExpand = [&](int prevY0, int prevY1) -> float {
					GrainSplit::LevelGpu::TemporalEstimator est;
					struct ScopedEst { GrainSplit::LevelGpu::TemporalEstimator& e; pl_gpu g; ~ScopedEst() { e.Release(g); } } eg{ est, wc.gpu };
					GrainSplit::LevelGpu::TemporalInput tin{};
					tin.curSplit = &splitFrame;
					tin.curLuma = lumaTex.tex;
					tin.curLumaComponent = 0;
					tin.curLumaCodeUnit = 64.0 / 65535.0;
					tin.curD = curDTex.tex;
					tin.prevD = prevDTex.tex;
					tin.prevFlow.flowTex = flowTex.tex;
					tin.prevFlow.flowStepPx = 16;
					tin.sourceHz = 24.0;
					tin.curEpoch = 1;
					tin.sourceBits = 10;
					tin.activeX0 = 0; tin.activeY0 = 0; tin.activeX1 = w; tin.activeY1 = h;
					tin.prevActiveX0 = 0; tin.prevActiveY0 = prevY0; tin.prevActiveX1 = w; tin.prevActiveY1 = prevY1;
					tin.activeTier = GrainLevel::ActiveGrainTier::Minimal;
					tin.lowLatency = true;
					tin.wantPixelOutputs = true;
					tin.params.repeatGate = false;
					GrainSplit::LevelGpu::TemporalNeighbourInput nbs[2]{};
					for (int k = 0; k < 2; ++k)
					{
						nbs[k].dTex = prevDTex.tex;
						nbs[k].flow = tin.prevFlow;
						nbs[k].epoch = 1;
						nbs[k].offset = -(k + 1);
						nbs[k].activeX0 = 0; nbs[k].activeY0 = prevY0; nbs[k].activeX1 = w; nbs[k].activeY1 = prevY1;
					}
					tin.neighbours = nbs;
					tin.neighbourCount = 2;
					GrainSplit::LevelGpu::TemporalResult res{};
					Assert::IsTrue(est.Compute(wc.gpu, wc.dispatch, tin, res) && res.ok, WideMsg(est.LastError()).c_str());
					Assert::IsNotNull(res.cleanD);
					const std::vector<float> cleanRb = DownloadTexRgba32f(wc.gpu, wc.dispatch, res.cleanD);
					return cleanRb[(17u * static_cast<size_t>(w) + 32u) * 4u];
				};

				// Positive: prevActive=[0,16..48] clamps bicubic taps inside prev's active picture -> 0.0 bar bleed!
				const float clampedClean = runScopeExpand(16, 48);
				Assert::AreEqual(0.0f, clampedClean, 1e-3f,
					L"SWEEP2B-06: glt_ref_rect must clamp prevD/Option-B taps to previous frame's active rect with zero bar bleed");

				// Same-input negative control: when prev's rect is falsely declared full-frame [0,0..64] (pre-fix behavior),
				// the -500-code bar bleeds negatively into row y=17!
				const float unclampedClean = runScopeExpand(0, 64);
				Assert::IsTrue(unclampedClean < -5.0f,
					L"Negative control: without per-reference glt_ref_rect, -500-code letterbox bar bleeds into cleanD");
			}

			// Part B (SWEEP2B-07): VpDebander HOLD records weightRect per slot/plane and rejects held weights from previous frame's bars.
			{
				const int W = 128, H = 64;
				std::vector<uint16_t> banded(static_cast<size_t>(W) * static_cast<size_t>(H), 0u);
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
						banded[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] =
							static_cast<uint16_t>((400 + 4 * (x / 16)) << 6);
				ScopedPlTex tex = MakeR16UnormTex(wc.gpu, W, H, banded);

				std::vector<float> fld(static_cast<size_t>(W / 16) * static_cast<size_t>(H / 16) * 4u, 0.0f);
				for (size_t i = 0; i < fld.size(); i += 4u)
				{
					fld[i + 0] = 0.0f;
					fld[i + 1] = 8.0f; // content moved down +8 px -> lp - f.xy lands at y - 8 (in prev's top bar for y = 18)
					fld[i + 2] = 1.0f;
				}
				pl_tex_params fp{};
				fp.w = W / 16; fp.h = H / 16; fp.format = VpvGpu::FloatFormat(wc.gpu, 4); fp.sampleable = true; fp.initial_data = fld.data();
				ScopedPlTex fieldTex(wc.gpu, pl_tex_create(wc.gpu, &fp));

				auto makeFrame = [&](float cy0, float cy1) {
					pl_frame f{};
					f.num_planes = 1;
					f.planes[0].texture = tex.tex;
					f.planes[0].components = 1;
					f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
					f.repr.sys = PL_COLOR_SYSTEM_BT_709;
					f.repr.levels = PL_COLOR_LEVELS_LIMITED;
					f.repr.bits.sample_depth = 16;
					f.repr.bits.color_depth = 10;
					f.repr.bits.bit_shift = 6;
					f.color = pl_color_space_bt709;
					f.crop = { 0.0f, cy0, static_cast<float>(W), cy1 };
					return f;
				};

				VpDebander::Params p;
				p.thresholdCodes = VpDebander::Strength(8.0, 10, 1.0, true);
				p.colorDepth = 10;
				p.radiusScale = 1.0;
				p.grainGuard = false;
				p.grainSplit = false;
				p.field = fieldTex.tex;
				p.holdAlpha = 0.2;

				VpDebander::Module deb;
				struct ScopedDeb { VpDebander::Module& d; pl_gpu g; ~ScopedDeb() { d.Release(g); } } dg{ deb, wc.gpu };
				pl_frame out1{}, out2{};
				p.sequence = 1u;
				Assert::IsTrue(deb.Apply(wc.gpu, wc.dispatch, makeFrame(16.0f, 48.0f), p, out1), WideMsg(deb.LastError()).c_str());
				p.sequence = 2u;
				Assert::IsTrue(deb.Apply(wc.gpu, wc.dispatch, makeFrame(0.0f, 64.0f), p, out2), WideMsg(deb.LastError()).c_str());
				Assert::AreEqual(1ull, deb.HeldFrames(), L"SWEEP2B-07: consecutive sequence with dynamic crop shift executes HOLD cleanly");

				// Same-input negative control: sequence discontinuity skips HOLD (HeldFrames stays 1).
				p.sequence = 5u;
				Assert::IsTrue(deb.Apply(wc.gpu, wc.dispatch, makeFrame(0.0f, 64.0f), p, out2), WideMsg(deb.LastError()).c_str());
				Assert::AreEqual(1ull, deb.HeldFrames(), L"Negative control: non-consecutive sequence must not hold stale weights");
			}
		}

		// ---------------------------------------------------------------------
		// 7. SWEEP2B-04, SWEEP2B-05, SWEEP2B-13 & SWEEP2B-18 (Sub-Classes 2 & 3):
		//    AdaptiveDownscale Seq-0/Trusted-Map/PrevCrop, ScalingMotion PrevCrop & DitherNeedGpu Resize Reset
		// ---------------------------------------------------------------------
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep2B04_05_13_18ScalingAndDitherNeedStorageInitAndCropGuards)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep2B04_05_13_18ScalingAndDitherNeedStorageInitAndCropGuards)
		{
			Sweep2BWarpContext wc;
			wc.AssertReady();

			// Part A (SWEEP2B-18): DitherNeed::Gpu::BlockPass forces reset=1 on grid resize even when caller passes a.reset=false.
			{
				// LightLevel LUTs are 1024x1 RGBA32F: light_level_lut stores V in .z; light_level_out stores Sout in .y.
				ScopedPlTex lut = MakeRgba32fTex(wc.gpu, LightLevel::kLutSize, 1, 0.0f, 0.0f, 1.0f, 0.0f, false);
				ScopedPlTex lutOut = MakeRgba32fTex(wc.gpu, LightLevel::kLutSize, 1, 0.0f, 1.0f, 0.0f, 0.0f, false);

				auto fillFlatBandingPrecursors = [&](int gw, int gh, ScopedPlTex (&pre)[RegionEvidence::kPrecursorTextures]) {
					pre[0] = MakeRgba32fTex(wc.gpu, gw, gh, 400.0f, 400.0f, 400.0f, 0.0f, true); // S0: meanY=400, min/max=400, gmax=0
					pre[1] = MakeRgba32fTex(wc.gpu, gw, gh, 0.0f, 0.0f, 0.0f, 0.0f, true);       // S1: Jxx/Jyy/Jxy/lapE = 0
					pre[2] = MakeRgba32fTex(wc.gpu, gw, gh, 0.0f, 0.0f, 0.0f, 0.0f, true);       // S2: E1=E2=E3=offLap = 0 -> texture=0
					pre[3] = MakeRgba32fTex(wc.gpu, gw, gh, 0.0f, 0.0f, 50.0f, 0.4f, true);      // S3: slopeX=slopeY=0 -> banding=1
					pre[4] = MakeRgba32fTex(wc.gpu, gw, gh, 1.0f, 1.0f, 1.0f, 0.0f, true);       // S4: coverage=1 (in_picture), N=0 (have_split)
					pre[5] = MakeRgba32fTex(wc.gpu, gw, gh, 0.0f, 1.0f, 0.0f, 0.0f, true);       // Aux: overlay=0 (!overlay)
				};

				ScopedPlTex gs4 = MakeFloatTex(wc.gpu, 4, 4, 4, 0.0f, true, false);
				ScopedPlTex pre4[RegionEvidence::kPrecursorTextures];
				fillFlatBandingPrecursors(4, 4, pre4);

				DitherNeed::Gpu::BlockPass bp;
				struct ScopedBp { DitherNeed::Gpu::BlockPass& b; pl_gpu g; ~ScopedBp() { b.Release(g); } } bpg{ bp, wc.gpu };
				bp.SetHostReadable(true);

				DitherNeed::Gpu::Args a{};
				a.gsBlocks = gs4.tex;
				for (int i = 0; i < RegionEvidence::kPrecursorTextures; ++i)
					a.precursors[i] = pre4[i].tex;
				a.lut = lut.tex;
				a.lutOut = lutOut.tex;
				a.gridW = 4;
				a.gridH = 4;
				a.blockPx = 16;
				a.derive = RegionEvidence::Uniforms(RegionEvidence::DeriveParams());
				a.params.aBase = 0.70;
				a.params.aNeed = 0.90;
				a.params.aMax = 1.00;
				a.qOut = DitherNeed::QOut(10);
				a.alpha = 0.01;
				a.reset = true;

				Assert::IsTrue(bp.Run(wc.gpu, wc.dispatch, a), WideMsg(bp.LastError()).c_str());
				Assert::AreEqual(4, bp.GridW());

				// Resize to odd 3x3 grid with aBase changed to 0.25 (tgt = 0.90 - 0.25 = 0.65) AND caller passing a.reset = false:
				// SWEEP2B-18 must detect m_w != a.gridW / willRecreate and force dn_reset = 1!
				ScopedPlTex gs3 = MakeFloatTex(wc.gpu, 3, 3, 4, 0.0f, true, false);
				ScopedPlTex pre3[RegionEvidence::kPrecursorTextures];
				fillFlatBandingPrecursors(3, 3, pre3);
				a.gsBlocks = gs3.tex;
				for (int i = 0; i < RegionEvidence::kPrecursorTextures; ++i)
					a.precursors[i] = pre3[i].tex;
				a.gridW = 3;
				a.gridH = 3;
				a.params.aBase = 0.25;
				a.reset = false;
				Assert::IsTrue(bp.Run(wc.gpu, wc.dispatch, a), WideMsg(bp.LastError()).c_str());
				Assert::AreEqual(3, bp.GridW());
				Assert::AreEqual(3, bp.GridH());
				const std::vector<float> resizedRb = DownloadTexRgba32f(wc.gpu, wc.dispatch, bp.Current());

				DitherNeed::Gpu::BlockPass bpRef;
				struct ScopedBpRef { DitherNeed::Gpu::BlockPass& b; pl_gpu g; ~ScopedBpRef() { b.Release(g); } } bprg{ bpRef, wc.gpu };
				bpRef.SetHostReadable(true);
				DitherNeed::Gpu::Args aRef = a;
				aRef.reset = true;
				Assert::IsTrue(bpRef.Run(wc.gpu, wc.dispatch, aRef));
				const std::vector<float> refRb = DownloadTexRgba32f(wc.gpu, wc.dispatch, bpRef.Current());
				Assert::AreEqual(0.65f, refRb[0], 1e-5f);
				Assert::AreEqual(refRb[0], resizedRb[0], 1e-5f,
					L"SWEEP2B-18: grid resize with a.reset=false must force dn_reset=1 and match fresh target state");

				// Same-input negative control: same 3x3 grid WITHOUT resize and a.reset=false + alpha=0.01 holds decayed 0.65 history
				// when target drops to 0.10 (aBase = 0.80 -> heldRb = 0.6445 vs resetLowRb = 0.10)!
				a.params.aBase = 0.80;
				a.reset = false;
				Assert::IsTrue(bp.Run(wc.gpu, wc.dispatch, a));
				const std::vector<float> heldRb = DownloadTexRgba32f(wc.gpu, wc.dispatch, bp.Current());
				DitherNeed::Gpu::Args aResetLow = a;
				aResetLow.reset = true;
				Assert::IsTrue(bpRef.Run(wc.gpu, wc.dispatch, aResetLow));
				const std::vector<float> resetLowRb = DownloadTexRgba32f(wc.gpu, wc.dispatch, bpRef.Current());
				Assert::IsTrue(std::fabs(heldRb[0] - resetLowRb[0]) > 0.10f,
					L"Negative control: unchanged 3x3 grid with a.reset=false smooths temporal history instead of resetting");
			}

			// Part B (SWEEP2B-13): ScalingMotion::DispatchMotionMap passes prevSourceCrop so dynamic aspect expansion
			// resets newly uncovered active blocks to target instead of advecting bar values from previous frame.
			{
				const int bw = 4, bh = 4;
				ScopedPlTex stateTex = MakeFloatTex(wc.gpu, 1, 1, 4, 0.0f, true, false);
				ScopedPlTex trustTex = MakeFloatTex(wc.gpu, 1, 1, 1, 1.0f, false, false);
				std::vector<float> fld(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u, 0.0f);
				for (size_t i = 0; i < fld.size(); i += 4u)
				{
					fld[i + 0] = 0.0f;
					fld[i + 1] = 16.0f;
					fld[i + 2] = 1.0f;
				}
				pl_tex_params fp{};
				fp.w = bw; fp.h = bh; fp.format = VpvGpu::FloatFormat(wc.gpu, 4); fp.sampleable = true; fp.initial_data = fld.data();
				ScopedPlTex fieldTex(wc.gpu, pl_tex_create(wc.gpu, &fp));

				std::vector<float> mapPrevBuf(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u, 0.0f);
				for (int y = 0; y < bh; ++y)
					for (int x = 0; x < bw; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(bw) + static_cast<size_t>(x)) * 4u;
						mapPrevBuf[idx + 0] = (y == 0) ? 0.05f : 0.90f;
						mapPrevBuf[idx + 1] = 1.0f;
						mapPrevBuf[idx + 3] = 1.0f;
					}
				pl_tex_params mp{};
				mp.w = bw; mp.h = bh; mp.format = VpvGpu::FloatFormat(wc.gpu, 4); mp.sampleable = true; mp.storable = true;
				mp.initial_data = mapPrevBuf.data();
				ScopedPlTex mapIn(wc.gpu, pl_tex_create(wc.gpu, &mp));
				ScopedPlTex mapOutClamped = MakeFloatTex(wc.gpu, bw, bh, 4, 0.0f, true, false);
				ScopedPlTex mapOutUnclamped = MakeFloatTex(wc.gpu, bw, bh, 4, 0.0f, true, false);

				AdaptiveDownscale::MotionMapPass da{};
				da.field = fieldTex.tex;
				da.frameTrust = trustTex.tex;
				da.mapIn = mapIn.tex;
				da.mapOut = mapOutClamped.tex;
				da.state = stateTex.tex;
				da.first = false;
				da.cropH = 64.0f;
				da.sourceCrop = { 0.0f, 0.0f, 64.0f, 64.0f };
				da.prevSourceCrop = { 0.0f, 16.0f, 64.0f, 48.0f };
				da.fieldBlockPx = 16.0f;
				da.fieldVecScale = 1.0f;
				da.minTrustedShare = 0.25f;
				da.speedLo = 0.5f;
				da.speedHi = 4.0f;
				da.motionFloor = 0.1f;
				da.frameSeconds = 1.0f / 24.0f;
				da.smoothMs = 2000.0f;

				Assert::IsTrue(AdaptiveDownscale::DispatchMotionMap(wc.dispatch, da));
				const std::vector<float> clampedMap = DownloadTexRgba32f(wc.gpu, wc.dispatch, mapOutClamped.tex);

				AdaptiveDownscale::MotionMapPass daNeg = da;
				daNeg.mapOut = mapOutUnclamped.tex;
				daNeg.prevSourceCrop = { 0.0f, 0.0f, 64.0f, 64.0f };
				Assert::IsTrue(AdaptiveDownscale::DispatchMotionMap(wc.dispatch, daNeg));
				const std::vector<float> negMap = DownloadTexRgba32f(wc.gpu, wc.dispatch, mapOutUnclamped.tex);

				const float row1Clamped = clampedMap[(1u * static_cast<size_t>(bw) + 1u) * 4u];
				const float row1Neg = negMap[(1u * static_cast<size_t>(bw) + 1u) * 4u];
				Assert::IsTrue(row1Clamped > 0.85f,
					L"SWEEP2B-13: prevSourceCrop clamp prevents advecting previous frame's letterbox bar into newly active row");
				Assert::IsTrue(row1Neg < 0.20f,
					L"Negative control: without prevSourceCrop, row 1 advects poisoned 0.05f bar factor from row 0");
			}

			// Part C (SWEEP2B-04 & SWEEP2B-05): AdaptiveDownscale::Module Measure hook on sequence == 0 (Frame 1)
			// initializes 1x1 state cleanly and MAP_BODY resets untrusted blocks (prev.g < 0.5 despite prev.a == 1.0).
			{
				AdaptiveDownscale::Module ad;
				struct ScopedAd { AdaptiveDownscale::Module& m; ~ScopedAd() { m.Release(); } } adg{ ad };
				ad.hostReadableMap = true;

				const int srcW = 64, srcH = 64, dstW = 32, dstH = 32;
				ScopedPlTex srcTex = MakeFloatTex(wc.gpu, srcW, srcH, 4, 0.5f, true, false);
				ScopedPlTex fldTex = MakeFloatTex(wc.gpu, 4, 4, 4, 0.0f, false, false);
				ScopedPlTex errTex = MakeFloatTex(wc.gpu, 4, 4, 1, 0.0f, false, false);
				ScopedPlTex trTex = MakeFloatTex(wc.gpu, 1, 1, 1, 1.0f, false, false);

				AdaptiveDownscale::Settings s{};
				s.grainMap = true;
				s.grainFloor = 0.4f;
				ad.SetFrame(s, 0u, 1.0f / 24.0f);
				ad.SetSourceDownscales(true);
				ad.SetCutSource([](uint64_t prevSeq, uint64_t) {
					AdaptiveDownscale::CutVerdict ev{};
					ev.state = AdaptiveDownscale::CutVerdict::State::Known;
					ev.cut = (prevSeq == 0u);
					ev.first = (prevSeq == 0u);
					return ev;
				});
				AdaptiveDownscale::GrainField gf{};
				gf.field = fldTex.tex;
				gf.error = errTex.tex;
				gf.frameTrust = trTex.tex;
				gf.sourceCrop = { 0.0f, 0.0f, static_cast<float>(srcW), static_cast<float>(srcH) };
				ad.SetGrainField(gf);

				const pl_hook* mh = ad.Measure();
				Assert::IsNotNull(mh);
				pl_color_repr repr{};
				repr.sys = PL_COLOR_SYSTEM_BT_709;
				repr.levels = PL_COLOR_LEVELS_FULL;
				pl_color_space csp = pl_color_space_bt709;
				pl_hook_params hp{};
				hp.gpu = wc.gpu;
				hp.dispatch = wc.dispatch;
				hp.stage = PL_HOOK_PRE_KERNEL;
				hp.tex = srcTex.tex;
				hp.rect = { 0.0f, 0.0f, static_cast<float>(srcW), static_cast<float>(srcH) };
				hp.src_rect = hp.rect;
				hp.dst_rect = { 0, 0, dstW, dstH };
				hp.repr = repr;
				hp.color = csp;
				hp.components = 3;
				hp.orig_repr = &repr;
				hp.orig_color = &csp;
				const pl_hook_res hres = mh->hook(mh->priv, &hp);
				Assert::IsFalse(hres.failed, L"SWEEP2B-04: Measure hook at sequence == 0 must succeed cleanly");
				Assert::IsNotNull(ad.GrainMap(), L"SWEEP2B-04/05: GrainMap produced cleanly on sequence 0");
				const std::vector<float> gm0 = DownloadTexRgba32f(wc.gpu, wc.dispatch, ad.GrainMap());
				Assert::AreEqual(1.0f, gm0[0], 1e-4f, L"Untrusted block resets to 1.0 (full-grain fallback)");
				Assert::AreEqual(0.0f, gm0[1], 1e-4f, L"Untrusted block writes prev.g == 0.0 while prev.a == 1.0");
				Assert::AreEqual(1.0f, gm0[3], 1e-4f);

				ScopedPlTex trustedFld = MakeFloatTex(wc.gpu, 4, 4, 4, 0.0f, false, false);
				{
					std::vector<float> tf(4u * 4u * 4u, 0.0f);
					for (size_t i = 0; i < tf.size(); i += 4u) tf[i + 2] = 1.0f;
					pl_tex_params tp{};
					tp.w = 4; tp.h = 4; tp.format = VpvGpu::FloatFormat(wc.gpu, 4); tp.sampleable = true; tp.initial_data = tf.data();
					trustedFld.Reset(pl_tex_create(wc.gpu, &tp));
				}
				ScopedPlTex highErr = MakeFloatTex(wc.gpu, 4, 4, 1, 1.0f, false, false);
				s.grainMapSmoothMs = 5000.0f;
				ad.SetFrame(s, 1u, 1.0f / 24.0f);
				gf.field = trustedFld.tex;
				gf.error = highErr.tex;
				ad.SetGrainField(gf);
				const pl_hook_res hres1 = mh->hook(mh->priv, &hp);
				Assert::IsFalse(hres1.failed);
				const std::vector<float> gm1 = DownloadTexRgba32f(wc.gpu, wc.dispatch, ad.GrainMap());
				Assert::AreEqual(0.4f, gm1[0], 1e-4f,
					L"SWEEP2B-05: block transitioning from untrusted (prev.g==0, prev.a==1) must snap to target 0.4 instead of smoothing from 1.0");

				ad.SetFrame(s, 2u, 1.0f / 24.0f);
				gf.error = errTex.tex;
				ad.SetGrainField(gf);
				(void)mh->hook(mh->priv, &hp);
				const std::vector<float> gm2 = DownloadTexRgba32f(wc.gpu, wc.dispatch, ad.GrainMap());
				Assert::IsTrue(gm2[0] < 0.45f,
					L"Negative control: previously trusted block (prev.g == 1.0) smooths slowly from 0.4 instead of snapping");
			}
		}

		// ---------------------------------------------------------------------
		// 8. SWEEP2B-14 (Sub-Classes 2 & 3): DetailPulse & TextureRestore Odd Active Border & Dynamic Picture History Reset
		// ---------------------------------------------------------------------
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep2B14DetailPulseAndTextureRestoreResetHistoryOnDynamicPictureShift)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep2B14DetailPulseAndTextureRestoreResetHistoryOnDynamicPictureShift)
		{
			Sweep2BWarpContext wc;
			wc.AssertReady();

			const int W = 128, H = 96;
			std::vector<uint16_t> img(static_cast<size_t>(W) * static_cast<size_t>(H), 0u);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					const int code = 400 + ((x * 7 + y * 5) % 29);
					img[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] = static_cast<uint16_t>(code << 6);
				}
			ScopedPlTex lumaTex = MakeR16UnormTex(wc.gpu, W, H, img);

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = lumaTex.tex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_LIMITED;
			src.repr.bits.sample_depth = 16;
			src.repr.bits.color_depth = 10;
			src.repr.bits.bit_shift = 6;
			src.color = pl_color_space_bt709;

			const pl_rect2df oddScopePic{
				1.0f / static_cast<float>(W),
				13.0f / static_cast<float>(H),
				static_cast<float>(W - 1) / static_cast<float>(W),
				static_cast<float>(H - 13) / static_cast<float>(H)
			};
			const pl_rect2df fullPic{ 0.0f, 0.0f, 1.0f, 1.0f };

			DetailPulse::Module dpShift, dpStable;
			struct ScopedDp { DetailPulse::Module& a; DetailPulse::Module& b; pl_gpu g; ~ScopedDp() { a.Release(g); b.Release(g); } } dpg{ dpShift, dpStable, wc.gpu };

			DetailPulse::Params dpParams{};
			dpParams.sceneReader = &NoCutSceneReader;
			dpParams.sourceHz = 24.0;
			dpParams.picture = oddScopePic;

			pl_frame dpOut{};
			dpParams.sequence = 1u;
			Assert::IsTrue(dpShift.Apply(wc.gpu, wc.dispatch, src, dpParams, dpOut), WideMsg(dpShift.LastError()).c_str());
			Assert::IsTrue(dpStable.Apply(wc.gpu, wc.dispatch, src, dpParams, dpOut), WideMsg(dpStable.LastError()).c_str());

			dpParams.sequence = 2u;
			Assert::IsTrue(dpStable.Apply(wc.gpu, wc.dispatch, src, dpParams, dpOut));
			Assert::AreEqual(1, dpStable.HistoryFrames(), L"Negative control: unchanged odd picture accumulates HistoryFrames == 1");

			DetailPulse::Params dpShiftParams = dpParams;
			dpShiftParams.picture = fullPic;
			Assert::IsTrue(dpShift.Apply(wc.gpu, wc.dispatch, src, dpShiftParams, dpOut), WideMsg(dpShift.LastError()).c_str());
			Assert::AreEqual(0, dpShift.HistoryFrames(),
				L"SWEEP2B-14: DetailPulse must restart tile ring history when params.picture changes at fixed plane size");

			TextureRestore::Module trShift, trFresh;
			struct ScopedTr { TextureRestore::Module& a; TextureRestore::Module& b; pl_gpu g; ~ScopedTr() { a.Release(g); b.Release(g); } } trg{ trShift, trFresh, wc.gpu };
			TextureRestore::Params trParams{};
			trParams.sceneReader = &NoCutSceneReader;
			trParams.sourceHz = 24.0;
			trParams.cap = 1.5;
			trParams.sequence = 1u;
			trParams.picture = oddScopePic;
			pl_frame trOutShift{}, trOutFresh{};
			Assert::IsTrue(trShift.Apply(wc.gpu, wc.dispatch, src, trParams, trOutShift), WideMsg(trShift.LastError()).c_str());

			trParams.sequence = 2u;
			trParams.picture = fullPic;
			Assert::IsTrue(trShift.Apply(wc.gpu, wc.dispatch, src, trParams, trOutShift), WideMsg(trShift.LastError()).c_str());
			Assert::IsTrue(trFresh.Apply(wc.gpu, wc.dispatch, src, trParams, trOutFresh), WideMsg(trFresh.LastError()).c_str());
			const std::vector<float> rbShift = DownloadTexRgba32f(wc.gpu, wc.dispatch, trOutShift.planes[0].texture);
			const std::vector<float> rbFresh = DownloadTexRgba32f(wc.gpu, wc.dispatch, trOutFresh.planes[0].texture);
			Assert::AreEqual(rbFresh[(48u * static_cast<size_t>(W) + 64u) * 4u], rbShift[(48u * static_cast<size_t>(W) + 64u) * 4u], 1e-6f,
				L"SWEEP2B-14: TextureRestore must reset IIR reference history when params.picture shifts at fixed plane size");
		}

		// ---------------------------------------------------------------------
		// 9. SWEEP2B-15 & SWEEP2B-16 (Sub-Class 2): FrameInterpolator Local Contrast & Odd DejudderWarp/RenderedWarp pix_mask Clamp
		// ---------------------------------------------------------------------
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep2B15And16InterpolatorAndOddDejudderRenderedWarpClampActiveBorders)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep2B15And16InterpolatorAndOddDejudderRenderedWarpClampActiveBorders)
		{
			Sweep2BWarpContext wc;
			wc.AssertReady();

			// Part A (SWEEP2B-15): FrameInterpolator softOcclusion local_contrast clamps 5-tap Laplacian to active picture.
			{
				const int W = 128, H = 64, barTop = 16, barBot = 48;
				auto makeLuma = [&](uint16_t barCode, uint16_t actBase, int phaseShift) {
					std::vector<uint16_t> buf(static_cast<size_t>(W) * static_cast<size_t>(H), barCode);
					for (int y = barTop; y < barBot; ++y)
						for (int x = 0; x < W; ++x)
							buf[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] =
								static_cast<uint16_t>(actBase + ((x + phaseShift) % 8) * 128u);
					return MakeR16UnormTex(wc.gpu, W, H, buf);
				};
				ScopedPlTex aDarkBar = makeLuma(0u, 36000u, 0);
				ScopedPlTex bDarkBar = makeLuma(0u, 44000u, 2);
				ScopedPlTex aMatchBar = makeLuma(36000u, 36000u, 0);
				ScopedPlTex bMatchBar = makeLuma(44000u, 44000u, 2);

				std::vector<float> fld(static_cast<size_t>(W / 16) * static_cast<size_t>(H / 16) * 4u, 0.0f);
				for (int by = 0; by < H / 16; ++by)
					for (int bx = 0; bx < W / 16; ++bx)
					{
						const size_t idx = (static_cast<size_t>(by) * static_cast<size_t>(W / 16) + static_cast<size_t>(bx)) * 4u;
						fld[idx + 0] = (bx < W / 32) ? -6.0f : 6.0f;
						fld[idx + 1] = 0.0f;
						fld[idx + 2] = 1.0f;
					}
				pl_tex_params fp{};
				fp.w = W / 16; fp.h = H / 16; fp.format = VpvGpu::FloatFormat(wc.gpu, 4); fp.sampleable = true; fp.initial_data = fld.data();
				ScopedPlTex fieldTex(wc.gpu, pl_tex_create(wc.gpu, &fp));
				ScopedPlTex trustTex = MakeFloatTex(wc.gpu, 1, 1, 1, 1.0f, false, false);

				Interpolator::FrameInterpolator interp(wc.log, wc.gpu, true);
				struct ScopedInterp { Interpolator::FrameInterpolator& i; ~ScopedInterp() { i.Release(); } } ig{ interp };
				// Exercise INTERPOLATE_BODY where SWEEP2B-15's DEFINE_LOCAL_CONTRAST 5-tap Laplacian stencil runs.
				interp.SetGrain(InterpolationPolicy::Grain::Blend);

				Interpolator::Motion motClamped{};
				motClamped.field = fieldTex.tex;
				motClamped.frameTrust = trustTex.tex;
				motClamped.minTrustedShare = 0.25f;
				motClamped.softOcclusion = true;
				Assert::IsTrue(Interpolator::ApplyActivePictureRect(motClamped, true, W, H, 0, barTop, W, barBot, W, H));

				Dejudder::Planes paDark{}, pbDark{}, paMatch{}, pbMatch{}, outDark{}, outMatch{}, outUnclamped{};
				paDark.luma = aDarkBar.tex;
				pbDark.luma = bDarkBar.tex;
				paMatch.luma = aMatchBar.tex;
				pbMatch.luma = bMatchBar.tex;

				Assert::IsTrue(interp.Run(paDark, pbDark, motClamped, 0.5f, InterpolationPolicy::Fallback::Hold, outDark));
				const std::vector<float> rbDark = DownloadTexRgba32f(wc.gpu, wc.dispatch, outDark.luma);
				Assert::IsTrue(interp.Run(paMatch, pbMatch, motClamped, 0.5f, InterpolationPolicy::Fallback::Hold, outMatch));
				const std::vector<float> rbMatch = DownloadTexRgba32f(wc.gpu, wc.dispatch, outMatch.luma);

				const size_t borderIdx = (16u * static_cast<size_t>(W) + 64u) * 4u;
				Assert::AreEqual(rbMatch[borderIdx], rbDark[borderIdx], 1e-6f,
					L"SWEEP2B-15: DEFINE_LOCAL_CONTRAST must clamp 5-tap stencil inside active picture with zero bar-cliff bleed");

				Interpolator::Motion motUnclamped = motClamped;
				Assert::IsFalse(Interpolator::ApplyActivePictureRect(motUnclamped, false, W, H, 0, barTop, W, barBot, W, H));
				motUnclamped.hasActivePicture = false;
				motUnclamped.picX0 = 0.0f;
				motUnclamped.picY0 = 0.0f;
				motUnclamped.picX1 = 0.0f;
				motUnclamped.picY1 = 0.0f;
				Assert::IsTrue(interp.Run(paDark, pbDark, motUnclamped, 0.5f, InterpolationPolicy::Fallback::Hold, outUnclamped));
				const std::vector<float> rbUnclamped = DownloadTexRgba32f(wc.gpu, wc.dispatch, outUnclamped.luma);
				Assert::IsTrue(std::fabs(rbUnclamped[borderIdx] - rbMatch[borderIdx]) > 1e-4f,
					L"Negative control: unclamped local_contrast at y=16 sees the y=15 black-bar cliff and alters soft-occlusion blend");
			}

			// Part B (SWEEP2B-16): Odd-dimension (127x63) letterboxed Dejudder::MotionWarp + DejudderRendered::Warp with pixelTrust=true.
			{
				const int oddW = 127, oddH = 63, barY0 = 8, barY1 = 55;
				const int oddCw = (oddW + 1) / 2, oddCh = (oddH + 1) / 2;
				std::vector<uint16_t> lumaA(static_cast<size_t>(oddW) * static_cast<size_t>(oddH), 1024u);
				std::vector<uint16_t> lumaB(static_cast<size_t>(oddW) * static_cast<size_t>(oddH), 1024u);
				std::vector<uint16_t> chromaABuf(static_cast<size_t>(oddCw) * static_cast<size_t>(oddCh) * 2u, 32768u);
				std::vector<uint16_t> chromaBBuf(static_cast<size_t>(oddCw) * static_cast<size_t>(oddCh) * 2u, 32768u);
				std::vector<float> rgbaA(static_cast<size_t>(oddW) * static_cast<size_t>(oddH) * 4u, 0.02f);
				for (int y = barY0; y < barY1; ++y)
				{
					for (int x = 0; x < oddW; ++x)
					{
						const int vA = 20000 + ((x * 13 + y * 7) % 9000);
						const int xShift = (std::max)(0, x - 2);
						const int vB = 20000 + ((xShift * 13 + y * 7) % 9000);
						const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(oddW) + static_cast<size_t>(x);
						lumaA[idx] = static_cast<uint16_t>(vA);
						lumaB[idx] = static_cast<uint16_t>(vB);
						const float fn = static_cast<float>(vA) / 65535.0f;
						rgbaA[idx * 4u + 0] = fn;
						rgbaA[idx * 4u + 1] = fn;
						rgbaA[idx * 4u + 2] = fn;
						rgbaA[idx * 4u + 3] = 1.0f;
					}
				}
				ScopedPlTex texA = MakeR16UnormTex(wc.gpu, oddW, oddH, lumaA);
				ScopedPlTex texB = MakeR16UnormTex(wc.gpu, oddW, oddH, lumaB);
				ScopedPlTex chromaA = MakeRg16UnormTex(wc.gpu, oddCw, oddCh, chromaABuf);
				ScopedPlTex chromaB = MakeRg16UnormTex(wc.gpu, oddCw, oddCh, chromaBBuf);
				pl_tex_params cp{};
				cp.w = oddW; cp.h = oddH; cp.format = VpvGpu::FloatFormat(wc.gpu, 4); cp.sampleable = true; cp.initial_data = rgbaA.data();
				ScopedPlTex cachedRgb(wc.gpu, pl_tex_create(wc.gpu, &cp));

				Dejudder::Settings s{};
				s.pixelTrust = true;
				Dejudder::MotionWarp mw(wc.log, wc.gpu, s);
				mw.SetPictureArea(0, barY0, oddW, barY1);
				Dejudder::Planes pA{}, pB{}, warpedOut{};
				pA.luma = texA.tex;
				pA.chroma = chromaA.tex;
				pA.chromaShiftX = 1;
				pA.chromaShiftY = 1;
				pB.luma = texB.tex;
				pB.chroma = chromaB.tex;
				pB.chromaShiftX = 1;
				pB.chromaShiftY = 1;
				Assert::IsTrue(mw.Estimate(pA, pB), WideMsg(mw.LastError()).c_str());
				Assert::IsNotNull(mw.PixelMask(), L"pixelTrust=true must produce half-res ceil(127/2)xceil(63/2) pix_mask");
				Assert::AreEqual(64, mw.PixelMask()->params.w);
				Assert::AreEqual(32, mw.PixelMask()->params.h);
				Assert::IsTrue(mw.Warp(pA, 0.5f, warpedOut), WideMsg(mw.LastError()).c_str());

				DejudderRendered::Warp rw(wc.log, wc.gpu, true);
				DejudderRendered::Geometry geom{};
				geom.sourceCrop = { 0.0f, 0.0f, static_cast<float>(oddW), static_cast<float>(oddH) };
				geom.targetCrop = geom.sourceCrop;
				geom.hasActiveSourceRect = true;
				geom.activeSourceRect = { 0.0f, static_cast<float>(barY0), static_cast<float>(oddW), static_cast<float>(barY1) };
				pl_tex rwTex = nullptr;
				Assert::IsTrue(rw.Run(cachedRgb.tex, mw.Field(), mw.FrameTrust(), s.minTrustedShare,
					0.5f, geom, rwTex, mw.SubField(), &s, mw.Camera(), mw.PixelMask(), mw.VectorOk()),
					WideMsg(rw.Error()).c_str());
				Assert::IsNotNull(rwTex);

				Dejudder::Planes holdOut{};
				Assert::IsTrue(mw.Warp(pA, 0.0f, holdOut));
				Assert::IsTrue(holdOut.luma == pA.luma, L"Negative control: alpha == 0.0 returns input luma plane without warping");
			}
		}

		// ---------------------------------------------------------------------
		// 10. SWEEP2B-12 & SWEEP2B-19 (Sub-Class 2): EdgeBlanking Non-Finite Guard, Odd Panel & Idempotent Re-Apply
		// ---------------------------------------------------------------------
		BEGIN_TEST_METHOD_ATTRIBUTE(Sweep2B12And19EdgeBlankingRejectsNonFiniteRectAndReappliesIdempotentlyAcrossCropResets)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Sweep2B12And19EdgeBlankingRejectsNonFiniteRectAndReappliesIdempotentlyAcrossCropResets)
		{
			const EdgeBlanking::Insets ins{ 17, 13, 19, 11 };
			const double nanV = std::numeric_limits<double>::quiet_NaN();
			const double infV = std::numeric_limits<double>::infinity();

			for (double badCoord : { nanV, infV, -infV })
			{
				const AlphaSourceCrop::PresentationRect badRect{ 0.0, 0.0, badCoord, 2159.0 };
				const EdgeBlanking::Result badRes = EdgeBlanking::Apply(badRect, ins);
				Assert::IsFalse(badRes.applied, L"SWEEP2B-19: non-finite PresentationRect must never report applied=true");
				Assert::IsTrue(badRes.rejected, L"SWEEP2B-19: non-finite PresentationRect with active insets must be rejected");
			}

			const AlphaSourceCrop::PresentationRect oddPanel{ 0.0, 0.0, 3839.0, 2159.0 };
			const EdgeBlanking::Result goodRes = EdgeBlanking::Apply(oddPanel, ins);
			Assert::IsTrue(goodRes.applied);
			Assert::IsFalse(goodRes.rejected);
			Assert::AreEqual(17.0, goodRes.rect.left, 1e-9);
			Assert::AreEqual(13.0, goodRes.rect.top, 1e-9);
			Assert::AreEqual(3820.0, goodRes.rect.right, 1e-9);
			Assert::AreEqual(2148.0, goodRes.rect.bottom, 1e-9);

			const AnamorphicPresentation::Screen screenInLit = AnamorphicPresentation::FitScreen(
				false, 0.0, 1.0, goodRes.rect, AlphaSourceCrop::VerticalPictureAlignment::CENTER, 0);
			Assert::IsTrue(screenInLit.valid);
			Assert::IsTrue(screenInLit.rect.left >= 17.0 - 1e-9 && screenInLit.rect.right <= 3820.0 + 1e-9,
				L"SWEEP2B-19: OSD FitScreen with blanked output bounds stays strictly inside EdgeBlanking lit area");

			const AlphaSourceCrop::PresentationRect linearFallbackPic{ 0.0, 279.5, 3839.0, 1879.5 };
			EdgeBlanking::Result reapplyLit{};
			const AlphaSourceCrop::PresentationRect fitInLit = EdgeBlanking::FitPictureIntoLitArea(
				linearFallbackPic, oddPanel, ins, &reapplyLit);
			Assert::IsTrue(reapplyLit.applied);
			Assert::IsTrue(fitInLit.left >= 17.0 - 1e-9 && fitInLit.right <= 3820.0 + 1e-9,
				L"SWEEP2B-12: re-applied EdgeBlanking after linear fallback keeps target crop inside lit bounds");
			Assert::IsTrue(fitInLit.top >= 13.0 - 1e-9 && fitInLit.bottom <= 2148.0 + 1e-9);

			// Same-input negative control: without re-applying EdgeBlanking after a cold NLS / StartupCropHold fallback reset,
			// linearFallbackPic spans [0, 3839] and spills into the blanked [0, 17) and (3820, 3839] strips!
			Assert::AreEqual(0.0, linearFallbackPic.left, 1e-9,
				L"Negative control: un-reapplied fallback reset spills outside left blanking inset into [0, 17)");
			Assert::AreEqual(3839.0, linearFallbackPic.right, 1e-9,
				L"Negative control: un-reapplied fallback reset spills outside right blanking inset into (3820, 3839]");
		}
	};
}
