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

namespace DvTrimSelection { struct ExtParams; }
struct VpvDolbyVisionMetadata;

namespace DvHostFidelity
{
	struct FrameState
	{
		bool authoritativeDvL1 = false;
		bool lastFrameSceneRefresh = false;
		bool hasSceneRefreshSequence = false;
		uint64_t lastSceneRefreshSequence = 0;
		// CO-36: visible +/-1 frame-off dynamic metadata sequence detector.
		bool hasLastMetadataSequence = false;
		uint64_t lastMetadataSequence = 0;
		int64_t lastMetadataSeqDelta = 0;
		uint64_t metadataSeqMismatchCount = 0;
		// F59 (B4-CRIT-01): per-scene late-table fallback latch so trims never jump mid-scene.
		bool sceneLatchActive = false;
		bool sceneStartedOnLateTableFallback = false;
		bool hasSceneLatchCounter = false;
		uint64_t lastSceneLatchCounter = 0;
		pl_peak_detect_params peakDetectScratch = {};
		bool haveLastReset = false;
		std::chrono::steady_clock::time_point lastReset;
		uint64_t resets = 0;
		uint64_t resetsSuppressed = 0;   // M2
		bool heldByTemporal = false;
		bool l5Used = false;
		bool ictcpHueNeedsDolbyStyle = false;
		int l9Unusable = -1;
		int l9Index = -1;
		const char* l9Applied = nullptr;   // M3 / M1 / L9 status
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
		bool dolbyOverridden = false;
		bool filmStrengthZeroWithRecovery = false;
	};

	struct FrameInputs
	{
		const VpvDolbyVisionMetadata* dm = nullptr;
		const DvFidelity::FrameExtension* ext = nullptr;
		DvFidelity::Switches switches;
		bool dolbyStyleWanted = false;
		bool isFreshFrame = true;
		bool temporalActive = false;
		uint64_t sourceSequence = 0;
		pl_renderer processingRenderer = nullptr;
		// CO-36: optional dynamic metadata sequence carried with frame/DM for +/-1 frame-off detection.
		bool hasMetadataSequence = false;
		uint64_t metadataSequence = 0;
	};

	struct PrimariesCache
	{
		bool valid = false;
		pl_color_primaries primaries = PL_COLOR_PRIM_UNKNOWN;
		bool ictcp = false;
		double kr = 0.0;
		double kb = 0.0;
		std::vector<std::pair<const char*, double>> ictcpParams;
	};

	struct TrimsFrameParams
	{
		const DvTrimSelection::ExtParams* extParams = nullptr;
		const PrimariesCache* primaries = nullptr;
		bool pq = false;
		double outputGamma = 2.4;
		int trcKind = 0;
		double trcParam = 0.0;
		double peakNits = 0.0;
		bool toneChroma = false;
		bool toneDolbyRunning = false;
		DvFidelity::ToneCurveParams toneCurve;
		bool ictcpHue = false;
	};

	constexpr double kSceneResetMinSeconds = 0.5;   // M2 rate guard

	DvFidelity::GamutClass GamutFromPlPrimaries(enum pl_color_primaries prim);
	void PrepareDvFidelityFrame(FrameState& st, pl_frame& renderImage, const FrameInputs& in);
	void ApplyColorMapSwitch(ColorMapSwitchState& st, pl_color_map_params& params, bool wantCieY, bool wantDolbyStyle);
	void ResetColorMapSwitch(ColorMapSwitchState& st, pl_color_map_params* params = nullptr);
	void AppendToneCurveParams(const DvFidelity::ToneCurveParams& tc, std::vector<std::pair<const char*, double>>& out);
	void RefreshPrimariesCache(PrimariesCache& cache, enum pl_color_primaries primaries, bool ictcp);
	void AppendTrimsFrameParams(const TrimsFrameParams& in, std::vector<std::pair<const char*, double>>& out);
	const VpvDolbyVisionMetadata* EffectiveDvMetadataForStage(bool originalPathway, bool dvVpMapping, const VpvDolbyVisionMetadata* dm);
	bool ApplyL5PeakDetectCrop(bool trustedAvailable, int trustedLeft, int trustedTop, int trustedRight, int trustedBottom, const VpvDolbyVisionMetadata* dm, int width, int height, pl_peak_detect_params& scratch, pl_render_params& frameParams, const pl_rect2df* imageCrop);
	void OnDvResyncRelatch(FrameState& st, ColorMapSwitchState& sw, pl_renderer processingRenderer, pl_color_map_params* colorMapParams = nullptr);
	bool UpdateSceneLateTableFallbackLatch(FrameState& st, bool newScene, bool onLateTableFallback);
	void NoteDynamicMetadataSequence(FrameState& st, uint64_t frameSequence, uint64_t metadataSequence);
	std::string StatusText(const DvFidelity::Switches& sw, const FrameState& st, const ColorMapSwitchState& cm);
	std::string HeldSwitches(const DvFidelity::Switches& sw);   // review M-3: the switches the temporal hold holds
	void RgbHexagonHueEval(const double pos[3], double kr, double kg, double kb, const double sat[6], const double hueDeg[6], bool evalSat, bool evalHue, double& outSat, double& outDeltaRad);
}
