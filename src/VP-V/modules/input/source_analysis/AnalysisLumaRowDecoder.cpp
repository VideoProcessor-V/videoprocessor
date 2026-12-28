// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include "pch.h"

#include "VpvAnalysisLuma.h"
#include <DolbyVisionTunnelInput.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>
#include <VP-V/modules/input/signal/DolbyVisionTunnelUnpackReference.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <utility>
#include <CpuFeatures.h>
#if defined(_M_X64) || defined(_M_IX86) || defined(__SSE4_1__)
#include <immintrin.h>
#endif

using namespace Vpv::AnalysisDomain;

namespace
{
	bool HasSse41RowSimd() noexcept
	{
		static const bool supported = []() noexcept -> bool {
#if defined(__SSE4_1__)
			return true;
#elif defined(_M_X64) || defined(_M_IX86)
			constexpr uint32_t kReq = (1u << 9) | (1u << 19);   // SSSE3 (pshufb) + SSE4.1 (packusdw)
			const auto& diag = CpuFeatures::GetDiagnostics();
			return diag.cpu.maxLeaf >= 1u && (diag.cpu.leaf1Ecx & kReq) == kReq;
#else
			return false;
#endif
		}();
		return supported;
	}

	bool CheckedMultiply(size_t left, size_t right, size_t& result)
	{
		if (left != 0 && right > (std::numeric_limits<size_t>::max)() / left)
			return false;
		result = left * right;
		return true;
	}

	uint16_t P010Code(const uint8_t* address)
	{
		return static_cast<uint16_t>((static_cast<uint16_t>(address[0]) |
			(static_cast<uint16_t>(address[1]) << 8)) >> 6);
	}

	uint32_t ReadBigEndian32(const uint8_t* address)
	{
		return (static_cast<uint32_t>(address[0]) << 24) |
			(static_cast<uint32_t>(address[1]) << 16) |
			(static_cast<uint32_t>(address[2]) << 8) |
			static_cast<uint32_t>(address[3]);
	}

	uint32_t ReadLittleEndian32(const uint8_t* address)
	{
		return static_cast<uint32_t>(address[0]) |
			(static_cast<uint32_t>(address[1]) << 8) |
			(static_cast<uint32_t>(address[2]) << 16) |
			(static_cast<uint32_t>(address[3]) << 24);
	}

	bool IsR10TunnelContainer(VideoFrameEncoding encoding) noexcept
	{
		return encoding == VideoFrameEncoding::R10b ||
			encoding == VideoFrameEncoding::R10l;
	}

	uint32_t ReadSdrTunnelWord(const uint8_t* address, VideoFrameEncoding encoding)
	{
		// R10b / R10l pack [R10 G10 B10 00] big / little endian; shifting right by 2
		// aligns their three 10-bit lanes with canonical r210 ([00 R10 G10 B10]).
		if (encoding == VideoFrameEncoding::R10b)
			return ReadBigEndian32(address) >> 2;
		if (encoding == VideoFrameEncoding::R10l)
			return ReadLittleEndian32(address) >> 2;
		return ReadDolbyVisionTunnelWord(address, encoding);
	}

	uint16_t Expand8To10(uint8_t value)
	{
		return static_cast<uint16_t>((static_cast<uint32_t>(value) * 1023 + 127) / 255);
	}

	uint16_t Clamp10(int value)
	{
		return static_cast<uint16_t>((std::max)(0, (std::min)(1023, value)));
	}

	struct LimitedRgbCoefficients
	{
		int32_t yR, yG, yB;
		int32_t cbR, cbG, cbB;
		int32_t crR, crG, crB;
	};

	constexpr LimitedRgbCoefficients BT709_R10 = {
		222927, 749942, 75707, -122880, -413378, 536258,
		536258, -487086, -49172
	};
	constexpr LimitedRgbCoefficients BT709_R210 = {
		217951, 733202, 74017, -120138, -404150, 524288,
		524288, -476214, -48074
	};
	constexpr LimitedRgbCoefficients BT2020_R10 = {
		275461, 710935, 62181, -149755, -386503, 536258,
		536258, -493128, -43130
	};
	constexpr LimitedRgbCoefficients BT2020_R210 = {
		269312, 695065, 60793, -146413, -377875, 524288,
		524288, -482120, -42168
	};
	// audit 2026-10-16: BT.601 (Kr 0.299, Kb 0.114) with the same scaling
	// as the BT.709 tables above (R10: luma 1, chroma 896/876; r210: luma
	// 876/896, chroma 1). Rows sum to the BT.709 rows' totals.
	constexpr LimitedRgbCoefficients BT601_R10 = {
		313524, 615514, 119538, -180972, -355286, 536258,
		536258, -449049, -87209
	};
	constexpr LimitedRgbCoefficients BT601_R210 = {
		306526, 601775, 116869, -176934, -347354, 524288,
		524288, -439026, -85262
	};

	int RoundQ20(int64_t value)
	{
		constexpr int64_t half = 1LL << 19;
		return value >= 0 ? static_cast<int>((value + half) >> 20) :
			-static_cast<int>(((-value) + half) >> 20);
	}

	uint16_t Round12To10(uint16_t value)
	{
		return static_cast<uint16_t>(
			(static_cast<uint32_t>(value) * 1023U + 2047U) / 4095U);
	}

	bool NominalLimitedNativeRgb(VideoFrameEncoding encoding) noexcept
	{
		return encoding == VideoFrameEncoding::R210 ||
			encoding == VideoFrameEncoding::R10b ||
			encoding == VideoFrameEncoding::R10l;
	}

	bool NonNominalNativeRgbRange(const AnalysisLumaSource& source) noexcept
	{
		if (source.format != AnalysisLumaFormat::NativeRgb)
			return false;
		const bool nominalLim = NominalLimitedNativeRgb(source.encoding);
		return (source.range == AnalysisLumaRange::Full && nominalLim) ||
			(source.range == AnalysisLumaRange::Limited && !nominalLim);
	}

	uint16_t ScaleLimited12To10(uint16_t value)
	{
		return Clamp10(static_cast<int>((static_cast<uint32_t>(value) + 2U) >> 2)); // PRECISION-OK WIRE-BYTES: 12-bit limited RGB carrier to 10-bit analysis axis
	}

	bool ReadR12BPixel(const uint8_t* source, int x, // PRECISION-OK WIRE-BYTES: raw packed R12B byte buffer input
		uint16_t& red, uint16_t& green, uint16_t& blue, bool limitedLevels = false)
	{
		const uint8_t* block = source + static_cast<size_t>(x / 8) * 36;
		auto byte = [block](int word, int index) noexcept
		{
			return block[word * 4 + index];
		};
		auto low = [&byte](int word, int index) noexcept
		{
			return static_cast<uint16_t>(byte(word, index) & 0x0f);
		};
		auto high = [&byte](int word, int index) noexcept
		{
			return static_cast<uint16_t>(byte(word, index) >> 4); // PRECISION-OK WIRE-BYTES: R12B nibble unpack into 12-bit sample
		};
		switch (x % 8)
		{
		case 0:
			red = byte(0, 3) | (low(0, 2) << 8);
			green = high(0, 2) | (static_cast<uint16_t>(byte(0, 1)) << 4);
			blue = byte(0, 0) | (low(1, 3) << 8);
			break;
		case 1:
			red = high(1, 3) | (static_cast<uint16_t>(byte(1, 2)) << 4);
			green = byte(1, 1) | (low(1, 0) << 8);
			blue = high(1, 0) | (static_cast<uint16_t>(byte(2, 3)) << 4);
			break;
		case 2:
			red = byte(2, 2) | (low(2, 1) << 8);
			green = high(2, 1) | (static_cast<uint16_t>(byte(2, 0)) << 4);
			blue = byte(3, 3) | (low(3, 2) << 8);
			break;
		case 3:
			red = high(3, 2) | (static_cast<uint16_t>(byte(3, 1)) << 4);
			green = byte(3, 0) | (low(4, 3) << 8);
			blue = high(4, 3) | (static_cast<uint16_t>(byte(4, 2)) << 4);
			break;
		case 4:
			red = byte(4, 1) | (low(4, 0) << 8);
			green = high(4, 0) | (static_cast<uint16_t>(byte(5, 3)) << 4);
			blue = byte(5, 2) | (low(5, 1) << 8);
			break;
		case 5:
			red = high(5, 1) | (static_cast<uint16_t>(byte(5, 0)) << 4);
			green = byte(6, 3) | (low(6, 2) << 8);
			blue = high(6, 2) | (static_cast<uint16_t>(byte(6, 1)) << 4);
			break;
		case 6:
			red = byte(6, 0) | (low(7, 3) << 8);
			green = high(7, 3) | (static_cast<uint16_t>(byte(7, 2)) << 4);
			blue = byte(7, 1) | (low(7, 0) << 8);
			break;
		default:
			red = high(7, 0) | (static_cast<uint16_t>(byte(8, 3)) << 4);
			green = byte(8, 2) | (low(8, 1) << 8);
			blue = high(8, 1) | (static_cast<uint16_t>(byte(8, 0)) << 4);
			break;
		}
		red = limitedLevels ? ScaleLimited12To10(red) : Round12To10(red);
		green = limitedLevels ? ScaleLimited12To10(green) : Round12To10(green);
		blue = limitedLevels ? ScaleLimited12To10(blue) : Round12To10(blue);
		return true;
	}

	bool ReadRgb10(const AnalysisLumaSource& source, int x, int y,
		uint16_t& red, uint16_t& green, uint16_t& blue, bool limitedLevels = false)
	{
		const uint8_t* row = source.data + static_cast<size_t>(y) * source.rowBytes;
		const uint8_t* pixel = row + static_cast<size_t>(x) * 4; // PRECISION-OK WIRE-BYTES: raw packed BGRA/RGBA byte buffer input
		switch (source.encoding)
		{
		case VideoFrameEncoding::BGRA_8BIT:
			blue = limitedLevels ? static_cast<uint16_t>(static_cast<uint16_t>(pixel[0]) << 2) : Expand8To10(pixel[0]);
			green = limitedLevels ? static_cast<uint16_t>(static_cast<uint16_t>(pixel[1]) << 2) : Expand8To10(pixel[1]);
			red = limitedLevels ? static_cast<uint16_t>(static_cast<uint16_t>(pixel[2]) << 2) : Expand8To10(pixel[2]);
			return true;
		case VideoFrameEncoding::ARGB_8BIT:
			red = limitedLevels ? static_cast<uint16_t>(static_cast<uint16_t>(pixel[1]) << 2) : Expand8To10(pixel[1]);
			green = limitedLevels ? static_cast<uint16_t>(static_cast<uint16_t>(pixel[2]) << 2) : Expand8To10(pixel[2]);
			blue = limitedLevels ? static_cast<uint16_t>(static_cast<uint16_t>(pixel[3]) << 2) : Expand8To10(pixel[3]);
			return true;
		case VideoFrameEncoding::R210:
		{
			const uint32_t word = ReadBigEndian32(pixel);
			red = static_cast<uint16_t>((word >> 20) & 0x3ff);
			green = static_cast<uint16_t>((word >> 10) & 0x3ff);
			blue = static_cast<uint16_t>(word & 0x3ff);
			return true;
		}
		case VideoFrameEncoding::R10b:
		{
			const uint32_t word = ReadBigEndian32(pixel);
			red = static_cast<uint16_t>((word >> 22) & 0x3ff);
			green = static_cast<uint16_t>((word >> 12) & 0x3ff);
			blue = static_cast<uint16_t>((word >> 2) & 0x3ff); // PRECISION-OK WIRE-BYTES: R210/10-bit packed blue channel bitfield extract
			return true;
		}
		case VideoFrameEncoding::R10l:
		{
			const uint32_t word = ReadLittleEndian32(pixel);
			red = static_cast<uint16_t>((word >> 22) & 0x3ff);
			green = static_cast<uint16_t>((word >> 12) & 0x3ff);
			blue = static_cast<uint16_t>((word >> 2) & 0x3ff); // PRECISION-OK WIRE-BYTES: R210/10-bit packed blue channel bitfield extract
			return true;
		}
		case VideoFrameEncoding::R12L:
		{
			const uint8_t* pair = row + static_cast<size_t>(x / 2) * 9;
			if ((x & 1) == 0)
			{
				red = static_cast<uint16_t>(pair[0] | ((pair[1] & 0x0f) << 8));
				green = static_cast<uint16_t>((pair[1] >> 4) | (pair[2] << 4));
				blue = static_cast<uint16_t>(pair[3] | ((pair[4] & 0x0f) << 8));
			}
			else
			{
				red = static_cast<uint16_t>((pair[4] >> 4) | (pair[5] << 4));
				green = static_cast<uint16_t>(pair[6] | ((pair[7] & 0x0f) << 8));
				blue = static_cast<uint16_t>((pair[7] >> 4) | (pair[8] << 4));
			}
			red = limitedLevels ? ScaleLimited12To10(red) : Round12To10(red);
			green = limitedLevels ? ScaleLimited12To10(green) : Round12To10(green);
			blue = limitedLevels ? ScaleLimited12To10(blue) : Round12To10(blue);
			return true;
		}
		case VideoFrameEncoding::R12B:
			return ReadR12BPixel(row, x, red, green, blue, limitedLevels);
		default:
			return false;
		}
	}

	uint64_t MixDomainKey(uint64_t hash, uint64_t value)
	{
		constexpr uint64_t prime = 1099511628211ull;
		for (unsigned byte = 0; byte < 8; ++byte)
		{
			hash ^= (value >> (byte * 8)) & 0xff;
			hash *= prime;
		}
		return hash;
	}

	uint64_t ComputeDomainKey(const VpvPreparedAnalysisFrame& result)
	{
		uint64_t hash = 14695981039346656037ull;
		hash = MixDomainKey(hash, 2); // range-aware evidence sampling contract version (Bill; VP-V mixed below)
		hash = MixDomainKey(hash, static_cast<uint64_t>(result.domain));
		hash = MixDomainKey(hash, static_cast<uint64_t>(result.source.width));
		hash = MixDomainKey(hash, static_cast<uint64_t>(result.source.height));
		hash = MixDomainKey(hash, static_cast<uint64_t>(result.source.encoding));
		hash = MixDomainKey(hash, static_cast<uint64_t>(result.source.colorspace));
		hash = MixDomainKey(hash, result.transferKey);
		hash = MixDomainKey(hash, static_cast<uint64_t>(result.sampleRange));
		hash = MixDomainKey(hash, result.colorDepth);
		hash = MixDomainKey(hash, result.bitShift);
		// dv_tunnel_gpu_unpack: decoded DV is the same evidence whether sampled from
		// CPU planes or raw words (GPU route), so storage layout stays out of its key.
		const bool decodedDv = result.domain == AnalysisFrameDomain::DecodedDolbyVision422;
		hash = MixDomainKey(hash, decodedDv ? 0 : result.rgbBitAlignment);
		hash = MixDomainKey(hash, result.dolbyFullRange ? 1 : 0);
		hash = MixDomainKey(hash, decodedDv ? 0 : result.source.rowBytes);
		hash = MixDomainKey(hash, decodedDv ? 0 : result.source.chromaRowBytes);
		// VP-V DIV-AN-01: limited-domain codes are distinct evidence from Bill's delivered codes
		// (mixed only when set so Original pathway keys remain unchanged).
		if (result.source.limitedDomain)
			hash = MixDomainKey(hash, 0x5650u);
		return hash ? hash : 1;
	}

	bool NativeQueuedYuvSupported(VideoFrameEncoding encoding)
	{
		return encoding == VideoFrameEncoding::UYVY ||
			encoding == VideoFrameEncoding::HDYC ||
			encoding == VideoFrameEncoding::V210 ||
			encoding == VideoFrameEncoding::P210 ||
			encoding == VideoFrameEncoding::P010 ||
			encoding == Vpv::FileEncoding::kNv12 ||
			encoding == Vpv::FileEncoding::kP016;
	}

	void NativeContract(VpvPreparedAnalysisFrame& result, VideoFrameEncoding encoding)
	{
		const bool rgb8 = encoding == VideoFrameEncoding::BGRA_8BIT ||
			encoding == VideoFrameEncoding::ARGB_8BIT;
		const bool rgb12 = encoding == VideoFrameEncoding::R12B ||
			encoding == VideoFrameEncoding::R12L;
		const bool yuv8 = encoding == VideoFrameEncoding::UYVY ||
			encoding == VideoFrameEncoding::HDYC ||
			encoding == Vpv::FileEncoding::kNv12;
		const bool yuv16 = encoding == Vpv::FileEncoding::kP016;
		result.colorDepth = yuv16 ? 16 : (rgb12 ? 12 : ((rgb8 || yuv8) ? 8 : 10));
		result.bitShift = (encoding == VideoFrameEncoding::P210 ||
			encoding == VideoFrameEncoding::P010) ? 6 : 0;
		result.sampleRange = (rgb8 || rgb12) ? VideoFrameSampleRange::FULL :
			VideoFrameSampleRange::LIMITED;
	}
}

bool VpvAnalysisLumaSource::IsValid() const
{
	if (!data || width < 1 || height < 1 || rowBytes == 0)
		return false;
	size_t requiredBytes = 0;
	if (!CheckedMultiply(rowBytes, static_cast<size_t>(height), requiredBytes) ||
		requiredBytes > dataBytes)
		return false;
	if (format == Vpv::AnalysisLuma::kPackedDolbyVision422)
		return DolbyVisionTunnelUnpackReference::SupportsContainer(encoding) && (width & 1) == 0 &&
			(rgbBitAlignment == 1 || rgbBitAlignment == 2) &&
			rowBytes >= static_cast<size_t>(width) * 4;
	if (format == AnalysisLumaFormat::SdrTunnelRgb && IsR10TunnelContainer(encoding))
		return (rgbBitAlignment == 1 || rgbBitAlignment == 2) &&
			rowBytes >= static_cast<size_t>(width) * 4;
	if (format == AnalysisLumaFormat::P010 &&
		(encoding == Vpv::FileEncoding::kNv12 || encoding == Vpv::FileEncoding::kP016))
	{
		const size_t minRow = encoding == Vpv::FileEncoding::kNv12
			? static_cast<size_t>(width)
			: static_cast<size_t>(width) * 2;
		if ((width & 1) != 0 || rowBytes < minRow || chromaRowBytes < minRow)
			return false;
		size_t chromaBytes = 0;
		const size_t chromaHeight = static_cast<size_t>((height + 1) / 2);
		return CheckedMultiply(chromaRowBytes, chromaHeight, chromaBytes) &&
			requiredBytes <= (std::numeric_limits<size_t>::max)() - chromaBytes &&
			requiredBytes + chromaBytes <= dataBytes;
	}
	return AnalysisLumaSource::IsValid();
}

bool VpvAnalysisLumaSource::Sample(int x, int y, AnalysisLumaSample& result) const
{
	if (!IsValid() || x < 0 || y < 0 || x >= width || y >= height)
		return false;
	return SampleUnchecked(x, y, result);
}

bool VpvAnalysisLumaSource::SampleUnchecked(int x, int y, AnalysisLumaSample& result) const
{
	if (format == Vpv::AnalysisLuma::kPackedDolbyVision422)
	{
		// The codes DecodedDolbyVision422 reads from the CPU's planes: the
		// pixel's 12-bit intensity and its pair's (C0, C1), upper ten bits.
		const uint8_t* row = data + static_cast<size_t>(y) * rowBytes;
		const uint32_t shift = DolbyVisionTunnelUnpackReference::ContainerShift(encoding, rgbBitAlignment == 1);
		const bool bigEndian = DolbyVisionTunnelUnpackReference::ContainerBigEndian(encoding);
		auto word = [row, bigEndian](int at)
		{
			const uint8_t* pixel = row + static_cast<size_t>(at) * 4; // PRECISION-OK WIRE-BYTES: raw packed 4-byte DV tunnel pixel
			return bigEndian ? ReadBigEndian32(pixel) : ReadLittleEndian32(pixel);
		};
		const int pair = x & ~1;
		// PRECISION-OK 119#1: legacy 10-bit AnalysisLumaSample contract (relocated from AnalysisLumaSource.cpp; 12-bit tap uses DvTunnelTapLaw)
		result.luma = static_cast<uint16_t>(DolbyVisionTunnelUnpackReference::Intensity(word(x), shift) >> 6);
		// PRECISION-OK 119#1: legacy 10-bit AnalysisLumaSample contract (relocated from AnalysisLumaSource.cpp)
		result.chromaU = static_cast<uint16_t>(DolbyVisionTunnelUnpackReference::Chroma(word(pair), shift) >> 6);
		// PRECISION-OK 119#1: legacy 10-bit AnalysisLumaSample contract (relocated from AnalysisLumaSource.cpp)
		result.chromaV = static_cast<uint16_t>(DolbyVisionTunnelUnpackReference::Chroma(word(pair + 1), shift) >> 6);
		if (fullRangeYuv)
		{
			// As the decoded planes: full-range DV codes to the limited domain.
			result.luma = FullLumaToLimited(result.luma, 1);
			result.chromaU = FullChromaToLimited(static_cast<int>(result.chromaU) - 512, 1);
			result.chromaV = FullChromaToLimited(static_cast<int>(result.chromaV) - 512, 1);
		}
		return true;
	}
	if (format != AnalysisLumaFormat::NativeRgb &&
		format != AnalysisLumaFormat::SdrTunnelRgb)
	{
		// audit 2026-10-16: full-range YCbCr (e.g. decoded DV with the DM
		// full-range flag) is mapped from its upper-ten-bit codes to the
		// limited domain; limited sources are returned unchanged.
		auto toLimited = [this](AnalysisLumaSample& sample)
		{
			if (!fullRangeYuv)
				return;
			sample.luma = FullLumaToLimited(sample.luma, 1);
			sample.chromaU = FullChromaToLimited(
				static_cast<int>(sample.chromaU) - 512, 1);
			sample.chromaV = FullChromaToLimited(
				static_cast<int>(sample.chromaV) - 512, 1);
		};
		if (format == AnalysisLumaFormat::NativeYuv422)
		{
			if (!AnalysisLumaSource::Sample(x, y, result))
				return false;
			toLimited(result);
			return true;
		}
		if (format == AnalysisLumaFormat::P010 && encoding == Vpv::FileEncoding::kNv12)
		{
			// PRECISION-OK WIRE-BYTES: raw byte offset into 8-bit NV12 planar file buffer
			const uint8_t* yPtr = data + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x);
			const size_t yPlaneBytes = rowBytes * static_cast<size_t>(height);
			// PRECISION-OK WIRE-BYTES: raw byte offset into 8-bit NV12 interleaved UV plane
			const uint8_t* uvPtr = data + yPlaneBytes + static_cast<size_t>(y / 2) * chromaRowBytes +
				static_cast<size_t>(x / 2) * 2;
			result.luma = static_cast<uint16_t>(*yPtr) << 2;
			result.chromaU = static_cast<uint16_t>(uvPtr[0]) << 2;
			result.chromaV = static_cast<uint16_t>(uvPtr[1]) << 2;
			toLimited(result);
			return true;
		}
		// PRECISION-OK WIRE-BYTES: raw byte offset into 16-bit planar capture buffer
		const uint8_t* luma = data + static_cast<size_t>(y) * rowBytes +
			static_cast<size_t>(x) * 2;
		const size_t lumaBytes = rowBytes * static_cast<size_t>(height);
		const size_t chromaLine = format == AnalysisLumaFormat::P210 ||
			format == AnalysisLumaFormat::DecodedDolbyVision422 ?
			static_cast<size_t>(y) : static_cast<size_t>(y / 2);
		// PRECISION-OK WIRE-BYTES: raw byte offset into 16-bit planar chroma buffer
		const uint8_t* chroma = data + lumaBytes + chromaLine * chromaRowBytes +
			static_cast<size_t>(x / 2) * 4;
		result.luma = P010Code(luma);
		result.chromaU = P010Code(chroma);
		result.chromaV = P010Code(chroma + 2);
		toLimited(result);
		return true;
	}
	const bool r10SdrTunnel =
		format == AnalysisLumaFormat::SdrTunnelRgb && IsR10TunnelContainer(encoding);
	const bool nonNominalRgbRange = NonNominalNativeRgbRange(*this);
	if (!limitedDomain && !r10SdrTunnel && !nonNominalRgbRange)
		return AnalysisLumaSource::Sample(x, y, result);

	const bool limitedRgb = (format == AnalysisLumaFormat::SdrTunnelRgb && range == AnalysisLumaRange::Limited) ||
		(format != AnalysisLumaFormat::SdrTunnelRgb && !FullRangeLevels());
	uint16_t red = 0;
	uint16_t green = 0;
	uint16_t blue = 0;
	if (format == AnalysisLumaFormat::SdrTunnelRgb)
	{
		// PRECISION-OK WIRE-BYTES: raw packed 4-byte SDR tunnel pixel
		const uint8_t* pixel = data + static_cast<size_t>(y) * rowBytes +
			static_cast<size_t>(x) * 4;
		const uint32_t word = ReadSdrTunnelWord(pixel, encoding);
		auto channel = [this](uint16_t code)
		{
			const uint8_t byte = static_cast<uint8_t>(rgbBitAlignment == 1 ?
				(code >> 2) : (code & 0xff)); // PRECISION-OK WIRE-BYTES: SDR tunnel 8-bit carrier extract
			return range == AnalysisLumaRange::Limited ?
				static_cast<uint16_t>(static_cast<uint16_t>(byte) << 2) : Expand8To10(byte);
		};
		red = channel(static_cast<uint16_t>((word >> 20) & 0x3ff));
		green = channel(static_cast<uint16_t>((word >> 10) & 0x3ff));
		blue = channel(static_cast<uint16_t>(word & 0x3ff));
	}
	else if (!ReadRgb10(*this, x, y, red, green, blue, limitedRgb))
		return false;

	const bool bt2020 = colorspace == ColorSpace::BT_2020;
	const bool bt601 = limitedDomain && IsBt601(colorspace); // audit 2026-10-16 (VP-V DIV-AN-01)
	if (limitedRgb)
	{
		const bool nativeR210Range = format != AnalysisLumaFormat::SdrTunnelRgb &&
			encoding == VideoFrameEncoding::R210;
		const LimitedRgbCoefficients& coefficients = bt2020 ?
			(nativeR210Range ? BT2020_R210 : BT2020_R10) :
			(bt601 ? (nativeR210Range ? BT601_R210 : BT601_R10) :
			(nativeR210Range ? BT709_R210 : BT709_R10));
		const int r = static_cast<int>(red) - 64;
		const int g = static_cast<int>(green) - 64;
		const int b = static_cast<int>(blue) - 64;
		result.luma = Clamp10(64 + RoundQ20(
			static_cast<int64_t>(coefficients.yR) * r +
			static_cast<int64_t>(coefficients.yG) * g +
			static_cast<int64_t>(coefficients.yB) * b));
		result.chromaU = Clamp10(512 + RoundQ20(
			static_cast<int64_t>(coefficients.cbR) * r +
			static_cast<int64_t>(coefficients.cbG) * g +
			static_cast<int64_t>(coefficients.cbB) * b));
		result.chromaV = Clamp10(512 + RoundQ20(
			static_cast<int64_t>(coefficients.crR) * r +
			static_cast<int64_t>(coefficients.crG) * g +
			static_cast<int64_t>(coefficients.crB) * b));
		return true;
	}
	if (!limitedDomain)
	{
		const FullRgbCoefficients& full = bt2020 ? BT2020_FULL : BT709_FULL;
		const int r = static_cast<int>(red);
		const int g = static_cast<int>(green);
		const int b = static_cast<int>(blue);
		result.luma = Clamp10((full.yR * r + full.yG * g + full.yB * b + 32768) >> 16);
		result.chromaU = Clamp10(((full.cbR * r + full.cbG * g + full.cbB * b + 32768) >> 16) + 512);
		result.chromaV = Clamp10(((full.crR * r + full.crG * g + full.crB * b + 32768) >> 16) + 512);
		return true;
	}
	return Vpv::AnalysisDomain::MapFullRgb(bt2020, bt601, red, green, blue, result);
}

bool VpvAnalysisLumaSource::SampleRow(int y, int x, int step,
	AnalysisLumaSample* samples, size_t count) const
{
	const bool r10SdrTunnel =
		format == AnalysisLumaFormat::SdrTunnelRgb && IsR10TunnelContainer(encoding);
	const bool vpFile420 =
		encoding == Vpv::FileEncoding::kNv12 || encoding == Vpv::FileEncoding::kP016;
	if (!vpFile420 && !limitedDomain && !fullRangeYuv && !r10SdrTunnel &&
		!NonNominalNativeRgbRange(*this) &&
		format != Vpv::AnalysisLuma::kPackedDolbyVision422)
		return AnalysisLumaSource::SampleRow(y, x, step, samples, count);
	if (!samples || !count || step <= 0 || x < 0 || x >= width || y < 0 || y >= height ||
		count - 1 > static_cast<size_t>((width - 1 - x) / step) || !IsValid())
		return false;
	for (size_t i = 0; i < count; ++i)
		if (!SampleUnchecked(x + static_cast<int>(i) * step, y, samples[i]))
			return false;
	return true;
}

bool VpvAnalysisLumaSource::MeasureLumaRowContent(int y, int x0, int x1, int step,
	uint16_t threshold, AnalysisLumaRowContent& result) const
{
	const bool r10SdrTunnel =
		format == AnalysisLumaFormat::SdrTunnelRgb && IsR10TunnelContainer(encoding);
	const bool vpFile420 =
		encoding == Vpv::FileEncoding::kNv12 || encoding == Vpv::FileEncoding::kP016;
	if (!vpFile420 && !fullRangeYuv && ((!limitedDomain && !r10SdrTunnel &&
		!NonNominalNativeRgbRange(*this) &&
		format != Vpv::AnalysisLuma::kPackedDolbyVision422) ||
		format == AnalysisLumaFormat::P010 || format == AnalysisLumaFormat::P210 ||
		format == AnalysisLumaFormat::DecodedDolbyVision422))
		return AnalysisLumaSource::MeasureLumaRowContent(y, x0, x1, step, threshold, result);

	result = {};
	if (!IsValid() || y < 0 || y >= height || x0 < 0 || x1 > width ||
		x0 >= x1 || step <= 0 || threshold > 1023)
		return false;
	result.left = width;
	for (int x = x0; x < x1; )
	{
		AnalysisLumaSample sample;
		if (!SampleUnchecked(x, y, sample))
			return false;
		if (sample.luma > threshold)
		{
			++result.samples;
			result.left = (std::min)(result.left, x);
			result.right = x;
		}
		if (step >= x1 - x)
			break;
		x += step;
	}
	return true;
}

bool VpvAnalysisLumaSource::RowWithinLimits(int y, uint16_t lumaMax,
	uint16_t chromaDeviation, bool& withinLimits, size_t& samplesChecked) const
{
	const bool r10SdrTunnel =
		format == AnalysisLumaFormat::SdrTunnelRgb && IsR10TunnelContainer(encoding);
	const bool vpFile420 =
		encoding == Vpv::FileEncoding::kNv12 || encoding == Vpv::FileEncoding::kP016;
	if (!vpFile420 && !fullRangeYuv && ((!limitedDomain && !r10SdrTunnel &&
		!NonNominalNativeRgbRange(*this) &&
		format != Vpv::AnalysisLuma::kPackedDolbyVision422) ||
		format == AnalysisLumaFormat::P010 || format == AnalysisLumaFormat::P210 ||
		format == AnalysisLumaFormat::DecodedDolbyVision422))
		return AnalysisLumaSource::RowWithinLimits(y, lumaMax, chromaDeviation,
			withinLimits, samplesChecked);

	withinLimits = false;
	samplesChecked = 0;
	if (!IsValid() || y < 0 || y >= height || lumaMax > 1023 || chromaDeviation > 512)
		return false;
	const auto inside = [=](const AnalysisLumaSample& sample)
	{
		return sample.luma <= lumaMax &&
			sample.chromaU >= 512 - chromaDeviation &&
			sample.chromaU <= 512 + chromaDeviation &&
			sample.chromaV >= 512 - chromaDeviation &&
			sample.chromaV <= 512 + chromaDeviation;
	};
	for (int x = 0; x < width; ++x)
	{
		AnalysisLumaSample sample;
		if (!SampleUnchecked(x, y, sample))
			return false;
		++samplesChecked;
		if (!inside(sample))
			return true;
	}
	withinLimits = true;
	return true;
}

bool VpvAnalysisLumaSource::FullRangeLevels() const
{
	// The levels Sample()'s RGB paths treat as full range (honouring explicit source_range overrides),
	// or a YCbCr source flagged / tagged full range.
	if (format == AnalysisLumaFormat::NativeRgb)
	{
		if (range == AnalysisLumaRange::Full)
			return true;
		if (range == AnalysisLumaRange::Limited)
			return false;
		return !NominalLimitedNativeRgb(encoding);
	}
	if (format == AnalysisLumaFormat::SdrTunnelRgb)
		return range != AnalysisLumaRange::Limited;
	return fullRangeYuv || range == AnalysisLumaRange::Full;
}

bool VpvAnalysisLumaSource::MapsToLimitedDomain() const
{
	// VP-V DIV-AN-01: RGB under limitedDomain; YCbCr planes flagged fullRangeYuv (matching Sample()).
	if (format == AnalysisLumaFormat::NativeRgb || format == AnalysisLumaFormat::SdrTunnelRgb)
		return limitedDomain && FullRangeLevels();
	return fullRangeYuv;
}

bool VpvAnalysisLumaSource::CodesFullRange() const
{
	return FullRangeLevels() && !MapsToLimitedDomain();
}

AnalysisLumaRange VpvAnalysisLumaSource::CodesRange() const
{
	return MapsToLimitedDomain() ? AnalysisLumaRange::Limited : range;
}

bool VpvAnalysisLumaSource::SampleLuma(int x, int y, uint16_t& luma) const
{
	if (x >= 0 && x < width)
		if (const uint16_t* row = SharedLumaRow(y))
		{
			luma = row[x];
			return true;
		}
	AnalysisLumaSample sample;
	if (!Sample(x, y, sample))
		return false;
	luma = sample.luma;
	return true;
}

void AnalysisLumaPlane::Bind(const VpvAnalysisLumaSource& source)
{
	width = source.width;
	height = source.height;
	boundData = source.data;
	boundRowBytes = source.rowBytes;
	boundChromaRowBytes = source.chromaRowBytes;
	boundFormat = static_cast<int>(source.format);
	boundEncoding = static_cast<int>(source.encoding);
	boundColorspace = static_cast<int>(source.colorspace);
	boundRange = (source.fullRangeYuv ? 1 : 0) | (static_cast<int>(source.range) << 1) |
		(source.limitedDomain ? 8 : 0);
	boundAlignment = source.rgbBitAlignment;
}

bool AnalysisLumaPlane::Matches(const VpvAnalysisLumaSource& source) const
{
	return width == source.width && height == source.height && boundData == source.data &&
		boundRowBytes == source.rowBytes && boundChromaRowBytes == source.chromaRowBytes &&
		boundFormat == static_cast<int>(source.format) && boundEncoding == static_cast<int>(source.encoding) &&
		boundColorspace == static_cast<int>(source.colorspace) &&
		boundRange == ((source.fullRangeYuv ? 1 : 0) | (static_cast<int>(source.range) << 1) |
			(source.limitedDomain ? 8 : 0)) &&
		boundAlignment == source.rgbBitAlignment;
}

const uint16_t* VpvAnalysisLumaSource::SharedLumaRow(int y) const
{
	const AnalysisLumaPlane* plane = sharedLuma.get();
	if (!plane || y < 0 || y >= height || !plane->Ready() || !plane->Matches(*this) ||
		plane->codes.size() != static_cast<size_t>(width) * static_cast<size_t>(height))
		return nullptr;
	return plane->codes.data() + static_cast<size_t>(y) * static_cast<size_t>(width);
}

bool VpvAnalysisLumaSource::SampleLumaRow(int x0, int y, int count, uint16_t* out) const
{
	if (!out || count < 0 || !IsValid() || x0 < 0 || y < 0 || y >= height || count > width - x0)
		return false;
	// Full-range YCbCr codes to the limited domain, as Sample() maps them.
	static const auto fullToLimited = []
	{
		std::array<uint16_t, 1024> table{};
		for (int code = 0; code < 1024; ++code)
			table[static_cast<size_t>(code)] = FullLumaToLimited(code, 1);
		return table;
	}();
	const bool mapYuv = MapsToLimitedDomain();
	if (format == AnalysisLumaFormat::P010 && encoding == Vpv::FileEncoding::kNv12)
	{
		// 8-bit planar NV12 Y plane: 1 byte per pixel shifted to 10-bit code units (matching SampleUnchecked).
		const uint8_t* row = data + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x0);
		if (mapYuv)
			for (int i = 0; i < count; ++i)
				out[i] = fullToLimited[static_cast<uint16_t>(row[i]) << 2];
		else
			for (int i = 0; i < count; ++i)
				out[i] = static_cast<uint16_t>(row[i]) << 2;
		return true;
	}
	if (format == AnalysisLumaFormat::P010 || format == AnalysisLumaFormat::P210 ||
		format == AnalysisLumaFormat::DecodedDolbyVision422)
	{
		// The upper ten bits of each little-endian 16-bit lane (P010Code and
		// DecodedDolbyVisionCode alike).
		const uint8_t* row = data + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x0) * 2;
		if (mapYuv)
			for (int i = 0; i < count; ++i)
				out[i] = fullToLimited[P010Code(row + static_cast<size_t>(i) * 2)];
		else
			for (int i = 0; i < count; ++i)
				out[i] = P010Code(row + static_cast<size_t>(i) * 2);
		return true;
	}
	if (format == AnalysisLumaFormat::NativeYuv422 &&
		(encoding == VideoFrameEncoding::UYVY || encoding == VideoFrameEncoding::HDYC))
	{
		const uint8_t* row = data + static_cast<size_t>(y) * rowBytes;
		for (int i = 0; i < count; ++i)
		{
			const int x = x0 + i;
			const uint16_t code = static_cast<uint16_t>(row[static_cast<size_t>(x / 2) * 4 + ((x & 1) ? 3 : 1)]) << 2;
			out[i] = mapYuv ? fullToLimited[code] : code;
		}
		return true;
	}
	if (format == AnalysisLumaFormat::NativeYuv422 && encoding == VideoFrameEncoding::V210)
	{
		// A1: Each 16-byte group carries six 10-bit lumas (ReadNativeYuv422's layout).
		static constexpr int lumaWord[6] = { 0, 1, 1, 2, 3, 3 };
		static constexpr int lumaShift[6] = { 10, 0, 20, 10, 0, 20 };
		const uint8_t* row = data + static_cast<size_t>(y) * rowBytes;
		int i = 0;
#if defined(_M_X64) || defined(_M_IX86) || defined(__SSE4_1__)
		if (HasSse41RowSimd())
		{
			// Scalar prefix until (x0 + i) aligns to a 6-pixel (16-byte) v210 group boundary.
			for (; i < count && ((x0 + i) % 6) != 0; ++i)
			{
				const int x = x0 + i, k = x % 6;
				const uint8_t* group = row + static_cast<size_t>(x / 6) * 16;
				const uint16_t code = static_cast<uint16_t>(
					(ReadLittleEndian32(group + lumaWord[k] * 4) >> lumaShift[k]) & 0x3ff);
				out[i] = mapYuv ? fullToLimited[code] : code;
			}
			// SSE4.1 (AVX baseline): unpack 6 pixels per 16-byte v210 group.
			// Byte pairs (1,2),(4,5),(6,7),(9,10),(12,13),(14,15) hold Y0..Y5 shifted right by
			// (2,0,4,2,0,4) bits; multiplying by (4,16,1,4,16,1) aligns all 6 codes to bits [13:4].
			const __m128i shuf = _mm_setr_epi8(1, 2, 4, 5, 6, 7, 9, 10, 12, 13, 14, 15, -1, -1, -1, -1);
			const __m128i mul = _mm_setr_epi16(4, 16, 1, 4, 16, 1, 0, 0);
			const __m128i mask = _mm_set1_epi16(0x03ff);
			const uint8_t* group = row + static_cast<size_t>((x0 + i) / 6) * 16;
			if (!mapYuv)
			{
				// Store 8 uint16_t per iteration (slots 6..7 overwritten by next iter or tail), safe while i + 8 <= count.
				for (; i + 8 <= count; i += 6, group += 16)
				{
					const __m128i g = _mm_loadu_si128(reinterpret_cast<const __m128i*>(group));
					const __m128i v = _mm_and_si128(_mm_srli_epi16(_mm_mullo_epi16(_mm_shuffle_epi8(g, shuf), mul), 4), mask);
					_mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), v);
				}
			}
			else
			{
				for (; i + 6 <= count; i += 6, group += 16)
				{
					const __m128i g = _mm_loadu_si128(reinterpret_cast<const __m128i*>(group));
					const __m128i v = _mm_and_si128(_mm_srli_epi16(_mm_mullo_epi16(_mm_shuffle_epi8(g, shuf), mul), 4), mask);
					alignas(16) uint16_t tmp[8];
					_mm_store_si128(reinterpret_cast<__m128i*>(tmp), v);
					out[i + 0] = fullToLimited[tmp[0]];
					out[i + 1] = fullToLimited[tmp[1]];
					out[i + 2] = fullToLimited[tmp[2]];
					out[i + 3] = fullToLimited[tmp[3]];
					out[i + 4] = fullToLimited[tmp[4]];
					out[i + 5] = fullToLimited[tmp[5]];
				}
			}
		}
#endif
		for (; i < count; ++i)
		{
			const int x = x0 + i, k = x % 6;
			const uint8_t* group = row + static_cast<size_t>(x / 6) * 16;
			const uint16_t code = static_cast<uint16_t>(
				(ReadLittleEndian32(group + lumaWord[k] * 4) >> lumaShift[k]) & 0x3ff);
			out[i] = mapYuv ? fullToLimited[code] : code;
		}
		return true;
	}
	if (format == Vpv::AnalysisLuma::kPackedDolbyVision422)
	{
		// A12: Fast SIMD 10-bit row decode for packed Dolby Vision tunnel (bit-identical to SampleUnchecked:
		// Intensity(word, shift) >> 6, then fullToLimited when fullRangeYuv).
		namespace R = DolbyVisionTunnelUnpackReference;
		const uint32_t shift = R::ContainerShift(encoding, rgbBitAlignment == 1);
		const bool bigEndian = R::ContainerBigEndian(encoding);
		const uint8_t* pixel = data + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x0) * 4; // PRECISION-OK WIRE-BYTES: raw packed 4-byte DV tunnel row pointer
		int i = 0;
#if defined(_M_X64) || defined(_M_IX86) || defined(__SSE4_1__)
		if (HasSse41RowSimd())
		{
			const __m128i bswap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
			const __m128i vShift = _mm_cvtsi32_si128(static_cast<int>(shift));
			const __m128i maskHi = _mm_set1_epi32(0x0FF0);
			const __m128i maskLo = _mm_set1_epi32(0x000F);
			for (; i + 8 <= count; i += 8, pixel += 32)
			{
				__m128i w0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(pixel));
				__m128i w1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(pixel + 16));
				if (bigEndian)
				{
					w0 = _mm_shuffle_epi8(w0, bswap);
					w1 = _mm_shuffle_epi8(w1, bswap);
				}
				w0 = _mm_srl_epi32(w0, vShift);
				w1 = _mm_srl_epi32(w1, vShift);
				const __m128i c0 = _mm_or_si128(_mm_and_si128(_mm_srli_epi32(w0, 6), maskHi), _mm_and_si128(w0, maskLo));
				const __m128i c1 = _mm_or_si128(_mm_and_si128(_mm_srli_epi32(w1, 6), maskHi), _mm_and_si128(w1, maskLo));
				const __m128i c10 = _mm_srli_epi16(_mm_packus_epi32(c0, c1), 2);
				if (!fullRangeYuv)
				{
					_mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), c10);
				}
				else
				{
					alignas(16) uint16_t tmp[8];
					_mm_store_si128(reinterpret_cast<__m128i*>(tmp), c10);
					out[i + 0] = fullToLimited[tmp[0]];
					out[i + 1] = fullToLimited[tmp[1]];
					out[i + 2] = fullToLimited[tmp[2]];
					out[i + 3] = fullToLimited[tmp[3]];
					out[i + 4] = fullToLimited[tmp[4]];
					out[i + 5] = fullToLimited[tmp[5]];
					out[i + 6] = fullToLimited[tmp[6]];
					out[i + 7] = fullToLimited[tmp[7]];
				}
			}
		}
#endif
		for (; i < count; ++i, pixel += 4)
		{
			const uint32_t word = bigEndian ? ReadBigEndian32(pixel) : ReadLittleEndian32(pixel);
			const uint16_t code = static_cast<uint16_t>(R::Intensity(word, shift) >> 6); // PRECISION-OK ANALYSIS-10BIT: 10-bit shared analysis luma plane (12-bit tap uses DvTunnelTapLaw)
			out[i] = fullRangeYuv ? fullToLimited[code] : code;
		}
		return true;
	}
	// SdrTunnelRgb takes the generic loop below: SampleUnchecked() applies range / container word unpacking.
	if (format == AnalysisLumaFormat::NativeRgb)
	{
		// Sample()'s luma arithmetic without the chroma, honouring FullRangeLevels().
		const bool fullLevels = FullRangeLevels();
		const bool bt2020 = colorspace == ColorSpace::BT_2020;
		const bool bt601 = limitedDomain && IsBt601(colorspace); // VP-V DIV-AN-01; Bill: BT.709
		const bool limitedRgb = !fullLevels;
		uint16_t red = 0, green = 0, blue = 0;
		if (limitedRgb && !NominalLimitedNativeRgb(encoding))
		{
			const LimitedRgbCoefficients& c = bt2020 ? BT2020_R10 : (bt601 ? BT601_R10 : BT709_R10);
			for (int i = 0; i < count; ++i)
			{
				if (!ReadRgb10(*this, x0 + i, y, red, green, blue, true))
					return false;
				const int64_t sum = static_cast<int64_t>(c.yR) * (static_cast<int>(red) - 64) +
					static_cast<int64_t>(c.yG) * (static_cast<int>(green) - 64) +
					static_cast<int64_t>(c.yB) * (static_cast<int>(blue) - 64);
				out[i] = Clamp10(64 + RoundQ20(sum));
			}
			return true;
		}
		if (limitedRgb && NominalLimitedNativeRgb(encoding))
		{
			const bool r210 = encoding == VideoFrameEncoding::R210;
			const LimitedRgbCoefficients& c = bt2020 ? (r210 ? BT2020_R210 : BT2020_R10) :
				(bt601 ? (r210 ? BT601_R210 : BT601_R10) : (r210 ? BT709_R210 : BT709_R10));
			// ReadRgb10's word layouts, decoded inline: r210 big-endian 2:10:10:10,
			// R10b big-endian and R10l little-endian 10:10:10:2.
			const uint8_t* pixel = data + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x0) * 4; // PRECISION-OK WIRE-BYTES: raw packed 4-byte DV tunnel row pointer // PRECISION-OK WIRE-BYTES: raw packed 4-byte pixel row pointer
			const bool bigEndian = encoding != VideoFrameEncoding::R10l;
			const int shift = r210 ? 0 : 2;
			// |sum| <= (222927 + 749942 + 75707) x 1023 < 2^31: exact in 32 bits.
			const int32_t yR = c.yR, yG = c.yG, yB = c.yB;
			int i = 0;
#if defined(__AVX__)
			{
				// Four pixels at a time (SSE4.1, in the AVX baseline), the same
				// integer arithmetic: byte order, shift, mask, Q20 products,
				// round half away from zero, clamp.
				const __m128i order = bigEndian ?
					_mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12) :
					_mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
				const __m128i wordShift = _mm_cvtsi32_si128(shift);
				const __m128i mask = _mm_set1_epi32(0x3ff), black = _mm_set1_epi32(64);
				const __m128i half = _mm_set1_epi32(1 << 19), top = _mm_set1_epi32(1023);
				const __m128i cr = _mm_set1_epi32(yR), cg = _mm_set1_epi32(yG), cb = _mm_set1_epi32(yB);
				for (; i + 4 <= count; i += 4, pixel += 16)
				{
					const __m128i words = _mm_srl_epi32(_mm_shuffle_epi8(
						_mm_loadu_si128(reinterpret_cast<const __m128i*>(pixel)), order), wordShift);
					const __m128i r = _mm_sub_epi32(_mm_and_si128(_mm_srli_epi32(words, 20), mask), black);
					const __m128i g = _mm_sub_epi32(_mm_and_si128(_mm_srli_epi32(words, 10), mask), black);
					const __m128i b = _mm_sub_epi32(_mm_and_si128(words, mask), black);
					const __m128i sum = _mm_add_epi32(_mm_add_epi32(_mm_mullo_epi32(cr, r),
						_mm_mullo_epi32(cg, g)), _mm_mullo_epi32(cb, b));
					const __m128i magnitude = _mm_srli_epi32(_mm_add_epi32(_mm_abs_epi32(sum), half), 20);
					const __m128i luma = _mm_min_epi32(_mm_max_epi32(
						_mm_add_epi32(black, _mm_sign_epi32(magnitude, sum)), _mm_setzero_si128()), top);
					_mm_storel_epi64(reinterpret_cast<__m128i*>(out + i), _mm_packus_epi32(luma, luma));
				}
			}
#endif
			for (; i < count; ++i, pixel += 4)
			{
				const uint32_t word = (bigEndian ? ReadBigEndian32(pixel) : ReadLittleEndian32(pixel)) >> shift;
				const int32_t sum = yR * (static_cast<int32_t>((word >> 20) & 0x3ff) - 64) +
					yG * (static_cast<int32_t>((word >> 10) & 0x3ff) - 64) +
					yB * (static_cast<int32_t>(word & 0x3ff) - 64);
				out[i] = Clamp10(64 + RoundQ20(sum));
			}
			return true;
		}
		if (fullLevels)
		{
		const FullRgbCoefficients& f = bt2020 ? BT2020_FULL : (bt601 ? BT601_FULL : BT709_FULL);
		const bool mapLimited = limitedDomain;
		auto fullLuma = [&f, mapLimited](int64_t r, int64_t g, int64_t b)
		{
			return Vpv::AnalysisDomain::FullRgbLuma(f, mapLimited, r, g, b);
		};
		const uint8_t* row = data + static_cast<size_t>(y) * rowBytes;
		if (encoding == VideoFrameEncoding::BGRA_8BIT || encoding == VideoFrameEncoding::ARGB_8BIT)
		{
			// 8-bit RGB: byte order as ReadRgb10.
			const bool bgra = encoding == VideoFrameEncoding::BGRA_8BIT;
			const uint8_t* pixel = row + static_cast<size_t>(x0) * 4; // PRECISION-OK WIRE-BYTES: raw packed 4-byte pixel row pointer
			for (int i = 0; i < count; ++i, pixel += 4)
			{
				red = Expand8To10(pixel[bgra ? 2 : 1]);
				green = Expand8To10(pixel[bgra ? 1 : 2]);
				blue = Expand8To10(pixel[bgra ? 0 : 3]);
				out[i] = fullLuma(red, green, blue);
			}
			return true;
		}
		for (int i = 0; i < count; ++i)
		{
			if (!ReadRgb10(*this, x0 + i, y, red, green, blue, false))
				return false;
			out[i] = fullLuma(red, green, blue);
		}
		return true;
		}
	}
	AnalysisLumaSample sample;
	for (int i = 0; i < count; ++i)
	{
		if (!SampleUnchecked(x0 + i, y, sample))
			return false;
		out[i] = sample.luma;
	}
	return true;
}

const uint16_t* VpvAnalysisLumaSource::LumaPlaneRow(int y) const
{
	if ((format != AnalysisLumaFormat::P010 && format != AnalysisLumaFormat::P210 &&
		format != AnalysisLumaFormat::DecodedDolbyVision422) ||
		encoding == Vpv::FileEncoding::kNv12 || y < 0 || y >= height || !IsValid())
		return nullptr;
	// Little-endian lanes read in place (x86/x64).
	const uint8_t* row = data + static_cast<size_t>(y) * rowBytes;
	if ((reinterpret_cast<uintptr_t>(row) & 1) != 0)
		return nullptr;
	return reinterpret_cast<const uint16_t*>(row);
}

uint16_t VpvAnalysisLumaSource::PlaneLuma(uint16_t code) const
{
	code &= 0x3ff;
	return MapsToLimitedDomain() ? FullLumaToLimited(code, 1) : code;
}

const char* VpvAnalysisLumaFormatName(const AnalysisLumaSource& source)
{
	if (source.format == Vpv::AnalysisLuma::kPackedDolbyVision422)
		return "packed-dv-12bit-422";
	return AnalysisLumaFormatName(source);
}

bool PreparePackedDolbyVisionAnalysisFrame(
	const VpvAnalysisFrameInput& input,
	VpvAnalysisLumaSource& backing,
	VpvPreparedAnalysisFrame& result)
{
	if ((input.encoding != VideoFrameEncoding::R210 &&
			input.encoding != VideoFrameEncoding::R10b &&
			input.encoding != VideoFrameEncoding::R10l) ||
		!input.nativeOwner || !input.converted422 ||
		(input.dolbyTunnelPackedAlignment != 1 &&
			input.dolbyTunnelPackedAlignment != 2) ||
		!input.convertedContract.IsValid() ||
		input.convertedContract.colorDepth != 12 ||
		input.convertedContract.bitShift != 4 ||
		input.convertedContract.sampleRange !=
			(input.dolby.fullRange ? VideoFrameSampleRange::FULL :
				VideoFrameSampleRange::LIMITED))
		return false;
	backing = VpvAnalysisLumaSource{
		input.nativeData, input.nativeBytes, input.width, input.height,
		input.nativeRowBytes, 0, Vpv::AnalysisLuma::kPackedDolbyVision422,
		input.encoding, input.colorspace, input.sourceGeneration
	};
	backing.rgbBitAlignment = input.dolbyTunnelPackedAlignment;
	backing.range = input.dolby.fullRange ? AnalysisLumaRange::Full : AnalysisLumaRange::Limited;
	backing.limitedDomain = input.vpLimitedDomain;
	backing.fullRangeYuv = input.vpLimitedDomain && input.dolby.fullRange;
	result.domain = AnalysisFrameDomain::DecodedDolbyVision422;
	result.sourceOwner = input.nativeOwner;
	result.sampleRange = input.convertedContract.sampleRange;
	result.colorDepth = input.convertedContract.colorDepth;
	result.bitShift = input.convertedContract.bitShift;
	result.rgbBitAlignment = input.dolbyTunnelPackedAlignment;
	result.dolbyFullRange = input.dolby.fullRange;
	return true;
}

VpvPreparedAnalysisFrame VpvPrepareAnalysisFrame(
	const VpvAnalysisFrameInput& input,
	const char** failureReason)
{
	VpvPreparedAnalysisFrame result;
	const auto fail = [&](const char* reason, bool clearResult = false)
	{
		if (failureReason)
			*failureReason = reason;
		return clearResult ? VpvPreparedAnalysisFrame{} : result;
	};
	result.profile = input.profile;
	result.transferKey = input.transferKey;
	if (input.width <= 0 || input.height <= 0)
		return fail("invalid-dimensions");

	auto native = [&](AnalysisLumaFormat format, ColorSpace colorspace)
	{
		return VpvAnalysisLumaSource{
			input.nativeData, input.nativeBytes, input.width, input.height,
			input.nativeRowBytes, 0, format, input.encoding, colorspace,
			input.sourceGeneration
		};
	};
	auto converted = [&](AnalysisLumaFormat format)
	{
		const size_t rowBytes = input.convertedRowBytes ?
			input.convertedRowBytes : static_cast<size_t>(input.width) * 2;
		const size_t chromaRowBytes = input.convertedChromaRowBytes ?
			input.convertedChromaRowBytes : static_cast<size_t>(input.width) * 2;
		return VpvAnalysisLumaSource{
			input.convertedData, input.convertedBytes, input.width, input.height,
			rowBytes, chromaRowBytes, format, input.encoding, input.colorspace,
			input.sourceGeneration
		};
	};

	VpvAnalysisLumaSource backing;
	if (input.dolbyVisionTunnel)
	{
		if (input.dolby.requiresBlackFrame)
			return fail("dolby-black-frame-required");
		if (input.dolby.valid && input.dolbyTunnelPackedAlignment != 0)
		{
			if (!PreparePackedDolbyVisionAnalysisFrame(input, backing, result))
				return fail("dolby-packed-contract-invalid");
		}
		else if (input.dolby.valid)
		{
			if (!(DolbyVisionTunnelEncodingSupported(input.encoding) ||
					DolbyVisionTunnelUnpackReference::SupportsContainer(input.encoding)) ||
				!input.convertedOwner || !input.converted422 ||
				!input.convertedContract.IsValid() ||
				input.convertedContract.colorDepth != 12 ||
				input.convertedContract.bitShift != 4 ||
				input.convertedContract.sampleRange !=
					(input.dolby.fullRange ? VideoFrameSampleRange::FULL :
						VideoFrameSampleRange::LIMITED))
				return fail("dolby-converted-contract-invalid");
			backing = converted(AnalysisLumaFormat::DecodedDolbyVision422);
			// audit 2026-10-16 (VP-V DIV-AN-01): full-range DV codes are mapped
			// to the limited analysis domain by the sampler (contract validated above).
			backing.fullRangeYuv = input.vpLimitedDomain && input.dolby.fullRange;
			result.domain = AnalysisFrameDomain::DecodedDolbyVision422;
			result.sourceOwner = input.convertedOwner;
			result.sampleRange = input.convertedContract.sampleRange;
			result.colorDepth = input.convertedContract.colorDepth;
			result.bitShift = input.convertedContract.bitShift;
			result.dolbyFullRange = input.dolby.fullRange;
			result.usesConverted = true;
		}
		else
		{
			// A missing/invalid packet cannot unlock the packed RGB transport.
			// The formatter alone can authorize a proven SDR alignment.
			// VP-V dv_tunnel_fixes: accept R10b / R10l SDR passthrough alongside Bill's
			// R210 / ARGB / BGRA tunnel containers (matching DolbyVisionTunnelR10SdrPassthrough).
			const bool sdrEncodingSupported =
				DolbyVisionTunnelEncodingSupported(input.encoding) ||
				IsR10TunnelContainer(input.encoding);
			if (!input.dolby.allowSdrFallback || input.tunnelSdrRgbRange == TunnelSdrRgbRange::Unknown ||
				(input.dolby.rgbBitAlignment != 1 &&
					input.dolby.rgbBitAlignment != 2) ||
				!sdrEncodingSupported ||
				!input.nativeOwner)
				return fail(input.convertedOwner ? "dolby-sdr-fallback-unavailable" : "dolby-converted-payload-missing");
			backing = native(AnalysisLumaFormat::SdrTunnelRgb, ColorSpace::REC_709);
			backing.rgbBitAlignment = input.dolby.rgbBitAlignment;
			result.domain = AnalysisFrameDomain::SdrTunnelRgb;
			result.sourceOwner = input.nativeOwner;
			result.sampleRange = input.tunnelSdrRgbRange == TunnelSdrRgbRange::Limited ?
				VideoFrameSampleRange::LIMITED : VideoFrameSampleRange::FULL;
			result.colorDepth = 8;
			result.rgbBitAlignment = input.dolby.rgbBitAlignment;
		}
	}
	else
	{
		const bool nativeRgb = AnalysisNativeRgbSupported(input.encoding);
		const bool nativeYuv = NativeQueuedYuvSupported(input.encoding);
		if (!nativeRgb && !nativeYuv)
			return fail("native-encoding-unsupported");
		if (nativeRgb)
		{
			backing = native(AnalysisLumaFormat::NativeRgb, input.colorspace);
			result.domain = AnalysisFrameDomain::NativeRgb;
		}
		else
		{
			const bool twoPlane420 = Vpv::FileEncoding::IsTwoPlane420(input.encoding);
			backing = native(input.encoding == VideoFrameEncoding::P210 ? AnalysisLumaFormat::P210 :
				twoPlane420 ? AnalysisLumaFormat::P010 : AnalysisLumaFormat::NativeYuv422,
				input.colorspace);
			if (input.encoding == VideoFrameEncoding::P210 || twoPlane420)
				backing.chromaRowBytes = input.nativeRowBytes;
			result.domain = twoPlane420 ?
				AnalysisFrameDomain::NativeYuv420 : AnalysisFrameDomain::NativeYuv422;
		}
		result.sourceOwner = input.nativeOwner;
		NativeContract(result, input.encoding);
		if (input.sourceSampleRangeOverride == VideoFrameSampleRange::FULL ||
			input.sourceSampleRangeOverride == VideoFrameSampleRange::LIMITED)
		{
			result.sampleRange = input.sourceSampleRangeOverride;
		}
		else if (nativeRgb)
		{
			if (input.sourceRangeOverride == AnalysisLumaRange::Full)
				result.sampleRange = VideoFrameSampleRange::FULL;
			else if (input.sourceRangeOverride == AnalysisLumaRange::Limited)
				result.sampleRange = VideoFrameSampleRange::LIMITED;
		}
		if (nativeYuv)
		{
			backing.fullRangeYuv = input.vpLimitedDomain &&
				result.sampleRange == VideoFrameSampleRange::FULL;
		}
	}

	if (!result.sourceOwner || !backing.IsValid())
		return fail("source-owner-or-storage-invalid", true);
	backing.backingOwner = result.sourceOwner;
	backing.limitedDomain = input.vpLimitedDomain; // VP-V DIV-AN-01 (Original: false)
	switch (result.sampleRange)
	{
	case VideoFrameSampleRange::LIMITED:
		backing.range = AnalysisLumaRange::Limited;
		break;
	case VideoFrameSampleRange::FULL:
		backing.range = AnalysisLumaRange::Full;
		break;
	default:
		backing.range = AnalysisLumaRange::Unknown;
		break;
	}
	result.source = std::move(backing);
	if (!result.source.IsValid())
		return fail("final-source-invalid", true);
	result.domainKey = ComputeDomainKey(result);
	return result;
}
