// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
/*
 * This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 3.
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License along with this program. If not, see < https://www.gnu.org/licenses/>.
 */

#include <VP-V/modules/colour/display_mapping/Hdr10PlusParser.h>

#include <cmath>
#include <cstdio>
#include <limits>

namespace Hdr10PlusParser
{
	namespace
	{
		// Strictly bounds-checked big-endian MSB-first bitstream reader.
		class BitReader
		{
		public:
			BitReader(const uint8_t* bytes, size_t byteSize)
				: m_bytes(bytes)
				, m_totalBits(byteSize <= ((std::numeric_limits<size_t>::max)() / 8u) ? byteSize * 8u : 0u)
				, m_overflow(byteSize > ((std::numeric_limits<size_t>::max)() / 8u))
			{}

			bool HasOverflow() const { return m_overflow; }
			size_t BitsConsumed() const { return m_bitPos; }
			size_t BitsRemaining() const { return m_totalBits - m_bitPos; }

			bool ReadBits(uint32_t bitCount, uint32_t& outValue)
			{
				if (bitCount == 0u || bitCount > 32u || m_overflow || bitCount > BitsRemaining())
					return false;
				uint32_t acc = 0u;
				for (uint32_t i = 0u; i < bitCount; ++i)
				{
					const size_t byteIdx = m_bitPos / 8u;
					const uint32_t bitInByte = 7u - static_cast<uint32_t>(m_bitPos % 8u);
					const uint32_t bit = static_cast<uint32_t>((m_bytes[byteIdx] >> bitInByte) & 1u);
					acc = (acc << 1u) | bit;
					++m_bitPos;
				}
				outValue = acc;
				return true;
			}

			bool SkipBits(size_t bitCount)
			{
				if (m_overflow || bitCount > BitsRemaining())
					return false;
				m_bitPos += bitCount;
				return true;
			}

		private:
			const uint8_t* m_bytes = nullptr;
			size_t m_totalBits = 0u;
			size_t m_bitPos = 0u;
			bool m_overflow = false;
		};

		bool Fail(ParseStatus* status, Error err, size_t bitsConsumed, const std::string& reason)
		{
			if (status)
			{
				status->error = err;
				status->bitsConsumed = bitsConsumed;
				status->reason = reason;
			}
			return false;
		}

		bool FailFmt(ParseStatus* status, Error err, size_t bitsConsumed, const char* fmt, uint32_t value)
		{
			char buf[160];
			std::snprintf(buf, sizeof(buf), fmt, value);
			return Fail(status, err, bitsConsumed, buf);
		}

		bool InUnitRange(double v)
		{
			return std::isfinite(v) && v >= 0.0 && v <= 1.0;
		}

		bool InNitsRange(double v)
		{
			return std::isfinite(v) && v >= 0.0 && v <= kLuminancePeakNits;
		}

		bool ReadActualPeakLuminanceGrid(BitReader& br, const char* label, ParseStatus* status)
		{
			uint32_t numRows = 0u;
			uint32_t numCols = 0u;
			if (!br.ReadBits(5u, numRows) || !br.ReadBits(5u, numCols))
				return Fail(status, Error::Truncated, br.BitsConsumed(),
					std::string("truncated ") + label + " actual peak luminance grid dimensions");
			if (numRows < kMinActualPeakGrid || numRows > kMaxActualPeakGrid)
				return FailFmt(status, Error::OutOfRangeValue, br.BitsConsumed(),
					"actual peak luminance num_rows %u out of [2, 25]", numRows);
			if (numCols < kMinActualPeakGrid || numCols > kMaxActualPeakGrid)
				return FailFmt(status, Error::OutOfRangeValue, br.BitsConsumed(),
					"actual peak luminance num_cols %u out of [2, 25]", numCols);
			const size_t gridBits = static_cast<size_t>(numRows) * static_cast<size_t>(numCols) * 4u;
			if (!br.SkipBits(gridBits))
				return Fail(status, Error::Truncated, br.BitsConsumed(),
					std::string("truncated ") + label + " actual peak luminance matrix");
			return true;
		}
	}

	const char* ErrorName(Error error)
	{
		switch (error)
		{
		case Error::None: return "ok";
		case Error::NullBuffer: return "null_buffer";
		case Error::Truncated: return "truncated";
		case Error::InvalidCountryCode: return "invalid_country_code";
		case Error::InvalidProviderCode: return "invalid_provider_code";
		case Error::InvalidProviderOrientedCode: return "invalid_provider_oriented_code";
		case Error::InvalidApplicationId: return "invalid_application_id";
		case Error::UnsupportedApplicationVersion: return "unsupported_application_version";
		case Error::InvalidWindowCount: return "invalid_window_count";
		case Error::InvalidBezierAnchorCount: return "invalid_bezier_anchor_count";
		case Error::OutOfRangeValue: return "out_of_range_value";
		default: return "unknown";
		}
	}

	bool ParseT35(const uint8_t* data, size_t size, Hdr10PlusMetadata& out, ParseStatus* status)
	{
		if (!data || size == 0u)
			return Fail(status, Error::NullBuffer, 0u, "null or empty ITU-T T.35 payload");

		BitReader br(data, size);
		if (br.HasOverflow())
			return Fail(status, Error::OutOfRangeValue, 0u, "payload byte size overflows bit counter");

		// 1. ITU-T T.35 / SMPTE ST 2094-40 identification header (56 bits).
		uint32_t countryCode = 0u;
		uint32_t providerCode = 0u;
		uint32_t providerOrientedCode = 0u;
		uint32_t appId = 0u;
		uint32_t appVersion = 0u;
		if (!br.ReadBits(8u, countryCode) ||
			!br.ReadBits(16u, providerCode) ||
			!br.ReadBits(16u, providerOrientedCode) ||
			!br.ReadBits(8u, appId) ||
			!br.ReadBits(8u, appVersion))
		{
			return Fail(status, Error::Truncated, br.BitsConsumed(),
				"truncated SMPTE ST 2094-40 ITU-T T.35 header (requires 7 bytes)");
		}

		if (countryCode != kCountryCode)
			return FailFmt(status, Error::InvalidCountryCode, br.BitsConsumed(),
				"invalid itu_t_t35_country_code 0x%02X (expected 0xB5)", countryCode);
		if (providerCode != kProviderCode)
			return FailFmt(status, Error::InvalidProviderCode, br.BitsConsumed(),
				"invalid itu_t_t35_terminal_provider_code 0x%04X (expected 0x003C)", providerCode);
		if (providerOrientedCode != kProviderOrientedCode)
			return FailFmt(status, Error::InvalidProviderOrientedCode, br.BitsConsumed(),
				"invalid itu_t_t35_terminal_provider_oriented_code 0x%04X (expected 0x0001)", providerOrientedCode);
		if (appId != kApplicationIdentifier)
			return FailFmt(status, Error::InvalidApplicationId, br.BitsConsumed(),
				"invalid application_identifier %u (expected 4)", appId);
		if (appVersion > kMaxApplicationVersion)
			return FailFmt(status, Error::UnsupportedApplicationVersion, br.BitsConsumed(),
				"unsupported application_version %u (expected <= 1)", appVersion);

		// 2. Processing windows: num_windows (u(2), must be in [1, 3]).
		uint32_t numWindows = 0u;
		if (!br.ReadBits(2u, numWindows))
			return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated num_windows");
		if (numWindows < kMinWindows || numWindows > kMaxWindows)
			return FailFmt(status, Error::InvalidWindowCount, br.BitsConsumed(),
				"invalid num_windows %u (expected 1..3)", numWindows);

		// Window 0 is implicitly the full frame. Extra windows (1..numWindows-1) carry 153 geometry bits each:
		// 6x u(16) corners/center + u(8) rotation_angle + 3x u(16) ellipse axes + u(1) overlap_process_option.
		constexpr size_t kExtraWindowGeometryBits = 9u * 16u + 8u + 1u;
		for (uint32_t w = 1u; w < numWindows; ++w)
		{
			if (!br.SkipBits(kExtraWindowGeometryBits))
				return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated processing window geometry");
		}

		// 3. Targeted system display maximum luminance & optional actual peak luminance matrix.
		uint32_t targetMaxLuma = 0u;
		uint32_t targetActualPeakFlag = 0u;
		if (!br.ReadBits(27u, targetMaxLuma) || !br.ReadBits(1u, targetActualPeakFlag))
			return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated targeted system display block");
		if (targetMaxLuma > kMaxTargetLuminanceNits)
			return FailFmt(status, Error::OutOfRangeValue, br.BitsConsumed(),
				"targeted_system_display_maximum_luminance %u exceeds 10000 nits", targetMaxLuma);
		if (targetActualPeakFlag != 0u)
		{
			if (!ReadActualPeakLuminanceGrid(br, "targeted system display", status))
				return false;
		}

		Hdr10PlusMetadata parsed;
		parsed.valid = true;
		parsed.hasIdentification = true;
		parsed.countryCode = countryCode;
		parsed.applicationVersion = appVersion;
		parsed.numWindows = numWindows;
		parsed.targetedSystemDisplayMaximumLuminance = static_cast<double>(targetMaxLuma);
		parsed.targetedSystemDisplayActualPeakLuminanceFlag = targetActualPeakFlag != 0u;

		// 4. Per-window color volume distribution statistics (window 0 retained; all windows validated).
		for (uint32_t w = 0u; w < numWindows; ++w)
		{
			uint32_t maxSclRaw[3] = {};
			uint32_t avgMaxRgbRaw = 0u;
			uint32_t numPercentiles = 0u;
			for (int c = 0; c < 3; ++c)
			{
				if (!br.ReadBits(17u, maxSclRaw[c]))
					return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated maxscl");
				if (maxSclRaw[c] > kMaxSclRaw)
					return FailFmt(status, Error::OutOfRangeValue, br.BitsConsumed(),
						"maxscl raw value %u exceeds 100000", maxSclRaw[c]);
			}
			if (!br.ReadBits(17u, avgMaxRgbRaw))
				return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated average_maxrgb");
			if (avgMaxRgbRaw > kMaxSclRaw)
				return FailFmt(status, Error::OutOfRangeValue, br.BitsConsumed(),
					"average_maxrgb raw value %u exceeds 100000", avgMaxRgbRaw);

			if (!br.ReadBits(4u, numPercentiles))
				return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated num_distribution_maxrgb_percentiles");
			if (numPercentiles > kMaxPercentiles)
				return FailFmt(status, Error::OutOfRangeValue, br.BitsConsumed(),
					"num_distribution_maxrgb_percentiles %u exceeds 15", numPercentiles);

			if (w == 0u)
			{
				for (int c = 0; c < 3; ++c)
				{
					parsed.maxScl[c] = static_cast<double>(maxSclRaw[c]) / kMaxSclScale;
					parsed.sceneMaxNits[c] = parsed.maxScl[c] * kLuminancePeakNits;
				}
				parsed.averageMaxRgb = static_cast<double>(avgMaxRgbRaw) / kMaxSclScale;
				parsed.sceneAvgNits = parsed.averageMaxRgb * kLuminancePeakNits;
				parsed.numPercentiles = numPercentiles;
			}

			for (uint32_t i = 0u; i < numPercentiles; ++i)
			{
				uint32_t pct = 0u;
				uint32_t valRaw = 0u;
				if (!br.ReadBits(7u, pct) || !br.ReadBits(17u, valRaw))
					return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated distribution_maxrgb_percentiles");
				if (pct > kMaxPercentilePercentage)
					return FailFmt(status, Error::OutOfRangeValue, br.BitsConsumed(),
						"distribution_index percentage %u exceeds 100", pct);
				if (valRaw > kMaxSclRaw)
					return FailFmt(status, Error::OutOfRangeValue, br.BitsConsumed(),
						"distribution_values raw %u exceeds 100000", valRaw);
				if (w == 0u)
				{
					parsed.percentilePercentage[i] = pct;
					parsed.percentile[i] = static_cast<double>(valRaw) / kMaxSclScale;
				}
			}

			uint32_t brightRaw = 0u;
			if (!br.ReadBits(10u, brightRaw))
				return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated fraction_bright_pixels");
			if (brightRaw > kMaxFractionBrightPixelsRaw)
				return FailFmt(status, Error::OutOfRangeValue, br.BitsConsumed(),
					"fraction_bright_pixels raw %u exceeds 1000", brightRaw);
			if (w == 0u)
				parsed.fractionBrightPixels = static_cast<double>(brightRaw) / kFractionBrightPixelsScale;
		}

		// 5. Mastering display actual peak luminance flag & optional matrix.
		uint32_t masteringActualPeakFlag = 0u;
		if (!br.ReadBits(1u, masteringActualPeakFlag))
			return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated mastering_display_actual_peak_luminance_flag");
		parsed.masteringDisplayActualPeakLuminanceFlag = masteringActualPeakFlag != 0u;
		if (masteringActualPeakFlag != 0u)
		{
			if (!ReadActualPeakLuminanceGrid(br, "mastering display", status))
				return false;
		}

		// 6. Per-window tone mapping Bezier curve & color saturation mapping.
		for (uint32_t w = 0u; w < numWindows; ++w)
		{
			uint32_t toneMappingFlag = 0u;
			if (!br.ReadBits(1u, toneMappingFlag))
				return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated tone_mapping_flag");
			if (toneMappingFlag != 0u)
			{
				if (targetMaxLuma == 0u)
					return Fail(status, Error::OutOfRangeValue, br.BitsConsumed(),
						"tone_mapping_flag == 1 requires targeted_system_display_maximum_luminance > 0");
				uint32_t kneeXRaw = 0u;
				uint32_t kneeYRaw = 0u;
				uint32_t numAnchors = 0u;
				if (!br.ReadBits(12u, kneeXRaw) || !br.ReadBits(12u, kneeYRaw) || !br.ReadBits(4u, numAnchors))
					return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated tone mapping knee/anchor count");
				if (numAnchors > kMaxBezierAnchors)
					return FailFmt(status, Error::InvalidBezierAnchorCount, br.BitsConsumed(),
						"num_bezier_curve_anchors %u exceeds 15", numAnchors);

				if (w == 0u)
				{
					parsed.toneMapping = true;
					parsed.kneePointX = static_cast<double>(kneeXRaw) / kKneePointScale;
					parsed.kneePointY = static_cast<double>(kneeYRaw) / kKneePointScale;
					parsed.numBezierAnchors = numAnchors;
				}
				for (uint32_t i = 0u; i < numAnchors; ++i)
				{
					uint32_t anchorRaw = 0u;
					if (!br.ReadBits(10u, anchorRaw))
						return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated bezier_curve_anchors");
					if (w == 0u)
						parsed.bezierAnchors[i] = static_cast<double>(anchorRaw) / kBezierAnchorScale;
				}
			}

			uint32_t colorSatFlag = 0u;
			if (!br.ReadBits(1u, colorSatFlag))
				return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated color_saturation_mapping_flag");
			if (colorSatFlag != 0u)
			{
				uint32_t colorSatRaw = 0u;
				if (!br.ReadBits(6u, colorSatRaw))
					return Fail(status, Error::Truncated, br.BitsConsumed(), "truncated color_saturation_weight");
				if (w == 0u)
				{
					parsed.colorSaturationMapping = true;
					parsed.colorSaturationWeight = static_cast<double>(colorSatRaw) / kColorSaturationWeightScale;
				}
			}
		}

		// Commit to `out` only after full bitstream validation succeeds.
		out = parsed;
		if (status)
		{
			status->error = Error::None;
			status->bitsConsumed = br.BitsConsumed();
			status->reason.clear();
		}
		return true;
	}

	bool ValidateMetadata(const Hdr10PlusMetadata& meta, ParseStatus* status)
	{
		if (!meta.valid)
			return Fail(status, Error::OutOfRangeValue, 0u, "metadata valid flag is false");
		if (meta.hasIdentification)
		{
			if (meta.countryCode != kCountryCode)
				return FailFmt(status, Error::InvalidCountryCode, 0u,
					"invalid countryCode 0x%02X (expected 0xB5)", meta.countryCode);
			if (meta.applicationVersion > kMaxApplicationVersion)
				return FailFmt(status, Error::UnsupportedApplicationVersion, 0u,
					"unsupported applicationVersion %u (expected <= 1)", meta.applicationVersion);
		}
		if (meta.numWindows < kMinWindows || meta.numWindows > kMaxWindows)
			return FailFmt(status, Error::InvalidWindowCount, 0u,
				"invalid numWindows %u (expected 1..3)", meta.numWindows);
		if (meta.numPercentiles > kMaxPercentiles)
			return FailFmt(status, Error::OutOfRangeValue, 0u,
				"numPercentiles %u exceeds 15", meta.numPercentiles);
		if (meta.numBezierAnchors > kMaxBezierAnchors)
			return FailFmt(status, Error::InvalidBezierAnchorCount, 0u,
				"numBezierAnchors %u exceeds 15", meta.numBezierAnchors);
		if (!InNitsRange(meta.targetedSystemDisplayMaximumLuminance))
			return Fail(status, Error::OutOfRangeValue, 0u,
				"targetedSystemDisplayMaximumLuminance out of [0, 10000] nits");
		for (int c = 0; c < 3; ++c)
		{
			if (!InUnitRange(meta.maxScl[c]) || !InNitsRange(meta.sceneMaxNits[c]))
				return Fail(status, Error::OutOfRangeValue, 0u, "maxScl / sceneMaxNits out of ST 2094-40 range");
		}
		if (!InUnitRange(meta.averageMaxRgb) || !InNitsRange(meta.sceneAvgNits))
			return Fail(status, Error::OutOfRangeValue, 0u, "averageMaxRgb / sceneAvgNits out of ST 2094-40 range");
		for (uint32_t i = 0u; i < meta.numPercentiles; ++i)
		{
			if (meta.percentilePercentage[i] > kMaxPercentilePercentage || !InUnitRange(meta.percentile[i]))
				return Fail(status, Error::OutOfRangeValue, 0u, "percentile entry out of ST 2094-40 range");
		}
		if (!InUnitRange(meta.fractionBrightPixels))
			return Fail(status, Error::OutOfRangeValue, 0u, "fractionBrightPixels out of [0, 1]");
		if (meta.toneMapping)
		{
			if (!(meta.targetedSystemDisplayMaximumLuminance > 0.0))
				return Fail(status, Error::OutOfRangeValue, 0u,
					"toneMapping requires targetedSystemDisplayMaximumLuminance > 0");
			if (!InUnitRange(meta.kneePointX) || !InUnitRange(meta.kneePointY))
				return Fail(status, Error::OutOfRangeValue, 0u, "kneePointX/Y out of [0, 1]");
			for (uint32_t i = 0u; i < meta.numBezierAnchors; ++i)
			{
				if (!InUnitRange(meta.bezierAnchors[i]))
					return Fail(status, Error::OutOfRangeValue, 0u, "bezierAnchors entry out of [0, 1]");
			}
		}
		if (meta.colorSaturationMapping &&
			(!std::isfinite(meta.colorSaturationWeight) || meta.colorSaturationWeight < 0.0 ||
				meta.colorSaturationWeight > 63.0 / kColorSaturationWeightScale))
		{
			return Fail(status, Error::OutOfRangeValue, 0u, "colorSaturationWeight out of [0, 7.875]");
		}
		if (status)
		{
			status->error = Error::None;
			status->bitsConsumed = 0u;
			status->reason.clear();
		}
		return true;
	}
}
