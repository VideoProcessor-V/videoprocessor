// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P10 D5 phase D1 (12-bit, owner ruling 2026-11-12): DvTunnelTapLaw carries the full 12-bit intensity,
// bit-exact with DolbyVisionTunnelUnpackReference for every container x alignment x range and all 4096
// values in both pair positions, plus random frames. The legacy ten-bit CPU tap (AnalysisLumaSource,
// PackedDolbyVision422) stays provable: its result is the 12-bit result >> 2. CPU only.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/modules/input/signal/DvTunnelTapLaw.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		const VideoFrameEncoding kContainers[] = { VideoFrameEncoding::R210, VideoFrameEncoding::R10b, VideoFrameEncoding::R10l };

		inline uint32_t NextRandom(uint32_t& seed)
		{
			seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
			return seed;
		}

		// Independent ITU-R BT.2100 12-bit narrow-range integer law (studio black 16*16=256, excursion 219*16=3504,
		// studio white 3760, full-range white 4095; zero self-reference to DvTunnelTapLaw or RoundDivide).
		inline uint16_t IndependentBt2100Limited12(int code12)
		{
			const long long mapped = std::llround(256.0 + static_cast<double>(code12) * 3504.0 / 4095.0);
			return static_cast<uint16_t>(mapped < 0LL ? 0 : (mapped > 4095LL ? 4095 : mapped));
		}

		inline uint16_t IndependentTapRange12(int code12, bool fullRange)
		{
			return fullRange ? IndependentBt2100Limited12(code12) : static_cast<uint16_t>(code12);
		}

		// Independent wire-bit packer written directly from HDMI 1.4a section 6.5.4 and SMPTE RP 210 / R10b / R10l
		// byte layouts (zero calls to DolbyVisionTunnelUnpackReference::ContainerBigEndian / ContainerShift).
		inline void PackWireDvTunnelWord(uint8_t out[4], VideoFrameEncoding container, int alignment,
			uint16_t intensity12, uint16_t chroma12, uint32_t junkBits)
		{
			const uint32_t r8 = (static_cast<uint32_t>(chroma12) >> 4) & 0xFFu;
			const uint32_t g8 = (static_cast<uint32_t>(intensity12) >> 4) & 0xFFu;
			const uint32_t b8 = ((static_cast<uint32_t>(chroma12) & 0xFu) << 4) | (static_cast<uint32_t>(intensity12) & 0xFu);
			const uint32_t jR = junkBits & 3u;
			const uint32_t jG = (junkBits >> 2) & 3u;
			const uint32_t jB = (junkBits >> 4) & 3u;
			const uint32_t jPad = (junkBits >> 6) & 3u;
			const bool highAligned = (alignment == 1);
			const uint32_t r10 = highAligned ? ((r8 << 2) | jR) : ((jR << 8) | r8);
			const uint32_t g10 = highAligned ? ((g8 << 2) | jG) : ((jG << 8) | g8);
			const uint32_t b10 = highAligned ? ((b8 << 2) | jB) : ((jB << 8) | b8);
			const uint32_t word = (container == VideoFrameEncoding::R210)
				? ((jPad << 30) | (r10 << 20) | (g10 << 10) | b10)
				: ((r10 << 22) | (g10 << 12) | (b10 << 2) | jPad);
			if (container != VideoFrameEncoding::R10l)
			{
				out[0] = static_cast<uint8_t>((word >> 24) & 0xFFu);
				out[1] = static_cast<uint8_t>((word >> 16) & 0xFFu);
				out[2] = static_cast<uint8_t>((word >> 8) & 0xFFu);
				out[3] = static_cast<uint8_t>(word & 0xFFu);
			}
			else
			{
				out[0] = static_cast<uint8_t>(word & 0xFFu);
				out[1] = static_cast<uint8_t>((word >> 8) & 0xFFu);
				out[2] = static_cast<uint8_t>((word >> 16) & 0xFFu);
				out[3] = static_cast<uint8_t>((word >> 24) & 0xFFu);
			}
		}

		inline void StoreRandomBytes(uint8_t out[4], uint32_t& seed)
		{
			const uint32_t r = NextRandom(seed);
			out[0] = static_cast<uint8_t>(r & 0xFFu);
			out[1] = static_cast<uint8_t>((r >> 8) & 0xFFu);
			out[2] = static_cast<uint8_t>((r >> 16) & 0xFFu);
			out[3] = static_cast<uint8_t>((r >> 24) & 0xFFu);
		}

		inline VpvAnalysisLumaSource Source(const std::vector<uint8_t>& data, int width, int height, size_t rowBytes,
			VideoFrameEncoding container, int alignment, bool fullRange)
		{
			VpvAnalysisLumaSource s;
			s.data = data.data();
			s.dataBytes = data.size();
			s.width = width;
			s.height = height;
			s.rowBytes = rowBytes;
			s.format = Vpv::AnalysisLuma::kPackedDolbyVision422;
			s.encoding = container;
			s.rgbBitAlignment = static_cast<uint8_t>(alignment);
			s.fullRangeYuv = fullRange;
			return s;
		}

		inline std::wstring Name(VideoFrameEncoding container, int alignment, bool fullRange)
		{
			const wchar_t* c = container == VideoFrameEncoding::R210 ? L"r210" :
				container == VideoFrameEncoding::R10b ? L"R10b" : L"R10l";
			return std::wstring(c) + (alignment == 1 ? L" high" : L" low") + (fullRange ? L" full" : L" limited");
		}
	}

	TEST_CLASS(DvTunnelTapLawExhaustiveTests)
	{
	public:
		TEST_METHOD(EveryIntensityInEveryContainerAlignmentAndRangeEqualsTheUnpackReference)
		{
			namespace R = DolbyVisionTunnelUnpackReference;
			Assert::AreEqual(12, DvTunnelTapLaw::kBits);
			uint32_t seed = 0x2545f491u;
			for (VideoFrameEncoding container : kContainers)
				for (int alignment = 1; alignment <= 2; ++alignment)
					for (int range = 0; range < 2; ++range)
					{
						const bool full = range == 1;
						const std::wstring what = Name(container, alignment, full);
						for (int position = 0; position < 2; ++position)
						{
							const size_t rowBytes = 12; // 8 B of pixels + 4 B padding
							std::vector<uint8_t> data(rowBytes * 4096, 0xA5);
							for (int i12 = 0; i12 < 4096; ++i12)
							{
								uint8_t* row = &data[static_cast<size_t>(i12) * rowBytes];
								const uint16_t chroma12 = static_cast<uint16_t>(NextRandom(seed) & 0xFFFu);
								const uint32_t junk = NextRandom(seed);
								PackWireDvTunnelWord(row + position * 4, container, alignment,
									static_cast<uint16_t>(i12), chroma12, junk);
								StoreRandomBytes(row + (1 - position) * 4, seed);
							}
							std::vector<uint16_t> unpacked(static_cast<size_t>(2) * 4096 * 2, 0);
							R::UnpackFrame(data.data(), rowBytes, 2, 4096, container, alignment == 1, unpacked.data());
							for (int i12 = 0; i12 < 4096; ++i12)
							{
								const uint8_t* pixel = &data[static_cast<size_t>(i12) * rowBytes + position * 4];
								const int reference = static_cast<int>(unpacked[static_cast<size_t>(i12) * 2 + position] >> 4);
								Assert::AreEqual(i12, reference, what.c_str());
								Assert::AreEqual(i12, static_cast<int>(DvTunnelTapLaw::Code12(pixel, container, alignment)), what.c_str());
								const int expected = static_cast<int>(IndependentTapRange12(i12, full));
								const int tap = DvTunnelTapLaw::TapCode(pixel, container, alignment, full);
								Assert::AreEqual(expected, tap, what.c_str());
								Assert::AreEqual(tap << 4, static_cast<int>(DvTunnelTapLaw::Tap16(pixel, container, alignment, full)), what.c_str());
								Assert::IsTrue(tap >= 0 && tap < DvTunnelTapLaw::kLevels, what.c_str());
							}
						}
					}
		}

		TEST_METHOD(TheLegacyTenBitTapIsTheTwelveBitTapShiftedRightByTwo)
		{
			// The old path stays provable against the real CPU tap (AnalysisLumaSource): limited range is exactly
			// tap12 >> 2; full range maps at another precision, so it agrees within one ten-bit code.
			uint32_t seed = 0x51ed270bu;
			for (VideoFrameEncoding container : kContainers)
				for (int alignment = 1; alignment <= 2; ++alignment)
					for (int range = 0; range < 2; ++range)
					{
						const bool full = range == 1;
						const std::wstring what = Name(container, alignment, full);
						const size_t rowBytes = 12;
						std::vector<uint8_t> data(rowBytes * 4096, 0);
						for (int i12 = 0; i12 < 4096; ++i12)
						{
							uint8_t* row = &data[static_cast<size_t>(i12) * rowBytes];
							const uint16_t chroma12 = static_cast<uint16_t>(NextRandom(seed) & 0xFFFu);
							PackWireDvTunnelWord(row, container, alignment, static_cast<uint16_t>(i12), chroma12, NextRandom(seed));
							StoreRandomBytes(row + 4, seed);
						}
						const VpvAnalysisLumaSource source = Source(data, 2, 4096, rowBytes, container, alignment, full);
						Assert::IsTrue(source.IsValid(), what.c_str());
						for (int i12 = 0; i12 < 4096; ++i12)
						{
							AnalysisLumaSample cpu;
							Assert::IsTrue(source.Sample(0, i12, cpu), what.c_str());
							const uint8_t* pixel = &data[static_cast<size_t>(i12) * rowBytes];
							const int legacy = DvTunnelTapLaw::Legacy10(DvTunnelTapLaw::TapCode(pixel, container, alignment, full));
							if (!full)
								Assert::AreEqual(static_cast<int>(cpu.luma), legacy, what.c_str());
							else
							{
								const int diff = static_cast<int>(cpu.luma) - legacy;
								Assert::IsTrue(diff >= -1 && diff <= 1, what.c_str());
							}
						}
					}
		}

		TEST_METHOD(RandomPaddedFramesEqualTheUnpackReferenceEverywhere)
		{
			namespace R = DolbyVisionTunnelUnpackReference;
			uint32_t seed = 0x9e3779b9u;
			for (VideoFrameEncoding container : kContainers)
				for (int alignment = 1; alignment <= 2; ++alignment)
					for (int range = 0; range < 2; ++range)
						for (int width : { 2, 6, 64, 130 })
						{
							const bool full = range == 1;
							const int height = 7;
							const size_t rowBytes = static_cast<size_t>(width) * 4 + 28;
							std::vector<uint8_t> data(rowBytes * height);
							for (uint8_t& b : data)
								b = static_cast<uint8_t>(NextRandom(seed));
							const std::wstring what = Name(container, alignment, full);
							const VpvAnalysisLumaSource src = Source(data, width, height, rowBytes, container, alignment, full);
							Assert::IsTrue(src.IsValid(), what.c_str());
							std::vector<uint16_t> unpacked(static_cast<size_t>(width) * height * 2, 0);
							R::UnpackFrame(data.data(), rowBytes, width, height, container, alignment == 1, unpacked.data());
							std::vector<uint16_t> rowTap(static_cast<size_t>(width), 0);
							for (int y = 0; y < height; ++y)
							{
								DvTunnelTapLaw::SourceTapRow12(src, y, rowTap.data());
								for (int x = 0; x < width; ++x)
								{
									const uint8_t* pixel = &data[static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x) * 4];
									const int i12 = static_cast<int>(unpacked[static_cast<size_t>(y) * width + x] >> 4);
									const int expected = static_cast<int>(IndependentTapRange12(i12, full));
									uint16_t tapFromSource = 0;
									Assert::IsTrue(DvTunnelTapLaw::SourceTap12(src, x, y, tapFromSource), what.c_str());
									Assert::AreEqual(expected, static_cast<int>(tapFromSource), what.c_str());
									Assert::AreEqual(expected, static_cast<int>(rowTap[static_cast<size_t>(x)]), what.c_str());
									Assert::AreEqual(expected, static_cast<int>(DvTunnelTapLaw::TapCode(pixel, container, alignment, full)), what.c_str());
								}
							}
						}
		}

		TEST_METHOD(TheRangeTableIsTheTwelveBitMapAndLimitedIsTheIdentity)
		{
			static uint16_t table[DvTunnelTapLaw::kLevels];
			DvTunnelTapLaw::BuildRangeTable(table);
			int previous = -1;
			int floorTruncDivergences = 0;
			int pow2DenomDivergences = 0;
			for (int code = 0; code < DvTunnelTapLaw::kLevels; ++code)
			{
				const int independent = static_cast<int>(IndependentBt2100Limited12(code));
				const int integerSpec = static_cast<int>(256 + (static_cast<int64_t>(code) * 3504 + 2047) / 4095);
				Assert::AreEqual(independent, integerSpec, L"double and exact integer BT.2100 narrow-range formulas agree");
				Assert::AreEqual(independent, static_cast<int>(DvTunnelTapLaw::FullLumaToLimited12(code)));
				Assert::AreEqual(independent, static_cast<int>(table[code]));
				Assert::AreEqual(independent, static_cast<int>(DvTunnelTapLaw::ToLimited(static_cast<uint16_t>(code), true)));
				Assert::AreEqual(code, static_cast<int>(DvTunnelTapLaw::ToLimited(static_cast<uint16_t>(code), false)));
				Assert::IsTrue(static_cast<int>(table[code]) >= previous, L"table must be monotonic");
				previous = table[code];

				// Same-domain negative controls: unrounded floor truncation and /4096 denominator both diverge on interior codes.
				const int naiveFloor = static_cast<int>(256 + (static_cast<int64_t>(code) * 3504) / 4095);
				const int naive4096 = static_cast<int>(256 + (static_cast<int64_t>(code) * 3504 + 2048) / 4096);
				if (naiveFloor != independent)
					++floorTruncDivergences;
				if (naive4096 != independent)
					++pow2DenomDivergences;
			}
			Assert::IsTrue(floorTruncDivergences > 2000, L"negative control: floor truncation diverges on >2000 interior codes");
			Assert::IsTrue(pow2DenomDivergences > 1500, L"negative control: /4096 denominator diverges across interior/upper codes");

			// Out-of-nominal clamp & super-white / sub-black ordering boundaries.
			for (int outOfRange : { -65535, -500, -100, -1, 4096, 4200, 65535 })
			{
				Assert::AreEqual(static_cast<int>(IndependentBt2100Limited12(outOfRange)),
					static_cast<int>(DvTunnelTapLaw::FullLumaToLimited12(outOfRange)));
			}
			Assert::AreEqual(255, static_cast<int>(DvTunnelTapLaw::FullLumaToLimited12(-1)));
			Assert::AreEqual(0, static_cast<int>(DvTunnelTapLaw::FullLumaToLimited12(-500)));
			Assert::AreEqual(3761, static_cast<int>(DvTunnelTapLaw::FullLumaToLimited12(4096)));
			Assert::AreEqual(4095, static_cast<int>(DvTunnelTapLaw::FullLumaToLimited12(65535)));

			Assert::AreEqual(256, static_cast<int>(table[0]));
			Assert::AreEqual(3760, static_cast<int>(table[4095]));
			// The studio endpoints agree with the ten-bit map's (64 / 940, times four).
			Assert::AreEqual(static_cast<int>(Vpv::AnalysisDomain::FullLumaToLimited(0, 1)) * 4, static_cast<int>(table[0]));
			Assert::AreEqual(static_cast<int>(Vpv::AnalysisDomain::FullLumaToLimited(1023, 1)) * 4, static_cast<int>(table[4095]));
		}

		TEST_METHOD(SupportsMirrorsTheCpuTapAcceptanceRules)
		{
			Assert::IsTrue(DvTunnelTapLaw::Supports(VideoFrameEncoding::R210, 1, 1920));
			Assert::IsTrue(DvTunnelTapLaw::Supports(VideoFrameEncoding::R10b, 2, 3840));
			Assert::IsTrue(DvTunnelTapLaw::Supports(VideoFrameEncoding::R10l, 1, 2));
			Assert::IsFalse(DvTunnelTapLaw::Supports(VideoFrameEncoding::R12B, 1, 1920));
			Assert::IsFalse(DvTunnelTapLaw::Supports(VideoFrameEncoding::R12L, 2, 1920));
			Assert::IsFalse(DvTunnelTapLaw::Supports(VideoFrameEncoding::R210, 0, 1920));
			Assert::IsFalse(DvTunnelTapLaw::Supports(VideoFrameEncoding::R210, 3, 1920));
			Assert::IsFalse(DvTunnelTapLaw::Supports(VideoFrameEncoding::R210, 1, 1921));
			// The same verdicts as AnalysisLumaSource::IsValid for the geometry it checks.
			std::vector<uint8_t> data(64 * 4, 0);
			for (VideoFrameEncoding container : { VideoFrameEncoding::R210, VideoFrameEncoding::R12B })
				for (int alignment = 0; alignment <= 3; ++alignment)
					for (int width : { 2, 3, 8 })
						Assert::AreEqual(DvTunnelTapLaw::Supports(container, alignment, width),
							Source(data, width, 4, static_cast<size_t>(width) * 4, container, alignment, false).IsValid());
		}

		TEST_METHOD(SourceTap12Refusals)
		{
			const int width = 8, height = 4;
			std::vector<uint8_t> bytes(static_cast<size_t>(width) * height * 4);
			uint32_t seed = 12345u;
			for (size_t i = 0; i < bytes.size(); i += 4)
				StoreRandomBytes(bytes.data() + i, seed);
			uint16_t tap = 0;
			VpvAnalysisLumaSource s = Source(bytes, width, height, static_cast<size_t>(width) * 4, VideoFrameEncoding::R210, 2, false);
			Assert::IsTrue(DvTunnelTapLaw::SourceTap12(s, 0, 0, tap), L"valid");
			Assert::IsFalse(DvTunnelTapLaw::SourceTap12(s, -1, 0, tap), L"x < 0");
			Assert::IsFalse(DvTunnelTapLaw::SourceTap12(s, width, 0, tap), L"x >= width");
			Assert::IsFalse(DvTunnelTapLaw::SourceTap12(s, 0, height, tap), L"y >= height");
			VpvAnalysisLumaSource noData = s;
			noData.data = nullptr;
			Assert::IsFalse(DvTunnelTapLaw::SourceTap12(noData, 0, 0, tap), L"no data");
			VpvAnalysisLumaSource badAlign = s;
			badAlign.rgbBitAlignment = 0;
			Assert::IsFalse(DvTunnelTapLaw::SourceTap12(badAlign, 0, 0, tap), L"alignment");
			VpvAnalysisLumaSource badContainer = s;
			badContainer.encoding = VideoFrameEncoding::BGRA_8BIT;
			Assert::IsFalse(DvTunnelTapLaw::SourceTap12(badContainer, 0, 0, tap), L"container");
			VpvAnalysisLumaSource odd = s;
			odd.width = 7;
			Assert::IsFalse(DvTunnelTapLaw::SourceTap12(odd, 0, 0, tap), L"odd width");
		}

		TEST_METHOD(SourceViewOf12FillsTheView)
		{
			const int width = 16, height = 8;
			std::vector<uint8_t> bytes(static_cast<size_t>(width) * height * 4);
			uint32_t seed = 54321u;
			for (size_t i = 0; i < bytes.size(); i += 4)
				StoreRandomBytes(bytes.data() + i, seed);
			VpvAnalysisLumaSource s = Source(bytes, width, height, static_cast<size_t>(width) * 4, VideoFrameEncoding::R210, 2, false);
			VpSkeleton::SourceFrameView view;
			Assert::IsTrue(VpFrameAnalysis::SourceViewOf12(s, view), L"view");
			Assert::IsTrue(view.Valid() && view.width == 16u && view.height == 8u && view.strideSamples == 16u, L"geometry");
			Assert::AreEqual(4, static_cast<int>(view.msbShift), L"12-bit codes in the low bits");
			Assert::IsTrue(view.keepAlive != nullptr, L"owns its codes");
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < width; ++x)
				{
					uint16_t tap = 0;
					DvTunnelTapLaw::SourceTap12(s, x, y, tap);
					Assert::AreEqual(static_cast<int>(tap), static_cast<int>(view.luma[static_cast<size_t>(y) * width + x]), L"sample");
				}
			// Refusals: another format, a short buffer.
			VpvAnalysisLumaSource other = s;
			other.format = AnalysisLumaFormat::P010;
			Assert::IsFalse(VpFrameAnalysis::SourceViewOf12(other, view), L"not a packed DV tunnel");
			VpvAnalysisLumaSource shortBuffer = s;
			shortBuffer.dataBytes = bytes.size() - 4;
			Assert::IsFalse(VpFrameAnalysis::SourceViewOf12(shortBuffer, view), L"buffer shorter than rows x height");
		}
	};
}
