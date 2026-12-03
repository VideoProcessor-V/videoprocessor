#pragma once
/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// colour.dm_curve helpers (CF-1 P4, plan-CF-dv-display-mapping P4).
//
//   1. Contrast recovery for DV pictures follows the NEED, never a private estimate: the one P14 read API
//      (SourceIdentity::QualityView / ContrastRecoveryActive) decides whether the picture needs libplacebo's
//      local contrast recovery.
//   2. The tone LUT size libplacebo bakes for the curve is CHOSEN FROM A MEASUREMENT: the linear interpolation of a
//      LUT of N samples against the analytic curve, evaluated on every 12-bit I code of the scene range, in 12-bit
//      output codes.
#include <VP-V/modules/colour/display_mapping/DvDolbyStyle.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>

#include <cstddef>
#include <string>
#include <vector>

namespace DmCurve
{
	constexpr int kCodeBits = 12;                                      // the display precision the error is stated in
	constexpr double kCodeScale = (1 << kCodeBits) - 1;                // 4095: PQ 0..1 -> 12-bit code
	constexpr double kMaxErrorCodes = 0.25;                            // LUT interpolation budget (12-bit codes)

	// The LUT size ladder tried in ascending order (libplacebo's default is 256).
	const std::vector<size_t>& Candidates();

	// libplacebo bakes lut[i] = f(lutMin + (lutMax - lutMin) * i / (size - 1)) and the shader interpolates linearly.
	// Returns the largest |interpolated - analytic| over all 12-bit codes inside the scene range, in 12-bit codes.
	double LutInterpolationError(const DvDolbyStyle::Curve& c, size_t size);

	struct LutChoice
	{
		size_t size = 0;           // 0 = nothing measured (identity curve or no scene range): leave libplacebo's size
		double errorCodes = 0.0;   // measured error at `size`
		bool withinBudget = true;  // false: even the largest candidate missed the budget (reported, never silent)
	};

	LutChoice ChooseLutSize(const DvDolbyStyle::Curve& c, double maxErrorCodes = kMaxErrorCodes);

	// ---- contrast recovery from the need --------------------------------------------------------------------------
	constexpr int kMsWeightUnspecified = -1;
	constexpr int kMsWeightNeutral = 2048;
	constexpr int kMsWeightMax = 4095;
	inline bool ValidMsWeight(int msWeight) { return msWeight >= 0 && msWeight <= kMsWeightMax; }

	struct Recovery
	{
		double value = 0.0;           // the contrast_recovery to give libplacebo for this DV picture
		bool needed = true;           // the need product says the picture benefits
		std::string status;           // "" = nothing to report; else the visible classical-quality wording
	};

	// `configured` is the profile's contrast_recovery (libplacebo's own value). The need comes only from the view
	// (R2-FIX-DVFID H5: authoritative). A valid ms_weight (dv_ms_weight on only) may then only LOWER the value
	// (DvFidelity::ScaleContrastRecovery), never raise it.
	Recovery RecoveryFromNeed(const SourceIdentity::QualityView& view, double configured, int msWeight = kMsWeightUnspecified);
}

#if defined(LIBPLACEBO_TONE_MAPPING_H_) && defined(LIBPLACEBO_SHADERS_COLORSPACE_H_)
namespace DmCurve
{
	// Applies the measured LUT size and the need-driven recovery to the shared colour-map parameters for DV pictures in
	// Dolby-style mode, and restores the configured values otherwise (same adopt-a-re-apply rule as DvDolbyStyle::ToneSwitch).
	class MapSwitch
	{
	public:
		void Apply(pl_color_map_params& params, bool active, size_t lutSize, bool setRecovery, double recovery);

		// Live ConfigureRenderParams replaced `params` with a fresh configured baseline: clear the override latch
		// without overwriting `params` (params == nullptr) so a new configured value equal to the old applied override
		// is never missed. When `params != nullptr` (mid-stream resync without a settings rebuild), restore any active
		// override back to the saved configured baseline before clearing the latch.
		void Reset(pl_color_map_params* params = nullptr)
		{
			if (params && m_overridden)
			{
				if (params->lut_size == m_appliedLut)
					params->lut_size = m_configuredLut;
				if (params->contrast_recovery == m_appliedRecovery)
					params->contrast_recovery = m_configuredRecovery;
			}
			m_overridden = false;
		}

		// The profile's own contrast_recovery: the stored one while our override is in place, else the live one.
		float ConfiguredRecovery(const pl_color_map_params& params) const;

	private:
		decltype(pl_color_map_params::lut_size) m_configuredLut = 0, m_appliedLut = 0;
		decltype(pl_color_map_params::contrast_recovery) m_configuredRecovery = 0, m_appliedRecovery = 0;
		bool m_overridden = false;
	};
}
#endif
