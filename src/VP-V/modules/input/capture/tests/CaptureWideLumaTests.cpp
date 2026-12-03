// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// S-2a GPU twin parity: GpuRgbUnpack's opt-in wide R12 matcher luma (Q6 fractions on the 10-bit axis, AnalysisAxis10.h
// au_axis_q6_scale) against the CPU law (Luma12FromRgb12 + AxisQ6 Scale), and the default-off path staying the legacy
// ten-bit luma (<< 6) within the exact derived worst-case Q6 rounding envelope (<= 73 Q6 units). New file: CaptureUnpackHookTests is not edited.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/input/source_analysis/AnalysisAxis10.h>

namespace VideoProcessorTest
{
	TEST_CLASS(CaptureWideLumaTests)
	{
	public:
		TEST_METHOD(WideLumaMatchesTheAxisLawAndOffStaysLegacy)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			GpuRgbUnpack unpack(fixture.Log(), gpu);
			unpack.SetHostReadableForTest(true);
			auto download = [&](pl_tex tex)
			{
				std::vector<uint16_t> samples(static_cast<size_t>(tex->params.w) * tex->params.h * tex->params.format->num_components);
				pl_tex_transfer_params d{};
				d.tex = tex;
				d.ptr = samples.data();
				Assert::IsTrue(pl_tex_download(gpu, &d), L"plane not host-readable");
				return samples;
			};
			uint32_t seed = 0x51ed270bu;
			auto next = [&seed]() { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
			const int64_t bt709[3] = { 13933, 46871, 4732 }, rec2020[3] = { 17218, 44444, 3886 };
			bool sawFraction = false;
			for (const VideoFrameEncoding encoding : { VideoFrameEncoding::R12B, VideoFrameEncoding::R12L })
				for (const bool bt2020 : { false, true })
				{
					const int width = 104, height = 104;   // PRE-C2 fixture: Bill's DisplayMode check (unchanged) requires height >= 100
					VideoStateComPtr state = new VideoState();
					state->valid = true;
					state->displayMode = std::make_shared<DisplayMode>(width, height, false, 24000, 1001);
					state->videoFrameEncoding = encoding;
					state->colorspace = bt2020 ? ColorSpace::BT_2020 : ColorSpace::REC_709;
					const size_t rowBytes = static_cast<size_t>(state->BytesPerRow());
					std::vector<BYTE> source(static_cast<size_t>(state->BytesPerFrame()));
					for (BYTE& b : source) b = static_cast<BYTE>(next());
					pl_tex rgb = nullptr, legacyLuma = nullptr, wideLuma = nullptr, wideRgb = nullptr;
					unpack.SetWideLuma(false);
					Assert::IsTrue(unpack.Unpack(encoding, bt2020, source.data(), rowBytes, width, height, rgb, legacyLuma));
					const std::vector<uint16_t> off = download(legacyLuma), picture = download(rgb);
					unpack.SetWideLuma(true);
					Assert::IsTrue(unpack.Unpack(encoding, bt2020, source.data(), rowBytes, width, height, wideRgb, wideLuma));
					const std::vector<uint16_t> on = download(wideLuma);
					unpack.SetWideLuma(false);   // the default again
					const int64_t* cy = bt2020 ? rec2020 : bt709;
					// Exact algebraic worst-case Q6 gap between wide AxisQ6(y12, 4095, Scale) and legacy (y10 << 6):
					//   - Wide path: y12 rounds (cy.p)/65536 (<= 0.5 12-bit code = <= 8 Q6), AxisQ6 rounds (<= 0.5 Q6) -> <= 8.5 Q6.
					//   - Legacy path (GpuRgbUnpack): each channel rounds t = (p*1023+2047)/4095 (<= 0.5 10-bit), matrix rounds y10
					//     (<= 0.5 10-bit); with BT.2020 coeff sum 65548/65536 this is <= 1.0002 ten-bit code = <= 64.01 Q6.
					//   - Triangle inequality ceiling: ceil(8.5 + 64.01) = 73 Q6 units.
					static constexpr int kMaxDerivedQ6Gap = 73;
					auto withinGap = [](uint16_t wide, uint16_t legacy) {
						return std::abs(static_cast<int>(wide) - static_cast<int>(legacy)) <= kMaxDerivedQ6Gap;
					};
					for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i)
					{
						// The picture holds the 12-bit value << 4: recover p exactly and run the CPU law.
						const int64_t p0 = picture[i * 4] >> 4, p1 = picture[i * 4 + 1] >> 4, p2 = picture[i * 4 + 2] >> 4;
						const uint32_t y12 = Vpv::AnalysisDomain::Luma12FromRgb12(cy[0], cy[1], cy[2], p0, p1, p2);
						const uint32_t want = Vpv::AnalysisDomain::AxisQ6(y12, 4095, Vpv::AnalysisDomain::AxisLaw::Scale);
						if (on[i] != want)
							Assert::Fail((std::wstring(L"wide luma differs from the CPU axis law at ") + std::to_wstring(i) + L": " +
								std::to_wstring(on[i]) + L" vs " + std::to_wstring(want)).c_str());
						Assert::AreEqual(static_cast<uint32_t>(0), static_cast<uint32_t>(off[i] & 63u));   // legacy: whole ten-bit codes
						Assert::IsTrue(withinGap(on[i], off[i]), L"wide luma must stay within derived 73 Q6 rounding bound of legacy");
						if ((on[i] & 63u) != 0u) sawFraction = true;
					}
					// Negative control: corrupting a pixel by kMaxDerivedQ6Gap + 1 Q6 units violates the derived bound.
					const uint16_t corrupted = (off[0] + static_cast<uint16_t>(kMaxDerivedQ6Gap + 1) <= 65535u)
						? static_cast<uint16_t>(off[0] + kMaxDerivedQ6Gap + 1)
						: static_cast<uint16_t>(off[0] - (kMaxDerivedQ6Gap + 1));
					Assert::IsFalse(withinGap(corrupted, off[0]), L"negative control: perturbation beyond kMaxDerivedQ6Gap must fail");
					pl_tex_destroy(gpu, &rgb);
					pl_tex_destroy(gpu, &legacyLuma);
					pl_tex_destroy(gpu, &wideLuma);
					pl_tex_destroy(gpu, &wideRgb);
				}
			Assert::IsTrue(sawFraction);
		}
	};
}
