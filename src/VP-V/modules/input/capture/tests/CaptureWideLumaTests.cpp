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
			std::string log;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			fixture.CaptureLog(&log);
			struct PlTexGuard
			{
				pl_gpu g = nullptr;
				pl_tex tex = nullptr;
				~PlTexGuard() { if (g && tex) pl_tex_destroy(g, &tex); }
			};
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
					PlTexGuard rgbGuard{ gpu }, legacyLumaGuard{ gpu }, wideLumaGuard{ gpu }, wideRgbGuard{ gpu };
					unpack.SetWideLuma(false);
					Assert::IsTrue(unpack.Unpack(encoding, bt2020, source.data(), rowBytes, width, height, rgbGuard.tex, legacyLumaGuard.tex));
					const std::vector<uint16_t> off = download(legacyLumaGuard.tex), picture = download(rgbGuard.tex);
					unpack.SetWideLuma(true);
					Assert::IsTrue(unpack.Unpack(encoding, bt2020, source.data(), rowBytes, width, height, wideRgbGuard.tex, wideLumaGuard.tex));
					const std::vector<uint16_t> on = download(wideLumaGuard.tex);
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
					// Negative control (LS-IN-CAP item 6, S01 L12): perturb the PRODUCTION output, not a value built here.
					// The first 36-byte block of row 0 (R12 pixels 0-7) is set to all ones or all zeros, whichever is
					// farther from pixel 0's legacy luma (every R12B / R12L channel then reads 4095 or 0; all-equal bytes
					// are invariant under R12B's word byte swap), and GpuRgbUnpack runs again with the wide luma on.
					// Its output must then fail BOTH checks above against the unperturbed frame's values at pixel 0:
					//   - the axis law of the unperturbed picture: y12 moves to 4095 (white) or 0 (black);
					//   - the 73-unit gap to the unperturbed legacy luma: off[0] < 32768 and the new luma is AxisQ6(4095)
					//     (the top of the axis), or off[0] >= 32768 and the new luma is 0, a distance of more than 73.
					{
						std::vector<BYTE> perturbed = source;
						const BYTE fill = off[0] < 32768u ? BYTE(0xFF) : BYTE(0x00);
						std::fill(perturbed.begin(), perturbed.begin() + 36, fill);
						PlTexGuard perturbedRgbGuard{ gpu }, perturbedLumaGuard{ gpu };
						unpack.SetWideLuma(true);
						Assert::IsTrue(unpack.Unpack(encoding, bt2020, perturbed.data(), rowBytes, width, height, perturbedRgbGuard.tex, perturbedLumaGuard.tex));
						unpack.SetWideLuma(false);
						const std::vector<uint16_t> mutated = download(perturbedLumaGuard.tex);
						const int64_t q0 = picture[0] >> 4, q1 = picture[1] >> 4, q2 = picture[2] >> 4;
						const uint32_t unperturbedWant = Vpv::AnalysisDomain::AxisQ6(
							Vpv::AnalysisDomain::Luma12FromRgb12(cy[0], cy[1], cy[2], q0, q1, q2), 4095, Vpv::AnalysisDomain::AxisLaw::Scale);
						Assert::AreNotEqual(unperturbedWant, static_cast<uint32_t>(mutated[0]),
							L"negative control: a perturbed production output fails the axis-law check");
						Assert::IsFalse(withinGap(mutated[0], off[0]),
							L"negative control: a perturbed production output fails the 73-unit gap check");
					}
				}
			Assert::IsTrue(sawFraction);
			AssertCleanLibplaceboLog(log);
		}
	};
}
