// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// IN-22: Runtime C++ unit tests for:
//  1) VpvDolbyVisionTunnelFormatter.AVX2.cpp: scalar-vs-AVX2 bit-identity across R210/R10b/R10l/BGRA/ARGB,
//     alignments 1 & 2, unaligned source/destination pointers, padded row strides, and tail widths;
//  2) QueueHardCapacity.cpp (QueueConfiguration::TryGetHardCapacityString priority & legacy fallback);
//  3) TwoPlane420Layout.cpp (TwoPlane420RowBytesPolicy & TwoPlane420FrameBytesPolicy);
//  4) DisplayModeRateLog.cpp (DisplayMode rate bounds, NanosecondsPerFrame, and ValidateDisplayModeRefreshRatePolicy).
// CPU only.

#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>
#include <VP-V/modules/input/signal/DisplayModeRateLog.h>

#include <ConfigFile.h>
#include <CpuFeatures.h>
#include <DisplayMode.h>
#include <P210FrameLayout.h>
#include <QueueConfiguration.h>
#include <VideoState.h>
#include <VP-V/modules/input/queue_timing/QueueHardCapacity.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionTunnelFormatter.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

uint32_t TwoPlane420RowBytesPolicy(VideoFrameEncoding encoding, unsigned int width, unsigned int height);
uint32_t TwoPlane420FrameBytesPolicy(VideoFrameEncoding encoding, unsigned int width, unsigned int height, uint32_t rowBytes);
void ValidateDisplayModeRefreshRatePolicy(double refreshRateHz, unsigned int frameWidth, unsigned int frameHeight, bool interlaced);

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace DvAvx2TestNs
	{
		inline void WriteBig32(uint8_t* dst, uint32_t w)
		{
			dst[0] = static_cast<uint8_t>((w >> 24) & 0xFFu);
			dst[1] = static_cast<uint8_t>((w >> 16) & 0xFFu);
			dst[2] = static_cast<uint8_t>((w >> 8) & 0xFFu);
			dst[3] = static_cast<uint8_t>(w & 0xFFu);
		}

		inline void WriteLittle32(uint8_t* dst, uint32_t w)
		{
			dst[0] = static_cast<uint8_t>(w & 0xFFu);
			dst[1] = static_cast<uint8_t>((w >> 8) & 0xFFu);
			dst[2] = static_cast<uint8_t>((w >> 16) & 0xFFu);
			dst[3] = static_cast<uint8_t>((w >> 24) & 0xFFu);
		}

		// Pack one RGB8 tunnel pixel (r8, g8, b8) into the given wire container and alignment (highAligned: bits [9:2] vs [7:0]).
		inline void PackPixel(uint8_t* dst, VideoFrameEncoding enc, bool highAligned, uint8_t r8, uint8_t g8, uint8_t b8)
		{
			if (enc == VideoFrameEncoding::BGRA_8BIT)
			{
				dst[0] = b8; dst[1] = g8; dst[2] = r8; dst[3] = 0xFFu;
				return;
			}
			if (enc == VideoFrameEncoding::ARGB_8BIT)
			{
				dst[0] = 0xFFu; dst[1] = r8; dst[2] = g8; dst[3] = b8;
				return;
			}
			const uint32_t r10 = highAligned ? (uint32_t(r8) << 2) : uint32_t(r8);
			const uint32_t g10 = highAligned ? (uint32_t(g8) << 2) : uint32_t(g8);
			const uint32_t b10 = highAligned ? (uint32_t(b8) << 2) : uint32_t(b8);
			const uint32_t r210Word = (r10 << 20) | (g10 << 10) | b10;
			if (enc == VideoFrameEncoding::R210)
				WriteBig32(dst, r210Word);
			else if (enc == VideoFrameEncoding::R10b)
				WriteBig32(dst, r210Word << 2);
			else
				WriteLittle32(dst, r210Word << 2);
		}

		inline VideoStateComPtr MakeTunnelState(VideoFrameEncoding enc, uint32_t width, uint32_t height)
		{
			VideoStateComPtr st(new VideoState());
			st->valid = true;
			st->videoFrameEncoding = enc;
			st->colorspace = ColorSpace::BT_2020;
			st->rgbTunnelBytesPreserved = true;
			st->dolbyVisionTunnel = true;
			st->displayMode = std::make_shared<DisplayMode>(width, height, false, 24000u, 1001u);
			return st;
		}

		struct ScopedTempConfig
		{
			std::string path;
			explicit ScopedTempConfig(const char* text)
			{
				static std::atomic<uint64_t> seq{ 0 };
				char dir[MAX_PATH] = {};
				GetTempPathA(MAX_PATH, dir);
				path = std::string(dir) + "vp-queue-hard-cap-" +
					std::to_string(GetCurrentProcessId()) + "-" +
					std::to_string(seq.fetch_add(1, std::memory_order_relaxed)) + ".cfg";
				std::ofstream out(path, std::ios::binary);
				out << text;
			}
			~ScopedTempConfig()
			{
				if (!path.empty())
					std::remove(path.c_str());
			}
		};
	}

	TEST_CLASS(VpvDolbyVisionTunnelFormatterAvx2Tests)
	{
	public:
		// IN-22: AVX2 vs scalar bit-identity across R210/R10b/R10l/BGRA/ARGB, alignments 1 & 2,
		// unaligned source/destination pointers, odd-mod-8 tail widths, and analytical ground truth.
		TEST_METHOD(Avx2MatchesScalarBitForBitAcrossEncodingsAlignmentsAndTails)
		{
			Assert::IsTrue(CpuFeatures::SupportsAvx2Kernels(),
				L"x64 test baseline requires AVX2 so ConversionMethod::AVX2 exercises ConvertRowsAVX2");
			const VideoFrameEncoding encodings[] = {
				VideoFrameEncoding::R210,
				VideoFrameEncoding::R10b,
				VideoFrameEncoding::R10l,
				VideoFrameEncoding::BGRA_8BIT,
				VideoFrameEncoding::ARGB_8BIT
			};
			// Even widths >= 100 (DisplayMode requires width >= 100, height >= 100) exercising every even residue
			// modulo 8 (0, 2, 4, 6) and modulo 16 (0, 2, 4, 6, 8, 10, 12, 14), plus >= 128 AVX2 vector boundary.
			const uint32_t widths[] = { 100u, 102u, 104u, 106u, 108u, 110u, 112u, 114u, 126u, 128u, 130u };
			const size_t srcOffsets[] = { 0u, 1u, 3u, 7u, 15u };
			const size_t dstOffsets[] = { 0u, 2u, 6u, 14u };
			constexpr uint32_t kHeight = 100u;

			for (VideoFrameEncoding enc : encodings)
			{
				const bool packedRgb8 = (enc == VideoFrameEncoding::BGRA_8BIT || enc == VideoFrameEncoding::ARGB_8BIT);
				for (bool highAligned : { false, true })
				{
					if (packedRgb8 && highAligned)
						continue;   // 8-bit RGB layouts are single-alignment by definition

					for (uint32_t width : widths)
					{
						VideoStateComPtr st = DvAvx2TestNs::MakeTunnelState(enc, width, kHeight);
						const uint32_t stride = st->BytesPerRow();
						Assert::IsTrue(stride >= width * 4u);

						VpvDolbyVisionTunnelFormatter scalarFmt, avx2Fmt;
						scalarFmt.SetAcceptR10Containers(true);
						avx2Fmt.SetAcceptR10Containers(true);
						scalarFmt.SetConversionMethod(VpvDolbyVisionTunnelFormatter::ConversionMethod::SCALAR);
						avx2Fmt.SetConversionMethod(VpvDolbyVisionTunnelFormatter::ConversionMethod::AVX2);
						scalarFmt.OnVideoState(st);
						avx2Fmt.OnVideoState(st);
						const size_t outBytes = static_cast<size_t>(scalarFmt.GetOutFrameSize());
						Assert::AreEqual<size_t>(static_cast<size_t>(width) * kHeight * 4u, outBytes);

						// Build deterministic source payload + independent analytical expected output.
						const size_t rawBytes = static_cast<size_t>(stride) * kHeight;
						std::vector<uint8_t> raw(rawBytes, 0xA5u);
						std::vector<uint16_t> expectedY(static_cast<size_t>(width) * kHeight, 0);
						std::vector<uint16_t> expectedUv(static_cast<size_t>(width) * kHeight, 0);
						uint32_t rng = 0x13579BDFu ^ (width * 2654435761u) ^ (static_cast<uint32_t>(enc) * 97u) ^ (highAligned ? 0x5555u : 0u);
						for (uint32_t y = 0; y < kHeight; ++y)
						{
							for (uint32_t x = 0; x < width; ++x)
							{
								rng = rng * 1664525u + 1013904223u;
								const uint8_t r8 = static_cast<uint8_t>((rng >> 24) & 0xFFu);
								const uint8_t g8 = static_cast<uint8_t>((rng >> 16) & 0xFFu);
								const uint8_t b8 = static_cast<uint8_t>((rng >> 8) & 0xFFu);
								DvAvx2TestNs::PackPixel(raw.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4u,
									enc, highAligned, r8, g8, b8);
								const size_t idx = static_cast<size_t>(y) * width + x;
								// Analytical HDMI 1.4a RGB8 tunnel -> 12-bit semiplanar (left-shifted 4 into uint16).
								expectedY[idx] = static_cast<uint16_t>((uint16_t(g8) << 8) | ((uint16_t(b8) & 0x0Fu) << 4));
								expectedUv[idx] = static_cast<uint16_t>((uint16_t(r8) << 8) | (uint16_t(b8) & 0xF0u));
							}
						}

						// Sweep unaligned source and destination pointer offsets.
						for (size_t sOff : srcOffsets)
						{
							std::vector<uint8_t> paddedSrc(rawBytes + 32u, 0xCCu);
							std::memcpy(paddedSrc.data() + sOff, raw.data(), rawBytes);
							for (size_t dOff : dstOffsets)
							{
								std::vector<BYTE> outScalarBuf(outBytes + 32u, 0xEEu);
								std::vector<BYTE> outAvx2Buf(outBytes + 32u, 0xDDu);
								BYTE* outScalar = outScalarBuf.data() + dOff;
								BYTE* outAvx2 = outAvx2Buf.data() + dOff;

								Assert::IsTrue(scalarFmt.UnpackPicture(paddedSrc.data() + sOff, outScalar, highAligned));
								Assert::IsTrue(avx2Fmt.UnpackPicture(paddedSrc.data() + sOff, outAvx2, highAligned));
								Assert::AreEqual(0, std::memcmp(outScalar, outAvx2, outBytes),
									L"AVX2 unpack must be bit-for-bit identical to scalar unpack");

								// Independent analytical verification (no self-referenced ground truth).
								const size_t planePixels = static_cast<size_t>(width) * kHeight;
								Assert::AreEqual(0, std::memcmp(outAvx2, expectedY.data(), planePixels * sizeof(uint16_t)),
									L"unpacked intensity plane must match analytical HDMI RGB8 tunnel law");
								Assert::AreEqual(0, std::memcmp(outAvx2 + planePixels * sizeof(uint16_t),
									expectedUv.data(), planePixels * sizeof(uint16_t)),
									L"unpacked chroma plane must match analytical HDMI RGB8 tunnel law");
							}
						}
					}
				}
			}

			// Odd-width refusal (every odd residue mod 16 >= 100 must throw in OnVideoState).
			for (uint32_t oddW : { 101u, 103u, 105u, 107u, 109u, 111u, 113u, 115u })
			{
				VideoStateComPtr oddState = DvAvx2TestNs::MakeTunnelState(VideoFrameEncoding::R210, oddW, 100u);
				VpvDolbyVisionTunnelFormatter fmt;
				bool threw = false;
				try { fmt.OnVideoState(oddState); }
				catch (const std::runtime_error&) { threw = true; }
				Assert::IsTrue(threw, L"odd tunnel width must be refused cleanly");
			}

			// Negative controls: (a) 1-bit payload flip changes unpacked output; (b) wrong alignment diverges.
			{
				constexpr uint32_t W = 114u, H = 100u;
				VideoStateComPtr st = DvAvx2TestNs::MakeTunnelState(VideoFrameEncoding::R210, W, H);
				const uint32_t stride = st->BytesPerRow();
				VpvDolbyVisionTunnelFormatter fmt;
				fmt.SetConversionMethod(VpvDolbyVisionTunnelFormatter::ConversionMethod::AVX2);
				fmt.OnVideoState(st);
				const size_t outBytes = static_cast<size_t>(fmt.GetOutFrameSize());

				std::vector<uint8_t> raw(static_cast<size_t>(stride) * H, 0);
				for (uint32_t y = 0; y < H; ++y)
					for (uint32_t x = 0; x < W; ++x)
						DvAvx2TestNs::PackPixel(raw.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4u,
							VideoFrameEncoding::R210, true, 0xA4u, 0x5Cu, 0x3Du);

				std::vector<BYTE> baseOut(outBytes, 0), flippedOut(outBytes, 0), wrongAlignOut(outBytes, 0);
				Assert::IsTrue(fmt.UnpackPicture(raw.data(), baseOut.data(), true));
				Assert::IsTrue(fmt.UnpackPicture(raw.data(), wrongAlignOut.data(), false));
				Assert::AreNotEqual(0, std::memcmp(baseOut.data(), wrongAlignOut.data(), outBytes),
					L"negative control: wrong highAligned flag must diverge");

				raw[static_cast<size_t>(W - 1) * 4u + 1] ^= 0x04u;   // flip 1 bit in tail pixel
				Assert::IsTrue(fmt.UnpackPicture(raw.data(), flippedOut.data(), true));
				Assert::AreNotEqual(0, std::memcmp(baseOut.data(), flippedOut.data(), outBytes),
					L"negative control: flipping 1 payload bit in odd tail pixel must change output");
			}
		}

		// IN-22: QueueHardCapacity.cpp config section priority ([queue] > [queue.<name>] > [command_line] > [general]).
		TEST_METHOD(QueueHardCapacityConfigPriorityAndLegacyFallback)
		{
			{
				DvAvx2TestNs::ScopedTempConfig cfg("[queue]\nqueue_size = 24\n[command_line]\nqueue_size = 12\n[general]\nqueue_size = 8\n");
				ConfigFile cf;
				Assert::IsTrue(cf.Load(cfg.path, ConfigFile::ReadPolicy::Fresh));
				std::string val, src;
				Assert::IsTrue(QueueConfiguration::TryGetHardCapacityString(cf, val, src));
				Assert::AreEqual(std::string("24"), val);
				Assert::AreEqual(std::string("queue"), src);
			}
			{
				DvAvx2TestNs::ScopedTempConfig cfg("[queue.movie]\nqueue_size = 18\n[command_line]\nqueue_size = 12\n");
				ConfigFile cf;
				Assert::IsTrue(cf.Load(cfg.path, ConfigFile::ReadPolicy::Fresh));
				std::string val, src;
				Assert::IsTrue(QueueConfiguration::TryGetHardCapacityString(cf, val, src));
				Assert::AreEqual(std::string("18"), val);
				Assert::AreEqual(std::string("queue.movie"), src);
			}
			{
				DvAvx2TestNs::ScopedTempConfig cfg("[command_line]\nqueue_size = 14\n[general]\nqueue_size = 9\n");
				ConfigFile cf;
				Assert::IsTrue(cf.Load(cfg.path, ConfigFile::ReadPolicy::Fresh));
				std::string val, src;
				Assert::IsTrue(QueueConfiguration::TryGetHardCapacityString(cf, val, src));
				Assert::AreEqual(std::string("14"), val);
				Assert::AreEqual(std::string("command_line"), src);
			}
			{
				DvAvx2TestNs::ScopedTempConfig cfg("[general]\nqueue_size = 10\n");
				ConfigFile cf;
				Assert::IsTrue(cf.Load(cfg.path, ConfigFile::ReadPolicy::Fresh));
				std::string val, src;
				Assert::IsTrue(QueueConfiguration::TryGetHardCapacityString(cf, val, src));
				Assert::AreEqual(std::string("10"), val);
				Assert::AreEqual(std::string("general"), src);
			}
			// Negative control: config without queue_size returns false.
			{
				DvAvx2TestNs::ScopedTempConfig cfg("[general]\nother_key = 1\n");
				ConfigFile cf;
				Assert::IsTrue(cf.Load(cfg.path, ConfigFile::ReadPolicy::Fresh));
				std::string val, src;
				Assert::IsFalse(QueueConfiguration::TryGetHardCapacityString(cf, val, src),
					L"negative control: absent queue_size must return false");
			}
		}

		// IN-22: TwoPlane420Layout.cpp row-bytes and frame-bytes layout invariants for P010 and NV12.
		TEST_METHOD(TwoPlane420LayoutRowAndFrameBytes)
		{
			P210FrameLayout p010{};
			Assert::IsTrue(GetP010FrameLayout(1920u, 1080u, p010));
			const uint32_t p010Row = TwoPlane420RowBytesPolicy(VideoFrameEncoding::P010, 1920u, 1080u);
			const uint32_t p010Frame = TwoPlane420FrameBytesPolicy(VideoFrameEncoding::P010, 1920u, 1080u, p010Row);
			Assert::AreEqual<uint32_t>(static_cast<uint32_t>(p010.rowBytes), p010Row);
			Assert::AreEqual<uint32_t>(static_cast<uint32_t>(p010.frameBytes), p010Frame);

			// NV12: 1 byte per luma sample rounded up to even width; 1.5x height with odd-height ceiling.
			Assert::AreEqual<uint32_t>(1920u, TwoPlane420RowBytesPolicy(Vpv::FileEncoding::kNv12, 1920u, 1080u));
			Assert::AreEqual<uint32_t>(1922u, TwoPlane420RowBytesPolicy(Vpv::FileEncoding::kNv12, 1921u, 1081u),
				L"odd width must round up to even");
			Assert::AreEqual<uint32_t>(1922u * (1081u + 541u),
				TwoPlane420FrameBytesPolicy(Vpv::FileEncoding::kNv12, 1921u, 1081u, 1922u),
				L"odd height must allocate ceil(height / 2) chroma rows");

			// Negative control: P010 rowBytes is strictly larger than NV12 rowBytes for the same width.
			Assert::IsTrue(p010Row > TwoPlane420RowBytesPolicy(Vpv::FileEncoding::kNv12, 1920u, 1080u),
				L"negative control: 16-bit P010 row must exceed 8-bit NV12 row");
		}

		// IN-22: DisplayModeRateLog.cpp refresh-rate support bounds, unusual-rate flag, and NanosecondsPerFrame rounding.
		TEST_METHOD(DisplayModeRateLogPolicyBoundsAndNanoseconds)
		{
			const double minHz = Vpv::DisplayModePolicy::MinimumRefreshRateHz();
			const double maxHz = Vpv::DisplayModePolicy::MaximumRefreshRateHz();
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateSupported(minHz));
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateSupported(maxHz));
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateSupported(24000.0 / 1001.0));
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateSupported(60000.0 / 1001.0));
			Assert::IsFalse(Vpv::DisplayModePolicy::IsRefreshRateSupported(minHz - 0.1), L"negative control: below min Hz refused");
			Assert::IsFalse(Vpv::DisplayModePolicy::IsRefreshRateSupported(maxHz + 0.1), L"negative control: above max Hz refused");

			Assert::IsFalse(Vpv::DisplayModePolicy::IsRefreshRateUnusual(23.0));
			Assert::IsFalse(Vpv::DisplayModePolicy::IsRefreshRateUnusual(120.5));
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateUnusual(22.999));
			Assert::IsTrue(Vpv::DisplayModePolicy::IsRefreshRateUnusual(120.501));

			// Exact rounded nanoseconds per frame for NTSC film, NTSC video, and PAL integer rates.
			const DisplayMode dm23976(1920u, 1080u, false, 24000u, 1001u);
			const DisplayMode dm5994(3840u, 2160u, false, 60000u, 1001u);
			const DisplayMode dm50(1920u, 1080u, false, 50u, 1u);
			Assert::AreEqual<uint64_t>(41708333ull, Vpv::DisplayModePolicy::NanosecondsPerFrame(dm23976));
			Assert::AreEqual<uint64_t>(16683333ull, Vpv::DisplayModePolicy::NanosecondsPerFrame(dm5994));
			Assert::AreEqual<uint64_t>(20000000ull, Vpv::DisplayModePolicy::NanosecondsPerFrame(dm50));

			// Supported unusual rate is accepted; unsupported rates throw.
			ValidateDisplayModeRefreshRatePolicy(15.0, 1920u, 1080u, false);
			bool threwLow = false;
			try { ValidateDisplayModeRefreshRatePolicy(0.0, 1920u, 1080u, false); }
			catch (const std::runtime_error&) { threwLow = true; }
			Assert::IsTrue(threwLow, L"negative control: 0 Hz must throw");

			bool threwHigh = false;
			try { ValidateDisplayModeRefreshRatePolicy(maxHz + 10.0, 1920u, 1080u, false); }
			catch (const std::runtime_error&) { threwHigh = true; }
			Assert::IsTrue(threwHigh, L"negative control: rate above maxHz must throw");
		}
	};
}
