// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V Dolby Vision fidelity host helpers (libplacebo-facing; R2-FIX-DVFID: each behaviour behind its own switch, all
// off = the base). Declaration-only header; all bodies and their documentation live in DvHostFidelity.cpp.
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>
#include <libplacebo/colorspace.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/colorspace.h>
#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace DvHostFidelity
{
	struct FrameState
	{
		bool authoritativeDvL1 = false, lastFrameSceneRefresh = false, hasSceneRefreshSequence = false;
		uint64_t lastSceneRefreshSequence = 0;
		pl_peak_detect_params peakDetectScratch = {};
		bool haveLastReset = false; std::chrono::steady_clock::time_point lastReset; uint64_t resets = 0, resetsSuppressed = 0;   // M2
		bool heldByTemporal = false, l5Used = false; int l9Unusable = -1, l9Index = -1; const char* l9Applied = nullptr;   // M3 / M1 / L9 status
	};

	struct ColorMapSwitchState
	{
		enum pl_hdr_metadata_type configuredMeta = PL_HDR_METADATA_ANY;
		enum pl_hdr_metadata_type appliedMeta = PL_HDR_METADATA_ANY;
		bool metaOverridden = false;
		bool configuredDynamicTarget = true;
		bool appliedDynamicTarget = false;
		float configuredFilmStrength = 0.3f;
		float appliedFilmStrength = 0.0f;
		bool dolbyOverridden = false, filmStrengthZeroWithRecovery = false;
	};

	struct FrameInputs
	{
		const DolbyVisionTunnelFrameMetadata* dm = nullptr; const DvFidelity::FrameExtension* ext = nullptr; DvFidelity::Switches switches;
		bool dolbyStyleWanted = false, isFreshFrame = true, temporalActive = false; uint64_t sourceSequence = 0; pl_renderer processingRenderer = nullptr;
	};
	constexpr double kSceneResetMinSeconds = 0.5;   // M2 rate guard

	DvFidelity::GamutClass GamutFromPlPrimaries(enum pl_color_primaries prim);
	void PrepareDvFidelityFrame(FrameState& st, pl_frame& renderImage, const FrameInputs& in);
	void ApplyColorMapSwitch(ColorMapSwitchState& st, pl_color_map_params& params, bool wantCieY, bool wantDolbyStyle);
	void ResetColorMapSwitch(ColorMapSwitchState& st);
	void AppendToneCurveParams(const DvFidelity::ToneCurveParams& tc, std::vector<std::pair<const char*, double>>& out);
	const DolbyVisionTunnelFrameMetadata* EffectiveDvMetadataForStage(bool originalPathway, bool dvVpMapping, const DolbyVisionTunnelFrameMetadata* dm);
	void ApplyL5PeakDetectCrop(bool trustedAvailable, int trustedLeft, int trustedTop, int trustedRight, int trustedBottom, const DolbyVisionTunnelFrameMetadata* dm, int width, int height, pl_peak_detect_params& scratch, pl_render_params& frameParams, const pl_rect2df* imageCrop);
	void OnDvResyncRelatch(FrameState& st, ColorMapSwitchState& sw, pl_renderer processingRenderer);
	std::string StatusText(const DvFidelity::Switches& sw, const FrameState& st, const ColorMapSwitchState& cm);
	std::string HeldSwitches(const DvFidelity::Switches& sw);   // review M-3: the switches the temporal hold holds
	void RgbHexagonHueEval(const double pos[3], double kr, double kg, double kb, const double sat[6], const double hueDeg[6], bool evalSat, bool evalHue, double& outSat, double& outDeltaRad);
}
