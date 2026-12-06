// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
/*
 * This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 3.
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License along with this program. If not, see < https://www.gnu.org/licenses/>.
 */

#pragma once

// C++14/17 compatible SMPTE ST 2094-40 (HDR10+) ITU-T T.35 bitstream parser.
// Decodes raw user_data_registered_itu_t_t35 payloads (HEVC SEI, AV1 metadata
// OBU, or CTA-861-G Extended InfoFrame (0x0004)) into the canonical ::Hdr10PlusMetadata struct shared
// with FileSideData::Hdr10PlusMetadata, SceneDescriptor, and MappingPolicy.
//
// Invariants:
//   - Every bit read is bounds-checked before access (zero out-of-bounds reads).
//   - Any malformed header, truncated buffer, invalid window count, or
//     out-of-range field returns false with an exact diagnostic status and
//     NEVER mutates `out`.

#include <VP-V/core/lib/Hdr10PlusMetadata.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace Hdr10PlusParser
{
	// SMPTE ST 2094-40 / ITU-T T.35 specification constants (Table 1 / Annex A).
	constexpr uint32_t kCountryCode = 0xB5u;                // ITU-T T.35 country_code (USA)
	constexpr uint32_t kProviderCode = 0x003Cu;             // terminal_provider_code (Samsung)
	constexpr uint32_t kProviderOrientedCode = 0x0001u;     // terminal_provider_oriented_code (ST 2094-40)
	constexpr uint32_t kApplicationIdentifier = 4u;         // ST 2094-40 Application #4
	constexpr uint32_t kMaxApplicationVersion = 1u;         // Supported ST 2094-40 versions: 0, 1
	constexpr uint32_t kMinWindows = 1u;
	constexpr uint32_t kMaxWindows = Hdr10PlusMetadata::kMaxWindows; // 3
	constexpr uint32_t kMaxTargetLuminanceNits = 10000u;    // ST 2084 peak (cd/m^2)
	constexpr uint32_t kMaxSclRaw = 100000u;                // 100000 * 0.1 = 10000.0 cd/m^2
	constexpr double kMaxSclScale = 100000.0;               // raw / 100000.0 -> [0, 1] of 10000 nits
	constexpr double kLuminancePeakNits = 10000.0;          // ST 2084 reference peak (cd/m^2)
	constexpr uint32_t kMaxPercentiles = Hdr10PlusMetadata::kMaxPercentiles; // 15
	constexpr uint32_t kMaxPercentilePercentage = 100u;     // [0, 100]%
	constexpr uint32_t kMaxFractionBrightPixelsRaw = 1000u; // raw / 1000.0 -> [0, 1]
	constexpr double kFractionBrightPixelsScale = 1000.0;
	constexpr uint32_t kMinActualPeakGrid = 2u;             // ST 2094-40 s6.2.2: [2, 25]
	constexpr uint32_t kMaxActualPeakGrid = 25u;
	constexpr uint32_t kKneePointMaxRaw = 4095u;            // 12-bit: raw / 4095.0 -> [0, 1]
	constexpr double kKneePointScale = 4095.0;
	constexpr uint32_t kMaxBezierAnchors = Hdr10PlusMetadata::kMaxBezierAnchors; // 15
	constexpr uint32_t kBezierAnchorMaxRaw = 1023u;         // 10-bit: raw / 1023.0 -> [0, 1]
	constexpr double kBezierAnchorScale = 1023.0;
	constexpr double kColorSaturationWeightScale = 8.0;     // 6-bit Q3.3 fixed-point: raw / 8.0

	enum class Error
	{
		None = 0,
		NullBuffer,
		Truncated,
		InvalidCountryCode,
		InvalidProviderCode,
		InvalidProviderOrientedCode,
		InvalidApplicationId,
		UnsupportedApplicationVersion,
		InvalidWindowCount,
		InvalidBezierAnchorCount,
		OutOfRangeValue,
	};

	struct ParseStatus
	{
		Error error = Error::None;
		size_t bitsConsumed = 0;
		std::string reason;

		bool Ok() const { return error == Error::None; }
	};

	const char* ErrorName(Error error);

	// Decodes a raw SMPTE ST 2094-40 ITU-T T.35 payload into `out`.
	// On any error, returns false, populates `status` (when non-null), and
	// leaves `out` completely untouched.
	bool ParseT35(const uint8_t* data, size_t size, Hdr10PlusMetadata& out, ParseStatus* status = nullptr);

	// Validates a populated Hdr10PlusMetadata struct (from either LAV side data
	// or ParseT35) against ST 2094-40 structural & numeric bounds.
	bool ValidateMetadata(const Hdr10PlusMetadata& meta, ParseStatus* status = nullptr);
}
