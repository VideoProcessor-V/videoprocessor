// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Shared header-only table-driven ISO/IEC 13818-1 (MPEG-2) CRC-32 for Dolby Vision
// tunnel transmission packets (polynomial 0x04C11DB7, MSB-first, init 0xFFFFFFFF,
// no final XOR). Kept dependency-free and inline so standalone tools such as
// VideoProcessor-DvLoopback compile and link without VideoProcessor-Lib.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace DvMpeg2Crc32
{
	inline const std::array<uint32_t, 256>& Table()
	{
		static const std::array<uint32_t, 256> table = [] {
			std::array<uint32_t, 256> t{};
			for (uint32_t n = 0; n < 256; ++n)
			{
				uint32_t c = n << 24;
				for (int k = 0; k < 8; ++k)
					c = (c & 0x80000000U) ? (c << 1) ^ 0x04C11DB7U : (c << 1);
				t[n] = c;
			}
			return t;
		}();
		return table;
	}

	inline uint32_t Compute(const uint8_t* bytes, size_t count)
	{
		const std::array<uint32_t, 256>& table = Table();
		uint32_t crc = 0xFFFFFFFFU;
		if (!bytes)
			return crc;
		for (size_t k = 0; k < count; ++k)
			crc = (crc << 8) ^ table[((crc >> 24) ^ bytes[k]) & 0xFFU];
		return crc;
	}
}
