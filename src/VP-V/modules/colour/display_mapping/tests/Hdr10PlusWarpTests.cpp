// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave A T-A6 Independent Red-Team adversarial WARP GPU test for SMPTE ST 2094-40 (HDR10+):
//   - LibplaceboConsumesHdr10PlusMetadataOnGpu [Category: GpuWarp]
//
// Exercises the real end-to-end pipeline on libplacebo D3D11 WARP:
//   ITU-T T.35 bitstream -> Hdr10PlusParser::ParseT35 -> SceneDescriptorParsers::FromHdr10Plus
//   -> MappingPolicies::ToLibplaceboHdrMetadata -> pl_render_image (pl_tone_map_st2094_40 &
//   Hdr10PlusCurve::Function) -> RGBA32F readback, with mandatory same-input negative controls
//   for static HDR10 (unpopulated dynamic metadata) and UNORM BTB/WTW clipping.

#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <VP-V/core/lib/DisplayProfile.h>
#include <VP-V/core/lib/Hdr10PlusMetadata.h>
#include <VP-V/core/lib/MappingPolicy.h>
#include <VP-V/core/lib/SceneDescriptor.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusCurve.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusParser.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		// Minimal independent MSB-first ST 2094-40 ITU-T T.35 encoder for synthetic GPU test fixtures.
		class WarpT35BitWriter
		{
		public:
			void WriteBits(uint32_t value, uint32_t bitCount)
			{
				for (uint32_t i = 0; i < bitCount; ++i)
				{
					const uint32_t shift = bitCount - 1u - i;
					const uint8_t bit = static_cast<uint8_t>((value >> shift) & 1u);
					if ((m_bitPos % 8u) == 0u)
						m_bytes.push_back(0u);
					const uint32_t bitInByte = 7u - static_cast<uint32_t>(m_bitPos % 8u);
					m_bytes.back() |= static_cast<uint8_t>(bit << bitInByte);
					++m_bitPos;
				}
			}

			const std::vector<uint8_t>& Bytes() const { return m_bytes; }

		private:
			std::vector<uint8_t> m_bytes;
			size_t m_bitPos = 0;
		};

		Hdr10PlusMetadata DecodeSyntheticT35Scene(
			uint32_t sceneMaxNits, uint32_t sceneAvgNits, uint32_t targetLumaNits,
			uint32_t kneeXRaw, uint32_t kneeYRaw, const std::vector<uint32_t>& anchorsRaw)
		{
			WarpT35BitWriter bw;
			bw.WriteBits(0xB5u, 8u);    // itu_t_t35_country_code
			bw.WriteBits(0x003Cu, 16u); // terminal_provider_code
			bw.WriteBits(0x0001u, 16u); // terminal_provider_oriented_code
			bw.WriteBits(4u, 8u);       // application_identifier
			bw.WriteBits(1u, 8u);       // application_version
			bw.WriteBits(1u, 2u);       // num_windows = 1
			bw.WriteBits(targetLumaNits, 27u);
			bw.WriteBits(0u, 1u);       // targeted_system_display_actual_peak_luminance_flag = 0

			const uint32_t maxSclRaw = sceneMaxNits * 10u; // 0.1 nits/unit
			const uint32_t avgRaw = sceneAvgNits * 10u;
			for (int c = 0; c < 3; ++c)
				bw.WriteBits(maxSclRaw, 17u);
			bw.WriteBits(avgRaw, 17u);
			bw.WriteBits(0u, 4u);       // num_distribution_maxrgb_percentiles = 0
			bw.WriteBits(0u, 10u);      // fraction_bright_pixels = 0
			bw.WriteBits(0u, 1u);       // mastering_display_actual_peak_luminance_flag = 0

			bw.WriteBits(1u, 1u);       // tone_mapping_flag = 1
			bw.WriteBits(kneeXRaw, 12u);
			bw.WriteBits(kneeYRaw, 12u);
			bw.WriteBits(static_cast<uint32_t>(anchorsRaw.size()), 4u);
			for (uint32_t a : anchorsRaw)
				bw.WriteBits(a, 10u);
			bw.WriteBits(0u, 1u);       // color_saturation_mapping_flag = 0

			Hdr10PlusMetadata meta;
			Hdr10PlusParser::ParseStatus status;
			Assert::IsTrue(
				Hdr10PlusParser::ParseT35(bw.Bytes().data(), bw.Bytes().size(), meta, &status),
				L"Synthetic T.35 fixture for GPU test must decode cleanly");
			Assert::IsTrue(status.Ok());
			Assert::IsTrue(meta.valid);
			return meta;
		}

		struct ScopedTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			~ScopedTex()
			{
				if (gpu && tex)
					pl_tex_destroy(gpu, &tex);
			}
		};

		struct ScopedLogCapture
		{
			TargetLutGpuFixture* fixture = nullptr;
			ScopedLogCapture(TargetLutGpuFixture& f, std::string& sink) : fixture(&f)
			{
				fixture->CaptureLog(&sink);
			}
			~ScopedLogCapture()
			{
				if (fixture)
					fixture->CaptureLog(nullptr);
			}
		};

		pl_frame MakeFloatRgbFrame(pl_tex tex, enum pl_color_primaries prim, enum pl_color_transfer trc)
		{
			pl_frame f{};
			f.num_planes = 1;
			f.planes[0].texture = tex;
			f.planes[0].components = 4;
			f.planes[0].component_mapping[0] = 0;
			f.planes[0].component_mapping[1] = 1;
			f.planes[0].component_mapping[2] = 2;
			f.planes[0].component_mapping[3] = 3;
			f.repr.sys = PL_COLOR_SYSTEM_RGB;
			f.repr.levels = PL_COLOR_LEVELS_FULL;
			f.color.primaries = prim;
			f.color.transfer = trc;
			return f;
		}

		HDRData Bt2020Master4000()
		{
			HDRData hdr;
			const pl_raw_primaries* bt2020 = pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
			hdr.displayPrimaryRedX = bt2020->red.x;
			hdr.displayPrimaryRedY = bt2020->red.y;
			hdr.displayPrimaryGreenX = bt2020->green.x;
			hdr.displayPrimaryGreenY = bt2020->green.y;
			hdr.displayPrimaryBlueX = bt2020->blue.x;
			hdr.displayPrimaryBlueY = bt2020->blue.y;
			hdr.whitePointX = bt2020->white.x;
			hdr.whitePointY = bt2020->white.y;
			hdr.masteringDisplayMinLuminance = 0.005;
			hdr.masteringDisplayMaxLuminance = 4000.0;
			hdr.maxCll = 4000.0;
			hdr.maxFall = 400.0;
			return hdr;
		}
	}

	TEST_CLASS(Hdr10PlusWarpTests)
	{
	public:
		// Blueprint 4.5 Contract #6:
		// Render synthetic PQ ramp + midtone patch + BTB/WTW strips through pl_render_image with
		// st2094-40 tone mapping using MappingPolicies::ToLibplaceboHdrMetadata:
		//   - Bright-scene metadata (4000 nits) vs dark-scene metadata (300 nits) produces measurably
		//     distinct tone-mapped output matching ST 2094-40 direction (dark scene brighter at midtone).
		//   - BTB/WTW preserved without NaN/wrap during active tone mapping AND preserved unclipped
		//     on identity/passthrough (1000-nit target >= 300-nit scene), with UNORM negative control.
		//   - Negative control: static unpopulated HDR10 metadata renders both scenes identically and
		//     over-darkens the 300-nit dark scene.
		BEGIN_TEST_METHOD_ATTRIBUTE(LibplaceboConsumesHdr10PlusMetadataOnGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LibplaceboConsumesHdr10PlusMetadataOnGpu)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP GPU fixture");
			std::string plLog;
			ScopedLogCapture logGuard(fixture, plLog);

			pl_gpu gpu = fixture.Gpu();
			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32, L"No host-readable RGBA32F format is available");
			const pl_fmt fmtUnorm16 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmtUnorm16, L"No host-readable RGBA16 UNORM format is available for BTB/WTW negative control");

			// Synthetic 256x16 BT.2020 PQ test plate:
			//   [  0,  16): BTB strip (-0.0625f = -2/32, exact dyadic binary16/binary32)
			//   [ 16, 176): 160-step monotonic PQ ramp from PQ(0.005 nits) to PQ(4000 nits)
			//   [176, 224): 100-nit midtone grey patch (PQ(100) ~ 0.5081)
			//   [224, 240): 300-nit highlight grey patch (PQ(300) ~ 0.6219)
			//   [240, 256): WTW strip (+1.0625f = +34/32, exact dyadic binary16/binary32)
			constexpr int kWidth = 256;
			constexpr int kHeight = 16;
			constexpr int kMidRow = kHeight / 2;
			constexpr int kBtbX = 8;
			constexpr int kRampStart = 16;
			constexpr int kRampLen = 160;
			constexpr int kMidtoneX = 200;
			constexpr int kHighlightX = 232;
			constexpr int kWtwX = 248;

			constexpr float kBtbPq = -0.0625f;
			constexpr float kWtwPq = 1.0625f;
			const float kMinPq = static_cast<float>(DvMath::PqFromNits(0.005));
			const float kMaxPq4000 = static_cast<float>(DvMath::PqFromNits(4000.0));
			const float kMidtonePq = static_cast<float>(DvMath::PqFromNits(100.0));
			const float kHighlightPq = static_cast<float>(DvMath::PqFromNits(300.0));

			std::vector<float> srcRgba(static_cast<size_t>(kWidth) * kHeight * 4u, 1.0f);
			for (int y = 0; y < kHeight; ++y)
			{
				for (int x = 0; x < kWidth; ++x)
				{
					float pq = 0.0f;
					if (x < kRampStart)
						pq = kBtbPq;
					else if (x < kRampStart + kRampLen)
					{
						const float t = static_cast<float>(x - kRampStart) / static_cast<float>(kRampLen - 1);
						pq = kMinPq + t * (kMaxPq4000 - kMinPq);
					}
					else if (x < 224)
						pq = kMidtonePq;
					else if (x < 240)
						pq = kHighlightPq;
					else
						pq = kWtwPq;

					const size_t idx = (static_cast<size_t>(y) * kWidth + static_cast<size_t>(x)) * 4u;
					srcRgba[idx + 0] = pq;
					srcRgba[idx + 1] = pq;
					srcRgba[idx + 2] = pq;
					srcRgba[idx + 3] = 1.0f;
				}
			}

			ScopedTex srcTex{ gpu, nullptr };
			pl_tex_params sp{};
			sp.w = kWidth;
			sp.h = kHeight;
			sp.format = fmt32;
			sp.sampleable = true;
			sp.initial_data = srcRgba.data();
			srcTex.tex = pl_tex_create(gpu, &sp);
			Assert::IsNotNull(srcTex.tex, L"Failed to create RGBA32F source texture");

			ScopedTex dstTex32{ gpu, nullptr };
			pl_tex_params dp32{};
			dp32.w = kWidth;
			dp32.h = kHeight;
			dp32.format = fmt32;
			dp32.renderable = true;
			dp32.host_readable = true;
			dstTex32.tex = pl_tex_create(gpu, &dp32);
			Assert::IsNotNull(dstTex32.tex, L"Failed to create RGBA32F target texture");

			// Build HDR10+ metadata end-to-end from ITU-T T.35 bitstreams -> SceneDescriptor -> MappingPolicy.
			const HDRData master = Bt2020Master4000();
			const SceneDescriptor staticBase = SceneDescriptorParsers::FromStaticHdr(&master);

			const Hdr10PlusMetadata brightMeta = DecodeSyntheticT35Scene(
				4000u, 1200u, 400u,
				102u, 1024u, // linear ST 2094-40 knee_x ~ 0.025 (100 nits), knee_y ~ 0.25 (100 nits)
				{ 430u, 573u, 685u, 777u, 849u, 910u, 962u, 992u, 1013u });
			const Hdr10PlusMetadata darkMeta = DecodeSyntheticT35Scene(
				300u, 60u, 100u,
				682u, 2048u, // linear ST 2094-40 knee_x ~ 0.167 (50 nits), knee_y ~ 0.50 (50 nits)
				{ 696u, 839u, 951u });

			const SceneDescriptor brightScene = SceneDescriptorParsers::FromHdr10Plus(brightMeta, staticBase);
			const SceneDescriptor darkScene = SceneDescriptorParsers::FromHdr10Plus(darkMeta, staticBase);

			const DisplayProfile display;
			const MappingPolicy policy = MappingPolicies::Default();
			const pl_hdr_metadata brightHdr = MappingPolicies::ToLibplaceboHdrMetadata(brightScene, display, policy);
			const pl_hdr_metadata darkHdr = MappingPolicies::ToLibplaceboHdrMetadata(darkScene, display, policy);
			const pl_hdr_metadata staticHdr = MappingPolicies::ToLibplaceboHdrMetadata(staticBase, display, policy);

			Assert::IsTrue(pl_hdr_metadata_contains(&brightHdr, PL_HDR_METADATA_HDR10PLUS),
				L"brightHdr must satisfy PL_HDR_METADATA_HDR10PLUS");
			Assert::IsTrue(pl_hdr_metadata_contains(&darkHdr, PL_HDR_METADATA_HDR10PLUS),
				L"darkHdr must satisfy PL_HDR_METADATA_HDR10PLUS");
			Assert::IsFalse(pl_hdr_metadata_contains(&staticHdr, PL_HDR_METADATA_HDR10PLUS),
				L"Negative control: staticHdr must NOT satisfy PL_HDR_METADATA_HDR10PLUS");

			// Verify libplacebo nominal luma inference sees the dynamic HDR10+ scene peaks (4000 vs 300 nits).
			{
				pl_color_space brightCs = pl_color_space_hdr10;
				brightCs.primaries = PL_COLOR_PRIM_BT_2020;
				brightCs.transfer = PL_COLOR_TRC_PQ;
				brightCs.hdr = brightHdr;
				float inferredBrightMax = 0.0f;
				pl_nominal_luma_params nlpB{};
				nlpB.color = &brightCs;
				nlpB.metadata = PL_HDR_METADATA_ANY;
				nlpB.scaling = PL_HDR_NITS;
				nlpB.out_max = &inferredBrightMax;
				pl_color_space_nominal_luma_ex(&nlpB);
				Assert::AreEqual(4000.0f, inferredBrightMax, 1.0f, L"libplacebo must infer 4000-nit scene_max");

				pl_color_space darkCs = brightCs;
				darkCs.hdr = darkHdr;
				float inferredDarkMax = 0.0f;
				pl_nominal_luma_params nlpD = nlpB;
				nlpD.color = &darkCs;
				nlpD.out_max = &inferredDarkMax;
				pl_color_space_nominal_luma_ex(&nlpD);
				Assert::AreEqual(300.0f, inferredDarkMax, 1.0f, L"libplacebo must infer 300-nit scene_max");
			}

			auto renderRgba32 = [&](const pl_hdr_metadata& srcHdr, float dstPeakNits,
				const pl_tone_map_function* tmFn, const wchar_t* label) -> std::vector<float>
			{
				pl_frame image = MakeFloatRgbFrame(srcTex.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				image.color.hdr = srcHdr;

				pl_frame out = MakeFloatRgbFrame(dstTex32.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				out.color.hdr.prim = srcHdr.prim;
				out.color.hdr.min_luma = 0.005f;
				out.color.hdr.max_luma = dstPeakNits;

				pl_color_map_params cmap = pl_color_map_default_params;
#if PL_API_VER >= 388
				cmap.dynamic_target = false;
#endif
#if defined(PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH)
				// VP-V pathway colour-map configuration (CoreSegments.inl, A-H1): identity-PQ pass-through opt-in.
				cmap.vpv_identity_pq_passthrough = true;
#endif
				cmap.tone_mapping_function = tmFn;
				cmap.metadata = PL_HDR_METADATA_ANY;
				cmap.contrast_recovery = 0.0f;
				cmap.gamut_mapping = &pl_gamut_map_clip;

				pl_render_params params = pl_render_fast_params;
				params.color_map_params = &cmap;
				params.peak_detect_params = nullptr;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
				params.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				params.output_fbo_float32 = true;
#endif
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params),
					(std::wstring(label) + L": pl_render_image failed").c_str());
				pl_gpu_finish(gpu);

				std::vector<float> dlBuf(srcRgba.size(), 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = dstTex32.tex;
				dl.ptr = dlBuf.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl),
					(std::wstring(label) + L": pl_tex_download failed").c_str());

				// Every rendered pixel must be finite and achromatic-neutral (R == G == B).
				for (size_t i = 0; i < dlBuf.size(); i += 4u)
				{
					const float r = dlBuf[i + 0];
					const float g = dlBuf[i + 1];
					const float b = dlBuf[i + 2];
					Assert::IsTrue(std::isfinite(r) && std::isfinite(g) && std::isfinite(b), label);
					Assert::IsTrue(std::fabs(r - g) < 2e-3f && std::fabs(g - b) < 2e-3f, label);
				}
				return dlBuf;
			};

			auto sampleR = [&](const std::vector<float>& buf, int x) -> float
			{
				return buf[(static_cast<size_t>(kMidRow) * kWidth + static_cast<size_t>(x)) * 4u];
			};

			// 1. Active ST 2094-40 GPU tone mapping onto a 200-nit BT.2020 PQ target.
			const std::vector<float> brightOut = renderRgba32(brightHdr, 200.0f, &pl_tone_map_st2094_40, L"st2094-40 bright 4000->200");
			const std::vector<float> darkOut = renderRgba32(darkHdr, 200.0f, &pl_tone_map_st2094_40, L"st2094-40 dark 300->200");

			// Monotonic PQ ramp check on both active renders + clean BTB/WTW ordering (no NaN/wraparound).
			for (const auto* buf : { &brightOut, &darkOut })
			{
				float prev = sampleR(*buf, kRampStart);
				for (int i = 1; i < kRampLen; ++i)
				{
					const float cur = sampleR(*buf, kRampStart + i);
					Assert::IsTrue(cur >= prev - 1e-3f, L"GPU ST 2094-40 PQ ramp must remain monotonic");
					prev = cur;
				}
				const float btbVal = sampleR(*buf, kBtbX);
				const float rampLo = sampleR(*buf, kRampStart);
				const float rampHi = sampleR(*buf, kRampStart + kRampLen - 1);
				const float wtwVal = sampleR(*buf, kWtwX);
				Assert::IsTrue(btbVal <= rampLo + 1e-3f, L"BTB must never wrap positive above black during tone mapping");
				Assert::IsTrue(wtwVal >= rampHi - 1e-3f, L"WTW must never collapse below peak white during tone mapping");
			}

			// ST 2094-40 direction & measurability: 300-nit dark scene must render measurably brighter than
			// 4000-nit bright scene at both the 100-nit midtone patch and the 300-nit highlight patch.
			const float brightMid = sampleR(brightOut, kMidtoneX);
			const float darkMid = sampleR(darkOut, kMidtoneX);
			const float brightHi = sampleR(brightOut, kHighlightX);
			const float darkHi = sampleR(darkOut, kHighlightX);
			Assert::IsTrue(darkMid > brightMid + 0.01f,
				(L"ST 2094-40 GPU dark-scene midtone must be measurably brighter than bright-scene midtone (dark=" +
					std::to_wstring(darkMid) + L", bright=" + std::to_wstring(brightMid) + L")").c_str());
			Assert::IsTrue(darkHi > brightHi + 0.01f,
				(L"ST 2094-40 GPU dark-scene highlight must be measurably brighter than bright-scene highlight (dark=" +
					std::to_wstring(darkHi) + L", bright=" + std::to_wstring(brightHi) + L")").c_str());

			// Also verify VP's custom Hdr10PlusCurve::Function() pl_tone_map_function callback on GPU.
			{
				const std::vector<float> vpBright = renderRgba32(brightHdr, 200.0f, &Hdr10PlusCurve::Function(), L"vp-st2094-40 bright");
				const std::vector<float> vpDark = renderRgba32(darkHdr, 200.0f, &Hdr10PlusCurve::Function(), L"vp-st2094-40 dark");
				Assert::IsTrue(sampleR(vpDark, kMidtoneX) > sampleR(vpBright, kMidtoneX) + 0.01f,
					L"VP Hdr10PlusCurve::Function() on GPU must also map dark scene brighter than bright scene");
			}

			// 2. Mandatory in-test negative control: static unpopulated HDR10 metadata on the exact same
			//    GPU texture and pl_render_params renders both scenes identically AND over-darkens the 300-nit scene.
			const std::vector<float> staticRunA = renderRgba32(staticHdr, 200.0f, &pl_tone_map_st2094_40, L"static HDR10 control A");
			const std::vector<float> staticRunB = renderRgba32(staticHdr, 200.0f, &pl_tone_map_st2094_40, L"static HDR10 control B");
			float maxStaticDiff = 0.0f;
			for (size_t i = 0; i < staticRunA.size(); ++i)
				maxStaticDiff = (std::max)(maxStaticDiff, std::fabs(staticRunA[i] - staticRunB[i]));
			Assert::AreEqual(0.0f, maxStaticDiff, 0.0f,
				L"Negative control: static unpopulated HDR10 metadata must render both scenes identically");

			const float staticMid = sampleR(staticRunA, kMidtoneX);
			const float staticHi = sampleR(staticRunA, kHighlightX);
			Assert::IsTrue(darkMid > staticMid + 0.01f && darkHi > staticHi + 0.01f,
				(L"Negative control: static HDR10 over-darkens 300-nit dark scene compared to HDR10+ (darkMid=" +
					std::to_wstring(darkMid) + L", staticMid=" + std::to_wstring(staticMid) + L")").c_str());

			// 3. GPU BTB/WTW unclipped preservation when target display peak (1000 nits) covers the
			//    HDR10+ dark scene peak (300 nits) on RGBA32F, paired with a [0, 1] UNORM negative control.
			const std::vector<float> passthroughOut = renderRgba32(
				darkHdr, 1000.0f, &pl_tone_map_st2094_40, L"HDR10+ passthrough 300<=1000 BTB/WTW");
			const float passBtb = sampleR(passthroughOut, kBtbX);
			const float passWtw = sampleR(passthroughOut, kWtwX);
			Assert::IsTrue(passBtb < -0.05f && std::fabs(passBtb - kBtbPq) <= 1e-3f,
				(L"HDR10+ passthrough (300 <= 1000 nits) must preserve BTB unclipped (got " + std::to_wstring(passBtb) + L")").c_str());
			Assert::IsTrue(passWtw > 1.05f && std::fabs(passWtw - kWtwPq) <= 1e-3f,
				(L"HDR10+ passthrough (300 <= 1000 nits) must preserve WTW unclipped (got " + std::to_wstring(passWtw) + L")").c_str());

			// BTB/WTW negative control: exact same render into a [0, 1] RGBA16 UNORM target clips both excursions.
			{
				ScopedTex dstUnorm{ gpu, nullptr };
				pl_tex_params dpu{};
				dpu.w = kWidth;
				dpu.h = kHeight;
				dpu.format = fmtUnorm16;
				dpu.renderable = true;
				dpu.host_readable = true;
				dstUnorm.tex = pl_tex_create(gpu, &dpu);
				Assert::IsNotNull(dstUnorm.tex, L"Failed to create RGBA16 UNORM negative-control target");

				pl_frame image = MakeFloatRgbFrame(srcTex.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				image.color.hdr = darkHdr;
				pl_frame outUnorm = MakeFloatRgbFrame(dstUnorm.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				outUnorm.color.hdr.prim = darkHdr.prim;
				outUnorm.color.hdr.min_luma = 0.005f;
				outUnorm.color.hdr.max_luma = 1000.0f;

				pl_color_map_params cmap = pl_color_map_default_params;
				cmap.tone_mapping_function = &pl_tone_map_st2094_40;
				cmap.metadata = PL_HDR_METADATA_ANY;
				cmap.contrast_recovery = 0.0f;
				cmap.gamut_mapping = &pl_gamut_map_clip;
#if PL_API_VER >= 388
				cmap.dynamic_target = false;
#endif
#if defined(PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH)
				// Match the RGBA32F pass configuration so the UNORM negative control isolates target-format clipping.
				cmap.vpv_identity_pq_passthrough = true;
#endif

				pl_render_params params = pl_render_fast_params;
				params.color_map_params = &cmap;
				params.peak_detect_params = nullptr;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &outUnorm, &params),
					L"UNORM BTB/WTW negative-control render failed");
				pl_gpu_finish(gpu);

				std::vector<uint16_t> unormBuf(static_cast<size_t>(kWidth) * kHeight * 4u, 0u);
				pl_tex_transfer_params dl{};
				dl.tex = dstUnorm.tex;
				dl.ptr = unormBuf.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"UNORM BTB/WTW negative-control download failed");

				const float unormBtb = static_cast<float>(unormBuf[(static_cast<size_t>(kMidRow) * kWidth + kBtbX) * 4u]) / 65535.0f;
				const float unormWtw = static_cast<float>(unormBuf[(static_cast<size_t>(kMidRow) * kWidth + kWtwX) * 4u]) / 65535.0f;
				Assert::IsTrue(std::fabs(unormBtb - kBtbPq) >= 0.06f,
					L"Negative control: UNORM target must clip BTB to >= 0");
				Assert::IsTrue(std::fabs(unormWtw - kWtwPq) >= 0.06f,
					L"Negative control: UNORM target must clip WTW to <= 1");
			}
		}

		// CRIT-1 / HIGH-3: GPU WARP parity between VP's Hdr10PlusCurve::Function() and vendored
		// pl_tone_map_st2094_40 at D == T (1000 -> 400 nits, knee_x = 0.20, knee_y = 0.50),
		// verifying exact linear-luminance shadow preservation at 1.15 nits (NOT PQ-distorted 13.9 nits)
		// and tight ramp-wide GPU parity with negative controls.
		BEGIN_TEST_METHOD_ATTRIBUTE(VpSt209440MatchesLibplaceboSt209440AtAuthoredTargetOnGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpSt209440MatchesLibplaceboSt209440AtAuthoredTargetOnGpu)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP GPU fixture");
			std::string plLog;
			ScopedLogCapture logGuard(fixture, plLog);

			pl_gpu gpu = fixture.Gpu();
			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32, L"No host-readable RGBA32F format is available");

			// 256x16 BT.2020 PQ plate:
			//   [  0,  32): 1.15-nit shadow patch (CRIT-1 exact check)
			//   [ 32, 192): 160-step monotonic PQ ramp from PQ(0.005 nits) to PQ(1000 nits)
			//   [192, 224): 100-nit linear-zone patch (below 200-nit knee -> exact 1:1)
			//   [224, 256): 500-nit Bezier-zone highlight patch (above 200-nit knee)
			constexpr int kWidth = 256;
			constexpr int kHeight = 16;
			constexpr int kMidRow = kHeight / 2;
			constexpr int kShadowX = 16;
			constexpr int kRampStart = 32;
			constexpr int kRampLen = 160;
			constexpr int kMid100X = 208;
			constexpr int kHi500X = 240;

			const float kShadowPq = static_cast<float>(DvMath::PqFromNits(1.15));
			const float kMinPq = static_cast<float>(DvMath::PqFromNits(0.005));
			const float kMaxPq1000 = static_cast<float>(DvMath::PqFromNits(1000.0));
			const float kMid100Pq = static_cast<float>(DvMath::PqFromNits(100.0));
			const float kHi500Pq = static_cast<float>(DvMath::PqFromNits(500.0));

			std::vector<float> srcRgba(static_cast<size_t>(kWidth) * kHeight * 4u, 1.0f);
			for (int y = 0; y < kHeight; ++y)
			{
				for (int x = 0; x < kWidth; ++x)
				{
					float pq = 0.0f;
					if (x < kRampStart)
						pq = kShadowPq;
					else if (x < kRampStart + kRampLen)
					{
						const float t = static_cast<float>(x - kRampStart) / static_cast<float>(kRampLen - 1);
						pq = kMinPq + t * (kMaxPq1000 - kMinPq);
					}
					else if (x < 224)
						pq = kMid100Pq;
					else
						pq = kHi500Pq;

					const size_t idx = (static_cast<size_t>(y) * kWidth + static_cast<size_t>(x)) * 4u;
					srcRgba[idx + 0] = pq;
					srcRgba[idx + 1] = pq;
					srcRgba[idx + 2] = pq;
					srcRgba[idx + 3] = 1.0f;
				}
			}

			ScopedTex srcTex{ gpu, nullptr };
			pl_tex_params sp{};
			sp.w = kWidth;
			sp.h = kHeight;
			sp.format = fmt32;
			sp.sampleable = true;
			sp.initial_data = srcRgba.data();
			srcTex.tex = pl_tex_create(gpu, &sp);
			Assert::IsNotNull(srcTex.tex, L"Failed to create RGBA32F source texture");

			ScopedTex dstTex32{ gpu, nullptr };
			pl_tex_params dp32{};
			dp32.w = kWidth;
			dp32.h = kHeight;
			dp32.format = fmt32;
			dp32.renderable = true;
			dp32.host_readable = true;
			dstTex32.tex = pl_tex_create(gpu, &dp32);
			Assert::IsNotNull(dstTex32.tex, L"Failed to create RGBA32F target texture");

			HDRData master1000 = Bt2020Master4000();
			master1000.masteringDisplayMinLuminance = static_cast<double>(PL_COLOR_HDR_BLACK);
			master1000.masteringDisplayMaxLuminance = 1000.0;
			master1000.maxCll = 1000.0;
			master1000.maxFall = 200.0;
			const SceneDescriptor staticBase = SceneDescriptorParsers::FromStaticHdr(&master1000);

			// Exact D == T = 400 nit ST 2094-40 scene: knee_x = 819/4095 = 0.20 exact, knee_y = 2048/4095 ~ 0.5001.
			const Hdr10PlusMetadata sceneMeta = DecodeSyntheticT35Scene(
				1000u, 150u, 400u,
				819u, 2048u,
				{ 634u, 757u, 859u, 941u, 992u });
			const SceneDescriptor dynScene = SceneDescriptorParsers::FromHdr10Plus(sceneMeta, staticBase);
			const DisplayProfile display;
			const pl_hdr_metadata hdr1000 = MappingPolicies::ToLibplaceboHdrMetadata(dynScene, display, MappingPolicies::Default());
			Assert::IsTrue(pl_hdr_metadata_contains(&hdr1000, PL_HDR_METADATA_HDR10PLUS));

			auto renderPlate = [&](const pl_hdr_metadata& srcHdr, const pl_tone_map_function* tmFn, const wchar_t* label) -> std::vector<float>
			{
				pl_frame image = MakeFloatRgbFrame(srcTex.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				image.color.hdr = srcHdr;

				pl_frame out = MakeFloatRgbFrame(dstTex32.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				out.color.hdr.prim = srcHdr.prim;
				out.color.hdr.min_luma = PL_COLOR_HDR_BLACK;
				out.color.hdr.max_luma = 400.0f;

				pl_color_map_params cmap = pl_color_map_default_params;
#if PL_API_VER >= 388
				cmap.dynamic_target = false;
#endif
#if defined(PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH)
				// VP-V pathway colour-map configuration (CoreSegments.inl, A-H1): identity-PQ pass-through opt-in.
				cmap.vpv_identity_pq_passthrough = true;
#endif
				cmap.tone_mapping_function = tmFn;
				cmap.metadata = PL_HDR_METADATA_ANY;
				cmap.contrast_recovery = 0.0f;
				cmap.gamut_mapping = &pl_gamut_map_clip;

				pl_render_params params = pl_render_fast_params;
				params.color_map_params = &cmap;
				params.peak_detect_params = nullptr;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
				params.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				params.output_fbo_float32 = true;
#endif
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params),
					(std::wstring(label) + L": pl_render_image failed").c_str());
				pl_gpu_finish(gpu);

				std::vector<float> dlBuf(srcRgba.size(), 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = dstTex32.tex;
				dl.ptr = dlBuf.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl),
					(std::wstring(label) + L": pl_tex_download failed").c_str());
				return dlBuf;
			};

			auto sampleR = [&](const std::vector<float>& buf, int x) -> float
			{
				return buf[(static_cast<size_t>(kMidRow) * kWidth + static_cast<size_t>(x)) * 4u];
			};

			const std::vector<float> plOut = renderPlate(hdr1000, &pl_tone_map_st2094_40, L"pl_tone_map_st2094_40 D==T");
			const std::vector<float> vpOut = renderPlate(hdr1000, &Hdr10PlusCurve::Function(), L"Hdr10PlusCurve::Function D==T");

			// 1. Shadow preservation at 1.15 nits on GPU for BOTH vendored libplacebo and VP curve.
			const double plShadowNits = DvMath::NitsFromPq(static_cast<double>(sampleR(plOut, kShadowX)));
			const double vpShadowNits = DvMath::NitsFromPq(static_cast<double>(sampleR(vpOut, kShadowX)));
			Assert::AreEqual(1.15, plShadowNits, 0.08,
				L"Vendored pl_tone_map_st2094_40 must preserve 1.15-nit shadow on GPU");
			Assert::AreEqual(1.15, vpShadowNits, 0.08,
				L"VP Hdr10PlusCurve::Function() must preserve 1.15-nit shadow on GPU (NOT PQ-distorted 13.9 nits)");

			// 2. Linear zone preservation at 100 nits (< 200-nit knee) and smooth Bezier roll-off at 500 nits.
			const double plMid100Nits = DvMath::NitsFromPq(static_cast<double>(sampleR(plOut, kMid100X)));
			const double vpMid100Nits = DvMath::NitsFromPq(static_cast<double>(sampleR(vpOut, kMid100X)));
			Assert::AreEqual(100.0, plMid100Nits, 2.0, L"pl_tone_map_st2094_40 must preserve 100-nit below-knee patch");
			Assert::AreEqual(100.0, vpMid100Nits, 2.0, L"Hdr10PlusCurve::Function() must preserve 100-nit below-knee patch");
			const double vpHi500Nits = DvMath::NitsFromPq(static_cast<double>(sampleR(vpOut, kHi500X)));
			Assert::IsTrue(vpHi500Nits > 200.0 && vpHi500Nits < 400.0,
				L"500-nit highlight must roll off smoothly inside (200, 400) nits");

			// 3. Ramp-wide GPU parity between Hdr10PlusCurve::Function() and vendored pl_tone_map_st2094_40 at D == T.
			float maxAbsPqDiff = 0.0f;
			for (int x = 0; x < kWidth; ++x)
			{
				const float diff = std::fabs(sampleR(vpOut, x) - sampleR(plOut, x));
				maxAbsPqDiff = (std::max)(maxAbsPqDiff, diff);
			}
			Assert::IsTrue(maxAbsPqDiff <= 2e-3f,
				(L"VP Hdr10PlusCurve::Function() must match vendored pl_tone_map_st2094_40 on GPU at D==T (maxDiff=" +
					std::to_wstring(maxAbsPqDiff) + L")").c_str());

			// 4. Negative controls on the exact same GPU plate:
			//    (a) Broken PQ-domain OOTF prediction at 1.15 nits (~13.9 nits) differs hugely from GPU output.
			const double pqBugShadow = (0.50 / 0.20) * (DvMath::PqFromNits(1.15) / DvMath::PqFromNits(1000.0)) * DvMath::PqFromNits(400.0);
			Assert::IsTrue(std::fabs(pqBugShadow - static_cast<double>(sampleR(vpOut, kShadowX))) > 0.15,
				L"Negative control: PQ-domain OOTF diverges > 0.15 PQ from linear-luminance GPU output at 1.15 nits");

			//    (b) Mismatched 4000-nit scene peak on the exact same GPU plate shifts 500-nit output measurably,
			//        proving the GPU parity check is genuinely sensitive to ST 2094-40 metadata.
			const Hdr10PlusMetadata mismatchMeta = DecodeSyntheticT35Scene(
				4000u, 800u, 400u,
				102u, 1024u,
				{ 430u, 573u, 685u, 777u, 849u });
			const pl_hdr_metadata hdr4000 = MappingPolicies::ToLibplaceboHdrMetadata(
				SceneDescriptorParsers::FromHdr10Plus(mismatchMeta, staticBase), display, MappingPolicies::Default());
			const std::vector<float> mismatchOut = renderPlate(hdr4000, &pl_tone_map_st2094_40, L"negative control 4000->400");
			const float mismatchDiff = std::fabs(sampleR(mismatchOut, kHi500X) - sampleR(plOut, kHi500X));
			Assert::IsTrue(mismatchDiff > 0.04f,
				L"Negative control: changing scene_max 1000 -> 4000 must shift 500-nit GPU output by > 0.04 PQ");
		}
	};
}
