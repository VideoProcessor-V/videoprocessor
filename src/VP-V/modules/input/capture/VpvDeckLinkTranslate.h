// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <blackmagic_decklink/BlackMagicDeckLinkTranslate.h>

#include <string>

struct VpvDeckLinkCaptureFormatPreferences : public DeckLinkCaptureFormatPreferences
{
	enum class YCbCr12Capture { Rgb12, V210, Off };
	YCbCr12Capture ycbcr12 = YCbCr12Capture::V210;
};

bool DeckLinkIsYCbCr12(BMDDetectedVideoInputFormatFlags flags);
BMDDetectedVideoInputFormatFlags DeckLinkYCbCr12AsRgb12(BMDDetectedVideoInputFormatFlags flags);
BMDDetectedVideoInputFormatFlags DeckLinkYCbCr12AsV210(BMDDetectedVideoInputFormatFlags flags);
bool ParseDeckLinkYCbCr12Capture(
	const std::string& value,
	VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture& choice);
bool ReadDeckLinkYCbCr12Preference(
	const ConfigFile& config,
	VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture& choice,
	std::string& error);
bool ReadVpvDeckLinkCaptureFormatPreferences(
	const ConfigFile& config,
	VpvDeckLinkCaptureFormatPreferences& preferences,
	std::string& error);
void SetActiveDeckLinkYCbCr12Capture(VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture choice) noexcept;
VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture ActiveDeckLinkYCbCr12Capture() noexcept;
const char* DeckLinkYCbCr12CaptureName(VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture choice) noexcept;

bool DeckLinkRateIs625Family(double frameRateHz);
bool DeckLinkModeTableFrameRate(
	BMDDisplayMode displayMode,
	BMDTimeValue& frameDuration,
	BMDTimeScale& timeScale);
DisplayModeSharedPtr TranslateDeckLinkDisplayMode(
	BMDDisplayMode displayMode,
	long width,
	long height,
	BMDTimeValue frameDuration,
	BMDTimeScale timeScale,
	BMDFieldDominance dominance);
DisplayModeSharedPtr TranslateDeckLinkDisplayMode(IDeckLinkDisplayMode* mode);
ColorSpace Translate(
	BMDColorspace colorSpace,
	uint32_t verticalLines,
	bool captureDisplayFixes,
	double frameRateHz = 0.0,
	bool* rec601OnOtherRaster = nullptr);
