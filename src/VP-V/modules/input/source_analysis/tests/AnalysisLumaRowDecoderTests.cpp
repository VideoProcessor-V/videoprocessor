// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Direct unit tests for AnalysisLumaRowDecoder.cpp (MapsToLimitedDomain, SampleLumaRow,
// SampleLuma, LumaPlaneRow, PlaneLuma, and PreparePackedDolbyVisionAnalysisFrame). CPU only.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "pch.h"
#include "CppUnitTest.h"

#include <DolbyVisionTunnelInput.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>
#include <VP-V/modules/input/source_analysis/identity/shared/BitDepthForensics.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Vpv::AnalysisDomain;

namespace Tests
{
	namespace
	{
		void WriteLittleEndian16(uint8_t* dst, uint16_t value)
		{
			dst[0] = static_cast<uint8_t>(value & 0xffu);
			dst[1] = static_cast<uint8_t>((value >> 8) & 0xffu);
		}

		void WriteLittleEndian32(uint8_t* dst, uint32_t value)
		{
			dst[0] = static_cast<uint8_t>(value & 0xffu);
			dst[1] = static_cast<uint8_t>((value >> 8) & 0xffu);
			dst[2] = static_cast<uint8_t>((value >> 16) & 0xffu);
			dst[3] = static_cast<uint8_t>((value >> 24) & 0xffu);
		}

		void WriteBigEndian32(uint8_t* dst, uint32_t value)
		{
			dst[0] = static_cast<uint8_t>((value >> 24) & 0xffu);
			dst[1] = static_cast<uint8_t>((value >> 16) & 0xffu);
			dst[2] = static_cast<uint8_t>((value >> 8) & 0xffu);
			dst[3] = static_cast<uint8_t>(value & 0xffu);
		}

		// Build a P010, P210, or DecodedDolbyVision422 buffer containing `lumaAt(x, y)`.
		std::vector<uint8_t> BuildPlanar16(
			AnalysisLumaFormat format,
			int width,
			int height,
			const std::vector<uint16_t>& lumaCodes)
		{
			const size_t rowBytes = static_cast<size_t>(width) * 2;
			const size_t chromaHeight = format == AnalysisLumaFormat::P010 ?
				static_cast<size_t>(height / 2) : static_cast<size_t>(height);
			std::vector<uint8_t> bytes(rowBytes * static_cast<size_t>(height) + rowBytes * chromaHeight, 0);
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < width; ++x)
				{
					const uint16_t code = lumaCodes[static_cast<size_t>(y) * width + x] & 0x3ffu;
					WriteLittleEndian16(bytes.data() + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x) * 2,
						static_cast<uint16_t>(code << 6));
				}
			const size_t chromaOffset = rowBytes * static_cast<size_t>(height);
			for (size_t y = 0; y < chromaHeight; ++y)
				for (int x = 0; x < width; ++x)
					WriteLittleEndian16(bytes.data() + chromaOffset + y * rowBytes + static_cast<size_t>(x) * 2,
						static_cast<uint16_t>(512u << 6));
			return bytes;
		}

		std::vector<uint8_t> BuildUyvy(int width, int height, const std::vector<uint16_t>& lumaCodes)
		{
			const size_t rowBytes = static_cast<size_t>(width) * 2;
			std::vector<uint8_t> bytes(rowBytes * static_cast<size_t>(height), 128);
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < width; ++x)
				{
					const uint8_t y8 = static_cast<uint8_t>((lumaCodes[static_cast<size_t>(y) * width + x] >> 2) & 0xffu);
					bytes[static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x / 2) * 4 + ((x & 1) ? 3 : 1)] = y8;
				}
			return bytes;
		}

		std::vector<uint8_t> BuildV210(int width, int height, const std::vector<uint16_t>& lumaCodes)
		{
			const size_t groupsPerRow = (static_cast<size_t>(width) + 5) / 6;
			const size_t rowBytes = groupsPerRow * 16;
			std::vector<uint8_t> bytes(rowBytes * static_cast<size_t>(height), 0);
			static constexpr int lumaWord[6] = { 0, 1, 1, 2, 3, 3 };
			static constexpr int lumaShift[6] = { 10, 0, 20, 10, 0, 20 };
			for (int y = 0; y < height; ++y)
			{
				for (size_t g = 0; g < groupsPerRow; ++g)
				{
					uint32_t words[4] = {
						512u | (512u << 20),
						512u << 10,
						512u | (512u << 20),
						512u << 10
					};
					for (int k = 0; k < 6; ++k)
					{
						const int x = static_cast<int>(g * 6 + k);
						const uint32_t code = x < width ? (lumaCodes[static_cast<size_t>(y) * width + x] & 0x3ffu) : 64u;
						words[lumaWord[k]] |= (code << lumaShift[k]);
					}
					uint8_t* dst = bytes.data() + static_cast<size_t>(y) * rowBytes + g * 16;
					for (int w = 0; w < 4; ++w)
						WriteLittleEndian32(dst + w * 4, words[w]);
				}
			}
			return bytes;
		}

		// Pack 8 pixels (12-bit RGB each) into one 36-byte R12B block (inverse of ReadR12BPixel).
		void PackR12BBlock(uint8_t* block, const uint16_t rgb[8][3])
		{
			auto setByte = [block](int word, int idx, uint8_t val) { block[word * 4 + idx] = val; };
			setByte(0, 3, static_cast<uint8_t>(rgb[0][0] & 0xffu));
			setByte(0, 2, static_cast<uint8_t>(((rgb[0][0] >> 8) & 0x0fu) | ((rgb[0][1] & 0x0fu) << 4)));
			setByte(0, 1, static_cast<uint8_t>((rgb[0][1] >> 4) & 0xffu));
			setByte(0, 0, static_cast<uint8_t>(rgb[0][2] & 0xffu));

			setByte(1, 3, static_cast<uint8_t>(((rgb[0][2] >> 8) & 0x0fu) | ((rgb[1][0] & 0x0fu) << 4)));
			setByte(1, 2, static_cast<uint8_t>((rgb[1][0] >> 4) & 0xffu));
			setByte(1, 1, static_cast<uint8_t>(rgb[1][1] & 0xffu));
			setByte(1, 0, static_cast<uint8_t>(((rgb[1][1] >> 8) & 0x0fu) | ((rgb[1][2] & 0x0fu) << 4)));

			setByte(2, 3, static_cast<uint8_t>((rgb[1][2] >> 4) & 0xffu));
			setByte(2, 2, static_cast<uint8_t>(rgb[2][0] & 0xffu));
			setByte(2, 1, static_cast<uint8_t>(((rgb[2][0] >> 8) & 0x0fu) | ((rgb[2][1] & 0x0fu) << 4)));
			setByte(2, 0, static_cast<uint8_t>((rgb[2][1] >> 4) & 0xffu));

			setByte(3, 3, static_cast<uint8_t>(rgb[2][2] & 0xffu));
			setByte(3, 2, static_cast<uint8_t>(((rgb[2][2] >> 8) & 0x0fu) | ((rgb[3][0] & 0x0fu) << 4)));
			setByte(3, 1, static_cast<uint8_t>((rgb[3][0] >> 4) & 0xffu));
			setByte(3, 0, static_cast<uint8_t>(rgb[3][1] & 0xffu));

			setByte(4, 3, static_cast<uint8_t>(((rgb[3][1] >> 8) & 0x0fu) | ((rgb[3][2] & 0x0fu) << 4)));
			setByte(4, 2, static_cast<uint8_t>((rgb[3][2] >> 4) & 0xffu));
			setByte(4, 1, static_cast<uint8_t>(rgb[4][0] & 0xffu));
			setByte(4, 0, static_cast<uint8_t>(((rgb[4][0] >> 8) & 0x0fu) | ((rgb[4][1] & 0x0fu) << 4)));

			setByte(5, 3, static_cast<uint8_t>((rgb[4][1] >> 4) & 0xffu));
			setByte(5, 2, static_cast<uint8_t>(rgb[4][2] & 0xffu));
			setByte(5, 1, static_cast<uint8_t>(((rgb[4][2] >> 8) & 0x0fu) | ((rgb[5][0] & 0x0fu) << 4)));
			setByte(5, 0, static_cast<uint8_t>((rgb[5][0] >> 4) & 0xffu));

			setByte(6, 3, static_cast<uint8_t>(rgb[5][1] & 0xffu));
			setByte(6, 2, static_cast<uint8_t>(((rgb[5][1] >> 8) & 0x0fu) | ((rgb[5][2] & 0x0fu) << 4)));
			setByte(6, 1, static_cast<uint8_t>((rgb[5][2] >> 4) & 0xffu));
			setByte(6, 0, static_cast<uint8_t>(rgb[6][0] & 0xffu));

			setByte(7, 3, static_cast<uint8_t>(((rgb[6][0] >> 8) & 0x0fu) | ((rgb[6][1] & 0x0fu) << 4)));
			setByte(7, 2, static_cast<uint8_t>((rgb[6][1] >> 4) & 0xffu));
			setByte(7, 1, static_cast<uint8_t>(rgb[6][2] & 0xffu));
			setByte(7, 0, static_cast<uint8_t>(((rgb[6][2] >> 8) & 0x0fu) | ((rgb[7][0] & 0x0fu) << 4)));

			setByte(8, 3, static_cast<uint8_t>((rgb[7][0] >> 4) & 0xffu));
			setByte(8, 2, static_cast<uint8_t>(rgb[7][1] & 0xffu));
			setByte(8, 1, static_cast<uint8_t>(((rgb[7][1] >> 8) & 0x0fu) | ((rgb[7][2] & 0x0fu) << 4)));
			setByte(8, 0, static_cast<uint8_t>((rgb[7][2] >> 4) & 0xffu));
		}

		void VerifySourceRowParity(const VpvAnalysisLumaSource& source, const wchar_t* tag)
		{
			Assert::IsTrue(source.IsValid(), tag);

			// (a) Full row + non-multiple-of-4 sub-row slices (x0=1, count=7 and x0=0, count=11) vs Sample().
			const int slices[][2] = { { 0, source.width }, { 1, 7 }, { 0, 11 } };
			for (int y = 0; y < source.height; ++y)
			{
				for (const auto& sl : slices)
				{
					const int x0 = sl[0], count = sl[1];
					std::vector<uint16_t> row(static_cast<size_t>(count), 0xFFFFu);
					Assert::IsTrue(source.SampleLumaRow(x0, y, count, row.data()), tag);
					for (int i = 0; i < count; ++i)
					{
						AnalysisLumaSample expected{};
						Assert::IsTrue(source.Sample(x0 + i, y, expected), tag);
						Assert::AreEqual<unsigned>(expected.luma, row[static_cast<size_t>(i)], tag);

						uint16_t viaSampleLuma = 0xFFFFu;
						Assert::IsTrue(source.SampleLuma(x0 + i, y, viaSampleLuma), tag);
						Assert::AreEqual<unsigned>(expected.luma, viaSampleLuma, tag);
					}
				}

				if (source.encoding == Vpv::FileEncoding::kNv12)
				{
					Assert::IsNull(source.LumaPlaneRow(y), tag);
				}
				else if (source.format == AnalysisLumaFormat::P010 ||
					source.format == AnalysisLumaFormat::P210 ||
					source.format == AnalysisLumaFormat::DecodedDolbyVision422)
				{
					const uint16_t* planeRow = source.LumaPlaneRow(y);
					Assert::IsNotNull(planeRow, tag);
					for (int x = 0; x < source.width; ++x)
					{
						AnalysisLumaSample expected{};
						Assert::IsTrue(source.Sample(x, y, expected), tag);
						Assert::AreEqual<unsigned>(expected.luma, source.PlaneLuma(static_cast<uint16_t>(planeRow[x] >> 6)), tag);
					}
				}
			}

			// (b) SharedLuma plane bound & published: SampleLuma must match per-pixel Sample() bit-exact.
			VpvAnalysisLumaSource withPlane = source;
			auto plane = std::make_shared<AnalysisLumaPlane>();
			Assert::IsTrue(plane->TryClaim(), tag);
			plane->Bind(withPlane);
			plane->codes.resize(static_cast<size_t>(withPlane.width) * static_cast<size_t>(withPlane.height), 0);
			for (int y = 0; y < withPlane.height; ++y)
				Assert::IsTrue(withPlane.SampleLumaRow(0, y, withPlane.width,
					plane->codes.data() + static_cast<size_t>(y) * static_cast<size_t>(withPlane.width)), tag);
			plane->Publish();
			withPlane.sharedLuma = plane;
			for (int y = 0; y < withPlane.height; ++y)
			{
				Assert::IsNotNull(withPlane.SharedLumaRow(y), tag);
				for (int x = 0; x < withPlane.width; ++x)
				{
					AnalysisLumaSample expected{};
					uint16_t luma = 0xFFFFu;
					Assert::IsTrue(withPlane.Sample(x, y, expected), tag);
					Assert::IsTrue(withPlane.SampleLuma(x, y, luma), tag);
					Assert::AreEqual<unsigned>(expected.luma, luma, tag);
				}
			}

			// (c) Invalid-argument refusal.
			uint16_t scratch[16] = {};
			Assert::IsFalse(source.SampleLumaRow(0, 0, 1, nullptr), L"null output refused");
			Assert::IsFalse(source.SampleLumaRow(0, 0, -1, scratch), L"negative count refused");
			Assert::IsFalse(source.SampleLumaRow(-1, 0, 1, scratch), L"negative x0 refused");
			Assert::IsFalse(source.SampleLumaRow(source.width - 2, 0, 3, scratch), L"x0 + count > width refused");
			Assert::IsFalse(source.SampleLumaRow(0, -1, 1, scratch), L"y < 0 refused");
			Assert::IsFalse(source.SampleLumaRow(0, source.height, 1, scratch), L"y >= height refused");
		}
	}

	TEST_CLASS(AnalysisLumaRowDecoderTests)
	{
	public:
		// Direct YCbCr SampleLumaRow / PlaneLuma / SampleLuma parity with Sample() across fullRangeYuv={false,true},
		// including limitedDomain=false (the LedDriveMeasurementTests / Bill AnalysisLumaSource caller pattern),
		// with a same-input negative control flipping ONLY fullRangeYuv (Rule 3).
		TEST_METHOD(YuvFullRangeRemapMatchesSampleEvenWhenLimitedDomainIsFalse)
		{
			constexpr int W = 6, H = 2;
			const std::vector<uint16_t> codes = {
				0, 512, 1023, 0, 512, 1023,
				0, 512, 1023, 0, 512, 1023
			};

			struct Case {
				AnalysisLumaFormat fmt;
				VideoFrameEncoding enc;
				bool isEightBit;
				const wchar_t* name;
			};
			const Case cases[] = {
				{ AnalysisLumaFormat::P010, VideoFrameEncoding::V210, false, L"P010" },
				{ AnalysisLumaFormat::P210, VideoFrameEncoding::V210, false, L"P210" },
				{ AnalysisLumaFormat::DecodedDolbyVision422, VideoFrameEncoding::R210, false, L"DecodedDV422" },
				{ AnalysisLumaFormat::NativeYuv422, VideoFrameEncoding::UYVY, true, L"UYVY" },
				{ AnalysisLumaFormat::NativeYuv422, VideoFrameEncoding::HDYC, true, L"HDYC" },
				{ AnalysisLumaFormat::NativeYuv422, VideoFrameEncoding::V210, false, L"V210" },
			};

			for (const Case& c : cases)
			{
				std::vector<uint8_t> bytes;
				size_t rowBytes = 0, chromaRowBytes = 0;
				if (c.fmt == AnalysisLumaFormat::P010 || c.fmt == AnalysisLumaFormat::P210 ||
					c.fmt == AnalysisLumaFormat::DecodedDolbyVision422)
				{
					bytes = BuildPlanar16(c.fmt, W, H, codes);
					rowBytes = static_cast<size_t>(W) * 2;
					chromaRowBytes = rowBytes;
				}
				else if (c.enc == VideoFrameEncoding::UYVY || c.enc == VideoFrameEncoding::HDYC)
				{
					bytes = BuildUyvy(W, H, codes);
					rowBytes = static_cast<size_t>(W) * 2;
				}
				else
				{
					bytes = BuildV210(W, H, codes);
					rowBytes = ((static_cast<size_t>(W) + 5) / 6) * 16;
				}

				VpvAnalysisLumaSource src{};
				src.data = bytes.data();
				src.dataBytes = bytes.size();
				src.width = W;
				src.height = H;
				src.rowBytes = rowBytes;
				src.chromaRowBytes = chromaRowBytes;
				src.format = c.fmt;
				src.encoding = c.enc;
				src.colorspace = ColorSpace::REC_709;
				src.range = AnalysisLumaRange::Full;
				src.fullRangeYuv = false;
				src.limitedDomain = false;

				const uint16_t rawWhite = c.isEightBit ? 1020u : 1023u;
				const uint16_t mappedWhite = c.isEightBit ? FullLumaToLimited(1020, 1) : 940u;

				// Unmapped full-range YCbCr (fullRangeYuv == false): raw codes preserved bit-exact and match Sample().
				Assert::IsFalse(src.MapsToLimitedDomain(), c.name);
				Assert::IsTrue(src.CodesFullRange(), c.name);
				Assert::IsTrue(src.CodesRange() == AnalysisLumaRange::Full, c.name);

				uint16_t rowUnmapped[3] = { 0xFFFFu, 0xFFFFu, 0xFFFFu };
				Assert::IsTrue(src.SampleLumaRow(0, 0, 3, rowUnmapped), c.name);
				Assert::AreEqual<unsigned>(0u, rowUnmapped[0], c.name);
				Assert::AreEqual<unsigned>(512u, rowUnmapped[1], c.name);
				Assert::AreEqual<unsigned>(rawWhite, rowUnmapped[2], c.name);
				for (int i = 0; i < 3; ++i)
				{
					AnalysisLumaSample s{};
					Assert::IsTrue(src.Sample(i, 0, s), c.name);
					Assert::AreEqual<unsigned>(s.luma, rowUnmapped[i], c.name);
				}
				Assert::AreEqual<unsigned>(0u, src.PlaneLuma(0), c.name);
				Assert::AreEqual<unsigned>(512u, src.PlaneLuma(512), c.name);
				Assert::AreEqual<unsigned>(1023u, src.PlaneLuma(1023), c.name);

				// Same-input negative control (Rule 3): flip ONLY fullRangeYuv = true (keeping limitedDomain = false)
				// on the exact same pixel buffer; SampleLumaRow/PlaneLuma MUST remap identically to Sample().
				src.fullRangeYuv = true;
				Assert::IsTrue(src.MapsToLimitedDomain(), c.name);
				Assert::IsFalse(src.CodesFullRange(), c.name);
				Assert::IsTrue(src.CodesRange() == AnalysisLumaRange::Limited, c.name);

				uint16_t rowMapped[3] = { 0xFFFFu, 0xFFFFu, 0xFFFFu };
				Assert::IsTrue(src.SampleLumaRow(0, 0, 3, rowMapped), c.name);
				Assert::AreEqual<unsigned>(64u, rowMapped[0], c.name);
				Assert::AreEqual<unsigned>(502u, rowMapped[1], c.name);
				Assert::AreEqual<unsigned>(mappedWhite, rowMapped[2], c.name);
				for (int i = 0; i < 3; ++i)
				{
					AnalysisLumaSample s{};
					Assert::IsTrue(src.Sample(i, 0, s), c.name);
					Assert::AreEqual<unsigned>(s.luma, rowMapped[i], c.name);
				}
				Assert::AreNotEqual<unsigned>(rowUnmapped[0], rowMapped[0], L"negative control: fullRangeYuv must remap black");
				Assert::AreNotEqual<unsigned>(rowUnmapped[1], rowMapped[1], L"negative control: fullRangeYuv must remap mid");
				Assert::AreNotEqual<unsigned>(rowUnmapped[2], rowMapped[2], L"negative control: fullRangeYuv must remap white");
				Assert::AreEqual<unsigned>(64u, src.PlaneLuma(0), c.name);
				Assert::AreEqual<unsigned>(502u, src.PlaneLuma(512), c.name);
				Assert::AreEqual<unsigned>(940u, src.PlaneLuma(1023), c.name);
			}
		}

		// Bit-exact parity between SampleLumaRow, SampleLuma (with/without SharedLuma), LumaPlaneRow+PlaneLuma,
		// and per-pixel Sample() across all 15 format/encoding combinations, 3 colorspaces, and non-4-aligned slices.
		TEST_METHOD(SampleLumaRowMatchesPerPixelSampleAcrossAllFormatsAndTails)
		{
			constexpr int W = 16, H = 2;
			std::vector<uint16_t> yCodes(static_cast<size_t>(W) * H);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					yCodes[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(((x * 67 + y * 211) * 7) & 0x3ff);

			const ColorSpace spaces[] = { ColorSpace::REC_709, ColorSpace::BT_2020, ColorSpace::REC_601_525 };

			// 1-3: Planar 16-bit YCbCr formats (P010, P210, DecodedDolbyVision422)
			for (AnalysisLumaFormat fmt : { AnalysisLumaFormat::P010, AnalysisLumaFormat::P210, AnalysisLumaFormat::DecodedDolbyVision422 })
			{
				const std::vector<uint8_t> bytes = BuildPlanar16(fmt, W, H, yCodes);
				for (ColorSpace cs : spaces)
					for (int lim = 0; lim < 2; ++lim)
						for (int isFull = 0; isFull < 2; ++isFull)
						{
							VpvAnalysisLumaSource s{};
							s.data = bytes.data();
							s.dataBytes = bytes.size();
							s.width = W;
							s.height = H;
							s.rowBytes = static_cast<size_t>(W) * 2;
							s.chromaRowBytes = s.rowBytes;
							s.format = fmt;
							s.encoding = VideoFrameEncoding::V210;
							s.colorspace = cs;
							s.range = isFull ? AnalysisLumaRange::Full : AnalysisLumaRange::Limited;
							s.limitedDomain = lim != 0;
							s.fullRangeYuv = isFull != 0;
							VerifySourceRowParity(s, L"Planar16");
						}
			}

			// 4-6: NativeYuv422 (UYVY, HDYC, V210)
			for (VideoFrameEncoding enc : { VideoFrameEncoding::UYVY, VideoFrameEncoding::HDYC, VideoFrameEncoding::V210 })
			{
				const bool isV210 = enc == VideoFrameEncoding::V210;
				const std::vector<uint8_t> bytes = isV210 ? BuildV210(W, H, yCodes) : BuildUyvy(W, H, yCodes);
				const size_t rowBytes = isV210 ? ((static_cast<size_t>(W) + 5) / 6) * 16 : static_cast<size_t>(W) * 2;
				for (ColorSpace cs : spaces)
					for (int lim = 0; lim < 2; ++lim)
						for (int isFull = 0; isFull < 2; ++isFull)
						{
							VpvAnalysisLumaSource s{};
							s.data = bytes.data();
							s.dataBytes = bytes.size();
							s.width = W;
							s.height = H;
							s.rowBytes = rowBytes;
							s.format = AnalysisLumaFormat::NativeYuv422;
							s.encoding = enc;
							s.colorspace = cs;
							s.range = isFull ? AnalysisLumaRange::Full : AnalysisLumaRange::Limited;
							s.limitedDomain = lim != 0;
							s.fullRangeYuv = isFull != 0;
							VerifySourceRowParity(s, L"NativeYuv422");
						}
			}

			// 7-11: Packed 4-byte NativeRgb (R210, R10b, R10l, BGRA_8BIT, ARGB_8BIT)
			for (VideoFrameEncoding enc : { VideoFrameEncoding::R210, VideoFrameEncoding::R10b, VideoFrameEncoding::R10l,
				VideoFrameEncoding::BGRA_8BIT, VideoFrameEncoding::ARGB_8BIT })
			{
				std::vector<uint8_t> bytes(static_cast<size_t>(W) * 4 * H, 0);
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						uint8_t* px = bytes.data() + (static_cast<size_t>(y) * W + x) * 4;
						const uint32_t r10 = static_cast<uint32_t>((x * 59 + y * 131) & 0x3ff);
						const uint32_t g10 = static_cast<uint32_t>((x * 37 + y * 241 + 100) & 0x3ff);
						const uint32_t b10 = static_cast<uint32_t>((x * 83 + y * 97 + 500) & 0x3ff);
						if (enc == VideoFrameEncoding::R210)
							WriteBigEndian32(px, (r10 << 20) | (g10 << 10) | b10);
						else if (enc == VideoFrameEncoding::R10b)
							WriteBigEndian32(px, (r10 << 22) | (g10 << 12) | (b10 << 2));
						else if (enc == VideoFrameEncoding::R10l)
							WriteLittleEndian32(px, (r10 << 22) | (g10 << 12) | (b10 << 2));
						else if (enc == VideoFrameEncoding::BGRA_8BIT)
						{
							px[0] = static_cast<uint8_t>(b10 >> 2);
							px[1] = static_cast<uint8_t>(g10 >> 2);
							px[2] = static_cast<uint8_t>(r10 >> 2);
							px[3] = 255;
						}
						else
						{
							px[0] = 255;
							px[1] = static_cast<uint8_t>(r10 >> 2);
							px[2] = static_cast<uint8_t>(g10 >> 2);
							px[3] = static_cast<uint8_t>(b10 >> 2);
						}
					}
				for (ColorSpace cs : spaces)
					for (int lim = 0; lim < 2; ++lim)
					{
						VpvAnalysisLumaSource s{};
						s.data = bytes.data();
						s.dataBytes = bytes.size();
						s.width = W;
						s.height = H;
						s.rowBytes = static_cast<size_t>(W) * 4;
						s.format = AnalysisLumaFormat::NativeRgb;
						s.encoding = enc;
						s.colorspace = cs;
						s.limitedDomain = lim != 0;
						VerifySourceRowParity(s, L"NativeRgb4");
					}
			}

			// 12-13: 12-bit NativeRgb (R12L, R12B)
			{
				const size_t rowBytes = static_cast<size_t>(W / 8) * 36;
				std::vector<uint8_t> r12l(rowBytes * H, 0), r12b(rowBytes * H, 0);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; x += 2)
					{
						const uint16_t r0 = static_cast<uint16_t>((x * 239 + y * 401) & 0xfff);
						const uint16_t g0 = static_cast<uint16_t>((x * 191 + y * 709 + 300) & 0xfff);
						const uint16_t b0 = static_cast<uint16_t>((x * 313 + y * 127 + 900) & 0xfff);
						const uint16_t r1 = static_cast<uint16_t>(((x + 1) * 239 + y * 401) & 0xfff);
						const uint16_t g1 = static_cast<uint16_t>(((x + 1) * 191 + y * 709 + 300) & 0xfff);
						const uint16_t b1 = static_cast<uint16_t>(((x + 1) * 313 + y * 127 + 900) & 0xfff);
						uint8_t* pr = r12l.data() + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x / 2) * 9;
						pr[0] = static_cast<uint8_t>(r0); pr[1] = static_cast<uint8_t>((r0 >> 8) | ((g0 & 0xf) << 4)); pr[2] = static_cast<uint8_t>(g0 >> 4);
						pr[3] = static_cast<uint8_t>(b0); pr[4] = static_cast<uint8_t>((b0 >> 8) | ((r1 & 0xf) << 4)); pr[5] = static_cast<uint8_t>(r1 >> 4);
						pr[6] = static_cast<uint8_t>(g1); pr[7] = static_cast<uint8_t>((g1 >> 8) | ((b1 & 0xf) << 4)); pr[8] = static_cast<uint8_t>(b1 >> 4);
					}
					for (int blk = 0; blk < W / 8; ++blk)
					{
						uint16_t rgb[8][3] = {};
						for (int k = 0; k < 8; ++k)
						{
							const int x = blk * 8 + k;
							rgb[k][0] = static_cast<uint16_t>((x * 239 + y * 401) & 0xfff);
							rgb[k][1] = static_cast<uint16_t>((x * 191 + y * 709 + 300) & 0xfff);
							rgb[k][2] = static_cast<uint16_t>((x * 313 + y * 127 + 900) & 0xfff);
						}
						PackR12BBlock(r12b.data() + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(blk) * 36, rgb);
					}
				}
				for (VideoFrameEncoding enc : { VideoFrameEncoding::R12L, VideoFrameEncoding::R12B })
				{
					const auto& bytes = enc == VideoFrameEncoding::R12L ? r12l : r12b;
					for (ColorSpace cs : spaces)
						for (int lim = 0; lim < 2; ++lim)
						{
							VpvAnalysisLumaSource s{};
							s.data = bytes.data();
							s.dataBytes = bytes.size();
							s.width = W;
							s.height = H;
							s.rowBytes = rowBytes;
							s.format = AnalysisLumaFormat::NativeRgb;
							s.encoding = enc;
							s.colorspace = cs;
							s.limitedDomain = lim != 0;
							VerifySourceRowParity(s, L"NativeRgb12");
						}
				}
			}

			// 14: SdrTunnelRgb (R210, alignment 1 & 2, Limited & Full)
			{
				std::vector<uint8_t> bytes(static_cast<size_t>(W) * 4 * H, 0);
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						const uint32_t r10 = static_cast<uint32_t>((x * 61 + y * 97) & 0x3ff);
						const uint32_t g10 = static_cast<uint32_t>((x * 43 + y * 173 + 64) & 0x3ff);
						const uint32_t b10 = static_cast<uint32_t>((x * 29 + y * 211 + 128) & 0x3ff);
						WriteBigEndian32(bytes.data() + (static_cast<size_t>(y) * W + x) * 4, (r10 << 20) | (g10 << 10) | b10);
					}
				for (ColorSpace cs : spaces)
					for (uint8_t align : { uint8_t(1), uint8_t(2) })
						for (AnalysisLumaRange rng : { AnalysisLumaRange::Limited, AnalysisLumaRange::Full })
							for (int lim = 0; lim < 2; ++lim)
							{
								VpvAnalysisLumaSource s{};
								s.data = bytes.data();
								s.dataBytes = bytes.size();
								s.width = W;
								s.height = H;
								s.rowBytes = static_cast<size_t>(W) * 4;
								s.format = AnalysisLumaFormat::SdrTunnelRgb;
								s.encoding = VideoFrameEncoding::R210;
								s.colorspace = cs;
								s.rgbBitAlignment = align;
								s.range = rng;
								s.limitedDomain = lim != 0;
								VerifySourceRowParity(s, L"SdrTunnelRgb");
							}
			}

			// 15: PackedDolbyVision422 (R210, alignment 1 & 2, fullRangeYuv independent of limitedDomain)
			{
				std::vector<uint8_t> bytes(static_cast<size_t>(W) * 4 * H, 0);
				uint32_t seed = 0x12345678u;
				for (size_t i = 0; i < bytes.size(); i += 4)
				{
					seed = seed * 1664525u + 1013904223u;
					WriteBigEndian32(bytes.data() + i, seed & 0x3fffffffu);
				}
				for (ColorSpace cs : spaces)
					for (uint8_t align : { uint8_t(1), uint8_t(2) })
						for (int lim = 0; lim < 2; ++lim)
							for (int isFull = 0; isFull < 2; ++isFull)
							{
								VpvAnalysisLumaSource s{};
								s.data = bytes.data();
								s.dataBytes = bytes.size();
								s.width = W;
								s.height = H;
								s.rowBytes = static_cast<size_t>(W) * 4;
								s.format = Vpv::AnalysisLuma::kPackedDolbyVision422;
								s.encoding = VideoFrameEncoding::R210;
								s.colorspace = cs;
								s.rgbBitAlignment = align;
								s.range = isFull ? AnalysisLumaRange::Full : AnalysisLumaRange::Limited;
								s.limitedDomain = lim != 0;
								s.fullRangeYuv = isFull != 0;
								VerifySourceRowParity(s, L"PackedDolbyVision422");
							}
			}
		}

		TEST_METHOD(LumaPlaneRowChecksAlignmentAndPlaneLumaMasksToTenBits)
		{
			constexpr int W = 4, H = 2;
			const std::vector<uint16_t> codes = { 0, 128, 512, 1023, 64, 256, 768, 940 };

			for (AnalysisLumaFormat fmt : { AnalysisLumaFormat::P010, AnalysisLumaFormat::P210, AnalysisLumaFormat::DecodedDolbyVision422 })
			{
				const std::vector<uint8_t> plane = BuildPlanar16(fmt, W, H, codes);
				// Add 1 byte leading padding so odd-offset view stays strictly in bounds.
				std::vector<uint8_t> padded(plane.size() + 2, 0);
				const size_t evenOffset = (reinterpret_cast<uintptr_t>(padded.data()) & 1u) == 0 ? 0u : 1u;
				std::memcpy(padded.data() + evenOffset, plane.data(), plane.size());

				VpvAnalysisLumaSource aligned{};
				aligned.data = padded.data() + evenOffset;
				aligned.dataBytes = plane.size();
				aligned.width = W;
				aligned.height = H;
				aligned.rowBytes = static_cast<size_t>(W) * 2;
				aligned.chromaRowBytes = aligned.rowBytes;
				aligned.format = fmt;
				aligned.encoding = VideoFrameEncoding::V210;
				aligned.colorspace = ColorSpace::REC_709;

				const uint16_t* row0 = aligned.LumaPlaneRow(0);
				Assert::IsNotNull(row0, L"even-aligned planar row returns non-null");
				for (int x = 0; x < W; ++x)
					Assert::AreEqual<unsigned>(codes[static_cast<size_t>(x)], static_cast<uint16_t>(row0[x] >> 6));
				Assert::IsNull(aligned.LumaPlaneRow(-1), L"y < 0 returns null");
				Assert::IsNull(aligned.LumaPlaneRow(H), L"y >= height returns null");

				// Odd-offset pointer must return nullptr.
				std::vector<uint8_t> oddBuf(plane.size() + 2, 0);
				const size_t oddOff = (reinterpret_cast<uintptr_t>(oddBuf.data()) & 1u) == 1 ? 0u : 1u;
				std::memcpy(oddBuf.data() + oddOff, plane.data(), plane.size());
				VpvAnalysisLumaSource unaligned = aligned;
				unaligned.data = oddBuf.data() + oddOff;
				unaligned.dataBytes = plane.size();
				Assert::IsTrue(unaligned.IsValid(), L"odd-aligned view is still a valid byte buffer");
				Assert::IsNull(unaligned.LumaPlaneRow(0), L"odd-offset data + 1 must return nullptr");
			}

			// Non-planar NativeRgb returns nullptr.
			std::vector<uint8_t> rgb(static_cast<size_t>(W) * 4 * H, 0);
			VpvAnalysisLumaSource rgbSrc{};
			rgbSrc.data = rgb.data();
			rgbSrc.dataBytes = rgb.size();
			rgbSrc.width = W;
			rgbSrc.height = H;
			rgbSrc.rowBytes = static_cast<size_t>(W) * 4;
			rgbSrc.format = AnalysisLumaFormat::NativeRgb;
			rgbSrc.encoding = VideoFrameEncoding::R210;
			rgbSrc.colorspace = ColorSpace::REC_709;
			Assert::IsNull(rgbSrc.LumaPlaneRow(0), L"non-planar NativeRgb must return nullptr");

			// PlaneLuma masks upper 6 bits (0xFC00) to 10 bits in both unmapped and limited-mapped modes.
			VpvAnalysisLumaSource maskSrc{};
			maskSrc.format = AnalysisLumaFormat::P010;
			for (int mapFull = 0; mapFull < 2; ++mapFull)
			{
				maskSrc.fullRangeYuv = mapFull != 0;
				for (uint16_t code = 0; code < 1024; ++code)
					Assert::AreEqual<unsigned>(maskSrc.PlaneLuma(code), maskSrc.PlaneLuma(static_cast<uint16_t>(0xFC00u | code)));
			}
		}

		TEST_METHOD(PreparePackedDolbyVisionAnalysisFrameSetsDomainAuthority)
		{
			constexpr int W = 16, H = 2;
			auto nativeBuf = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(W) * 4 * H, 0);
			// Populate distinct non-zero 10-bit words so SampleLumaRow() produces different luma codes
			// between Original (unmapped full-range) and VP-V limited-domain remapping.
			for (size_t i = 0; i < nativeBuf->size(); i += 4)
				WriteBigEndian32(nativeBuf->data() + i, (i % 8 == 0) ? 0x00000000u : 0x3fffffffu);

			uint16_t origFullRow[W] = {};
			uint16_t vpvFullRow[W] = {};
			for (int vpLim = 0; vpLim < 2; ++vpLim)
			{
				for (int dvFull = 0; dvFull < 2; ++dvFull)
				{
					VpvAnalysisFrameInput input{};
					input.nativeData = nativeBuf->data();
					input.nativeBytes = nativeBuf->size();
					input.nativeRowBytes = static_cast<size_t>(W) * 4;
					input.nativeOwner = nativeBuf;
					input.width = W;
					input.height = H;
					input.encoding = VideoFrameEncoding::R210;
					input.colorspace = ColorSpace::BT_2020;
					input.sourceGeneration = 42;
					input.converted422 = true;
					input.dolbyVisionTunnel = true;
					input.dolbyTunnelPackedAlignment = 1;
					input.dolby.valid = true;
					input.dolby.fullRange = dvFull != 0;
					input.convertedContract.sampleRange = dvFull ? VideoFrameSampleRange::FULL : VideoFrameSampleRange::LIMITED;
					input.convertedContract.colorDepth = 12;
					input.convertedContract.bitShift = 4;
					input.vpLimitedDomain = vpLim != 0;

					VpvAnalysisLumaSource backing{};
					VpvPreparedAnalysisFrame result{};
					Assert::IsTrue(PreparePackedDolbyVisionAnalysisFrame(input, backing, result));

					const bool expectLimited = vpLim != 0;
					const bool expectFull = dvFull != 0;
					const AnalysisLumaRange expectRange = expectFull ? AnalysisLumaRange::Full : AnalysisLumaRange::Limited;
					Assert::AreEqual(expectLimited, backing.limitedDomain, L"backing.limitedDomain must reflect input.vpLimitedDomain");
					Assert::IsTrue(backing.range == expectRange, L"backing.range must reflect input.dolby.fullRange");
					Assert::AreEqual(expectLimited && expectFull, backing.fullRangeYuv, L"backing.fullRangeYuv invariant");
					Assert::AreEqual(expectLimited && expectFull, backing.MapsToLimitedDomain(),
						L"backing.MapsToLimitedDomain() must agree with vpLimitedDomain && dolby.fullRange");
					Assert::AreEqual(!expectLimited && expectFull, backing.CodesFullRange(),
						L"CodesFullRange() must stay true only when Original pathway + full-range DV");
					Assert::IsTrue(backing.CodesRange() == (backing.MapsToLimitedDomain() ? AnalysisLumaRange::Limited : expectRange),
						L"CodesRange() must reflect effective analysis range");

					uint16_t row[W] = {};
					Assert::IsTrue(backing.SampleLumaRow(0, 0, W, row), L"prepared backing must decode cleanly");
					for (int x = 0; x < W; ++x)
					{
						AnalysisLumaSample s{};
						Assert::IsTrue(backing.Sample(x, 0, s));
						Assert::AreEqual<unsigned>(s.luma, row[x], L"prepared backing SampleLumaRow must match Sample()");
					}
					if (expectFull)
						std::memcpy(expectLimited ? vpvFullRow : origFullRow, row, sizeof(row));
				}
			}

			// Same-input negative control (Rule 3): flipping ONLY input.vpLimitedDomain on full-range DV
			// changes decoded SampleLumaRow output from unmapped full-range to limited-domain mapped codes.
			bool anyRemapDiff = false;
			for (int x = 0; x < W; ++x)
				if (origFullRow[x] != vpvFullRow[x])
					anyRemapDiff = true;
			Assert::IsTrue(anyRemapDiff, L"negative control: vpLimitedDomain flip must change full-range DV decoded luma");
		}

		// Interconnect MEDIUM-3 (Item 10): R10b / R10l DV tunnel SDR passthrough parity alongside R210
		// across VpvPrepareAnalysisFrame, IsValid, Sample, SampleRow, SampleLumaRow, MeasureLumaRowContent,
		// and RowWithinLimits, plus negative controls proving naive ReadDolbyVisionTunnelWord mangles R10b/R10l
		// and invalid encodings/alignments/flags are rejected.
		TEST_METHOD(SdrTunnelRgbR10bAndR10lMatchR210AcrossPrepareAndSampling)
		{
			constexpr int W = 8, H = 4;
			const size_t rowBytes = static_cast<size_t>(W) * 4;
			auto r210Buf = std::make_shared<std::vector<uint8_t>>(rowBytes * H, 0);
			auto r10bBuf = std::make_shared<std::vector<uint8_t>>(rowBytes * H, 0);
			auto r10lBuf = std::make_shared<std::vector<uint8_t>>(rowBytes * H, 0);

			for (int y = 0; y < H; ++y)
			{
				for (int x = 0; x < W; ++x)
				{
					const uint32_t r10 = static_cast<uint32_t>((64 + x * 97 + y * 53) & 0x3ffu);
					const uint32_t g10 = static_cast<uint32_t>((80 + x * 61 + y * 109) & 0x3ffu);
					const uint32_t b10 = static_cast<uint32_t>((96 + x * 43 + y * 131) & 0x3ffu);
					const uint32_t r210Word = (r10 << 20) | (g10 << 10) | b10;
					// R10b / R10l carry [R10 G10 B10 00] (plus arbitrary low-2 pad bits that must be ignored).
					const uint32_t r10Word = (r10 << 22) | (g10 << 12) | (b10 << 2) | static_cast<uint32_t>((x + y) & 3u);
					const size_t off = (static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4;
					WriteBigEndian32(r210Buf->data() + off, r210Word);
					WriteBigEndian32(r10bBuf->data() + off, r10Word);
					WriteLittleEndian32(r10lBuf->data() + off, r10Word);
				}
			}

			// Negative control (Rule 3): prove the naive Bill ReadDolbyVisionTunnelWord path mangles R10b & R10l.
			const uint32_t refWord0 = ReadDolbyVisionTunnelWord(r210Buf->data(), VideoFrameEncoding::R210);
			const uint32_t naiveR10b0 = ReadDolbyVisionTunnelWord(r10bBuf->data(), VideoFrameEncoding::R10b);
			const uint32_t naiveR10l0 = ReadDolbyVisionTunnelWord(r10lBuf->data(), VideoFrameEncoding::R10l);
			Assert::AreNotEqual<unsigned>(refWord0, naiveR10b0,
				L"negative control: naive ReadDolbyVisionTunnelWord must diverge on R10b (missing >> 2 shift)");
			Assert::AreNotEqual<unsigned>(refWord0, naiveR10l0,
				L"negative control: naive ReadDolbyVisionTunnelWord must diverge on R10l (wrong endian + shift)");

			const auto makeInput = [&](VideoFrameEncoding enc, const std::shared_ptr<std::vector<uint8_t>>& buf,
				uint8_t align, TunnelSdrRgbRange rng, bool vpLim)
			{
				VpvAnalysisFrameInput in{};
				in.nativeData = buf->data();
				in.nativeBytes = buf->size();
				in.nativeRowBytes = rowBytes;
				in.nativeOwner = buf;
				in.width = W;
				in.height = H;
				in.encoding = enc;
				in.colorspace = ColorSpace::REC_709;
				in.sourceGeneration = 17;
				in.dolbyVisionTunnel = true;
				in.tunnelSdrRgbRange = rng;
				in.vpLimitedDomain = vpLim;
				in.dolby.valid = false;
				in.dolby.requiresBlackFrame = false;
				in.dolby.allowSdrFallback = true;
				in.dolby.rgbBitAlignment = align;
				return in;
			};

			for (uint8_t align : { uint8_t(1), uint8_t(2) })
			{
				for (TunnelSdrRgbRange rng : { TunnelSdrRgbRange::Limited, TunnelSdrRgbRange::Full })
				{
					for (int vpLim = 0; vpLim < 2; ++vpLim)
					{
						const char* refErr = nullptr;
						const VpvPreparedAnalysisFrame ref = VpvPrepareAnalysisFrame(
							makeInput(VideoFrameEncoding::R210, r210Buf, align, rng, vpLim != 0), &refErr);
						Assert::IsTrue(ref.IsValid(), L"R210 SDR tunnel baseline must prepare cleanly");

						const VideoFrameEncoding r10Encs[2] = { VideoFrameEncoding::R10b, VideoFrameEncoding::R10l };
						const std::shared_ptr<std::vector<uint8_t>> r10Bufs[2] = { r10bBuf, r10lBuf };
						for (int k = 0; k < 2; ++k)
						{
							const char* err = nullptr;
							const VpvPreparedAnalysisFrame got = VpvPrepareAnalysisFrame(
								makeInput(r10Encs[k], r10Bufs[k], align, rng, vpLim != 0), &err);
							Assert::IsTrue(got.IsValid(), L"R10b/R10l SDR tunnel passthrough must prepare cleanly");
							Assert::AreEqual(static_cast<int>(AnalysisFrameDomain::SdrTunnelRgb),
								static_cast<int>(got.domain));
							Assert::AreEqual<unsigned>(8u, got.colorDepth);
							Assert::AreEqual<unsigned>(align, got.rgbBitAlignment);
							Assert::IsTrue(got.sampleRange == ref.sampleRange);

							for (int y = 0; y < H; ++y)
							{
								std::vector<AnalysisLumaSample> refRow(W), gotRow(W);
								Assert::IsTrue(ref.source.SampleRow(y, 0, 1, refRow.data(), W));
								Assert::IsTrue(got.source.SampleRow(y, 0, 1, gotRow.data(), W));
								std::vector<uint16_t> refLuma(W), gotLuma(W);
								Assert::IsTrue(ref.source.SampleLumaRow(0, y, W, refLuma.data()));
								Assert::IsTrue(got.source.SampleLumaRow(0, y, W, gotLuma.data()));
								for (int x = 0; x < W; ++x)
								{
									AnalysisLumaSample refPx{}, gotPx{};
									Assert::IsTrue(ref.source.Sample(x, y, refPx));
									Assert::IsTrue(got.source.Sample(x, y, gotPx));
									Assert::AreEqual<unsigned>(refPx.luma, gotPx.luma, L"luma parity");
									Assert::AreEqual<unsigned>(refPx.chromaU, gotPx.chromaU, L"chromaU parity");
									Assert::AreEqual<unsigned>(refPx.chromaV, gotPx.chromaV, L"chromaV parity");
									Assert::AreEqual<unsigned>(refRow[static_cast<size_t>(x)].luma,
										gotRow[static_cast<size_t>(x)].luma, L"SampleRow parity");
									Assert::AreEqual<unsigned>(refLuma[static_cast<size_t>(x)],
										gotLuma[static_cast<size_t>(x)], L"SampleLumaRow parity");
								}

								AnalysisLumaRowContent refContent{}, gotContent{};
								Assert::IsTrue(ref.source.MeasureLumaRowContent(y, 0, W, 1, 200, refContent));
								Assert::IsTrue(got.source.MeasureLumaRowContent(y, 0, W, 1, 200, gotContent));
								Assert::AreEqual<size_t>(refContent.samples, gotContent.samples);
								Assert::AreEqual(refContent.left, gotContent.left);
								Assert::AreEqual(refContent.right, gotContent.right);

								bool refWithin = false, gotWithin = false;
								size_t refChecked = 0, gotChecked = 0;
								Assert::IsTrue(ref.source.RowWithinLimits(y, 940, 256, refWithin, refChecked));
								Assert::IsTrue(got.source.RowWithinLimits(y, 940, 256, gotWithin, gotChecked));
								Assert::AreEqual(refWithin, gotWithin);
								Assert::AreEqual<size_t>(refChecked, gotChecked);
							}
						}
					}
				}
			}

			// Negative controls: unsupported encoding, bad alignment, disallowed fallback, or black-frame requirement must reject.
			const char* failReason = nullptr;
			const VpvPreparedAnalysisFrame badEnc = VpvPrepareAnalysisFrame(
				makeInput(VideoFrameEncoding::R12B, r10bBuf, 1, TunnelSdrRgbRange::Limited, true), &failReason);
			Assert::IsFalse(badEnc.IsValid(), L"negative control: R12B must not pass DV SDR passthrough gate");
			Assert::IsNotNull(failReason);

			const VpvPreparedAnalysisFrame badAlign = VpvPrepareAnalysisFrame(
				makeInput(VideoFrameEncoding::R10b, r10bBuf, 0, TunnelSdrRgbRange::Limited, true), &failReason);
			Assert::IsFalse(badAlign.IsValid(), L"negative control: alignment=0 must reject R10b SDR passthrough");

			VpvAnalysisFrameInput disallowed = makeInput(
				VideoFrameEncoding::R10l, r10lBuf, 2, TunnelSdrRgbRange::Full, true);
			disallowed.dolby.allowSdrFallback = false;
			Assert::IsFalse(VpvPrepareAnalysisFrame(disallowed).IsValid(),
				L"negative control: allowSdrFallback=false must reject R10l SDR passthrough");
		}
	};

	TEST_CLASS(AnalysisLumaTwoPlaneFileEncodingTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(PrepareAndSampleNativeNv12AndP016IncludingOddHeight)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PrepareAndSampleNativeNv12AndP016IncludingOddHeight)
		{
			constexpr int w = 16;
			constexpr int h = 9; // odd height exercises ceil(h / 2) chroma plane sizing
			const size_t chromaH = static_cast<size_t>((h + 1) / 2);

			// 1. Native NV12 (8-bit Y plane + interleaved UV plane).
			auto nv12 = std::make_shared<std::vector<uint8_t>>(
				static_cast<size_t>(w) * static_cast<size_t>(h) + static_cast<size_t>(w) * chromaH, 128u);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					(*nv12)[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] =
						static_cast<uint8_t>(16 + ((y * 13 + x * 7) % 219));

			VpvAnalysisFrameInput nv12In{};
			nv12In.encoding = Vpv::FileEncoding::kNv12;
			nv12In.nativeData = nv12->data();
			nv12In.nativeBytes = nv12->size();
			nv12In.nativeRowBytes = static_cast<size_t>(w);
			nv12In.nativeOwner = nv12;
			nv12In.width = w;
			nv12In.height = h;
			nv12In.colorspace = ColorSpace::REC_709;
			const char* reason = nullptr;
			const VpvPreparedAnalysisFrame prepNv12 = VpvPrepareAnalysisFrame(nv12In, &reason);
			Assert::IsTrue(prepNv12.IsValid(), L"native kNv12 odd-height buffer must prepare cleanly");
			VerifySourceRowParity(prepNv12.source, L"kNv12");
			bool nv12Within = false;
			size_t nv12Checked = 0;
			Assert::IsTrue(prepNv12.source.RowWithinLimits(h - 1, 940, 256, nv12Within, nv12Checked));
			Assert::IsTrue(nv12Within);

			// Negative control: truncated NV12 buffer (missing odd chroma row) must be refused.
			VpvAnalysisFrameInput shortNv12 = nv12In;
			shortNv12.nativeBytes = nv12->size() - static_cast<size_t>(w);
			Assert::IsFalse(VpvPrepareAnalysisFrame(shortNv12).IsValid());

			// 2. Native P016 (16-bit LE Y plane + interleaved 16-bit UV plane).
			const size_t rowBytes16 = static_cast<size_t>(w) * 2u;
			auto p016 = std::make_shared<std::vector<uint8_t>>(
				rowBytes16 * static_cast<size_t>(h) + rowBytes16 * chromaH, 0u);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const uint16_t code10 = static_cast<uint16_t>(64 + ((y * 29 + x * 17) % 876));
					WriteLittleEndian16(
						p016->data() + static_cast<size_t>(y) * rowBytes16 + static_cast<size_t>(x) * 2u,
						static_cast<uint16_t>(code10 << 6));
				}

			VpvAnalysisFrameInput p016In{};
			p016In.encoding = Vpv::FileEncoding::kP016;
			p016In.nativeData = p016->data();
			p016In.nativeBytes = p016->size();
			p016In.nativeRowBytes = rowBytes16;
			p016In.nativeOwner = p016;
			p016In.width = w;
			p016In.height = h;
			p016In.colorspace = ColorSpace::REC_709;
			const VpvPreparedAnalysisFrame prepP016 = VpvPrepareAnalysisFrame(p016In, &reason);
			Assert::IsTrue(prepP016.IsValid(), L"native kP016 odd-height buffer must prepare cleanly");
			VerifySourceRowParity(prepP016.source, L"kP016");
		}
	};

	TEST_CLASS(GroupBAuditSourceAnalysisAndForensicsTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(M401_SourceQualityViewPreservesClassicalBitsWhenForensicsUnpopulated)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M401_SourceQualityViewPreservesClassicalBitsWhenForensicsUnpopulated)
		{
			::SourceIdentity::Record unpopulatedRecord = {};
			unpopulatedRecord.unitVersion = ::SourceIdentity::kUnitVersion;
			unpopulatedRecord.tier = 2;
			unpopulatedRecord.latched = ::SourceIdentity::FieldBit(::SourceIdentity::Field::Quality);
			unpopulatedRecord.timeUs = 1000000;
			unpopulatedRecord.maxAgeUs = 2000000;
			unpopulatedRecord.level = 1.0f;
			unpopulatedRecord.bitDepthOrigin = 0;
			unpopulatedRecord.effectiveBits = 10.0f;

			::SourceIdentity::ClassicalQuality classical = {};
			classical.reading = true;
			classical.effectiveBits = 8.0;

			// When forensics has not yet populated bitDepthOrigin (== 0), View must preserve classical 8.0-bit detection
			// rather than clobbering it with Record's default 10.0f initializer.
			const ::SourceIdentity::QualityView fallbackView =
				::SourceIdentity::View(&unpopulatedRecord, classical, true, 1000000);
			Assert::AreEqual(8.0, fallbackView.effectiveBits, 1e-5);
			Assert::AreEqual<int>(0, static_cast<int>(fallbackView.bitDepthOrigin));

			// Positive control: once forensics populates bitDepthOrigin != 0, forensics effectiveBits & quantStepCodes govern.
			::SourceIdentity::Record populatedRecord = unpopulatedRecord;
			populatedRecord.bitDepthOrigin = 1;
			populatedRecord.effectiveBits = 8.0f;
			populatedRecord.quantStepCodes = 4.0f;
			const ::SourceIdentity::QualityView forensicsView =
				::SourceIdentity::View(&populatedRecord, classical, true, 1000000);
			Assert::AreEqual(8.0, forensicsView.effectiveBits, 1e-5);
			Assert::AreEqual(4.0, forensicsView.quantStepCodes, 1e-5);
			Assert::AreEqual<int>(1, static_cast<int>(forensicsView.bitDepthOrigin));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M403_LimitedRangeNativeRgbMapsStudioBlackTo64AndStudioWhiteTo940)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M403_LimitedRangeNativeRgbMapsStudioBlackTo64AndStudioWhiteTo940)
		{
			// 8-bit BGRA pixels at studio-limited black (16,16,16) and studio-limited white (235,235,235).
			const uint8_t bgraRow[16] = {
				16, 16, 16, 255,
				235, 235, 235, 255,
				16, 16, 16, 255,
				235, 235, 235, 255
			};

			VpvAnalysisLumaSource limitedRgb(
				bgraRow, sizeof(bgraRow), 4, 1, sizeof(bgraRow), 0,
				AnalysisLumaFormat::NativeRgb, VideoFrameEncoding::BGRA_8BIT, ColorSpace::REC_709,
				1, 0, nullptr, AnalysisLumaRange::Limited, false, true);

			Assert::IsFalse(limitedRgb.FullRangeLevels());
			uint16_t limitedOut[4] = { 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu };
			Assert::IsTrue(limitedRgb.SampleLumaRow(0, 0, 4, limitedOut));
			Assert::AreEqual<unsigned>(64u, limitedOut[0]);
			Assert::AreEqual<unsigned>(940u, limitedOut[1]);

			// Same-input negative control flipping ONLY range to AnalysisLumaRange::Full:
			// code 16 is misinterpreted as lifted grey (~119 > 110) and code 235 as compressed white (~871 < 880).
			VpvAnalysisLumaSource fullRgb = limitedRgb;
			fullRgb.range = AnalysisLumaRange::Full;
			Assert::IsTrue(fullRgb.FullRangeLevels());
			uint16_t fullOut[4] = {};
			Assert::IsTrue(fullRgb.SampleLumaRow(0, 0, 4, fullOut));
			Assert::IsTrue(fullOut[0] > 110u);
			Assert::IsTrue(fullOut[1] < 880u);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M406_BitDepthForensicsRejectsSparseUiRungsAndClippedRailInverseGreenSamples)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M406_BitDepthForensicsRejectsSparseUiRungsAndClippedRailInverseGreenSamples)
		{
			// Sparse 10-bit synthetic UI palette with only 8 discrete 3-bin clusters (N_eff ~ 23.6, between 16 and 32):
			// must NOT hallucinate post-8-bit smoothing (broadenSigmaCodes must remain 0.0).
			uint32_t sparseUiHist[1024] = {};
			for (int k = 0; k < 8; ++k)
			{
				const int c = 100 + k * 80;
				sparseUiHist[c - 1] = 120;
				sparseUiHist[c] = 500;
				sparseUiHist[c + 1] = 120;
			}
			const ::SourceIdentity::Forensics::CombBankResult sparseRes =
				::SourceIdentity::Forensics::EvaluateCombBank(sparseUiHist, 1024, 1);
			Assert::IsTrue(sparseRes.effectiveRungs >= 16.0 && sparseRes.effectiveRungs < 32.0);
			Assert::AreEqual(0.0, sparseRes.broadenSigmaCodes, 1e-9);

			// Clipped rail (Y <= 64 or Y >= 940) & high-chroma-gradient transitions must be excluded by EvaluateInverseGreenComb.
			uint16_t railY[64] = {};
			uint16_t railCb[64] = {};
			uint16_t railCr[64] = {};
			for (size_t i = 0; i < 64; ++i)
			{
				railY[i] = (i < 32) ? 64u : 940u;
				railCb[i] = static_cast<uint16_t>((i & 1u) ? 560u : 460u);
				railCr[i] = 512u;
			}
			const ::SourceIdentity::Forensics::CombBankResult railRes =
				::SourceIdentity::Forensics::EvaluateInverseGreenComb(railY, railCb, railCr, 64, false);
			Assert::IsFalse(railRes.informative);
			Assert::IsFalse(railRes.detected);
			Assert::AreEqual(0.0, railRes.maxRCal, 1e-9);
		}
	};
}
