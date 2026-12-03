// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ColorSpace.h>

// Hunt 2 (08 #4): colour mapping for capture sources flagged BT.601 at any
// picture height. The flag decides the matrix (BT.601); the line count only
// picks between the two BT.601 entries, which differ in their primaries:
// 576/625 lines -> REC_601_625 (EBU), every other height -> REC_601_525
// (SMPTE 170M, the colorimetry HDMI's AVI InfoFrame names for C = 01, so an
// HD source declaring "SMPTE 170M / BT.601" keeps the standard it declared).
// Integration 2026-10-17: rasters other than 480/486/525 and 576/625 choose
// the entry from the measured frame-rate family (25 Hz family -> 625, every
// other rate or no rate -> 525), the same rule DeckLink's Translate uses.
ColorSpace Rec601ColorSpace(unsigned int activeLines, double frameRateHz = 0.0);

// True for an integral rate that is a multiple of 25 but not of 24 or 30
// (25, 50, 100 Hz ...). 1000/1001 rates, 0 and NaN are not.
bool RateIs625Family(double frameRateHz);

// CTA-861 AVI InfoFrame colorimetry: C (data byte 2, bits 7:6) and EC (data
// byte 3, bits 6:4, read when C = 11).
enum class AviColorimetry
{
	NoData,   // C = 00: the CTA-861 default applies (SD: BT.601, HD: BT.709)
	Bt601,    // SMPTE 170M, xvYCC601, sYCC601, opYCC601
	Bt709,    // BT.709, xvYCC709
	Bt2020,   // BT.2020 (constant or non-constant luminance)
	Other,    // opRGB, reserved values
};
AviColorimetry DecodeAviColorimetry(unsigned int c, unsigned int ec);
