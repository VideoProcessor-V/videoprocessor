// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P10 D5 phase D1: the Dolby Vision tunnel's analysis-tap law (the CPU reference), 12-bit.
//
// The tunnel is a packed raw payload (r210 / R10b / R10l, 4 B per pixel, RGB8 in the high or the low
// eight bits of each 10-bit channel, carrying the 12-bit intensity I and the alternating chroma C).
// Owner ruling 2026-11-12: the pipeline is 12-bit capable end to end, so the tap carries the FULL 12-bit
// intensity (kBits = 12), not today's CPU tap's `>> 6` ten-bit code. The decode is the existing
// DolbyVisionTunnelUnpackReference (Intensity returns I in the high 12 bits of 16; `>> 4` is the plain
// 12-bit I); nothing here re-implements it. The legacy ten-bit law stays provable: Legacy10 = code12 >> 2
// (exact when limited; the full-range map differs by at most one code, as it rounds at another precision).
// AnalysisLumaSource.cpp (the CPU tap) is NOT changed (rule 32: no hook sites); P10 reads the 12-bit tap through SourceTap12.
//
//   code12 = Intensity(word, ContainerShift(container, highAligned)) >> 4
//   tap12  = fullRange ? FullLumaToLimited12(code12) : code12
//            FullLumaToLimited12(c) = clamp(256 + round(c * 3504 / 4095), 0, 4095)   (4 x the 10-bit map's
//            64 + round(c * 876 / 1023): black 256, white 3760, rounded half away from zero)
//   tap16  = tap12 << 4                                                      (12 bits in the high of 16)
//
// The full-range map is table-driven for the GPU: BuildRangeTable() fills the 4096 entries from the same
// function (an 8 KB R16 texture / uniform), exact by construction.

#include <VP-V/modules/input/signal/DolbyVisionTunnelUnpackReference.h>
#include <VP-V/modules/input/source_analysis/AnalysisLumaDomain.h>

#include <VideoFrameEncoding.h>

#include <cstddef>
#include <cstdint>
#if defined(_M_X64) || defined(_M_IX86) || defined(__SSE4_1__)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

namespace DvTunnelTapLaw
{
	constexpr int kBits = 12;                     // the tap's bit depth
	constexpr int kLevels = 1 << kBits;           // 4096
	constexpr int kLegacyBits = 10;               // today's CPU tap
	constexpr int kLegacyShift = kBits - kLegacyBits;
	// W21-1: the lane shift of the 12-bit tap (SourceFrameView::msbShift): the code in the high bits of the 16-bit lane sample, so
	// MsbAlign(code12) = code12 << 4 is the Q6 analysis axis value (AnalysisAxis10.h), the same axis as a 10-bit tap at shift 6.
	constexpr int kLaneShift = 16 - kBits;

	// rgbBitAlignment as AnalysisLumaSource carries it: 1 high, 2 low eight bits.
	inline bool SupportsAlignment(int alignment) { return alignment == 1 || alignment == 2; }

	// The tap covers a (container, alignment, width) the CPU tap accepts (AnalysisLumaSource::IsValid).
	// INVARIANT (W21 FIN): for format PackedDolbyVision422, AnalysisLumaSource::IsValid() requires SupportsContainer(encoding),
	// width >= 1 and even, and alignment 1 or 2 - a superset of this test - so IsValid() implies Supports(): a valid packed DV frame is
	// never refused by this law. VpFrameAnalysis::SourceViewOf12 asserts it; callers that gate on IsValid() do not test it again.
	inline bool Supports(VideoFrameEncoding container, int alignment, int width)
	{
		return DolbyVisionTunnelUnpackReference::SupportsContainer(container) && SupportsAlignment(alignment) &&
			width > 0 && (width & 1) == 0;
	}

	// The 12-bit intensity as the shader's Intensity() returns it (I in the high bits of 16).
	inline uint32_t Intensity16(const uint8_t* pixel, VideoFrameEncoding container, int alignment)
	{
		namespace R = DolbyVisionTunnelUnpackReference;
		return R::Intensity(R::Word(pixel, R::ContainerBigEndian(container)), R::ContainerShift(container, alignment == 1));
	}

	// The 12-bit code before the range map: I itself.
	inline uint16_t Code12(const uint8_t* pixel, VideoFrameEncoding container, int alignment)
	{
		return static_cast<uint16_t>(Intensity16(pixel, container, alignment) >> 4);
	}

	// Full range -> the limited code domain at 12-bit precision.
	inline uint16_t FullLumaToLimited12(int code12)
	{
		const int64_t limited = 256 + Vpv::AnalysisDomain::RoundDivide(static_cast<int64_t>(code12) * 3504, 4095);
		return static_cast<uint16_t>(limited < 0 ? 0 : (limited > 4095 ? 4095 : limited));
	}

	inline uint16_t ToLimited(uint16_t code12, bool fullRange)
	{
		return fullRange ? FullLumaToLimited12(code12) : code12;
	}

	// The tap code, twelve bits, in the analysis domain.
	inline uint16_t TapCode(const uint8_t* pixel, VideoFrameEncoding container, int alignment, bool fullRange)
	{
		return ToLimited(Code12(pixel, container, alignment), fullRange);
	}

	// The lane's 16-bit tap sample: the twelve-bit code in the high bits.
	inline uint16_t Tap16(const uint8_t* pixel, VideoFrameEncoding container, int alignment, bool fullRange)
	{
		return static_cast<uint16_t>(TapCode(pixel, container, alignment, fullRange) << 4);
	}

	// S-2a: the tap on the unit's analysis axis (Q6 = 10-bit axis * 64): the 12-bit tap carries two fraction bits, and
	// its whole axis code (Q6 / 64, floor) is the legacy ten-bit value. Same number as Tap16 by the shared shift law (pinned by the tests).
	inline uint32_t TapAxisQ6(uint16_t tap12)
	{
		return Vpv::AnalysisDomain::AxisQ6(tap12, Vpv::AnalysisDomain::CodeMaximum(kBits));
	}

	// The legacy ten-bit tap (AnalysisLumaSource's Sample().luma today), derived from the 12-bit tap: the
	// limited code >> 2. Exact when limited; when full range the CPU maps the ten-bit code, so it may differ
	// by one code (see the tests).
	inline uint16_t Legacy10(uint16_t tap12) { return static_cast<uint16_t>(tap12 >> kLegacyShift); }

	// The GPU's range table: entry c = FullLumaToLimited12(c) for c in 0..4095.
	inline void BuildRangeTable(uint16_t (&table)[kLevels])
	{
		for (int code = 0; code < kLevels; ++code)
			table[code] = FullLumaToLimited12(code);
	}

	// Process-wide L1-resident 12-bit full -> limited LUT (8 KB), exact by construction from BuildRangeTable().
	inline const uint16_t* FullRangeTable()
	{
		struct Table
		{
			uint16_t codes[kLevels];
			Table() { BuildRangeTable(codes); }
		};
		static const Table table;
		return table.codes;
	}

	// Scalar reference implementation of TapRow12 (fallback on non-AVX CPUs and bit-exact reference for tests).
	inline void TapRow12Scalar(const uint8_t* row, int width, VideoFrameEncoding container, int alignment, bool fullRange, uint16_t* dst)
	{
		namespace R = DolbyVisionTunnelUnpackReference;
		const uint32_t shift = R::ContainerShift(container, alignment == 1);
		const bool bigEndian = R::ContainerBigEndian(container);
		for (int x = 0; x < width; ++x)
		{
			const size_t at = static_cast<size_t>(x) * 4;   // one 32-bit container word per pixel
			const uint32_t word = R::Word(row + at, bigEndian);   // the reference's own word assembly (rule 1: no private copy)
			// The lane word (I in the high 12 of 16) back to the whole 12-bit code: the axis header's owned inverse (Code12FromLane16).
			dst[x] = ToLimited(static_cast<uint16_t>(Vpv::AnalysisDomain::Code12FromLane16(R::Intensity(word, shift))), fullRange);
		}
	}

	inline bool HasSse41() noexcept
	{
		static const bool supported = []() noexcept -> bool {
#if defined(__SSE4_1__)
			return true;
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
			int regs[4] = {};
			__cpuid(regs, 0);
			if (regs[0] < 1)
				return false;
			__cpuid(regs, 1);
			constexpr int kReq = (1 << 9) | (1 << 19);   // SSSE3 (pshufb) + SSE4.1 (packusdw)
			return (regs[2] & kReq) == kReq;
#else
			return false;
#endif
		}();
		return supported;
	}

	// W21-1 / A2: one row of the 12-bit tap (width pixels of 4 bytes at `row`) with runtime-checked SSE4.1 SIMD.
	// Bit-identical to TapRow12Scalar for all containers (R210/R10b/R10l), alignments (1/2), widths, and ranges.
	// Derivation from R::Intensity(p, s) >> 4 for s in {0, 2, 4}:
	//   Intensity(p, s) = ((p >> (2 + s)) & 0xFF00) | ((p << (4 - s)) & 0xF0)
	//   Intensity(p, s) >> 4 = ((p >> (6 + s)) & 0x0FF0) | ((p >> s) & 0x000F)
	// Let w = p >> s: code12 = ((w >> 6) & 0x0FF0) | (w & 0x000F).
	inline void TapRow12(const uint8_t* row, int width, VideoFrameEncoding container, int alignment, bool fullRange, uint16_t* dst)
	{
		if (!row || !dst || width <= 0)
			return;
		namespace R = DolbyVisionTunnelUnpackReference;
		const uint32_t shift = R::ContainerShift(container, alignment == 1);
		const bool bigEndian = R::ContainerBigEndian(container);
		const uint16_t* const rangeLut = fullRange ? FullRangeTable() : nullptr;
		int x = 0;
#if defined(_M_X64) || defined(_M_IX86) || defined(__SSE4_1__)
		if (HasSse41())
		{
			const __m128i bswap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
			const __m128i vShift = _mm_cvtsi32_si128(static_cast<int>(shift));
			const __m128i maskHi = _mm_set1_epi32(0x0FF0);
			const __m128i maskLo = _mm_set1_epi32(0x000F);
			for (; x + 8 <= width; x += 8)
			{
				const uint8_t* p = row + static_cast<size_t>(x) * 4;
				__m128i w0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
				__m128i w1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16));
				if (bigEndian)
				{
					w0 = _mm_shuffle_epi8(w0, bswap);
					w1 = _mm_shuffle_epi8(w1, bswap);
				}
				w0 = _mm_srl_epi32(w0, vShift);
				w1 = _mm_srl_epi32(w1, vShift);
				const __m128i c0 = _mm_or_si128(_mm_and_si128(_mm_srli_epi32(w0, 6), maskHi), _mm_and_si128(w0, maskLo));
				const __m128i c1 = _mm_or_si128(_mm_and_si128(_mm_srli_epi32(w1, 6), maskHi), _mm_and_si128(w1, maskLo));
				const __m128i packed = _mm_packus_epi32(c0, c1);
				if (!rangeLut)
				{
					_mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x), packed);
				}
				else
				{
					alignas(16) uint16_t tmp[8];
					_mm_store_si128(reinterpret_cast<__m128i*>(tmp), packed);
					dst[x + 0] = rangeLut[tmp[0]];
					dst[x + 1] = rangeLut[tmp[1]];
					dst[x + 2] = rangeLut[tmp[2]];
					dst[x + 3] = rangeLut[tmp[3]];
					dst[x + 4] = rangeLut[tmp[4]];
					dst[x + 5] = rangeLut[tmp[5]];
					dst[x + 6] = rangeLut[tmp[6]];
					dst[x + 7] = rangeLut[tmp[7]];
				}
			}
		}
#endif
		for (; x < width; ++x)
		{
			const size_t at = static_cast<size_t>(x) * 4;
			const uint32_t word = R::Word(row + at, bigEndian);
			const uint16_t code12 = static_cast<uint16_t>(Vpv::AnalysisDomain::Code12FromLane16(R::Intensity(word, shift)));
			dst[x] = rangeLut ? rangeLut[code12] : code12;
		}
	}

	// W21 FIN: row y (the whole width) of a packed DV tunnel analysis source through TapRow12, with the source's own container,
	// alignment and range flag. SourceT as SourceTap12 below (duck-typed). The caller checks the frame (IsValid) and 0 <= y < height.
	template <typename SourceT>
	inline void SourceTapRow12(const SourceT& source, int y, uint16_t* dst)
	{
		TapRow12(source.data + static_cast<size_t>(y) * source.rowBytes, source.width, source.encoding, source.rgbBitAlignment,
			source.fullRangeYuv, dst);
	}

	// The 12-bit tap of one pixel of a packed DV tunnel analysis source (the side read of the CPU tap: Bill's
	// AnalysisLumaSource::Sample() keeps its ten-bit luma byte-identical and is NOT edited; P10 reads the same frame
	// bytes here). SourceT = AnalysisLumaSource (duck-typed so this header does not include it): needs data, rowBytes,
	// width, height, encoding, rgbBitAlignment, fullRangeYuv. Returns false when the pixel is outside the frame or the
	// container / alignment is not a tunnel the tap covers. The caller checks format == PackedDolbyVision422.
	template <typename SourceT>
	inline bool SourceTap12(const SourceT& source, int x, int y, uint16_t& tap12)
	{
		if (!source.data || x < 0 || y < 0 || x >= source.width || y >= source.height ||
			!Supports(source.encoding, source.rgbBitAlignment, source.width))
			return false;
		const uint8_t* row = source.data + static_cast<size_t>(y) * source.rowBytes;
		tap12 = TapCode(row + static_cast<size_t>(x) * 4, source.encoding, source.rgbBitAlignment, source.fullRangeYuv);
		return true;
	}
}
