#pragma once
/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// Dolby Vision trims with CM v4.0 Level 8 (feat/dv-l8, 2026-10-24), behind dv_trims.
// NOT Dolby display management and NOT certified (the certified reference is LLDV from the
// Apple TV): the same non-certified approximation as DolbyVisionTrims.h (L2), applied in the
// same stage - in PQ relative to the display peak, AFTER libplacebo's tone mapping
// (PRE_OUTPUT, shaders/DV trims.glsl), following the tone-mapping target nits live.
#include <VP-V/modules/colour/display_mapping/DolbyVisionTrims.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include <VP-V/modules/input/signal/DvSignalLevels.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace DvTrimSelection
{
	using DolbyVisionTrims::Params;
	using DolbyVisionTrims::Signal;
	using Trim = VpvDolbyVisionMetadata::Trim;

	enum class Level { None, L2, L8 };
	// F59: per-scene trim placement latch (gamut table vs older trims pass when gamut table is late; NEVER "no trims").
	enum class Placement { GamutTable, LegacyTrimsPass };

	inline const char* LevelName(Level level)
	{
		return level == Level::L8 ? "L8" : level == Level::L2 ? "L2" : "none";
	}

	constexpr double kSatVectorRange = 0.5;      // byte 0..255 -> gain 0.5..~1.5 (128 = 1)
	constexpr double kHueVectorDegrees = 30.0;   // byte 0..255 -> -30..~+30 degrees (128 = 0)
	constexpr int kHues = 6;                     // R, Y, G, C, B, M
	constexpr double kPi = 3.14159265358979323846;

	// The trim one selection applies: L2's five fields plus L8's optional ones.
	struct ExtParams
	{
		Params base;
		double midContrast = 0.0;
		double clipTrim = 0.0;
		double saturation[kHues] = { 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 };
		double hueDegrees[kHues] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
	};

	// CF-1 FIX1 SHOULD 2 (doc 115 B13): the largest saturation gain the trim can apply.
	double PeakSaturationGain(const ExtParams& p);
	bool HueVectorNeutral(const ExtParams& p);
	bool SatVectorNeutral(const ExtParams& p);
	bool ExtrasNeutral(const ExtParams& p);
	bool Neutral(const ExtParams& p);

	// Every L8 code a transport can corrupt is a 12-bit field (the vectors are bytes).
	bool ValidL8(const Trim& t);
	ExtParams FromL2(const Trim& t);
	ExtParams DecodeL8(const Trim& t);
	ExtParams Lerp(const ExtParams& a, const ExtParams& b, double w);

	// The predefined CM v4.0 target displays VP assumes (12-bit PQ of the target peak; -1 = unknown).
	int PredefinedTargetMaxPq(uint8_t index, bool cmv40 = false);
	DvFidelity::GamutClass PredefinedTargetPrimaries(uint8_t index);

	// The 12-bit PQ peak an L8 block's target refers to (-1 = unknown); `from` names the source.
	int ResolveL8TargetPq(const VpvDolbyVisionMetadata& dm, uint8_t index, const char** from = nullptr, bool cmv40 = false);
	DvFidelity::GamutClass ResolveL8TargetPrimaries(const VpvDolbyVisionMetadata& dm, uint8_t index);

	struct Candidate
	{
		int trimIndex = -1;         // dm.trims[] index
		int targetPq = 0;           // 12-bit PQ code of the target peak
		DvFidelity::GamutClass targetGamut = DvFidelity::GamutClass::Unknown;
		int msWeight = -1;
		ExtParams params;
	};

	struct Selection
	{
		bool apply = false;          // a non-neutral trim was chosen
		Level level = Level::None;   // the level the trim came from
		ExtParams params;
		int lowerIndex = -1;         // dm.trims[] index at or below the display (-1 none)
		int upperIndex = -1;         // dm.trims[] index at or above the display
		double weight = 0.0;         // toward upper (0 = lower only)
		double displayPq = 0.0;      // 12-bit PQ code of the display peak
		double targetMaxNits = 0.0;  // W23-DV-H1: authored target peak nits of the chosen/interpolated trim
		int msWeight = -1;
		bool l8FromExtension = false;
		bool l8Cmv40 = false;        // dv_l8_targets
		int l8Present = 0;           // valid L8 blocks in the DM
		int l8Unresolved = 0;        // ... of which the target is unknown (skipped)
		int firstUnresolvedIndex = -1;
		bool l8CoveredWorse = false; // usable L8 present, but L2's targets cover the display better
		bool sceneStartedOnLateTableFallback = false; // F59: latched per scene so placement never jumps mid-scene
		Placement placement = Placement::GamutTable;  // F59: GamutTable vs LegacyTrimsPass (never suppresses trims)
		const char* reason = "";
	};

	// GEM-016 (Gemini colour-dv-hdr PERF-6, as written): the candidates on the stack, Candidate[kMaxCandidates]
	// (no heap vector per level per frame). Same order, same contents.
	struct CandidateList
	{
		static constexpr int kMaxCandidates =
			DvFidelity::FrameExtension::kMaxL8Trims > VpvDolbyVisionMetadata::kMaxTrims
			? DvFidelity::FrameExtension::kMaxL8Trims
			: VpvDolbyVisionMetadata::kMaxTrims;
		Candidate items[kMaxCandidates];
		int count = 0;
		void push_back(const Candidate& c)
		{
			if (count < kMaxCandidates)
				items[count++] = c;
		}
		size_t size() const { return static_cast<size_t>(count); }
		bool empty() const { return count == 0; }
		const Candidate& operator[](int k) const { return items[k]; }
		const Candidate* begin() const { return items; }
		const Candidate* end() const { return items + count; }
	};

	// The usable trims of one level, in DM order (Level::L8 prefers dedicated ext->l8Trims[] so L2 never crowds out L8, T1.3).
	CandidateList Candidates(const VpvDolbyVisionMetadata& dm, Level level,
		int* l8Present = nullptr, int* l8Unresolved = nullptr, int* firstUnresolved = nullptr,
		const DvFidelity::FrameExtension* ext = nullptr, const DvFidelity::Switches* sw = nullptr);

	// How well a level's targets cover the display (12-bit PQ codes).
	double Coverage(const CandidateList& cands, double displayPq);

	// L2's rule over one level's candidates (identical to DolbyVisionTrims::Select for L2).
	void SelectAmong(const VpvDolbyVisionMetadata& dm, const CandidateList& cands, Selection& s,
		DvFidelity::GamutClass displayGamut = DvFidelity::GamutClass::Unknown);

	// The trim for a display peak in nits (the tone-mapping target, > 0): L8, else L2, else none.
	Selection Select(const VpvDolbyVisionMetadata& dm, double displayPeakNits,
		DvFidelity::GamutClass displayGamut = DvFidelity::GamutClass::Unknown,
		const DvFidelity::FrameExtension* ext = nullptr, const DvFidelity::Switches* sw = nullptr,
		bool sceneStartedOnLateTableFallback = false);

	// ------------------------------------------------------------------ the pixel

	// v + mc (v - 1/2) 4 v (1 - v) on 0..1 (outside: unchanged).
	double MidContrast(double v, double mc);
	// v + ct u^2 (1 - u), u = (v - 1/2) / (1/2) clamped to 0..1.
	double ClipTrim(double v, double ct);
	// L2's curve, then (L8) the mid-contrast and clip bends on the in-range part.
	double Curve(double t, const ExtParams& p, double fadeT);
	// The hue-centre weights of a chroma vector (L - Y): hue in the RGB hexagon, R = 0..300 degrees.
	bool HueOf(const double C[3], double& x, double& y, double& degrees);
	double HueInterp(const double v[kHues], double degrees);
	// One pixel of the output signal (r, g, b in place).
	void ApplyPixel(double rgb[3], const ExtParams& p, const Signal& s, bool wtwExcessGamutCap = true, bool peakChannelGuard = true);

	// ------------------------------------------------------------------ status and shader

	// "DV trims: L8" / "DV trims: L2" / "DV trims: none" (the Ctrl+I / status words).
	std::string StatusText(bool enabled, const Selection& s);
	std::string Describe(const Selection& s);
	void AppendShaderParameters(const ExtParams& p, std::vector<std::pair<const char*, double>>& out);
	std::vector<std::pair<const char*, double>> ShaderParameters(const ExtParams& p);
}
