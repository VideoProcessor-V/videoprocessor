// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// colour.appearance: the uniform block of the CAM16 appearance pass, packed from the viewing
// conditions once per settings or room step (never per pixel). CPU only; the shader (CAM-3) reads
// this layout. All floats, 16-byte rows, so the same bytes can feed a std140 uniform block.

#include "Cam16.h"

namespace Cam16
{
	// One side of the model (reference or screen), the per-condition constants the shader needs.
	struct SideUniforms
	{
		float dc[3];      // adaptation gain per CAT16 channel
		float fl;         // luminance-level adaptation factor
		float nbb;        // background induction (= Ncb)
		float aw;         // achromatic response of the white
		float cz;         // c * z (J exponent)
		float nc;         // chromatic induction of the surround
		float n;          // Yb / Yw
		float tFactor;    // (1.64 - 0.29^n)^0.73
		float flQuarter;  // FL^0.25
		float pad;
	};

	struct Cam16Uniforms
	{
		SideUniforms reference;
		SideUniforms screen;
		float strength;   // 0 = identity, 1 = full model
		float veil;       // screen-side flare as a fraction of the screen white (0 in reference mode)
		float screenWhiteNits;
		float referenceWhiteNits;
	};
	static_assert(sizeof(SideUniforms) == 48, "SideUniforms rows are 16 bytes");
	static_assert(sizeof(Cam16Uniforms) == 112, "Cam16Uniforms rows are 16 bytes");

	struct UniformInputs
	{
		double referenceWhiteNits = 100.0;  // Lw_ref
		double screenWhiteNits = 100.0;     // Lw_screen (measured or the placeholder)
		Surround referenceSurround = kSurroundDim;   // reference mode is DIM, fixed
		Surround screenSurround = kSurroundDark;     // from the room (interpolated by the caller)
		double veilNits = 0.0;              // room light reflected by the screen, cd/m2
		double strength = 1.0;
		double adaptingFraction = 0.2;      // La = adaptingFraction x Lw (CIE usual: 20 % grey background)
		double backgroundY = 20.0;
		double whiteXyz[3] = { 95.047, 100.0, 108.883 };   // FIX1 SHOULD 3: the output white (Y = 100), from the target primaries
		bool hasReferenceWhiteXyz = false;
		double referenceWhiteXyz[3] = { 95.047, 100.0, 108.883 };   // T2.4: L11 intended reference whitepoint
	};

	SideUniforms PackSide(const Prepared& p);

	Conditions MakeConditions(double whiteNits, const Surround& surround, double adaptingFraction, double backgroundY);

	// FIX1 SHOULD 3: the same, adapted to the output's own white (not a fixed D65).
	Conditions MakeConditions(double whiteNits, const Surround& surround, double adaptingFraction, double backgroundY,
		const double whiteXyz[3]);

	// The two viewing conditions of one frame: the reference side, and the screen side with the flare in its adapting field
	// (FIX1 MUST 5). PackUniforms and the trim x Hunt cap (FIX1 SHOULD 2) use the same two.
	Conditions ReferenceConditions(const UniformInputs& in);
	Conditions ScreenConditions(const UniformInputs& in);

	// FIX1 MUST 5 (refs/125 s4: the veil enters the SCREEN side as flare on the inverse). The flare is part of the screen
	// viewing conditions (the eye adapts to the screen light plus the reflected room light), and the displayed light is
	// brought down by a flare TOE, never a subtract-and-clip: g(o) = o (o + f) / (o + 2 f), normalised so g(u) = u
	// (u = upper: 1.0 for SDR, 10000 / referenceWhiteNits for ST.2084 PQ).
	// For o >> f, g(o) + f ~ o (the seen light keeps the intended contrast); near black g has slope 1/2 and reaches 0 only
	// at 0, so every displayed level stays distinct (no shadow crush, low-level grain kept). Monotonic on [0, u] with
	// 0 < g(o) < o < g(o) + f on (0, u); f = 0 is the identity. The shader's ap_flare (shaders/vp_cam16_appearance.glsl) is
	// this function, per channel.
	double FlareToDisplayed(double o, double f, double upper = 1.0);

	Cam16Uniforms PackUniforms(const UniformInputs& in);
}
