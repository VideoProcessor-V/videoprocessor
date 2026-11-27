// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// scaling.output: the shared grain source's validity rule (X5-GRAIN-P10; gate cb-u1 r1 SHOULD 5), on the CPU tier. The three
// textures (P10 blocks, P11 mean luma, P11 coverage) must share ONE block grid, or the scaler's per-block reads would misalign
// silently. Textures are plain structs here: no device, no GPU object is touched.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleStage.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>
#include <VP-V/modules/repair/grain_split/P10gCpu.h>
#if defined(_WIN64)
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <libplacebo/shaders/custom.h>
#endif

#include <cmath>
#include <limits>
#include <memory>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(AdaptiveGrainSourceTests)
	{
	public:
		TEST_METHOD(GrainSourceIsValidOnlyForOneSharedBlockGrid)
		{
			pl_tex_t p10{}, s0{}, s4{};
			for (pl_tex_t* t : { &p10, &s0, &s4 })
			{
				t->params.w = 24;
				t->params.h = 15;
			}
			AdaptiveDownscale::GrainSource g;
			Assert::IsFalse(g.Valid(), L"a default source (no textures) is not valid");
			g.p10Blocks = &p10;
			g.p11Stats0 = &s0;
			g.p11Stats4 = &s4;
			Assert::IsTrue(g.SameGrid(), L"three textures of one grid share it");
			Assert::IsTrue(g.Valid(), L"three textures of one grid are a valid source");

			// Any one of the three on another grid (width or height) is a mismatch, whichever it is.
			for (pl_tex_t* odd : { &p10, &s0, &s4 })
			{
				const int w = odd->params.w, h = odd->params.h;
				odd->params.w = w / 2;
				Assert::IsFalse(g.SameGrid(), L"another width is a grid mismatch");
				Assert::IsFalse(g.Valid(), L"another width is not a valid source");
				odd->params.w = w;
				odd->params.h = h / 2;
				Assert::IsFalse(g.SameGrid(), L"another height is a grid mismatch");
				Assert::IsFalse(g.Valid(), L"another height is not a valid source");
				odd->params.h = h;
				Assert::IsTrue(g.Valid(), L"restored: valid again");
			}
		}

		TEST_METHOD(GrainSourceNeedsAllThreeTexturesAndPositiveScalars)
		{
			pl_tex_t p10{}, s0{}, s4{};
			for (pl_tex_t* t : { &p10, &s0, &s4 })
			{
				t->params.w = 24;
				t->params.h = 15;
			}
			auto make = [&]()
			{
				AdaptiveDownscale::GrainSource g;
				g.p10Blocks = &p10;
				g.p11Stats0 = &s0;
				g.p11Stats4 = &s4;
				return g;
			};
			Assert::IsTrue(make().Valid(), L"the complete source is valid");
			{
				AdaptiveDownscale::GrainSource g = make();
				g.p10Blocks = nullptr;
				Assert::IsFalse(g.Valid(), L"no P10 blocks");
			}
			{
				AdaptiveDownscale::GrainSource g = make();
				g.p11Stats0 = nullptr;
				Assert::IsFalse(g.Valid(), L"no P11 mean luma");
			}
			{
				AdaptiveDownscale::GrainSource g = make();
				g.p11Stats4 = nullptr;
				Assert::IsFalse(g.Valid(), L"no P11 coverage");
			}
			{
				AdaptiveDownscale::GrainSource g = make();
				g.blockPx = 0;
				Assert::IsFalse(g.Valid(), L"a zero block size");
			}
			{
				AdaptiveDownscale::GrainSource g = make();
				g.codeToEightBit = 0.0f;
				Assert::IsFalse(g.Valid(), L"a zero code scale");
			}
		}

		TEST_METHOD(GrainEnergyPerSigmaIsTheWhiteNoiseLaplacianConstant)
		{
			// The energy per sigma constant is sqrt(20) x sqrt(2 / pi) to float precision (the derivation in AdaptiveDownscale.h);
			// it fails on the old mistyped literal 3.5682208 (2.7e-5 off). The mapping of each reported case to its status line
			// and fallback reason is tested on the stage (AdaptiveScalingHookTests, WARP).
			const double exact = std::sqrt(20.0) * std::sqrt(2.0 / 3.14159265358979323846);
			Assert::IsTrue(std::fabs(static_cast<double>(AdaptiveDownscale::kEdgeEnergyPerSigma) - exact) < 1e-6,
				L"kEdgeEnergyPerSigma = sqrt(20) sqrt(2/pi) = 3.5682482");
		}

		TEST_METHOD(GrainSourceSameGridIsNullSafe)
		{
			// Gate cb-u1 r2 NIT: SameGrid() is public; with any texture missing it answers "no shared grid" instead of
			// dereferencing a null texture (before f41a2c1c5 each of these calls read through a null pointer).
			pl_tex_t p10{}, s0{}, s4{};
			for (pl_tex_t* t : { &p10, &s0, &s4 })
			{
				t->params.w = 24;
				t->params.h = 15;
			}
			Assert::IsFalse(AdaptiveDownscale::GrainSource().SameGrid(), L"no textures: no shared grid");
			for (int missing = 0; missing < 3; ++missing)
			{
				AdaptiveDownscale::GrainSource g;
				g.p10Blocks = missing == 0 ? nullptr : &p10;
				g.p11Stats0 = missing == 1 ? nullptr : &s0;
				g.p11Stats4 = missing == 2 ? nullptr : &s4;
				Assert::IsFalse(g.SameGrid(), L"one texture missing: no shared grid");
			}
			AdaptiveDownscale::GrainSource all;
			all.p10Blocks = &p10; all.p11Stats0 = &s0; all.p11Stats4 = &s4;
			Assert::IsTrue(all.SameGrid(), L"control: all three present on one grid share it");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GrainLevelFactsCodeToEightBitAndMetadataRoundTrip)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainLevelFactsCodeToEightBitAndMetadataRoundTrip)
		{
			// POD2-H1: kP10gGrainLevel carries native bit depth (codeToEightBit = 255 / ((1 << depth) - 1)) and blockPx.
			Assert::IsTrue(std::fabs(GrainSplit::LevelGpu::CodeToEightBitOf(8) - 1.0) < 1e-12,
				L"8-bit codeToEightBit must be 255/255 = 1.0");
			Assert::IsTrue(std::fabs(GrainSplit::LevelGpu::CodeToEightBitOf(10) - (255.0 / 1023.0)) < 1e-12,
				L"10-bit codeToEightBit must be 255/1023");
			Assert::IsTrue(std::fabs(GrainSplit::LevelGpu::CodeToEightBitOf(12) - (255.0 / 4095.0)) < 1e-12,
				L"12-bit codeToEightBit must be 255/4095");
			Assert::IsTrue(std::fabs(GrainSplit::LevelGpu::CodeToEightBitOf(16) - (255.0 / 65535.0)) < 1e-15,
				L"16-bit codeToEightBit must be 255/65535");
			for (int invalidBits : { -5, -1, 0, 17, 32 })
			{
				Assert::IsTrue(std::fabs(GrainSplit::LevelGpu::CodeToEightBitOf(invalidBits) - (255.0 / 1023.0)) < 1e-12,
					L"out-of-range depth (<= 0 or > 16) must fall back to 10-bit 255/1023");
			}
			for (int d : { 8, 10, 12, 16 })
			{
				GrainSplit::LevelCpu::Meta m;
				m.sourceBits = d;
				m.blockPx = 16;
				Assert::IsTrue(std::fabs(GrainSplit::LevelCpu::CodeToEightBitOf(d) - GrainSplit::LevelGpu::CodeToEightBitOf(d)) < 1e-12,
					L"LevelCpu::CodeToEightBitOf must match LevelGpu::CodeToEightBitOf");
				Assert::IsTrue(std::fabs(m.CodeToEightBit() - GrainSplit::LevelGpu::CodeToEightBitOf(d)) < 1e-12,
					L"LevelCpu::Meta::CodeToEightBit() must match CodeToEightBitOf");
			}

			// 16-bit sigma normalization + hardcoded-10-bit ~64x overstatement negative control.
			const double sigma16 = 65535.0 / 255.0;
			const double energy16 = sigma16 * AdaptiveDownscale::GrainLevelEnergyScale(
				static_cast<float>(GrainSplit::LevelGpu::CodeToEightBitOf(16)));
			const double naive10On16 = sigma16 * AdaptiveDownscale::GrainLevelEnergyScale(255.0f / 1023.0f);
			Assert::IsTrue(std::fabs(energy16 - static_cast<double>(AdaptiveDownscale::kEdgeEnergyPerSigma)) < 1e-4,
				L"16-bit facts must normalize 16-bit sigma back to 1.0 8-bit code energy");
			Assert::IsTrue(naive10On16 > 60.0 * static_cast<double>(AdaptiveDownscale::kEdgeEnergyPerSigma),
				L"negative control: hardcoded 10-bit scale overstates 16-bit grain sigma by ~64x");

			// Negative control (POD2-H1 4x bug): a 1.0 8-bit-code sigma in a 12-bit source has sigma_12 = 4095/255.
			// With 12-bit facts, energy matches 1.0 * kEdgeEnergyPerSigma; the old hardcoded 10-bit scale is ~4x too large.
			const double sigma12 = 4095.0 / 255.0;
			const double energy12 = sigma12 * AdaptiveDownscale::GrainLevelEnergyScale(
				static_cast<float>(GrainSplit::LevelGpu::CodeToEightBitOf(12)));
			const double naive10BitEnergy = sigma12 * AdaptiveDownscale::GrainLevelEnergyScale(255.0f / 1023.0f);
			Assert::IsTrue(std::fabs(energy12 - static_cast<double>(AdaptiveDownscale::kEdgeEnergyPerSigma)) < 1e-4,
				L"12-bit facts must normalize 12-bit sigma back to 1.0 8-bit code energy");
			Assert::IsTrue(naive10BitEnergy > 3.9 * static_cast<double>(AdaptiveDownscale::kEdgeEnergyPerSigma),
				L"negative control: hardcoded 10-bit scale overstates 12-bit grain sigma by ~4x");

			// FactsOf(AcquireResult) round-trip + untagged negative control.
			auto facts = std::make_shared<GrainSplit::LevelGpu::GrainLevelFacts>();
			facts->sourceBits = 12;
			facts->blockPx = 32;
			facts->codeToEightBit = GrainSplit::LevelGpu::CodeToEightBitOf(12);
			VpSkeleton::AcquireResult r;
			r.status = VpSkeleton::AcquireStatus::Reused;
			r.gpu.textureSet = GrainSplit::LevelGpu::GrainLevelFactsTag();
			r.gpu.keepAlive = facts;
			const GrainSplit::LevelGpu::GrainLevelFacts* read = GrainSplit::LevelGpu::FactsOf(r);
			Assert::IsNotNull(read, L"tagged AcquireResult must yield GrainLevelFacts");
			Assert::AreEqual(12, read->sourceBits, L"sourceBits must round-trip");
			Assert::AreEqual(32, read->blockPx, L"blockPx must round-trip");
			Assert::IsTrue(std::fabs(read->codeToEightBit - (255.0 / 4095.0)) < 1e-12, L"codeToEightBit must round-trip");

			VpSkeleton::AcquireResult untagged = r;
			untagged.gpu.textureSet = nullptr;
			Assert::IsNull(GrainSplit::LevelGpu::FactsOf(untagged),
				L"negative control: untagged AcquireResult must return nullptr");
			VpSkeleton::AcquireResult failed = r;
			failed.status = VpSkeleton::AcquireStatus::Unavailable;
			Assert::IsNull(GrainSplit::LevelGpu::FactsOf(failed),
				L"negative control: unavailable AcquireResult must return nullptr");

			// S3-M2 + S5-H2: AdaptiveDownscaleStage::Stage::Register sanitises invalid P10gFacts codeToEightBit
			// (0.0, negative, NaN, +Inf) and invalid blockPx (<= 0) back to the safe 10-bit default (255/1023, blockPx=16),
			// verified end-to-end through real WARP GPU AdaptiveDownscale::Module blend execution so un-sanitised NaN/0
			// or wrong blockPx cannot slip past a stage-flag-only check.
#if defined(_WIN64)
			{
				TargetLutGpuFixture fixture;
				Assert::IsTrue(fixture.Create(), L"Could not create WARP GPU fixture for AdaptiveGrainSourceTests");
				pl_gpu gpu = fixture.Gpu();

				const int sw = 64, sh = 64, ow = 128, oh = 128;
				std::vector<float> srcPixels(static_cast<size_t>(sw) * sh * 4u, 1.0f);
				for (int y = 0; y < sh; ++y)
					for (int x = 0; x < sw; ++x)
					{
						// High-contrast fine edges so Measure() edge term > 0 and sharp vs faithful branches diverge strongly.
						const float v = (((x / 2) + (y / 2)) & 1) ? 0.80f : 0.20f;
						const size_t idx = (static_cast<size_t>(y) * sw + x) * 4u;
						srcPixels[idx + 0] = v;
						srcPixels[idx + 1] = v;
						srcPixels[idx + 2] = v;
						srcPixels[idx + 3] = 1.0f;
					}

				// 4x4 kP10gGrainLevel texture: block (0,0) has N_b = 0 (clean), while block (1,0) and all others have mid-ramp N_b = 36
				// (sigma = 6 codes: at 10-bit 255/1023, energy = 6 * 3.5682 * 255/1023 = 5.337 lands squarely inside (grainLo=2, grainHi=8)
				//  -> g ~= 0.475; at 16-bit 255/65535, energy = 0.0833 < grainLo -> g = 1.0; at 8-bit 1.0, energy = 21.41 > grainHi -> g = 0.10;
				//  and for sps in [16..32) x [0..16), blockPx=16 reads block (1,0)=36 whereas blockPx=32 reads block (0,0)=0!).
				std::vector<float> levelData(4u * 4u * 4u, 0.0f);
				for (int by = 0; by < 4; ++by)
					for (int bx = 0; bx < 4; ++bx)
					{
						const size_t idx = (static_cast<size_t>(by) * 4u + bx) * 4u;
						levelData[idx + 0] = (bx == 0 && by == 0) ? 0.0f : 36.0f;
						levelData[idx + 3] = 1.0f;
					}

				pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				Assert::IsNotNull(rgba32f);
				pl_tex_params sp{};
				sp.w = sw; sp.h = sh; sp.format = rgba32f; sp.sampleable = true; sp.initial_data = srcPixels.data();
				pl_tex srcTex = pl_tex_create(gpu, &sp);
				pl_tex_params gp{};
				gp.w = 4; gp.h = 4; gp.format = rgba32f; gp.sampleable = true; gp.initial_data = levelData.data();
				pl_tex levelTex = pl_tex_create(gpu, &gp);
				pl_tex_params tp{};
				tp.w = ow; tp.h = oh; tp.format = rgba32f; tp.renderable = true; tp.host_readable = true;
				pl_tex dstTex = pl_tex_create(gpu, &tp);

				static const char sharpHookSrc[] =
					"//!HOOK POSTKERNEL\n"
					"//!BIND HOOKED\n"
					"//!DESC test grain facts sharp branch\n"
					"vec4 hook() {\n"
					"    vec4 c = HOOKED_tex(HOOKED_pos);\n"
					"    vec4 b = 0.25 * (HOOKED_texOff(vec2(-1,0)) + HOOKED_texOff(vec2(1,0)) + HOOKED_texOff(vec2(0,-1)) + HOOKED_texOff(vec2(0,1)));\n"
					"    return clamp(c + 0.90 * (c - b), 0.0, 1.0);\n"
					"}\n";
				const pl_hook* sharpHook = pl_mpv_user_shader_parse(gpu, sharpHookSrc, sizeof(sharpHookSrc) - 1);

				struct GpuCleanup
				{
					pl_gpu g;
					const pl_hook** hk;
					pl_tex* s;
					pl_tex* l;
					pl_tex* d;
					~GpuCleanup()
					{
						if (hk && *hk) pl_mpv_user_shader_destroy(hk);
						if (d && *d) pl_tex_destroy(g, d);
						if (l && *l) pl_tex_destroy(g, l);
						if (s && *s) pl_tex_destroy(g, s);
					}
				} cleanup{ gpu, &sharpHook, &srcTex, &levelTex, &dstTex };
				Assert::IsTrue(srcTex != nullptr && levelTex != nullptr && dstTex != nullptr && sharpHook != nullptr);

				auto runWithFacts = [&](double codeToEightBit, int blockPx, int sourceBits) -> std::vector<float>
				{
					AdaptiveDownscale::Module mod;
					AdaptiveDownscaleStage::Stage stage{ mod };
					AdaptiveDownscale::Settings st;
					st.float32Picture = true;
					// Isolate the grain term g in w = clamp(w_base * (1 - e) * g, 0, 1) so the high-contrast 2x2
					// checkerboard does not force e = 1 (w = 0) across all codeToEightBit / blockPx variants.
					st.edgeLo = 500.0f;
					st.edgeHi = 501.0f;
					st.grainFloor = 0.10f;
					st.grainLo = 2.0f;
					st.grainHi = 8.0f;

					AdaptiveDownscaleStage::Frame frame;
					frame.adaptive = &st;
					frame.adaptiveUpscale = true;
					frame.lowBitrateOff = true;
					frame.fboFloat32 = 1;
					frame.sourceSequence = 1;
					frame.nominalSourceRateHz = 24.0;
					frame.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
					frame.targetCrop = { 0.0f, 0.0f, static_cast<float>(ow), static_cast<float>(oh) };

					auto factsPtr = std::make_shared<GrainSplit::LevelGpu::GrainLevelFacts>();
					factsPtr->sourceBits = sourceBits;
					factsPtr->blockPx = blockPx;
					factsPtr->codeToEightBit = codeToEightBit;

					AdaptiveDownscaleStage::Host host;
					host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
					host.bitrate = [](double& q) { q = 1.0; return false; };
					host.nlsMapping = []() { return NlsMaskMapping::Mapping{}; };
					host.ssimInChain = []() { return false; };
					host.motion = []() { return AdaptiveDownscaleStage::MotionSource{}; };
					host.publishStatus = []() {};
					host.acquire = [&](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&) {
						VpSkeleton::AcquireResult ar;
						if (id == VpSkeleton::kP10gGrainLevel)
						{
							ar.status = VpSkeleton::AcquireStatus::Reused;
							ar.gpu.resource = const_cast<void*>(static_cast<const void*>(levelTex));
							ar.gpu.width = 4;
							ar.gpu.height = 4;
							ar.gpu.textureSet = GrainSplit::LevelGpu::GrainLevelFactsTag();
							ar.gpu.keepAlive = factsPtr;
						}
						return ar;
					};

					double weight = 1.0;
					bool grainWanted = false, noSsim = false;
					std::vector<const pl_hook*> hooks;
					hooks.push_back(sharpHook);
					stage.Register(frame, host, { weight, grainWanted, noSsim }, hooks);
					Assert::IsTrue(stage.GrainTerm().published,
						L"P10gFacts must keep kP10gGrainLevel published (sanitising invalid scalars to 10-bit / 16px defaults)");
					Assert::AreEqual(size_t(3), hooks.size());

					pl_frame srcFrame = TargetLutGpuFixture::MakeRgbFrame(srcTex);
					pl_frame dstFrame = TargetLutGpuFixture::MakeRgbFrame(dstTex);
					srcFrame.color.transfer = PL_COLOR_TRC_BT_1886;
					dstFrame.color.transfer = PL_COLOR_TRC_BT_1886;
					pl_render_params rparams = pl_render_default_params;
					rparams.dither_params = nullptr;
					rparams.error_diffusion = nullptr;
					rparams.upscaler = &pl_filter_lanczos;
					rparams.hooks = hooks.data();
					rparams.num_hooks = static_cast<int>(hooks.size());
					AdaptiveDownscaleStage::Light light;
					light.sourceCrop = frame.sourceCrop;
					light.targetCrop = frame.targetCrop;
					light.upscaleGamma = true;
					light.slotRuns = true;
					stage.ApplyLight(rparams, light);
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &srcFrame, &dstFrame, &rparams));
					pl_gpu_finish(gpu);
					Assert::IsTrue(mod.Active() && mod.PublishedGrainUsed() && mod.Failures() == 0);

					std::vector<float> out(static_cast<size_t>(ow) * oh * 4u, 0.0f);
					pl_tex_transfer_params xfer{};
					xfer.tex = dstTex;
					xfer.ptr = out.data();
					Assert::IsTrue(pl_tex_download(gpu, &xfer));
					mod.Release();
					return out;
				};

				const std::vector<float> ref10Bit16Px = runWithFacts(255.0 / 1023.0, 16, 10);
				const std::vector<float> valid16Bit16Px = runWithFacts(255.0 / 65535.0, 16, 16);
				const std::vector<float> valid10Bit32Px = runWithFacts(255.0 / 1023.0, 32, 10);

				auto maxProbeDiff = [&](const std::vector<float>& a, const std::vector<float>& b) -> float
				{
					float maxDiff = 0.0f;
					// Probe destination region x in [36..60), y in [4..28) corresponding to source sps in [18..30) x [2..14):
					// block (1,0) under blockPx=16 vs block (0,0) under blockPx=32!
					for (int y = 4; y < 28; ++y)
						for (int x = 36; x < 60; ++x)
						{
							const size_t idx = (static_cast<size_t>(y) * ow + x) * 4u;
							Assert::IsTrue(std::isfinite(a[idx]) && std::isfinite(b[idx]), L"GPU output pixel must be finite");
							const float d = std::fabs(a[idx] - b[idx]);
							if (d > maxDiff) maxDiff = d;
						}
					return maxDiff;
				};

				// Negative controls: prove both codeToEightBit AND blockPx genuinely change the rendered GPU pixels!
				Assert::IsTrue(maxProbeDiff(ref10Bit16Px, valid16Bit16Px) > 0.01f,
					L"negative control (codeToEightBit): valid 16-bit scale (255/65535) must measurably diverge from 10-bit (255/1023) on GPU");
				Assert::IsTrue(maxProbeDiff(ref10Bit16Px, valid10Bit32Px) > 0.01f,
					L"negative control (blockPx): valid blockPx=32 must measurably diverge from blockPx=16 on spatially split kP10gGrainLevel");

				// Positive sanitisation checks: every invalid codeToEightBit (0, -1, NaN, +Inf) and invalid blockPx (0, -8)
				// must produce finite GPU pixels matching explicit {255/1023, blockPx=16} to float precision!
				const double badScales[4] = {
					0.0,
					-1.0,
					std::numeric_limits<double>::quiet_NaN(),
					std::numeric_limits<double>::infinity()
				};
				const int badBlocks[4] = { 0, -8, 0, -16 };
				for (int i = 0; i < 4; ++i)
				{
					const std::vector<float> sanitisedOut = runWithFacts(badScales[i], badBlocks[i], 16);
					Assert::IsTrue(maxProbeDiff(ref10Bit16Px, sanitisedOut) < 1e-5f,
						L"S5-H2: sanitised invalid codeToEightBit/blockPx must match explicit {255/1023, blockPx=16} GPU output");
				}
			}
#endif
		}
	};
}
