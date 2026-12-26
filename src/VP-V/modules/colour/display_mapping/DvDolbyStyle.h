#pragma once
/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// "Dolby-style" tone mapping for Dolby Vision content (feat/dv-l8 task 5, 2026-10-24), behind
// the renderer key dv_tone_mapping (libplacebo | dolby_style).
// APPROXIMATION, NOT CERTIFIED, NOT Dolby display management.
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include <VP-V/modules/colour/display_mapping/DvTrimSelection.h>
#include <VP-V/modules/colour/display_mapping/DvHostFidelity.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace DvDolbyStyle
{
	constexpr double kMidAdaptation = 1.0;
	constexpr double kMidCeiling = 0.85;        // the target mid stays below this share of the target range
	constexpr double kMidMinShare = 0.1;        // the source mid is kept inside [10 %, 90 %] of the scene range
	constexpr double kMidMaxShare = 0.9;
	constexpr double kDefaultMidShare = 0.5;    // no L1 average: the scene range's middle (PQ)
	constexpr double kBelowTolerance = 1e-4;    // ICtCp trims: round-trip rounding allowed below black (share of the light)

	// ------------------------------------------------------------------ the curve (PQ 0..1)

	struct Curve
	{
		bool identity = true;
		double sMin = 0.0, sMid = 0.5, sMax = 1.0;   // source anchors (PQ)
		double tMin = 0.0, tMid = 0.5, tMax = 1.0;   // target anchors (PQ)
		double c1 = 0.0, c2 = 1.0, c3 = 0.0;         // y = (c1 + c2 x) / (1 + c3 x) on [sMin, sMax]

		double Core(double x) const { return (c1 + c2 * x) / (1.0 + c3 * x); }
		double Slope(double x) const {
			const double d = 1.0 + c3 * x;
			return (c2 - c1 * c3) / (d * d);
		}
		DvFidelity::ToneCurveParams ToToneCurveParams() const;
		double InverseMap(double y) const;
		double Map(double x) const;
	};

	// The rational through three points (ST 2094-10 Annex B form). False when degenerate.
	bool Solve(double x1, double y1, double x2, double y2, double x3, double y3, double& c1, double& c2, double& c3);

	// The scene curve. sAvg <= 0: unknown (the middle of the scene range). All values PQ 0..1.
	Curve Build(double sMin, double sAvg, double sMax, double tMin, double tMax);

	// T1.4: ITU-R BT.2035 0.05-nit black floor bounds per-scene L1+L3 min_pq against fog/veil crush.
	constexpr double kSceneMinAdaptCeilingNits = 0.05;
	double BoundedSceneMinPq(const VpvDolbyVisionMetadata& dm, const DvFidelity::FrameExtension* ext = nullptr);

	// The curve for a DM and a target (nits).
	Curve ForDm(const VpvDolbyVisionMetadata& dm, double targetMinNits, double targetMaxNits, const DvFidelity::FrameExtension* ext = nullptr, bool sceneMin = false);

	// ------------------------------------------------------------------ ICtCp (BT.2100)

	// Linear BT.2020 RGB (1 = 10000 nits) <-> LMS, and PQ LMS <-> ICtCp (ITU-R BT.2100 Table 7).
	// The ICtCp matrices and 3x3 helpers live in DvMath.h (CF-1 P2); same names, same arithmetic.
	using DvMath::kRgb2020ToLms;
	using DvMath::kLmsToIctcp;
	using DvMath::Mul;
	using DvMath::Invert;

	// RGB -> XYZ of primaries (CIE xy of R, G, B, W): DvMath.h (CF1-FIN MUST 1), same arithmetic.
	using DvMath::RgbToXyz;

	// The output RGB -> LMS matrix (linear, output primaries in, BT.2100 LMS out).
	void OutputToLms(const double red[2], const double green[2], const double blue[2], const double white[2], double m[3][3]);

	// Linear output RGB in nits -> ICtCp (and back).
	void ToIctcp(const double nits[3], const double toLms[3][3], double ictcp[3]);
	void FromIctcp(const double ictcp[3], const double fromLms[3][3], double nits[3]);

	// ------------------------------------------------------------------ trims in ICtCp

	struct IctcpSignal
	{
		DolbyVisionTrims::Signal signal;   // the output signal (PQ or gamma), its peak, kr / kg / kb
		double toLms[3][3] = {};           // output RGB -> LMS
		double fromLms[3][3] = {};         // LMS -> output RGB
	};

	IctcpSignal MakeSignal(const DolbyVisionTrims::Signal& s, const double red[2], const double green[2],
		const double blue[2], const double white[2]);

	// One pixel of the output signal (in place) in ICtCp.
	void ApplyPixelIctcp(double rgb[3], const DvTrimSelection::ExtParams& p, const IctcpSignal& is,
		const Curve* toneCurve = nullptr, bool ictcpHue = false, bool coneSpaceExtendedCarry = true,
		bool peakChannelGuard = true);

	// ------------------------------------------------------------------ mode, status, conditions

	enum class Mode { Libplacebo, DolbyStyle };

	Mode ParseMode(const std::string& value);

	// The fallback's own name: the configured libplacebo curve (it stays in force when Dolby-style cannot run), with
	// the luminance trims only when dv_trims is on: "<curve>" / "<curve> + trims".
	std::string FallbackName(bool trimsOn, const std::string& libplaceboCurve);

	// "DV tone mapping: Dolby-style (approx.)" [+ "; L1 missing -> mid-range fallback"] /
	// "... libplacebo (<curve>)" / "... <curve> [+ trims] (Dolby-style could not run: why)".
	std::string StatusText(Mode requested, bool running, const std::string& libplaceboCurve, const std::string& fallbackReason,
		bool trimsOn = true, bool l1Missing = false);

	// The conditions the grade / the trims assumed, per DV picture: what a later CAM16 stage must
	// NOT compensate again (it compensates only the difference to the real screen and room).
	struct ReferenceConditions
	{
		bool valid = false;                 // a DV picture with DM
		DvTrimSelection::Level trimLevel = DvTrimSelection::Level::None;
		bool trimApplied = false;
		double trimTargetMinNits = 0.0;     // the selected / interpolated trim target
		double trimTargetMaxNits = 0.0;
		double masteringPeakNits = 0.0;     // L6 (else the DM's source range = L0)
		double masteringMinNits = 0.0;
		bool masteringFromL6 = false;
		int sourcePrimaryIndex = -1;        // L9 (-1 = absent)
		uint8_t contentType = 0;            // L11 (0 = absent / default)
		bool referenceMode = false;         // L11 reference-mode flag
		bool dolbyStyleCurve = false;       // true: the Dolby-style curve ran; false: libplacebo's
		std::string curve;                  // "dolby_style" or libplacebo's curve name (e.g. "bt2390")
	};

	ReferenceConditions Conditions(const VpvDolbyVisionMetadata& dm, const DvTrimSelection::Selection& trims,
		bool dolbyStyle, const std::string& curveName, const DvFidelity::FrameExtension* ext = nullptr);
}

// ------------------------------------------------------------------ the libplacebo function
// Only where libplacebo's headers are included (the renderer); the maths above stays pure.
#if defined(LIBPLACEBO_TONE_MAPPING_H_) && defined(LIBPLACEBO_SHADERS_COLORSPACE_H_)
namespace DvDolbyStyle
{
	void MapLut(float* lut, const struct pl_tone_map_params* params);

	// The output transfers the trims stage supports (as the renderer's dv_trims gate).
	bool OutputSupported(enum pl_color_transfer trc);

	// Why the Dolby-style mode cannot run for this picture ("" = it can, or it was not asked for).
	std::string CannotRun(bool wanted, bool calibrationLut, enum pl_color_transfer trc, bool colourStageRuns,
		bool trimsShaderMissing = false);

	// dv_space and the output RGB -> LMS matrix for shaders/DV trims.glsl.
	std::vector<std::pair<const char*, double>> ShaderParameters(bool ictcp, const pl_raw_primaries* prim);

	// Swaps the tone-mapping function for DV pictures and restores the configured one after
	// (a settings re-apply in between is adopted as the new configured function).
	class ToneSwitch
	{
	public:
		void Apply(pl_color_map_params& params, const pl_tone_map_function* want);

		// Live ConfigureRenderParams replaced `params` with a fresh configured baseline: clear the override latch
		// without overwriting `params` (params == nullptr) so a new configured curve equal to the old applied fallback
		// is never missed. When `params != nullptr` (mid-stream resync without a settings rebuild), restore any active
		// override back to the saved configured baseline before clearing the latch.
		void Reset(pl_color_map_params* params = nullptr)
		{
			if (params && m_overridden && params->tone_mapping_function == m_applied)
				params->tone_mapping_function = m_configured;
			m_overridden = false;
		}

	private:
		const pl_tone_map_function* m_configured = nullptr;
		const pl_tone_map_function* m_applied = nullptr;
		bool m_overridden = false;
	};

	// The custom function the renderer sets for DV pictures in Dolby-style mode.
	const pl_tone_map_function& Function();
}
#endif
