// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#pragma warning(disable : 26812)  // class enum over class in BM API

#include <atomic>
#include <stdexcept>

#include <DeckLinkAPI_h.h>

#include <VP-V/modules/input/capture/VpvDeckLinkTranslate.h>
#include <VP-V/modules/input/signal/CaptureColorimetry.h>

namespace
{
	DisplayMode::FieldOrder TranslateFieldOrder(BMDFieldDominance dominance)
	{
		return dominance == bmdUpperFieldFirst ? DisplayMode::FieldOrder::TopFirst :
			dominance == bmdLowerFieldFirst ? DisplayMode::FieldOrder::BottomFirst :
			DisplayMode::FieldOrder::Unknown;
	}
}

bool ParseDeckLinkYCbCr12Capture(
	const std::string& value,
	VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture& choice)
{
	using Choice = VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture;
	const std::string normalized = ConfigFile::NormalizeName(value);
	if (normalized == "auto")
		choice = VpvDeckLinkCaptureFormatPreferences{}.ycbcr12;   // bug hunt 2: v210
	else if (normalized == "v210")
		choice = Choice::V210;
	else if (normalized == "rgb12")
		choice = Choice::Rgb12;
	else if (normalized == "off")
		choice = Choice::Off;
	else
		return false;
	return true;
}

bool DeckLinkIsYCbCr12(BMDDetectedVideoInputFormatFlags flags)
{
	return (flags & bmdDetectedVideoInputYCbCr422) && (flags & bmdDetectedVideoInput12BitDepth) &&
		!(flags & bmdDetectedVideoInputRGB444);
}

BMDDetectedVideoInputFormatFlags DeckLinkYCbCr12AsRgb12(BMDDetectedVideoInputFormatFlags flags)
{
	if (!DeckLinkIsYCbCr12(flags))
		return flags;
	return static_cast<BMDDetectedVideoInputFormatFlags>(
		(flags & ~bmdDetectedVideoInputYCbCr422) | bmdDetectedVideoInputRGB444);
}

BMDDetectedVideoInputFormatFlags DeckLinkYCbCr12AsV210(BMDDetectedVideoInputFormatFlags flags)
{
	if (!DeckLinkIsYCbCr12(flags))
		return flags;
	return static_cast<BMDDetectedVideoInputFormatFlags>(
		(flags & ~bmdDetectedVideoInput12BitDepth) | bmdDetectedVideoInput10BitDepth);
}

bool DeckLinkRateIs625Family(double frameRateHz)
{
	// One classifier for both capture cards (CaptureColorimetry.cpp).
	return RateIs625Family(frameRateHz);
}

bool DeckLinkModeTableFrameRate(
	BMDDisplayMode displayMode,
	BMDTimeValue& frameDuration,
	BMDTimeScale& timeScale)
{
	// audit 2026-10-16: exact table rationals for DCI 29.97 (30000/1001) and DCI 60 (60000/1000),
	// falling back to Bill's untouched Translate(displayMode) table for every other known mode.
	if (displayMode == bmdMode4kDCI2997)
	{
		frameDuration = 1001;
		timeScale = 30000;
		return true;
	}
	if (displayMode == bmdMode4kDCI60)
	{
		frameDuration = 1000;
		timeScale = 60000;
		return true;
	}
	try
	{
		const DisplayModeSharedPtr mode = Translate(displayMode);
		if (!mode)
			return false;
		frameDuration = static_cast<BMDTimeValue>(mode->FrameDuration());
		timeScale = static_cast<BMDTimeScale>(mode->TimeScale());
		return true;
	}
	catch (const std::exception&)
	{
		return false;
	}
}

DisplayModeSharedPtr TranslateDeckLinkDisplayMode(
	BMDDisplayMode displayMode,
	long width,
	long height,
	BMDTimeValue frameDuration,
	BMDTimeScale timeScale,
	BMDFieldDominance dominance)
{
	// audit 2026-10-16: the table stays authoritative for the modes it knows
	// (exact rationals); any other mode is built from what the card reports
	// instead of throwing, so a new card or SDK mode does not stall capture.
	if (displayMode == bmdMode4kDCI2997)
	{
		return std::make_shared<DisplayMode>(
			4096U, 2160U, false, 30000U, 1001U, TranslateFieldOrder(dominance));
	}
	if (displayMode == bmdMode4kDCI60)
	{
		return std::make_shared<DisplayMode>(
			4096U, 2160U, false, 60000U, 1000U, TranslateFieldOrder(dominance));
	}
	BMDTimeValue tableDuration = 0;
	BMDTimeScale tableScale = 0;
	if (DeckLinkModeTableFrameRate(displayMode, tableDuration, tableScale))
		return Translate(displayMode, dominance);

	if (width <= 0 || height <= 0 || frameDuration <= 0 || timeScale <= 0 ||
		frameDuration > 0xFFFFFFFFLL || timeScale > 0xFFFFFFFFLL)
		throw std::runtime_error("DeckLink display mode is not in the mode table and reports no usable geometry/frame rate");

	// Interlaced modes report the frame (two-field) rate, as the table does.
	const bool interlaced =
		dominance == bmdUpperFieldFirst || dominance == bmdLowerFieldFirst;
	return std::make_shared<DisplayMode>(
		static_cast<unsigned int>(width),
		static_cast<unsigned int>(height),
		interlaced,
		static_cast<unsigned int>(timeScale),
		static_cast<unsigned int>(frameDuration),
		TranslateFieldOrder(dominance));
}

bool ReadDeckLinkYCbCr12Preference(
	const ConfigFile& config,
	VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture& choice,
	std::string& error)
{
	std::string ycc12;
	if (!config.TryGetString("decklink", "ycbcr_12bit_capture", ycc12))
		return true;
	if (!ParseDeckLinkYCbCr12Capture(ycc12, choice))
	{
		error = "Invalid [decklink] ycbcr_12bit_capture='" + ycc12 + "'";
		return false;
	}
	return true;
}

bool ReadVpvDeckLinkCaptureFormatPreferences(
	const ConfigFile& config,
	VpvDeckLinkCaptureFormatPreferences& preferences,
	std::string& error)
{
	preferences = {};
	error.clear();
	if (!ReadDeckLinkYCbCr12Preference(config, preferences.ycbcr12, error))
		return false;
	return ReadDeckLinkCaptureFormatPreferences(config, preferences, error);
}

namespace
{
	std::atomic<int> g_activeDeckLinkYCbCr12Capture{
		static_cast<int>(VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture::V210)
	};
}

void SetActiveDeckLinkYCbCr12Capture(VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture choice) noexcept
{
	g_activeDeckLinkYCbCr12Capture.store(static_cast<int>(choice), std::memory_order_release);
}

VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture ActiveDeckLinkYCbCr12Capture() noexcept
{
	return static_cast<VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture>(
		g_activeDeckLinkYCbCr12Capture.load(std::memory_order_acquire));
}

const char* DeckLinkYCbCr12CaptureName(VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture choice) noexcept
{
	switch (choice)
	{
	case VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture::Rgb12: return "rgb12";
	case VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture::Off: return "off";
	case VpvDeckLinkCaptureFormatPreferences::YCbCr12Capture::V210:
	default: return "v210";
	}
}

ColorSpace Translate(
	BMDColorspace colorSpace,
	uint32_t verticalLines,
	bool captureDisplayFixes,
	double frameRateHz,
	bool* rec601OnOtherRaster)
{
	if (rec601OnOtherRaster)
		*rec601OnOtherRaster = false;

	switch (colorSpace)
	{
	case bmdColorspaceRec601:
		if (!captureDisplayFixes)
		{
			if (verticalLines == 486)
				return ColorSpace::UNKNOWN;
			if (verticalLines == 525)
				return ColorSpace::REC_601_525;
			if (verticalLines == 576)
				return ColorSpace::REC_601_576;
			if (verticalLines == 625)
				return ColorSpace::REC_601_625;
		}
		else
		{
			if (verticalLines == 486 || verticalLines == 480 || verticalLines == 525)
				return ColorSpace::REC_601_525;
			if (verticalLines == 576 || verticalLines == 625)
				return ColorSpace::REC_601_625;
		}

		if (rec601OnOtherRaster)
			*rec601OnOtherRaster = true;
		return DeckLinkRateIs625Family(frameRateHz) ?
			ColorSpace::REC_601_625 : ColorSpace::REC_601_525;

	case bmdColorspaceRec709:
		return ColorSpace::REC_709;

	case bmdColorspaceRec2020:
		return ColorSpace::BT_2020;
	}

	throw std::runtime_error("Failed to translate ColorSpace");
}

DisplayModeSharedPtr TranslateDeckLinkDisplayMode(IDeckLinkDisplayMode* mode)
{
	if (!mode)
		throw std::runtime_error("No DeckLink display mode");
	BMDTimeValue frameDuration = 0;
	BMDTimeScale timeScale = 0;
	if (mode->GetFrameRate(&frameDuration, &timeScale) != S_OK)
		frameDuration = timeScale = 0;
	return TranslateDeckLinkDisplayMode(
		mode->GetDisplayMode(),
		mode->GetWidth(),
		mode->GetHeight(),
		frameDuration,
		timeScale,
		mode->GetFieldDominance());
}
