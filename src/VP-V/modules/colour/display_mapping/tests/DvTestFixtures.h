/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

// Canonical 12-bit integer RPU test fixture builders shared across DV display-mapping tests
// (P7-22a: eliminates divergent local Dm() / Pq() helpers).
#include <VP-V/modules/colour/display_mapping/DolbyVisionTrims.h>
#include <video_frame_formatter/IVideoFrameFormatter.h>

#include <cmath>
#include <cstdint>
#include <initializer_list>

namespace Tests { namespace DvFixtures
{
	using Trim = DolbyVisionTunnelFrameMetadata::Trim;

	// Exact 12-bit integer RPU PQ code [0, 4095] (std::lround matches Dolby RPU quantization, <= 0.5 code).
	inline uint16_t PqCode12(double nits)
	{
		const long rounded = std::lround(DolbyVisionTrims::PqFromNits(nits) * 4095.0);
		return static_cast<uint16_t>(rounded < 0 ? 0 : (rounded > 4095 ? 4095 : rounded));
	}

	inline Trim MakeL2Trim(uint16_t targetMaxPq, uint16_t slope = 2048)
	{
		Trim t;
		t.level = 2;
		t.targetMaxPq = targetMaxPq;
		t.slope = slope;
		t.offset = 2048;
		t.power = 2048;
		t.chromaWeight = 2048;
		t.saturationGain = 2048;
		return t;
	}

	inline Trim MakeL8Trim(uint8_t targetDisplayIndex, uint16_t slope = 2048)
	{
		Trim t = MakeL2Trim(0, slope);
		t.level = 8;
		t.targetDisplayIndex = targetDisplayIndex;
		return t;
	}

	inline DolbyVisionTunnelFrameMetadata MakeDm(
		std::initializer_list<Trim> trims,
		uint16_t sourceMaxPq = 3696,
		uint16_t sourceMinPq = 62)
	{
		DolbyVisionTunnelFrameMetadata dm;
		dm.valid = true;
		dm.sourceMinPq = sourceMinPq;
		dm.sourceMaxPq = sourceMaxPq;
		for (const Trim& t : trims)
		{
			if (dm.trimCount < DolbyVisionTunnelFrameMetadata::kMaxTrims)
				dm.trims[dm.trimCount++] = t;
		}
		return dm;
	}
} }
