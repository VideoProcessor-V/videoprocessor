// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V extended Dolby Vision display-management metadata (L2/L8 trims, L5 active area,
// L6 mastering/CLL, L9/L10 target displays, L11 content hints, DM hold state).
// Subclasses Bill's untouched DolbyVisionTunnelFrameMetadata (IVideoFrameFormatter.h = 0 edits)
// and travels inside Vpv::Capture::PayloadExtension (CapturePayload.h).

#include <video_frame_formatter/IVideoFrameFormatter.h>

#include <cstdint>

struct VpvDolbyVisionMetadata : public DolbyVisionTunnelFrameMetadata
{
	struct Trim
	{
		uint8_t level = 0;              // 2 or 8
		uint8_t targetDisplayIndex = 0; // L8 only (refers to L10 / predefined target)
		uint16_t targetMaxPq = 0;       // L2 only (12-bit PQ code)
		uint16_t slope = 0;
		uint16_t offset = 0;
		uint16_t power = 0;
		uint16_t chromaWeight = 0;
		uint16_t saturationGain = 0;
		int16_t msWeight = 0;
		bool hasMidContrastAndClip = false; // L8 optional
		uint16_t midContrast = 0;
		uint16_t clipTrim = 0;
		bool hasSaturationVector = false;   // L8 optional
		uint8_t saturationVector[6] = {};
		bool hasHueVector = false;          // L8 optional
		uint8_t hueVector[6] = {};
	};
	static constexpr uint8_t kMaxTrims = 8;
	uint8_t trimCount = 0;
	bool trimOverflow = false;
	Trim trims[kMaxTrims] = {};

	// L5 active area: offsets in source pixels from each edge (13-bit fields).
	bool hasActiveArea = false;
	uint16_t activeAreaLeft = 0;
	uint16_t activeAreaRight = 0;
	uint16_t activeAreaTop = 0;
	uint16_t activeAreaBottom = 0;

	// L6 static ST 2086 / CTA-861.3 values carried in the DM.
	bool hasL6 = false;
	uint16_t l6MaxDisplayMasteringLuminance = 0;
	uint16_t l6MinDisplayMasteringLuminance = 0;
	bool hasContentLight = false;
	uint16_t maxCll = 0;
	uint16_t maxFall = 0;

	// L11 content type, white point, reference mode, and picture-mode hints.
	bool hasL11 = false;
	uint8_t l11ContentType = 0;
	uint8_t l11Whitepoint = 0;
	bool l11ReferenceMode = false;
	uint8_t l11Sharpness = 0;
	uint8_t l11NoiseReduction = 0;
	uint8_t l11MpegNoiseReduction = 0;
	uint8_t l11FrameRateConversion = 0;
	uint8_t l11Brightness = 0;
	uint8_t l11Color = 0;
	uint8_t l11Raw[4] = {};

	bool reusedPreviousDm = false;

	// CM v4.0 L9 (source primaries) and L10 (custom target displays).
	struct TargetDisplay
	{
		uint8_t index = 0;
		uint16_t maxPq = 0;
		uint16_t minPq = 0;
		uint8_t primaryIndex = 0;
	};
	static constexpr uint8_t kMaxTargetDisplays = 8;
	uint8_t targetDisplayCount = 0;
	TargetDisplay targetDisplays[kMaxTargetDisplays] = {};
	bool hasL9 = false;
	uint8_t l9SourcePrimaryIndex = 0;

	// Bounded hold of a rejected DM (0 = own, 1 = held, 2 = static-only).
	uint8_t dmHoldPhase = 0;
	uint32_t dmRejectedPictures = 0;

	static VpvDolbyVisionMetadata FromBill(const DolbyVisionTunnelFrameMetadata& base)
	{
		VpvDolbyVisionMetadata out;
		static_cast<DolbyVisionTunnelFrameMetadata&>(out) = base;
		if (base.hasSourcePrimaries)
		{
			out.hasL9 = true;
			out.l9SourcePrimaryIndex = base.sourcePrimaryIndex;
		}
		return out;
	}
};
