// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// AVX2-only kernels for VpvDolbyVisionTunnelFormatter. Runtime dispatch stays in the baseline formatter object.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <vector>
#include <thread>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <immintrin.h>
#include "VpvDolbyVisionTunnelFormatter.h"

#if !defined(__AVX2__)
#error This file requires /arch:AVX2
#endif

namespace
{
	inline __m128i PackEight(__m256i words) noexcept
	{
		return _mm_packus_epi32(_mm256_castsi256_si128(words),
			_mm256_extracti128_si256(words, 1));
	}

	// audit 2026-10-16: word loaders. r210/R10b are big-endian words (byte
	// swap); R10l is little-endian (direct load). Same code for r210.
	template<bool BigEndian> struct WordLoader;
	template<> struct WordLoader<true>
	{
		static __m256i Load8(const uint8_t* bytes, __m256i reverseEachWord) noexcept
		{
			return _mm256_shuffle_epi8(_mm256_loadu_si256(
				reinterpret_cast<const __m256i*>(bytes)), reverseEachWord);
		}
		static uint32_t Load1(const uint8_t* b) noexcept
		{
			return (static_cast<uint32_t>(b[0]) << 24) |
				(static_cast<uint32_t>(b[1]) << 16) |
				(static_cast<uint32_t>(b[2]) << 8) | b[3];
		}
	};
	template<> struct WordLoader<false>
	{
		static __m256i Load8(const uint8_t* bytes, __m256i) noexcept
		{
			return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(bytes));
		}
		static uint32_t Load1(const uint8_t* b) noexcept
		{
			return (static_cast<uint32_t>(b[3]) << 24) |
				(static_cast<uint32_t>(b[2]) << 16) |
				(static_cast<uint32_t>(b[1]) << 8) | b[0];
		}
	};

	// Shift: 0/2 = r210 low8/high8; 2/4 = R10b/R10l low8/high8 (the R10
	// word is the r210 word << 2, so the same masks apply with Shift + 2).
	template<unsigned Shift, bool BigEndian = true>
	void ConvertRowsImpl(const uint8_t* source, uint16_t* output,
		uint32_t width, uint32_t height, uint32_t stride,
		uint32_t firstRow, uint32_t rowCount) noexcept
	{
		const __m256i reverseEachWord = _mm256_setr_epi8(
			3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12,
			3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
		const __m256i highMask = _mm256_set1_epi32(0xFF00);
		const __m256i lowMask = _mm256_set1_epi32(0xF0);
		const size_t planePixels = static_cast<size_t>(width) * height;
		for (uint32_t row = firstRow; row < firstRow + rowCount; ++row)
		{
			const uint8_t* input = source + static_cast<size_t>(row) * stride;
			uint16_t* y = output + static_cast<size_t>(row) * width;
			uint16_t* uv = output + planePixels + static_cast<size_t>(row) * width;
			uint32_t x = 0;
			for (; x + 8 <= width; x += 8)
			{
				const __m256i p = WordLoader<BigEndian>::Load8(
					input + static_cast<size_t>(x) * 4, reverseEachWord);
				const __m256i yHigh = _mm256_and_si256(
					_mm256_srli_epi32(p, 2 + Shift), highMask);
				const __m256i yLow = _mm256_and_si256(
					_mm256_slli_epi32(p, 4 - Shift), lowMask);
				const __m256i uvHigh = _mm256_and_si256(
					_mm256_srli_epi32(p, 12 + Shift), highMask);
				const __m256i uvLow = _mm256_and_si256(
					_mm256_srli_epi32(p, Shift), lowMask);
				_mm_storeu_si128(reinterpret_cast<__m128i*>(y + x),
					PackEight(_mm256_or_si256(yHigh, yLow)));
				_mm_storeu_si128(reinterpret_cast<__m128i*>(uv + x),
					PackEight(_mm256_or_si256(uvHigh, uvLow)));
			}
			for (; x < width; ++x)
			{
				const uint32_t p = WordLoader<BigEndian>::Load1(
					input + static_cast<size_t>(x) * 4);
				y[x] = static_cast<uint16_t>(
					((p >> (2 + Shift)) & 0xFF00U) |
					((p << (4 - Shift)) & 0xF0U));
				uv[x] = static_cast<uint16_t>(
					((p >> (12 + Shift)) & 0xFF00U) |
					((p >> Shift) & 0xF0U));
			}
		}
		_mm256_zeroupper();
	}
	template<bool Bgra>
	void ConvertRgb8Rows(const uint8_t* source, uint16_t* output,
		uint32_t width, uint32_t height, uint32_t stride,
		uint32_t firstRow, uint32_t rowCount) noexcept
	{
		const __m256i byteMask = _mm256_set1_epi32(255);
		const __m256i nibbleMask = _mm256_set1_epi32(15);
		const size_t planePixels = static_cast<size_t>(width) * height;
		for (uint32_t row = firstRow; row < firstRow + rowCount; ++row)
		{
			const uint8_t* input = source + static_cast<size_t>(row) * stride;
			uint16_t* y = output + static_cast<size_t>(row) * width;
			uint16_t* uv = output + planePixels + static_cast<size_t>(row) * width;
			uint32_t x = 0;
			for (; x + 8 <= width; x += 8)
			{
				const __m256i p = _mm256_loadu_si256(
					reinterpret_cast<const __m256i*>(input + static_cast<size_t>(x) * 4));
				const __m256i r = _mm256_and_si256(_mm256_srli_epi32(p, Bgra ? 16 : 8), byteMask);
				const __m256i g = _mm256_and_si256(_mm256_srli_epi32(p, Bgra ? 8 : 16), byteMask);
				const __m256i b = _mm256_and_si256(_mm256_srli_epi32(p, Bgra ? 0 : 24), byteMask);
				const __m256i intensity = _mm256_or_si256(_mm256_slli_epi32(g, 8),
					_mm256_slli_epi32(_mm256_and_si256(b, nibbleMask), 4));
				const __m256i chroma = _mm256_or_si256(_mm256_slli_epi32(r, 8),
					_mm256_and_si256(b, _mm256_set1_epi32(240)));
				_mm_storeu_si128(reinterpret_cast<__m128i*>(y + x), PackEight(intensity));
				_mm_storeu_si128(reinterpret_cast<__m128i*>(uv + x), PackEight(chroma));
			}
			for (; x < width; ++x)
			{
				const uint8_t* p = input + static_cast<size_t>(x) * 4;
				const uint8_t r = p[Bgra ? 2 : 1], g = p[Bgra ? 1 : 2], b = p[Bgra ? 0 : 3];
				y[x] = static_cast<uint16_t>((uint16_t(g) << 8) | ((b & 15) << 4));
				uv[x] = static_cast<uint16_t>((uint16_t(r) << 8) | (b & 240));
			}
		}
		_mm256_zeroupper();
	}
}

void VpvDolbyVisionTunnelFormatter::ConvertRowsAVX2(
	const uint8_t* source, uint16_t* output,
	uint32_t width, uint32_t height, uint32_t stride,
	VideoFrameEncoding encoding, WordLayout wordLayout,
	uint32_t firstRow, uint32_t rowCount, bool leftAligned) const
{
	// audit 2026-10-16: R10b/R10l dispatch; the r210 branch is unchanged.
	if (wordLayout == WordLayout::R10_BIG_ENDIAN)
	{
		if (leftAligned)
			ConvertRowsImpl<4>(source, output, width, height, stride,
				firstRow, rowCount);
		else
			ConvertRowsImpl<2>(source, output, width, height, stride,
				firstRow, rowCount);
		return;
	}
	if (wordLayout == WordLayout::R10_LITTLE_ENDIAN)
	{
		if (leftAligned)
			ConvertRowsImpl<4, false>(source, output, width, height, stride,
				firstRow, rowCount);
		else
			ConvertRowsImpl<2, false>(source, output, width, height, stride,
				firstRow, rowCount);
		return;
	}
	if (encoding == VideoFrameEncoding::ARGB_8BIT)
		ConvertRgb8Rows<false>(source, output, width, height, stride, firstRow, rowCount);
	else if (encoding == VideoFrameEncoding::BGRA_8BIT)
		ConvertRgb8Rows<true>(source, output, width, height, stride, firstRow, rowCount);
	else if (leftAligned)
		ConvertRowsImpl<2>(source, output, width, height, stride,
			firstRow, rowCount);
	else
		ConvertRowsImpl<0>(source, output, width, height, stride,
			firstRow, rowCount);
}
