// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// colour.appearance: the decision of the CAM16 appearance pass (CF-1 CAM-3). CPU only: it chooses the reference
// white (Lw_ref), resolves the room (RoomLight), packs the uniform block and turns it into the shader's parameter
// list. The host (CoreSegments.inl) only calls Decide() once per frame and hands the result to the S2 segment; the
// shader is shaders\vp_cam16_appearance.glsl.
//
// Reference white (refs/125 s2): the DV trim target's peak when a trim was applied (the picture is graded for it),
// else, for SDR content, 100 nits; else (HDR10, DV without a trim, LLDV) the configured sdr_target_nits; else 100 nits.
// FIX1 SHOULD 1: keyed by the SOURCE content, not the output transfer. An LLDV picture is treated as HDR10 (no DV reference).
// Reference mode (L11): when the picture says it is a reference-mode picture and appearance_honour_l11 is on, the room
// is replaced by the reference room (dim, no veil) and the screen-white step still runs (said in the status, never silent).
//
// General, not fixed: every number comes from the inputs; nothing here names a display, a rate or a resolution.

#include "Cam16Uniforms.h"
#include "RoomLight.h"
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace AppearanceStage
{
	using ParameterList = std::vector<std::pair<const char*, double>>;

	// W4-6.6 (T2#3): exact bit-pattern cache key over all 48 uniform inputs from ShaderParameters + device epoch.
	struct LutCacheKey
	{
		static constexpr size_t kParamCount = 48;
		uint32_t bits[kParamCount] = {};
		uint64_t deviceEpoch = 0;
		bool valid = false;
	};

	struct Inputs
	{
		bool on = false;                       // appearance (the VP-V switch)
		double strength = 1.0;                 // appearance_strength
		RoomLight::Params room;                // appearance_room + the ambient anchors / reflect / cap
		RoomLight::Record record;              // the room_light product (latest sealed)
		bool recordAvailable = false;          // something was published
		bool atCut = false;
		double now = 0.0;                      // monotonic seconds
		double screenWhiteNits = 48.0;         // appearance_screen_white_nits (measured or the placeholder)
		bool screenWhiteMeasured = false;      // appearance_screen_white_measured
		bool trimApplied = false;              // the DV trim ran this frame
		double trimTargetNits = 0.0;           // the trim's display peak
		double sdrTargetNits = 0.0;            // the configured SDR target nits (0 = unknown)
		bool sourceSdr = false;                // FIX1 SHOULD 1: the source picture is SDR (its reference white is 100 nits)
		double trimSaturationGain = 1.0;       // FIX1 SHOULD 2: the trim's largest saturation gain (doc 115 B13 cap)
		double toeKnee = 0.0;                  // FIX1 SHOULD 3: gamma_boost_knee (encoded fraction 0..0.5; 0 = no toe)
		bool signalPq = false;                 // the output transfer is PQ (else a power-law gamma)
		double outputGamma = 2.4;
		bool l11ReferenceMode = false;         // the picture carries the L11 reference-mode flag
		uint8_t l11Whitepoint = 0;             // T2.4: L11 intended whitepoint code (0 = D65/default, 1..15 = 6504+wp*375K)
		bool honourL11 = true;                 // appearance_honour_l11
		double rgbToXyz[9] = {};               // output primaries, white Y = 1 (row-major); BT.709 / D65 until set
		bool calibrationLutBefore = false;     // FIX1 MUST 2: libplacebo applies a calibration LUT before this pass (target.lut)
		bool transferSupported = true; int transferKind = 0; double transferParam = 0.0;   // S2-H2: ExtendedRange::OutputTransfer

		// CF1-FIN MUST 1: the default matrix comes from DvMath (the one home of the primaries maths), not a literal.
		Inputs();
	};

	struct Decision
	{
		bool active = false;                   // the hook runs this frame
		bool l11Ignored = false;               // CAM-4: the L11 reference-mode flag held the room back this frame
		bool lutConflict = false;              // FIX1 MUST 2: off because a calibration LUT runs before it (listed, never silent)
		bool transferUnsupported = false;      // S2-H2: off for unsupported output transfer (listed, never silent)
		double referenceWhiteNits = 100.0;
		double huntGain = 1.0;                 // FIX1 SHOULD 2: the model's own saturation gain this frame
		double huntScale = 1.0;                // the factor on M that keeps trim x Hunt within the cap (1 without a trim)
		Cam16::Cam16Uniforms uniforms = {};
		RoomLight::Resolved room;
		ParameterList parameters;              // the shader's parameters, in a fixed order
		std::string status;                    // one plain-language line for Ctrl+I / Config
	};

	double ReferenceWhite(const Inputs& in);

	// FIX1 SHOULD 3: the output white (Y = 100) is the matrix's white (row sums of RGB to XYZ, white Y = 1).
	void WhiteXyz(const double rgbToXyz[9], double out[3]);

	// FIX1 SHOULD 2 (doc 115 B13): the model's own saturation gain H, measured as the xy chroma gain of a representative
	// colour (linear RGB 0.4 / 0.2 / 0.2 of the output primaries, through the reference side then the screen side).
	double HuntChromaGain(const Cam16::UniformInputs& ui, const double rgbToXyz[9]);

	// FIX1 SHOULD 2: the factor on the shader's M that keeps trim gain x Hunt gain within the larger of the two alone
	// (Cam16::CappedHuntGain). 1 without a trim.
	double HuntScale(bool trimApplied, double trimSaturationGain, double huntGain);

	// Output primaries (xy) -> RGB to XYZ with the white at Y = 1 (row-major [9]): DvMath.h (CF1-FIN MUST 1).
	// false: a y <= 0 or singular primaries, the matrix untouched.
	using DvMath::RgbToXyz;

	void AddSide(ParameterList& p, const char* const names[10], const Cam16::SideUniforms& s);

	// The shader's parameters from a packed block (names match shaders\vp_cam16_appearance.glsl).
	ParameterList ShaderParameters(const Cam16::Cam16Uniforms& u, const Inputs& in, double huntScale = 1.0);

	// One decision per frame. Off: nothing (the status line "appearance: off" is the host's). Never silent otherwise.
	// CF1-G7b: ambient_adapt is replaced only while appearance really acts (the rule the saturation step uses per frame,
	// CF1-FIN SHOULD B). PostLoad forced ambient_adapt off for a configured appearance (replaced); a frame where the pass is
	// not active (strength 0 is never replaced; a calibration LUT before it, a lost shader) gives ambient_adapt back.
	inline bool AmbientAdaptGivenBack(bool replaced, bool appearanceActive) { return replaced && !appearanceActive; }
	inline bool AmbientAdaptOn(bool ambientAdapt, bool replaced, bool appearanceActive)
	{
		return ambientAdapt || AmbientAdaptGivenBack(replaced, appearanceActive);
	}
	// Gate G1 MUST-5: the host's LED intent evaluation runs on the SAVED ambient_adapt (or intent_black / intent_display, or
	// a non-zero LED limit already sent). True while ambient_adapt is given back but none of those runs it: the LED shadow
	// cap's ambient term is then not refreshed (FallbackCatalog::AmbientAdaptLedShadowCapSaved lists it).
	inline bool LedShadowCapUsesSavedAmbient(bool givenBack, bool savedAmbientAdapt, bool intentBlackOn, bool intentDisplay,
		double sentShadowMinimumShare, double sentAmbientBlackNits)
	{
		return givenBack && !savedAmbientAdapt && !intentBlackOn && !intentDisplay &&
			sentShadowMinimumShare == 0.0 && sentAmbientBlackNits == 0.0;
	}

	Decision Decide(const Inputs& in, RoomLight::Smoother& smoother);
}
