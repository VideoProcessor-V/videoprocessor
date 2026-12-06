// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
/*
 * This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 3.
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License along with this program. If not, see < https://www.gnu.org/licenses/>.
 */

#pragma once

// Canonical SMPTE ST 2094-40 (HDR10+) per-frame dynamic metadata struct.
// C++14/17 compatible (no Windows/COM/libplacebo dependencies) so both the LAV file
// side-data bridge (FileSideData::Hdr10PlusMetadata), the raw ITU-T T.35
// bitstream parser (Hdr10PlusParser), SceneDescriptor, and display mapping
// share ONE struct with zero duplicate definitions.

#include <cstdint>

struct Hdr10PlusMetadata
{
	static constexpr uint32_t kMaxWindows = 3;
	static constexpr uint32_t kMaxPercentiles = 15;
	static constexpr uint32_t kMaxBezierAnchors = 15;

	bool valid = false;
	bool hasIdentification = false; // false for legacy LAV GUID without T.35 header
	uint32_t countryCode = 0;        // itu_t_t35_country_code (0xB5 = USA)
	uint32_t applicationVersion = 0; // SMPTE ST 2094-40 application_version (0 or 1)
	uint32_t numWindows = 0;         // 1..3; window 0 (the full frame) is kept
	// Window 0. maxScl / averageMaxRgb are linear light in [0, 1] of 10000 cd/m^2;
	// sceneMaxNits / sceneAvgNits are the corresponding cd/m^2 values.
	double maxScl[3] = {};
	double averageMaxRgb = 0.0;
	double sceneMaxNits[3] = {};
	double sceneAvgNits = 0.0;
	uint32_t numPercentiles = 0;     // <= 15
	uint32_t percentilePercentage[kMaxPercentiles] = {};
	double percentile[kMaxPercentiles] = {}; // linear [0, 1] of 10000 cd/m^2
	double fractionBrightPixels = 0.0;
	bool toneMapping = false;        // tone_mapping_flag
	double kneePointX = 0.0;         // [0, 1]
	double kneePointY = 0.0;         // [0, 1]
	uint32_t numBezierAnchors = 0;   // <= 15
	double bezierAnchors[kMaxBezierAnchors] = {};
	bool colorSaturationMapping = false;
	double colorSaturationWeight = 0.0;
	// Targeted system display maximum luminance (cd/m^2).
	double targetedSystemDisplayMaximumLuminance = 0.0;
	bool targetedSystemDisplayActualPeakLuminanceFlag = false;
	bool masteringDisplayActualPeakLuminanceFlag = false;
};
