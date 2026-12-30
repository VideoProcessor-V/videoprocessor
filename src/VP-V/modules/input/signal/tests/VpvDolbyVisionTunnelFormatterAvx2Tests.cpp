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
#include <DebugLog.h>
#include <DisplayMode.h>
#include <P210FrameLayout.h>
#include <QueueConfiguration.h>
#include <VideoFrame.h>
#include <VideoState.h>
#include <VP-V/modules/input/queue_timing/QueueHardCapacity.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionTunnelFormatter.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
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

		// B6 / F81: Mirror Bill's L9 overrun rule on VpvDolbyVisionTunnelFormatter:
		// an intact L9 header whose declared payload overruns the DM drops L9 and stops parsing
		// further extensions, keeping core DM and previously parsed extensions (e.g., L1).
		// Negative control: a non-L9 overrun (e.g. L5) must still reject the DM body.
		TEST_METHOD(F81_Level9OverrunDropsOnlyL9AndKeepsEarlierMetadata)
		{
			auto crc32 = [](const uint8_t* bytes, size_t count) -> uint32_t {
				uint32_t rem = 0xFFFFFFFFu;
				for (size_t i = 0; i < count; ++i)
					for (int bit = 7; bit >= 0; --bit)
					{
						const bool fb = ((rem >> 31) ^ ((bytes[i] >> bit) & 1u)) != 0;
						rem <<= 1;
						if (fb) rem ^= 0x04C11DB7u;
					}
				return rem;
			};
			auto put16 = [](std::vector<uint8_t>& b, size_t at, uint16_t v) {
				b[at] = static_cast<uint8_t>(v >> 8);
				b[at + 1] = static_cast<uint8_t>(v & 0xFFu);
			};
			auto put32 = [](uint8_t* p, uint32_t v) {
				p[0] = static_cast<uint8_t>(v >> 24);
				p[1] = static_cast<uint8_t>(v >> 16);
				p[2] = static_cast<uint8_t>(v >> 8);
				p[3] = static_cast<uint8_t>(v);
			};
			auto makeDmBody = [&](uint16_t sceneMaxPq) -> std::vector<uint8_t> {
				std::vector<uint8_t> dm(71, 0);
				dm[1] = 1;
				const int16_t nl[] = { 8192, -4096, 2048, 0, 8192, -2048, 512, 256, 8192 };
				const uint16_t lin[] = { 16384, 0, 0, 0, 8192, 0, 0, 0, 4096 };
				for (size_t i = 0; i < 9; ++i)
				{
					put16(dm, 2 + i * 2, static_cast<uint16_t>(nl[i]));
					put16(dm, 32 + i * 2, lin[i]);
				}
				dm[60] = 12; dm[61] = 2; dm[62] = 1; dm[63] = 1;
				put16(dm, 64, 62); put16(dm, 66, 3696);
				dm[70] = 1;
				const size_t at = dm.size();
				dm.resize(at + 11, 0);
				put32(dm.data() + at, 6u);
				dm[at + 4] = 1u;
				put16(dm, at + 5, 62u);
				put16(dm, at + 7, sceneMaxPq);
				put16(dm, at + 9, 1024u);
				return dm;
			};
			auto appendExt = [&](std::vector<uint8_t>& dm, uint8_t level, const std::vector<uint8_t>& payload, uint32_t declaredLen) {
				++dm[70];
				const size_t at = dm.size();
				dm.resize(at + 5 + payload.size());
				put32(dm.data() + at, declaredLen);
				dm[at + 4] = level;
				if (!payload.empty())
					std::copy(payload.begin(), payload.end(), dm.begin() + at + 5);
			};
			auto buildFrame = [&](const std::vector<uint8_t>& body, uint32_t w, uint32_t h, VideoStateComPtr& st, std::vector<BYTE>& buf) {
				st = DvAvx2TestNs::MakeTunnelState(VideoFrameEncoding::R210, w, h);
				std::vector<uint16_t> y(size_t(w) * h), c(size_t(w) * h);
				buf.assign(st->BytesPerFrame(), 0);
				const uint32_t stride = st->BytesPerRow();
				for (size_t i = 0; i < y.size(); ++i)
				{
					y[i] = static_cast<uint16_t>(i & 4095u);
					c[i] = static_cast<uint16_t>((i * 73u + 31u) & 4095u);
				}
				std::vector<std::array<uint8_t, 128>> pkts;
				size_t off = 0;
				do
				{
					std::array<uint8_t, 128> pkt{};
					const bool first = pkts.empty();
					const size_t cap = first ? 119u : 121u;
					const size_t chunk = (std::min)(cap, body.size() - off);
					const bool last = off + chunk == body.size();
					const unsigned kind = first ? (last ? 0u : 1u) : (last ? 3u : 2u);
					pkt[0] = static_cast<uint8_t>(kind << 6);
					pkt[1] = static_cast<uint8_t>((3u << 4) | 3u);
					pkt[2] = 0u;
					if (first) { pkt[3] = static_cast<uint8_t>(body.size() >> 8); pkt[4] = static_cast<uint8_t>(body.size()); }
					if (chunk) std::copy_n(body.data() + off, chunk, pkt.data() + (first ? 5u : 3u));
					put32(pkt.data() + 124, crc32(pkt.data(), 124));
					pkts.push_back(pkt);
					off += chunk;
					if (last) break;
				} while (true);
				for (size_t p = 0; p < pkts.size(); ++p)
					for (size_t copy = 0; copy < 3u; ++copy)
						for (size_t bit = 0; bit < 1024u; ++bit)
						{
							const size_t px = p * 3072u + copy * 1024u + bit;
							const unsigned mbit = (pkts[p][bit / 8u] >> (7u - bit % 8u)) & 1u;
							unsigned par = 0u;
							for (unsigned b = 0; b < 12u; ++b)
							{
								par ^= (y[px] >> b) & 1u;
								if (b != 0u) par ^= (c[px] >> b) & 1u;
							}
							c[px] = static_cast<uint16_t>((c[px] / 2u) * 2u + (mbit ^ par));
						}
				for (size_t i = 0; i < y.size(); ++i)
				{
					const uint8_t r8 = static_cast<uint8_t>(c[i] / 16u);
					const uint8_t g8 = static_cast<uint8_t>(y[i] / 16u);
					const uint8_t b8 = static_cast<uint8_t>((c[i] % 16u) * 16u + (y[i] % 16u));
					BYTE* dst = buf.data() + (i / w) * stride + (i % w) * 4u;
					DvAvx2TestNs::PackPixel(dst, VideoFrameEncoding::R210, true, r8, g8, b8);
				}
			};

			// Positive case (F81): L1 (sceneMaxPq = 2560) followed by truncated L9 (declared 8 bytes, only 1 present).
			{
				auto body = makeDmBody(2560u);
				appendExt(body, 9u, { 255u }, 8u);
				VideoStateComPtr st;
				std::vector<BYTE> buf;
				buildFrame(body, 130u, 128u, st, buf);
				VpvDolbyVisionTunnelFormatter fmt;
				fmt.OnVideoState(st);
				Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE),
					static_cast<int>(fmt.AnalyzeFrame(VideoFrame(buf.data(), 1u, 0, nullptr))));
				const VpvDolbyVisionMetadata md = fmt.GetVpvDolbyVisionMetadata();
				Assert::IsTrue(md.valid, L"F81: L9 overrun must keep core DM valid");
				Assert::IsTrue(md.hasSceneMetadata, L"F81: L9 overrun must keep earlier L1 scene metadata");
				Assert::AreEqual(2560u, static_cast<unsigned>(md.sceneMaxPq), L"F81: earlier L1 sceneMaxPq preserved");
				Assert::IsTrue(md.sourcePrimariesMalformed, L"F81: L9 overrun must mark sourcePrimariesMalformed");
				Assert::IsFalse(md.hasSourcePrimaries, L"F81: L9 overrun must discard L9 primaries");
				Assert::IsFalse(md.hasL9, L"F81: L9 overrun must clear VP-V hasL9");
			}

			// Negative control: non-L9 extension (L5) overrun must still reject the DM body.
			{
				auto badBody = makeDmBody(2560u);
				appendExt(badBody, 5u, { 0u }, 8u);
				VideoStateComPtr st;
				std::vector<BYTE> buf;
				buildFrame(badBody, 130u, 128u, st, buf);
				VpvDolbyVisionTunnelFormatter fmt;
				fmt.OnVideoState(st);
				Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
					static_cast<int>(fmt.AnalyzeFrame(VideoFrame(buf.data(), 1u, 0, nullptr))),
					L"F81 negative control: non-L9 overrun must return BLACK");
				const VpvDolbyVisionMetadata md = fmt.GetVpvDolbyVisionMetadata();
				Assert::IsFalse(md.valid, L"F81 negative control: non-L9 overrun must reject the DM body");
			}
		}

		// B6 / F82: Apply LooksLikeTunnel BEFORE the first good header lock so a damaged first
		// tunnel frame is NOT silently passed as normal SDR RGB. Clean SDR RGB negative control
		// must still allow SDR fallback.
		TEST_METHOD(F82_DamagedFirstTunnelFrameBlockedFromSdrFallback)
		{
			constexpr uint32_t kW = 130u, kH = 128u;
			VideoStateComPtr st = DvAvx2TestNs::MakeTunnelState(VideoFrameEncoding::R210, kW, kH);
			const uint32_t stride = st->BytesPerRow();

			// Clean negative control: ordinary smooth grey/gradient SDR RGB8 (high8 aligned, NO tunnel cue).
			std::vector<BYTE> cleanSdr(st->BytesPerFrame(), 0);
			for (uint32_t y = 0; y < kH; ++y)
				for (uint32_t x = 0; x < kW; ++x)
				{
					const uint8_t v = static_cast<uint8_t>((x + y) & 0xFFu);
					BYTE* dst = cleanSdr.data() + y * stride + x * 4u;
					DvAvx2TestNs::PackPixel(dst, VideoFrameEncoding::R210, true, v, v, v);
				}
			{
				VpvDolbyVisionTunnelFormatter fmt;
				fmt.OnVideoState(st);
				Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
					static_cast<int>(fmt.AnalyzeFrame(VideoFrame(cleanSdr.data(), 1u, 0, nullptr))),
					L"F82 negative control: clean SDR without DV metadata returns BLACK from AnalyzeFrame");
				const VpvDolbyVisionMetadata md = fmt.GetVpvDolbyVisionMetadata();
				Assert::IsFalse(md.valid, L"F82 negative control: SDR frame has no DV metadata");
				Assert::IsTrue(md.allowSdrFallback, L"F82 negative control: clean SDR RGB8 must still allow SDR fallback");
			}

			// Damaged first tunnel frame: tunnel pixel pattern (smooth G = I[11:4], near-neutral R = C[11:4],
			// noisy low-nibble B) with NO valid CRC header packet (never locked).
			std::vector<BYTE> damagedTunnel(st->BytesPerFrame(), 0);
			for (uint32_t y = 0; y < kH; ++y)
				for (uint32_t x = 0; x < kW; ++x)
				{
					const uint32_t idx = y * kW + x;
					const uint16_t intensity = static_cast<uint16_t>((y * 2u) & 4095u); // smooth G
					const uint16_t chroma = static_cast<uint16_t>((idx & 1u) ? (2048u + 5u) : (2048u - 5u)); // near-neutral R
					const uint8_t r8 = static_cast<uint8_t>(chroma / 16u);
					const uint8_t g8 = static_cast<uint8_t>(intensity / 16u);
					const uint8_t b8 = static_cast<uint8_t>(((idx * 73u + 19u) & 0x0Fu) * 16u + ((idx * 37u) & 0x0Fu));
					BYTE* dst = damagedTunnel.data() + y * stride + x * 4u;
					DvAvx2TestNs::PackPixel(dst, VideoFrameEncoding::R210, true, r8, g8, b8);
				}
			{
				VpvDolbyVisionTunnelFormatter fmt;
				fmt.OnVideoState(st);
				Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
					static_cast<int>(fmt.AnalyzeFrame(VideoFrame(damagedTunnel.data(), 1u, 0, nullptr))),
					L"F82: damaged first tunnel frame must return BLACK");
				const VpvDolbyVisionMetadata md = fmt.GetVpvDolbyVisionMetadata();
				Assert::IsFalse(md.valid, L"F82: damaged first tunnel frame has no valid DM");
				Assert::IsFalse(md.allowSdrFallback,
					L"F82: damaged first tunnel frame must NOT be silently passed through as normal SDR RGB");
			}
		}

		// S1/S2 & F82 safety: unconfirmed progressive tunnel-like content evaluates BOTH Cue 1 and Cue 2
		// before lock and holds black for at most UnconfirmedTunnelHoldFrames() (~1.001 s) so dark tunnel
		// openings never flash red while rare progressive SDR with neutral R releases cleanly to SDR.
		// Interlaced (!m_tunnelCapable) signals pass through to SDR even with noisy-B pixels.
		// Negative control: the exact same noisy-B damaged-tunnel buffer on progressive still blocks
		// SDR fallback via Cue 1.
		BEGIN_TEST_METHOD_ATTRIBUTE(F82_ProgressiveNonDvSdrWithNeutralRNotBlackScreenedAndInterlacedPassesThrough)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F82_ProgressiveNonDvSdrWithNeutralRNotBlackScreenedAndInterlacedPassesThrough)
		{
			constexpr uint32_t kW = 130u, kH = 128u;
			VideoStateComPtr stProgressive = DvAvx2TestNs::MakeTunnelState(VideoFrameEncoding::R210, kW, kH);
			const uint32_t stride = stProgressive->BytesPerRow();

			// 1. Progressive smooth dark non-DV SDR (R=128, G=20, B=20): S1/S2 evaluates BOTH cues
			//    before lock so dark tunnel openings never flash red, bounded by UnconfirmedTunnelHoldFrames()
			//    (~1.001 s) so rare progressive SDR triggering Cue 2 releases cleanly to SDR and stays released.
			std::vector<BYTE> smoothDarkSdr(stProgressive->BytesPerFrame(), 0);
			for (uint32_t y = 0; y < kH; ++y)
				for (uint32_t x = 0; x < kW; ++x)
				{
					BYTE* dst = smoothDarkSdr.data() + y * stride + x * 4u;
					DvAvx2TestNs::PackPixel(dst, VideoFrameEncoding::R210, true, 128u, 20u, 20u);
				}
			// Precondition proving Cue 2 genuinely fires on this raster:
			VpvDolbyVisionTunnelFormatter::RasterView smoothRaster;
			smoothRaster.data = smoothDarkSdr.data();
			smoothRaster.width = kW;
			smoothRaster.height = kH;
			smoothRaster.stride = stride;
			smoothRaster.encoding = VideoFrameEncoding::R210;
			Assert::IsTrue(VpvDolbyVisionTunnelFormatter::LooksLikeTunnelContent(smoothRaster),
				L"Negative control: Cue 2 matches R=128,G=20,B=20");
			{
				VpvDolbyVisionTunnelFormatter fmt;
				fmt.OnVideoState(stProgressive);
				const uint64_t holdLimit = fmt.UnconfirmedTunnelHoldFrames();
				Assert::IsTrue(holdLimit >= 2ull, L"S1/S2: derived pre-lock hold limit must be >= 2 pictures");
				Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
					static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), 1u, 0, nullptr))),
					L"S1/S2: held unconfirmed picture must return BLACK");
				const VpvDolbyVisionMetadata mdHeld = fmt.GetVpvDolbyVisionMetadata();
				Assert::IsFalse(mdHeld.valid, L"S1/S2: smooth non-DV SDR frame has no valid DV metadata");
				Assert::IsFalse(mdHeld.allowSdrFallback,
					L"S1/S2: first unconfirmed picture matching Cue 2 is held black within UnconfirmedTunnelHoldFrames()");
				Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
					static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), holdLimit, 0, nullptr))),
					L"S1/S2: released non-DV SDR without valid DM returns BLACK from AnalyzeFrame");
				const VpvDolbyVisionMetadata mdReleased = fmt.GetVpvDolbyVisionMetadata();
				Assert::IsFalse(mdReleased.valid, L"S1/S2: released non-DV SDR has no valid DV metadata");
				Assert::IsFalse(mdReleased.requiresBlackFrame, L"S1/S2: released progressive SDR must not require black frame");
				Assert::IsTrue(mdReleased.allowSdrFallback,
					L"S1/S2: unconfirmed progressive non-DV SDR with neutral R must release cleanly at UnconfirmedTunnelHoldFrames()");
			}

			// Shared noisy-B damaged-tunnel raster (smooth G + near-neutral R + noisy low-nibble B, no valid CRC).
			std::vector<BYTE> damagedTunnel(stProgressive->BytesPerFrame(), 0);
			for (uint32_t y = 0; y < kH; ++y)
				for (uint32_t x = 0; x < kW; ++x)
				{
					const uint32_t idx = y * kW + x;
					const uint16_t intensity = static_cast<uint16_t>((y * 2u) & 4095u);
					const uint16_t chroma = static_cast<uint16_t>((idx & 1u) ? (2048u + 5u) : (2048u - 5u));
					const uint8_t r8 = static_cast<uint8_t>(chroma / 16u);
					const uint8_t g8 = static_cast<uint8_t>(intensity / 16u);
					const uint8_t b8 = static_cast<uint8_t>(((idx * 73u + 19u) & 0x0Fu) * 16u + ((idx * 37u) & 0x0Fu));
					BYTE* dst = damagedTunnel.data() + y * stride + x * 4u;
					DvAvx2TestNs::PackPixel(dst, VideoFrameEncoding::R210, true, r8, g8, b8);
				}

			// 2. Interlaced (!m_tunnelCapable) carrying the exact noisy-B raster must pass through to SDR.
			VideoStateComPtr stInterlaced = DvAvx2TestNs::MakeTunnelState(VideoFrameEncoding::R210, kW, kH);
			stInterlaced->displayMode = std::make_shared<DisplayMode>(kW, kH, true, 30000u, 1001u);
			{
				VpvDolbyVisionTunnelFormatter fmt;
				fmt.OnVideoState(stInterlaced);
				Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
					static_cast<int>(fmt.AnalyzeFrame(VideoFrame(damagedTunnel.data(), 1u, 0, nullptr))),
					L"F82 interlaced: non-DV frame returns BLACK from AnalyzeFrame");
				const VpvDolbyVisionMetadata md = fmt.GetVpvDolbyVisionMetadata();
				Assert::IsFalse(md.valid, L"F82 interlaced: interlaced raster never locks DV");
				Assert::IsFalse(md.requiresBlackFrame, L"F82 interlaced: !m_tunnelCapable must not force black frame");
				Assert::IsTrue(md.allowSdrFallback,
					L"F82 interlaced: !m_tunnelCapable must disable F82 and allow SDR passthrough");
			}

			// 3. In-test negative control: exact same noisy-B buffer on progressive (interlaced = false)
			//    still triggers F82 Cue 1 and blocks SDR fallback.
			{
				VpvDolbyVisionTunnelFormatter fmt;
				fmt.OnVideoState(stProgressive);
				Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
					static_cast<int>(fmt.AnalyzeFrame(VideoFrame(damagedTunnel.data(), 1u, 0, nullptr))),
					L"F82 negative control: damaged first progressive tunnel frame must return BLACK");
				const VpvDolbyVisionMetadata md = fmt.GetVpvDolbyVisionMetadata();
				Assert::IsFalse(md.valid, L"F82 negative control: damaged first progressive tunnel frame has no valid DM");
				Assert::IsFalse(md.allowSdrFallback,
					L"F82 negative control: progressive noisy-B damaged tunnel frame must still block SDR fallback");
			}
		}

		// F82 locked Cue 2 retention: once DV lock is confirmed (m_tunnelConfirmed == true),
		// Cue 2 (neutral R with |R - G| > 32) remains enabled so header-less dark tunnel black
		// (R=128, G=0, B=0; smooth B) does NOT falsely exit to SDR past the 2 s SDR-exit window.
		// Negative control: ordinary smooth grey SDR (R=67, G=67, B=67) on the same locked
		// formatter exits to SDR once the 2 s window elapses.
		BEGIN_TEST_METHOD_ATTRIBUTE(F82_LockedTunnelRetainsNeutralRCue2DuringHeaderlessTunnelBlack)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F82_LockedTunnelRetainsNeutralRCue2DuringHeaderlessTunnelBlack)
		{
			auto crc32 = [](const uint8_t* bytes, size_t count) -> uint32_t {
				uint32_t rem = 0xFFFFFFFFu;
				for (size_t i = 0; i < count; ++i)
					for (int bit = 7; bit >= 0; --bit)
					{
						const bool fb = ((rem >> 31) ^ ((bytes[i] >> bit) & 1u)) != 0;
						rem <<= 1;
						if (fb) rem ^= 0x04C11DB7u;
					}
				return rem;
			};
			auto put16 = [](std::vector<uint8_t>& b, size_t at, uint16_t v) {
				b[at] = static_cast<uint8_t>(v >> 8);
				b[at + 1] = static_cast<uint8_t>(v & 0xFFu);
			};
			auto put32 = [](uint8_t* p, uint32_t v) {
				p[0] = static_cast<uint8_t>(v >> 24);
				p[1] = static_cast<uint8_t>(v >> 16);
				p[2] = static_cast<uint8_t>(v >> 8);
				p[3] = static_cast<uint8_t>(v);
			};

			constexpr uint32_t kW = 130u, kH = 128u;
			VideoStateComPtr st = DvAvx2TestNs::MakeTunnelState(VideoFrameEncoding::R210, kW, kH);
			const uint32_t stride = st->BytesPerRow();

			// Build one CRC-valid single-packet DV header + L1 DM frame to lock m_tunnelConfirmed = true.
			std::vector<uint8_t> dm(71, 0);
			dm[1] = 1;
			const int16_t nl[] = { 8192, -4096, 2048, 0, 8192, -2048, 512, 256, 8192 };
			const uint16_t lin[] = { 16384, 0, 0, 0, 8192, 0, 0, 0, 4096 };
			for (size_t i = 0; i < 9; ++i)
			{
				put16(dm, 2 + i * 2, static_cast<uint16_t>(nl[i]));
				put16(dm, 32 + i * 2, lin[i]);
			}
			dm[60] = 12; dm[61] = 2; dm[62] = 1; dm[63] = 1;
			put16(dm, 64, 62); put16(dm, 66, 3696);
			dm[70] = 1;
			const size_t extAt = dm.size();
			dm.resize(extAt + 11, 0);
			put32(dm.data() + extAt, 6u);
			dm[extAt + 4] = 1u;
			put16(dm, extAt + 5, 62u);
			put16(dm, extAt + 7, 2560u);
			put16(dm, extAt + 9, 1024u);

			std::array<uint8_t, 128> pkt{};
			pkt[0] = 0u; // single-packet DM
			pkt[1] = static_cast<uint8_t>((3u << 4) | 3u);
			pkt[2] = 0u;
			pkt[3] = static_cast<uint8_t>(dm.size() >> 8);
			pkt[4] = static_cast<uint8_t>(dm.size());
			std::copy_n(dm.data(), dm.size(), pkt.data() + 5u);
			put32(pkt.data() + 124, crc32(pkt.data(), 124));

			std::vector<uint16_t> yPlane(size_t(kW) * kH), cPlane(size_t(kW) * kH);
			for (size_t i = 0; i < yPlane.size(); ++i)
			{
				yPlane[i] = static_cast<uint16_t>(i & 4095u);
				cPlane[i] = static_cast<uint16_t>((i * 73u + 31u) & 4095u);
			}
			for (size_t copy = 0; copy < 3u; ++copy)
				for (size_t bit = 0; bit < 1024u; ++bit)
				{
					const size_t px = copy * 1024u + bit;
					const unsigned mbit = (pkt[bit / 8u] >> (7u - bit % 8u)) & 1u;
					unsigned par = 0u;
					for (unsigned b = 0; b < 12u; ++b)
					{
						par ^= (yPlane[px] >> b) & 1u;
						if (b != 0u) par ^= (cPlane[px] >> b) & 1u;
					}
					cPlane[px] = static_cast<uint16_t>((cPlane[px] / 2u) * 2u + (mbit ^ par));
				}
			std::vector<BYTE> validDvBuf(st->BytesPerFrame(), 0);
			for (size_t i = 0; i < yPlane.size(); ++i)
			{
				const uint8_t r8 = static_cast<uint8_t>(cPlane[i] / 16u);
				const uint8_t g8 = static_cast<uint8_t>(yPlane[i] / 16u);
				const uint8_t b8 = static_cast<uint8_t>((cPlane[i] % 16u) * 16u + (yPlane[i] % 16u));
				BYTE* dst = validDvBuf.data() + (i / kW) * stride + (i % kW) * 4u;
				DvAvx2TestNs::PackPixel(dst, VideoFrameEncoding::R210, true, r8, g8, b8);
			}

			// Header-less tunnel black (R=128, G=0, B=0): smooth B (Cue 1 false), neutral R far from G (Cue 2 true).
			std::vector<BYTE> tunnelBlack(st->BytesPerFrame(), 0);
			// Header-less smooth grey SDR (R=67, G=67, B=67): neither Cue 1 nor Cue 2 matches.
			std::vector<BYTE> smoothGreySdr(st->BytesPerFrame(), 0);
			for (uint32_t y = 0; y < kH; ++y)
				for (uint32_t x = 0; x < kW; ++x)
				{
					DvAvx2TestNs::PackPixel(tunnelBlack.data() + y * stride + x * 4u,
						VideoFrameEncoding::R210, true, 128u, 0u, 0u);
					DvAvx2TestNs::PackPixel(smoothGreySdr.data() + y * stride + x * 4u,
						VideoFrameEncoding::R210, true, 67u, 67u, 67u);
				}

			VpvDolbyVisionTunnelFormatter fmt;
			fmt.OnVideoState(st);

			// 1. Lock the formatter onto the valid DV frame.
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(validDvBuf.data(), 1u, 0, nullptr))));
			const VpvDolbyVisionMetadata lockedMd = fmt.GetVpvDolbyVisionMetadata();
			Assert::IsTrue(lockedMd.valid, L"F82 locked Cue 2 precondition: valid header locks DV");
			Assert::IsFalse(lockedMd.allowSdrFallback, L"F82 locked Cue 2 precondition: locked DV blocks SDR fallback");

			// 2. Feed header-less tunnel black across > 2 s (61 source pictures > 48-frame SDR exit window):
			//    Frame 2 is still inside the 24-frame DM packet-loss retention window, so DM stays valid with
			//    reusedPreviousDm=true while AnalyzeFrame returns BLACK (aligned with requiresBlackFrame=true
			//    and blocking SDR fallback); by frame 62 (> 24 frames lost), expired DM clears md.valid while
			//    Cue 2 holds requiresBlackFrame and blocks SDR exit as long as m_tunnelConfirmed is true.
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(tunnelBlack.data(), 2u, 0, nullptr))),
				L"F82 locked Cue 2: header-less frame 2 inside 24-frame DM retention window must return BLACK");
			const VpvDolbyVisionMetadata frame2Md = fmt.GetVpvDolbyVisionMetadata();
			Assert::IsTrue(frame2Md.valid,
				L"F82 locked Cue 2: frame 2 inside 24-frame retention window keeps retained DM valid");
			Assert::IsTrue(frame2Md.reusedPreviousDm,
				L"F82 locked Cue 2: frame 2 without header must report reusedPreviousDm");
			Assert::IsTrue(frame2Md.requiresBlackFrame,
				L"F82 locked Cue 2: header-less frame 2 must still set requiresBlackFrame=true");
			Assert::IsFalse(frame2Md.allowSdrFallback,
				L"F82 locked Cue 2: locked tunnel frame 2 must block SDR fallback");
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(tunnelBlack.data(), 62u, 0, nullptr))),
				L"F82 locked Cue 2: header-less tunnel black frame 62 must return BLACK");
			const VpvDolbyVisionMetadata blackMd = fmt.GetVpvDolbyVisionMetadata();
			Assert::IsFalse(blackMd.valid, L"F82 locked Cue 2: expired DM clears md.valid");
			Assert::IsTrue(blackMd.requiresBlackFrame,
				L"F82 locked Cue 2: header-less tunnel black must hold requiresBlackFrame while locked");
			Assert::IsFalse(blackMd.allowSdrFallback,
				L"F82 locked Cue 2: locked tunnel must NOT falsely exit to SDR during header-less tunnel black");

			// 3. Negative control on the exact same locked formatter: ordinary smooth grey SDR (Cue 1 & Cue 2 false)
			//    exits to SDR cleanly once >= 48 source pictures elapse without a header or tunnel cue.
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothGreySdr.data(), 63u, 0, nullptr))),
				L"F82 negative control: grey SDR frame 63 returns BLACK from AnalyzeFrame");
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothGreySdr.data(), 115u, 0, nullptr))),
				L"F82 negative control: grey SDR frame 115 returns BLACK from AnalyzeFrame");
			const VpvDolbyVisionMetadata exitMd = fmt.GetVpvDolbyVisionMetadata();
			Assert::IsFalse(exitMd.valid, L"F82 negative control: grey SDR has no DV metadata");
			Assert::IsFalse(exitMd.requiresBlackFrame,
				L"F82 negative control: grey SDR past 2 s window must clear requiresBlackFrame");
			Assert::IsTrue(exitMd.allowSdrFallback,
				L"F82 negative control: smooth grey SDR past 2 s window must allow SDR fallback");
		}

		// S1/S2 backwards-counter re-arm: once unconfirmed tunnel-like content has released to SDR
		// (m_unconfirmedTunnelReleased == true), a monotonic forward counter keeps SDR released,
		// whereas a backwards counter (counter < m_unconfirmedTunnelStartCounter, e.g. stream loop
		// without OnVideoState) must re-arm the pre-lock black hold and emit the pre-lock hold
		// diagnostic log exactly once per episode.
		BEGIN_TEST_METHOD_ATTRIBUTE(S1S2_UnconfirmedPreLockBackwardsCounterRearmsAfterReleaseAndLogsOncePerEpisode)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S1S2_UnconfirmedPreLockBackwardsCounterRearmsAfterReleaseAndLogsOncePerEpisode)
		{
			struct ScopedDebugLogCapture
			{
				static std::mutex& Mutex() { static std::mutex m; return m; }
				static std::vector<std::string>& Lines() { static std::vector<std::string> v; return v; }
				static void __cdecl Sink(const char* msg)
				{
					if (!msg)
						return;
					std::lock_guard<std::mutex> lock(Mutex());
					Lines().emplace_back(msg);
				}
				ScopedDebugLogCapture()
				{
					{
						std::lock_guard<std::mutex> lock(Mutex());
						Lines().clear();
					}
					DebugLog::SetExternalSink(&Sink);
				}
				~ScopedDebugLogCapture() { DebugLog::SetExternalSink(nullptr); }
				size_t CountContaining(const char* needle) const
				{
					std::lock_guard<std::mutex> lock(Mutex());
					size_t n = 0;
					for (const std::string& line : Lines())
						if (line.find(needle) != std::string::npos)
							++n;
					return n;
				}
			};

			constexpr uint32_t kW = 130u, kH = 128u;
			VideoStateComPtr stProgressive = DvAvx2TestNs::MakeTunnelState(VideoFrameEncoding::R210, kW, kH);
			const uint32_t stride = stProgressive->BytesPerRow();
			std::vector<BYTE> smoothDarkSdr(stProgressive->BytesPerFrame(), 0);
			for (uint32_t y = 0; y < kH; ++y)
				for (uint32_t x = 0; x < kW; ++x)
					DvAvx2TestNs::PackPixel(smoothDarkSdr.data() + y * stride + x * 4u,
						VideoFrameEncoding::R210, true, 128u, 20u, 20u);

			VpvDolbyVisionTunnelFormatter::RasterView smoothRaster;
			smoothRaster.data = smoothDarkSdr.data();
			smoothRaster.width = kW;
			smoothRaster.height = kH;
			smoothRaster.stride = stride;
			smoothRaster.encoding = VideoFrameEncoding::R210;
			Assert::IsTrue(VpvDolbyVisionTunnelFormatter::LooksLikeTunnelContent(smoothRaster),
				L"Precondition: Cue 2 matches R=128,G=20,B=20");

			const char* const kHoldLogNeedle = "pre-lock hold outputting black for unconfirmed tunnel-like content";
			ScopedDebugLogCapture logCapture;
			VpvDolbyVisionTunnelFormatter fmt;
			fmt.OnVideoState(stProgressive);
			const uint64_t holdLimit = fmt.UnconfirmedTunnelHoldFrames();
			Assert::IsTrue(holdLimit >= 2ull, L"S1/S2: derived pre-lock hold limit must be >= 2 pictures");

			// Episode 1 starts at counter=10 so counter=1 later is strictly < m_unconfirmedTunnelStartCounter.
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), 10u, 0, nullptr))),
				L"S1/S2 Episode 1: initial unconfirmed frame must return BLACK");
			Assert::IsFalse(fmt.GetVpvDolbyVisionMetadata().allowSdrFallback,
				L"S1/S2 Episode 1: initial unconfirmed tunnel-like frame must hold black");
			Assert::AreEqual(static_cast<size_t>(1), logCapture.CountContaining(kHoldLogNeedle),
				L"S1/S2 Episode 1: pre-lock hold must log once on episode entry");

			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), 11u, 0, nullptr))),
				L"S1/S2 Episode 1: second unconfirmed frame must return BLACK");
			Assert::IsFalse(fmt.GetVpvDolbyVisionMetadata().allowSdrFallback,
				L"S1/S2 Episode 1: second frame within hold limit must stay held black");
			Assert::AreEqual(static_cast<size_t>(1), logCapture.CountContaining(kHoldLogNeedle),
				L"S1/S2 Episode 1: pre-lock hold log must be once per episode");

			// Release cleanly at UnconfirmedTunnelHoldFrames().
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), 10u + holdLimit - 1u, 0, nullptr))),
				L"S1/S2 Episode 1: released non-DV frame returns BLACK from AnalyzeFrame");
			const VpvDolbyVisionMetadata ep1Released = fmt.GetVpvDolbyVisionMetadata();
			Assert::IsFalse(ep1Released.valid);
			Assert::IsTrue(ep1Released.allowSdrFallback,
				L"S1/S2 Episode 1: must release to SDR at UnconfirmedTunnelHoldFrames()");

			// Negative control: monotonic forward counter while released stays released without re-arming or re-logging.
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), 10u + holdLimit, 0, nullptr))),
				L"S1/S2 negative control: forward non-DV frame returns BLACK from AnalyzeFrame");
			Assert::IsTrue(fmt.GetVpvDolbyVisionMetadata().allowSdrFallback,
				L"S1/S2 negative control: forward counter while released must not re-arm pre-lock hold");
			Assert::AreEqual(static_cast<size_t>(1), logCapture.CountContaining(kHoldLogNeedle),
				L"S1/S2 negative control: forward counter while released must not emit a second hold log");

			// Episode 2: backwards counter (1 < 10) without OnVideoState must re-arm the pre-lock hold
			// and emit the pre-lock hold diagnostic exactly once for the new episode.
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), 1u, 0, nullptr))),
				L"S1/S2 Episode 2: re-armed initial frame must return BLACK");
			const VpvDolbyVisionMetadata ep2Rearmed = fmt.GetVpvDolbyVisionMetadata();
			Assert::IsFalse(ep2Rearmed.valid);
			Assert::IsFalse(ep2Rearmed.allowSdrFallback,
				L"S1/S2 Episode 2: backwards counter (< startCounter) must re-arm pre-lock hold after release without OnVideoState");
			Assert::AreEqual(static_cast<size_t>(2), logCapture.CountContaining(kHoldLogNeedle),
				L"S1/S2 Episode 2: re-armed pre-lock hold must emit its diagnostic log once for Episode 2");

			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), 2u, 0, nullptr))),
				L"S1/S2 Episode 2: second held frame must return BLACK");
			Assert::IsFalse(fmt.GetVpvDolbyVisionMetadata().allowSdrFallback,
				L"S1/S2 Episode 2: subsequent frame within hold limit must stay held black");
			Assert::AreEqual(static_cast<size_t>(2), logCapture.CountContaining(kHoldLogNeedle),
				L"S1/S2 Episode 2: pre-lock hold log must stay once per episode");

			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), holdLimit, 0, nullptr))),
				L"S1/S2 Episode 2: released non-DV frame returns BLACK from AnalyzeFrame");
			Assert::IsTrue(fmt.GetVpvDolbyVisionMetadata().allowSdrFallback,
				L"S1/S2 Episode 2: re-armed episode must release cleanly again at UnconfirmedTunnelHoldFrames()");
		}

		// M6 regression: Episode 1 starts at counter == 0 (pre-fix `counter < startCounter` was `0 < 0 == false`,
		// failing to detect loop-back to counter == 0 after release without OnVideoState).
		BEGIN_TEST_METHOD_ATTRIBUTE(M6_UnconfirmedPreLockZeroBasedCounterLoopRearmsAfterRelease)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M6_UnconfirmedPreLockZeroBasedCounterLoopRearmsAfterRelease)
		{
			constexpr uint32_t kW = 130u, kH = 128u;
			VideoStateComPtr stProgressive = DvAvx2TestNs::MakeTunnelState(VideoFrameEncoding::R210, kW, kH);
			const uint32_t stride = stProgressive->BytesPerRow();
			std::vector<BYTE> smoothDarkSdr(stProgressive->BytesPerFrame(), 0);
			for (uint32_t y = 0; y < kH; ++y)
				for (uint32_t x = 0; x < kW; ++x)
					DvAvx2TestNs::PackPixel(smoothDarkSdr.data() + y * stride + x * 4u,
						VideoFrameEncoding::R210, true, 128u, 20u, 20u);

			VpvDolbyVisionTunnelFormatter fmt;
			fmt.OnVideoState(stProgressive);
			const uint64_t holdLimit = fmt.UnconfirmedTunnelHoldFrames();
			Assert::IsTrue(holdLimit >= 2ull, L"M6: derived pre-lock hold limit must be >= 2 pictures");

			// Episode 1: starts strictly at counter == 0.
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), 0u, 0, nullptr))),
				L"M6 Episode 1: counter=0 must return BLACK");
			Assert::IsFalse(fmt.GetVpvDolbyVisionMetadata().allowSdrFallback,
				L"M6 Episode 1: counter=0 must hold black");
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), holdLimit - 1u, 0, nullptr))),
				L"M6 Episode 1: released non-DV frame returns BLACK from AnalyzeFrame");
			Assert::IsTrue(fmt.GetVpvDolbyVisionMetadata().allowSdrFallback,
				L"M6 Episode 1: must release to SDR at holdLimit - 1");

			// Negative control: forward progression past release stays released.
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), holdLimit, 0, nullptr))),
				L"M6 negative control: forward non-DV frame returns BLACK from AnalyzeFrame");
			Assert::IsTrue(fmt.GetVpvDolbyVisionMetadata().allowSdrFallback,
				L"M6 negative control: forward counter after release stays released");

			// Episode 2: loop back to counter == 0 WITHOUT OnVideoState (pre-fix 0 < 0 == false failed to re-arm!).
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), 0u, 0, nullptr))),
				L"M6 Episode 2: counter=0 re-arm must return BLACK");
			Assert::IsFalse(fmt.GetVpvDolbyVisionMetadata().allowSdrFallback,
				L"M6 Episode 2: looping back to counter=0 without OnVideoState MUST re-arm pre-lock black hold");
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(fmt.AnalyzeFrame(VideoFrame(smoothDarkSdr.data(), holdLimit - 1u, 0, nullptr))),
				L"M6 Episode 2: released non-DV frame returns BLACK from AnalyzeFrame");
			Assert::IsTrue(fmt.GetVpvDolbyVisionMetadata().allowSdrFallback,
				L"M6 Episode 2: re-armed 0-based episode must release cleanly again at holdLimit - 1");
		}

		// CPU/GPU parity on header-less frames inside the 24-frame DM retention window after DV lock:
		// Both AnalyzeFrame (GPU path) and FormatVideoFrame (CPU path) must immediately return BLACK /
		// zeroed output (never unpacking header-less pixels while requiresBlackFrame == true), while
		// retaining valid DM metadata. Negative control: a CRC-valid no_md header on the exact same
		// locked formatters still returns PICTURE and unpacks real non-zero pixels.
		BEGIN_TEST_METHOD_ATTRIBUTE(LockedHeaderlessFrameWithinDmRetentionWindowReturnsBlackAndZeroesCpuOutput)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LockedHeaderlessFrameWithinDmRetentionWindowReturnsBlackAndZeroesCpuOutput)
		{
			auto crc32 = [](const uint8_t* data, size_t length) -> uint32_t {
				uint32_t crc = 0xFFFFFFFFu;
				for (size_t i = 0; i < length; ++i)
				{
					crc ^= static_cast<uint32_t>(data[i]) << 24;
					for (int b = 0; b < 8; ++b)
						crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04C11DB7u) : (crc << 1);
				}
				return crc; // Dolby Vision CRC-32/MPEG-2 (init 0xFFFFFFFF, no final XOR)
			};
			auto put16 = [](std::vector<uint8_t>& buf, size_t at, uint16_t v) {
				buf[at] = static_cast<uint8_t>(v >> 8);
				buf[at + 1] = static_cast<uint8_t>(v & 0xFFu);
			};
			auto put32 = [](uint8_t* p, uint32_t v) {
				p[0] = static_cast<uint8_t>(v >> 24);
				p[1] = static_cast<uint8_t>(v >> 16);
				p[2] = static_cast<uint8_t>(v >> 8);
				p[3] = static_cast<uint8_t>(v);
			};

			constexpr uint32_t kW = 130u, kH = 128u;
			VideoStateComPtr st = DvAvx2TestNs::MakeTunnelState(VideoFrameEncoding::R210, kW, kH);
			const uint32_t stride = st->BytesPerRow();

			std::vector<uint8_t> dm(71, 0);
			dm[1] = 1;
			const int16_t nl[] = { 8192, -4096, 2048, 0, 8192, -2048, 512, 256, 8192 };
			const uint16_t lin[] = { 16384, 0, 0, 0, 8192, 0, 0, 0, 4096 };
			for (size_t i = 0; i < 9; ++i)
			{
				put16(dm, 2 + i * 2, static_cast<uint16_t>(nl[i]));
				put16(dm, 32 + i * 2, lin[i]);
			}
			dm[60] = 12; dm[61] = 2; dm[62] = 1; dm[63] = 1;
			put16(dm, 64, 62); put16(dm, 66, 3696);
			dm[70] = 0;

			auto packFrameWithPacket = [&](const std::array<uint8_t, 128>& pkt, bool embedPacket) {
				std::vector<uint16_t> yPlane(size_t(kW) * kH), cPlane(size_t(kW) * kH);
				for (size_t i = 0; i < yPlane.size(); ++i)
				{
					yPlane[i] = static_cast<uint16_t>(512u + (i & 2047u));
					cPlane[i] = static_cast<uint16_t>(1024u + ((i * 73u + 31u) & 2047u));
				}
				if (embedPacket)
				{
					for (size_t copy = 0; copy < 3u; ++copy)
						for (size_t bit = 0; bit < 1024u; ++bit)
						{
							const size_t px = copy * 1024u + bit;
							const unsigned mbit = (pkt[bit / 8u] >> (7u - bit % 8u)) & 1u;
							unsigned par = 0u;
							for (unsigned b = 0; b < 12u; ++b)
							{
								par ^= (yPlane[px] >> b) & 1u;
								if (b != 0u) par ^= (cPlane[px] >> b) & 1u;
							}
							cPlane[px] = static_cast<uint16_t>((cPlane[px] / 2u) * 2u + (mbit ^ par));
						}
				}
				std::vector<BYTE> buf(st->BytesPerFrame(), 0);
				for (size_t i = 0; i < yPlane.size(); ++i)
				{
					const uint8_t r8 = static_cast<uint8_t>(cPlane[i] / 16u);
					const uint8_t g8 = static_cast<uint8_t>(yPlane[i] / 16u);
					const uint8_t b8 = static_cast<uint8_t>((cPlane[i] % 16u) * 16u + (yPlane[i] % 16u));
					BYTE* dst = buf.data() + (i / kW) * stride + (i % kW) * 4u;
					DvAvx2TestNs::PackPixel(dst, VideoFrameEncoding::R210, true, r8, g8, b8);
				}
				return buf;
			};

			std::array<uint8_t, 128> dmPkt{};
			dmPkt[0] = 0u;
			dmPkt[1] = static_cast<uint8_t>((3u << 4) | 3u);
			dmPkt[3] = static_cast<uint8_t>(dm.size() >> 8);
			dmPkt[4] = static_cast<uint8_t>(dm.size());
			std::copy_n(dm.data(), dm.size(), dmPkt.data() + 5u);
			put32(dmPkt.data() + 124, crc32(dmPkt.data(), 124));

			std::array<uint8_t, 128> noMdPkt{};
			noMdPkt[0] = 1u; // CRC-valid header with no_md=1 (healthy transport reusing active DM)
			noMdPkt[1] = static_cast<uint8_t>((3u << 4) | 3u);
			put32(noMdPkt.data() + 124, crc32(noMdPkt.data(), 124));

			std::vector<BYTE> validDv = packFrameWithPacket(dmPkt, true);
			std::vector<BYTE> headerlessNonZero = packFrameWithPacket(dmPkt, false);
			std::vector<BYTE> validNoMd = packFrameWithPacket(noMdPkt, true);

			VpvDolbyVisionTunnelFormatter gpuFmt, cpuFmt;
			gpuFmt.OnVideoState(st);
			cpuFmt.OnVideoState(st);

			// 1. Lock both formatters on frame 1 (valid DM header).
			std::vector<BYTE> cpuOut(static_cast<size_t>(cpuFmt.GetOutFrameSize()), 0xCDu);
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE),
				static_cast<int>(gpuFmt.AnalyzeFrame(VideoFrame(validDv.data(), 1u, 0, nullptr))));
			Assert::IsTrue(cpuFmt.FormatVideoFrame(VideoFrame(validDv.data(), 1u, 0, nullptr), cpuOut.data()));
			Assert::IsTrue(std::any_of(cpuOut.begin(), cpuOut.end(), [](BYTE b) { return b != 0u; }),
				L"Precondition: valid locked DV frame unpacks non-zero pixels on CPU");

			// 2. Frame 2: header-less frame carrying non-zero pixels inside the 24-frame DM hold.
			//    Both GPU AnalyzeFrame and CPU FormatVideoFrame MUST produce BLACK / all-zero bytes.
			std::fill(cpuOut.begin(), cpuOut.end(), 0xCDu);
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
				static_cast<int>(gpuFmt.AnalyzeFrame(VideoFrame(headerlessNonZero.data(), 2u, 0, nullptr))),
				L"Header-less frame after DV lock must return FrameResult::BLACK immediately");
			Assert::IsTrue(cpuFmt.FormatVideoFrame(VideoFrame(headerlessNonZero.data(), 2u, 0, nullptr), cpuOut.data()),
				L"CPU FormatVideoFrame must succeed with zeroed output on header-less locked frame");
			const bool cpuAllZero = std::all_of(cpuOut.begin(), cpuOut.end(), [](BYTE b) { return b == 0u; });
			Assert::IsTrue(cpuAllZero,
				L"CPU FormatVideoFrame must zero output (never unpack header-less pixels while requiresBlackFrame is true)");
			const VpvDolbyVisionMetadata gpuMd2 = gpuFmt.GetVpvDolbyVisionMetadata();
			const VpvDolbyVisionMetadata cpuMd2 = cpuFmt.GetVpvDolbyVisionMetadata();
			Assert::IsTrue(gpuMd2.valid && cpuMd2.valid, L"DM stays valid inside 24-frame retention window");
			Assert::IsTrue(gpuMd2.reusedPreviousDm && cpuMd2.reusedPreviousDm, L"reusedPreviousDm must be true");
			Assert::IsTrue(gpuMd2.requiresBlackFrame && cpuMd2.requiresBlackFrame, L"requiresBlackFrame must be true");
			Assert::IsFalse(gpuMd2.allowSdrFallback || cpuMd2.allowSdrFallback, L"SDR fallback must stay blocked");

			// 3. Negative control on the exact same locked formatters: a CRC-valid no_md header
			//    reuses DM WITHOUT requiresBlackFrame, so both paths still return PICTURE and unpack pixels.
			std::fill(cpuOut.begin(), cpuOut.end(), 0u);
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE),
				static_cast<int>(gpuFmt.AnalyzeFrame(VideoFrame(validNoMd.data(), 3u, 0, nullptr))),
				L"Negative control: valid no_md header must still return FrameResult::PICTURE");
			Assert::IsTrue(cpuFmt.FormatVideoFrame(VideoFrame(validNoMd.data(), 3u, 0, nullptr), cpuOut.data()));
			Assert::IsTrue(std::any_of(cpuOut.begin(), cpuOut.end(), [](BYTE b) { return b != 0u; }),
				L"Negative control: valid no_md header must unpack non-zero pixels on CPU");
			const VpvDolbyVisionMetadata gpuMd3 = gpuFmt.GetVpvDolbyVisionMetadata();
			const VpvDolbyVisionMetadata cpuMd3 = cpuFmt.GetVpvDolbyVisionMetadata();
			Assert::IsTrue(gpuMd3.valid && cpuMd3.valid);
			Assert::IsFalse(gpuMd3.requiresBlackFrame || cpuMd3.requiresBlackFrame,
				L"Negative control: valid no_md header must not set requiresBlackFrame");

			// 4. Re-lock with a valid DV metadata frame at seq 4u so m_hasPacketLoss resets cleanly,
			//    then verify exact 23 / 24 / 25 frame DM hold expiration boundary at 24000/1001 Hz (m_packetLossLimit == 24).
			Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE),
				static_cast<int>(gpuFmt.AnalyzeFrame(VideoFrame(validDv.data(), 4u, 0, nullptr))));
			Assert::IsTrue(cpuFmt.FormatVideoFrame(VideoFrame(validDv.data(), 4u, 0, nullptr), cpuOut.data()));
			for (uint64_t lost = 1u; lost <= 25u; ++lost)
			{
				const uint64_t seq = 4u + lost;
				std::fill(cpuOut.begin(), cpuOut.end(), 0xCDu);
				Assert::AreEqual(static_cast<int>(VpvDolbyVisionTunnelFormatter::FrameResult::BLACK),
					static_cast<int>(gpuFmt.AnalyzeFrame(VideoFrame(headerlessNonZero.data(), seq, 0, nullptr))),
					L"Header-less frame during/after DM hold must return BLACK on GPU");
				Assert::IsTrue(cpuFmt.FormatVideoFrame(VideoFrame(headerlessNonZero.data(), seq, 0, nullptr), cpuOut.data()));
				Assert::IsTrue(std::all_of(cpuOut.begin(), cpuOut.end(), [](BYTE b) { return b == 0u; }),
					L"Header-less frame during/after DM hold must stay zeroed on CPU");
				const VpvDolbyVisionMetadata gMd = gpuFmt.GetVpvDolbyVisionMetadata();
				const VpvDolbyVisionMetadata cMd = cpuFmt.GetVpvDolbyVisionMetadata();
				Assert::IsTrue(gMd.requiresBlackFrame && cMd.requiresBlackFrame);
				if (lost < 24u)
				{
					Assert::IsTrue(gMd.valid && cMd.valid, L"DM must stay valid through lost frame 23");
					Assert::IsTrue(gMd.reusedPreviousDm && cMd.reusedPreviousDm);
				}
				else
				{
					Assert::IsFalse(gMd.valid || cMd.valid, L"DM must expire at lost frame 24 and stay invalid at 25");
				}
			}
		}
	};
}
