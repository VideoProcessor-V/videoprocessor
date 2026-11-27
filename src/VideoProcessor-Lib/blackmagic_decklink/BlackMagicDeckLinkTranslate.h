/*
 * Copyright(C) 2021 Dennis Fleurbaaij <mail@dennisfleurbaaij.com>
 *
 * This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 3.
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License along with this program. If not, see < https://www.gnu.org/licenses/>.
 */

#pragma once


#include <DeckLinkAPI_h.h>

#include <ColorFormat.h>
#include <BitDepth.h>
#include <VideoFrameEncoding.h>
#include <EOTF.h>
#include <ColorSpace.h>
#include <DisplayMode.h>
#include <ConfigFile.h>

#include <functional>
#include <string>


struct DeckLinkCaptureFormatPreferences
{
	BMDPixelFormat rgb8 = bmdFormat8BitARGB;
	BMDPixelFormat rgb10 = bmdFormat10BitRGB;
	BMDPixelFormat rgb12 = bmdFormat12BitRGB;
	enum class YCbCr12Capture { Rgb12, V210, Off };
	YCbCr12Capture ycbcr12 = YCbCr12Capture::V210;
};

bool DeckLinkIsYCbCr12(BMDDetectedVideoInputFormatFlags flags);
BMDDetectedVideoInputFormatFlags DeckLinkYCbCr12AsRgb12(BMDDetectedVideoInputFormatFlags flags);
BMDDetectedVideoInputFormatFlags DeckLinkYCbCr12AsV210(BMDDetectedVideoInputFormatFlags flags);
bool ParseDeckLinkYCbCr12Capture(const std::string& value, DeckLinkCaptureFormatPreferences::YCbCr12Capture& choice);
bool ReadDeckLinkYCbCr12Preference(const ConfigFile& config,
	DeckLinkCaptureFormatPreferences::YCbCr12Capture& choice, std::string& error);

bool ReadDeckLinkCaptureFormatPreferences(const ConfigFile& config,
	DeckLinkCaptureFormatPreferences& preferences, std::string& error);

BMDPixelFormat CanonicalDeckLinkCapturePixelFormat(
	BMDDetectedVideoInputFormatFlags detectedSignalFlags);

BMDPixelFormat PreferredDeckLinkCapturePixelFormat(
	BMDDetectedVideoInputFormatFlags detectedSignalFlags,
	const DeckLinkCaptureFormatPreferences& preferences);

BMDPixelFormat ResolveDeckLinkCapturePixelFormat(
	BMDDetectedVideoInputFormatFlags detectedSignalFlags,
	const DeckLinkCaptureFormatPreferences& preferences,
	const std::function<bool(BMDPixelFormat)>& isSupported,
	bool& usedFallback);

const char* DeckLinkPixelFormatName(BMDPixelFormat pixelFormat);


ColorFormat TranslateColorFormat(BMDDetectedVideoInputFormatFlags detectedVideoInputFormatFlagsValue);

BitDepth TranslateBithDepth(BMDDetectedVideoInputFormatFlags detectedVideoInputFormatFlagsValue);

VideoFrameEncoding Translate(BMDPixelFormat, ColorSpace);

EOTF TranslateEOTF(LONGLONG electroOpticalTransferFuncValue, bool* reserved = nullptr);
bool DeckLinkRateIs625Family(double frameRateHz);
ColorSpace Translate(BMDColorspace, uint32_t verticalLines, bool captureDisplayFixes = true,
	double frameRateHz = 0.0, bool* rec601OnOtherRaster = nullptr);

DisplayModeSharedPtr Translate(BMDDisplayMode, BMDFieldDominance dominance=bmdUnknownFieldDominance);

double FPS(BMDDisplayMode displayMode);
bool DeckLinkModeTableFrameRate(BMDDisplayMode displayMode, BMDTimeValue& frameDuration, BMDTimeScale& timeScale);
DisplayModeSharedPtr TranslateDeckLinkDisplayMode(BMDDisplayMode displayMode,
	long width, long height, BMDTimeValue frameDuration, BMDTimeScale timeScale, BMDFieldDominance dominance);
DisplayModeSharedPtr TranslateDeckLinkDisplayMode(IDeckLinkDisplayMode* mode);
