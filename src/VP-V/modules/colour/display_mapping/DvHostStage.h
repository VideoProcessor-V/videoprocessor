#pragma once
/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// WP-14: the renderer host's Dolby Vision glue (OnTunnelState, SyncContainer, SyncCalibrationLut,
// IngressSuffix, SkipVpDeband, SkipPlaneDeband, PrepareDmPreDeband/FinishDmPreDeband, PrepareToneAndTrims/FinishTrims,
// PrepareAppearance/FinishAppearance, ReleaseHooks). Render thread only; fallbacks go through the host's registry
// (ADR-0001, vp-no-silent-fallbacks). libplacebo headers precede DvDolbyStyle.h so its libplacebo section is enabled.
#pragma warning(push)
#pragma warning(disable: 4244) // conversion warning in an upstream inline helper (as in the renderer)
#include <libplacebo/colorspace.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include <libplacebo/renderer.h>
#include <libplacebo/tone_mapping.h>
#include <libplacebo/shaders/colorspace.h>
#pragma warning(pop)

#include <DebugLog.h>
#include <VideoFrame.h>
#include <VideoState.h>
#include <microsoft_directshow/MadVRShaderLoader.h>
#include <VP-V/core/LumaWeights.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <VP-V/core/lib/SceneDescriptor.h>
#include <VP-V/modules/colour/display_mapping/DolbyVisionTrims.h>
#include <VP-V/modules/colour/display_mapping/DvDolbyStyle.h>
#include <VP-V/modules/colour/display_mapping/DmCurve.h>
#include <VP-V/modules/colour/display_mapping/DmContainer.h>
#include <VP-V/modules/colour/display_mapping/DmPreDeband.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusCurve.h>
#include <VP-V/modules/colour/display_mapping/Hdr10PlusDtmFallback.h>
#include <VP-V/modules/colour/appearance/Cam16LutCache.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/colour/display_mapping/DvHostFidelity.h>
#include <VP-V/modules/colour/display_mapping/DvTrimSelection.h>
#include <VP-V/modules/input/signal/DvCompareCapture.h>
#include <VP-V/modules/input/signal/DvMetadataHold.h>
#include <VP-V/modules/input/signal/DvTunnelPolicy.h>

#include <Windows.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

class DvHostStage
{
public:
	using Engage = std::function<void(const char* id, const std::string& reason)>;
	using Release = std::function<void(const char* id)>;

	// One render frame's inputs at the PRE_OUTPUT hook point.
	struct Frame
	{
		const std::string& toneMappingMode;   // dv_tone_mapping: libplacebo | dolby_style
		bool trims;                           // dv_trims
		const std::string& libplaceboCurve;   // tone_mapping (the curve libplacebo runs otherwise)
		const std::string& compareFolder;     // dv_compare_capture_folder ("" = VP_DV_COMPARE_PATH / off)
		bool colourStageRuns;                 // the colour.sdr_tone_shape slot runs this frame
		const pl_frame& image;                // the source picture as rendered
		const pl_frame& target;               // the output target (its LUT and transfer)
		const VpvDolbyVisionMetadata* dm;   // the picture's DM, or null (no converted payload)
		double outputGamma;                   // the output transfer's gamma (host: LedDisplayGamma)
		const VideoState& state;              // for the comparison capture
		const VideoFrame* rawFrame;           // the raw capture frame, or null
		uint64_t counter;                     // the frame counter
		bool trimsStageRuns = true;           // the colour.dm_trims slot runs this frame (CF-1 P3; trailing so older initialisers compile)
		const SourceIdentity::QualityView* quality = nullptr;   // CF-1 P4: the P14 view for the contrast-recovery need (null = leave libplacebo's value)
		const DvFidelity::FrameExtension* dvFidelity = nullptr; // Tier 1 DV fidelity sidecar (scene_refresh_flag, L9 custom primaries, separate L8 trims, L3 offsets)
		const SceneDescriptor* scene = nullptr;                 // optional per-frame SceneDescriptor (HDR10+ ST 2094-40 when hdr10PlusEnabled; null = DV path unchanged)
		bool hdr10PlusEnabled = false;                          // HDR10+ dynamic display mapping enabled (default off until Wave B hdr10_plus wires it)
		bool peakDetectionEnabled = true;                       // CR:CO-C17: peak_detection == off keeps measured-peak DTM fallback inactive
		bool sceneCut = false;                                  // F59: independent scene-boundary signal (from shared U7 scene verdict)
		bool gamutTableLate = false;                            // F59: gamut table not ready yet (latches LegacyTrimsPass placement for scene; held DM keeps trims)
	};

	DvHostStage(CustomHookChain::Loader loader, Engage engage, Release release);

	// R2-FIX-DVFID H1: the frame's first DV call latches the switches (all off = the base) for PrepareToneAndTrims.
	void PrepareDvFidelityFrame(pl_frame& renderImage, const DvHostFidelity::FrameInputs& in);
	void NoteL5Used(bool used) { m_fidelityFrame.l5Used = used; }
	bool HasAuthoritativeDvL1() const { return m_fidelityFrame.authoritativeDvL1; }
	bool LastFrameSceneRefresh() const { return m_fidelityFrame.lastFrameSceneRefresh; }
	bool TrimsShaderMissing() const { return m_trimsShaderMissing; }
	bool ApplyL5PeakDetectCrop(bool trustedAvail, int tL, int tT, int tR, int tB,
		const VpvDolbyVisionMetadata* dm, int w, int h, pl_render_params& fp, const pl_rect2df* imageCrop = nullptr);
	void OnDvResyncRelatch(pl_renderer processingRenderer = nullptr, pl_color_map_params* colorMapParams = nullptr);

	void OnTunnelState(bool tunnelActive, const VpvDolbyVisionMetadata* dm, bool container12Bit = false);
	bool SyncContainer(bool dolbyVisionTunnel, const std::string& containerName, const std::string& dvDisplayMapping);
	void SyncCalibrationLut(const std::string& configuredStage, const std::string& resolvedStage, bool lutThisFrame);

	// The tail of the ingress status line for a DV tunnel picture (+ the DV metadata switches on; none = the base's line).
	std::string IngressSuffix(const VpvDolbyVisionMetadata& dm) const;

	bool SkipVpDeband(bool dolbyVisionPicture, bool vpDebandOn, std::string& debandState);
	bool SkipPlaneDeband(bool tunnelFixes, bool dolbyVisionPicture, bool debandRequested);

	// The hooks go with the device.
	void ReleaseHooks();

	// Called right after ConfigureRenderParams replaces colorMapParams with a fresh configured projection.
	void ResetParameterSwitches();
	void SyncProjectionEpoch(uint64_t epoch);

	// CF-DV P5 (colour.dm_pre): post-decode I-only DV debander (DmPreDeband.h, shaders/vp_dm_pre_deband.glsl).
	CustomHookChain::Chain& DmPreDebandHook() { return m_dmPreHook; }
	const std::string& DmPreDebandStatus() const { return m_dmPreStatus; }
	const DmPreDeband::Decision& DmPreDebandDecision() const { return m_dmPreDecision; }
	const DmPreDeband::Decision& PrepareDmPreDeband(const DmPreDeband::Inputs& in, const CustomHookChain::TemplateValues& hookTemplates);
	void FinishDmPreDeband(size_t collected);

	const DvTrimSelection::Selection* TakeTrimsSelection();
	double TrimsTargetNits() const { return m_trimsTargetNits; }
	// W23-DV-H1: authored target peak of the selected/interpolated trim (used by AppearanceStage Lw_ref).
	double TrimAuthoredTargetNits() const { return m_trimAuthoredTargetNits; }
	// FIX1 SHOULD 2 / S2-M1: the trim's largest saturation gain this frame (1 = none) and whether the shader will run.
	double TrimsSaturationGain() const { return m_trimsSaturationGain; }
	bool TrimsWillRun() const { return m_trimsWillRun; }

	// The reference viewing conditions of the last DV picture (for the later CAM16 stage).
	const std::string& ContrastRecoveryStatus() const { return m_recoveryStatus; }
	const std::string& ToneLutStatus() const { return m_lutStatus; }
	const DvDolbyStyle::ReferenceConditions& ReferenceConditions() const { return m_referenceConditions; }
	const std::string& TrimsStatus() const { return m_trimsStatus; }
	const std::string& ToneStatus() const { return m_toneStatus; }

	// HDR10+ (SMPTE ST 2094-40) display mapping state & fast-attack/slow-release DTM fallback.
	const std::string& Hdr10PlusStatus() const { return m_hdr10PlusStatus; }
	std::string Hdr10PlusStatusShown() const;
	const std::string& Hdr10PlusToneLutStatus() const { return m_hdr10PlusLutStatus; }
	const Hdr10PlusCurve::Curve& LastHdr10PlusCurve() const { return m_lastHdr10PlusCurve; }
	const Hdr10PlusDtmFallback::State& Hdr10PlusFallbackState() const { return m_hdr10PlusDtmFallback.Current(); }
	SceneDescriptor ActiveHdr10PlusFallbackScene(const SceneDescriptor& staticBase) const;
	bool Hdr10PlusToneRunning() const { return m_hdr10PlusToneRunning; }
	void PrepareHdr10PlusDtmFallback(bool hdr10PlusEnabled, bool hasDynamicMetadata,
		double measuredPeakNits, double measuredAvgNits, double sourceRateHz, bool confirmedCut,
		bool peakDetectionEnabled = true, bool cadenceRepeat = false);
	void ResetHdr10PlusState();

	CustomHookChain::Chain& TrimsHook() { return m_trimsHook; }

	CustomHookChain::Chain& AppearanceHook() { return m_appearanceHook; }
	const std::string& AppearanceStatus() const { return m_appearanceStatus; }   // render thread
	// CF-1 FIX1 SHOULD 5: the same line for the status thread (Ctrl+I "Appearance:"), copied under its own lock.
	std::string AppearanceStatusShown() const;
	const AppearanceStage::Decision& AppearanceDecision() const { return m_appearanceDecision; }
	Cam16LutCache::Cache& AppearanceLut() { return m_appearanceLut; }
	const Cam16LutCache::Cache& AppearanceLut() const { return m_appearanceLut; }
	// CF1-FIN SHOULD A: this frame's DV picture wants VP's display mapping (trims or the Dolby-style curve) after the LUT.
	bool DisplayMappingWantsLutAfter() const { return m_dmWantsLutAfter; }
	// displayedCuts: the intent interpreter's running count of displayed cuts (a change = the room change may land now).
	const AppearanceStage::Decision& PrepareAppearance(AppearanceStage::Inputs in, const CustomHookChain::TemplateValues& hookTemplates,
		uint64_t displayedCuts, pl_gpu gpu = nullptr, bool dvSceneRefresh = false, int outputBits = 0);
	void FinishAppearance(size_t collected);

	// The DV shader parameters in the order the host always set them (selection, ICtCp, then the
	// fixed five): the segment's ParameterList.
	using ParameterList = std::vector<std::pair<const char*, double>>;
	// GEM-016 (Gemini PERF-6, as written): the member ParameterList the host swaps into the frame's trims parameters and
	// back after the segment collected, so the list keeps its capacity across frames (no per-frame heap growth).
	ParameterList& TrimsParameterBuffer() { return m_trimsParameterBuffer; }

	// PRE_OUTPUT, phase 1 (before the S2 segment collects) and phase 2 (after the S2 segment collected).
	void PrepareToneAndTrims(const Frame& f, pl_color_map_params& colorMapParams,
		const CustomHookChain::TemplateValues& hookTemplates, bool& trimsWanted, ParameterList& trimsParams);
	void FinishTrims(size_t collected);

private:
	// What phase 1 decided for phase 2 (this frame only).
	struct Pending
	{
		bool ran = false;            // the trims block ran (dv_trims on, or a last state to clear)
		bool collect = false;        // a trims hook was asked of the segment
		bool trims = false, lut = false, dvPicture = false, dvTonePicture = false, pq = false, gammaSignal = false;
		bool trimsStageRuns = false; // GEM-004: the colour.dm_trims slot runs this frame
		double peak = 0.0;
		std::string state, params, libplaceboCurve;
		DvTrimSelection::Selection selection;
		const VpvDolbyVisionMetadata* dm = nullptr;
		const DvFidelity::FrameExtension* dvFidelity = nullptr;
	};
	Pending m_pending;
	// GEM-016: the output primaries' luminance weights and ICtCp matrices, recomputed only when the primaries change.
	DvHostFidelity::PrimariesCache m_primariesCache;
	ParameterList m_trimsParameterBuffer;   // GEM-016: TrimsParameterBuffer
	CustomHookChain::Chain m_trimsHook;      // DV L2 trims (dv_trims)
	CustomHookChain::Chain m_dmPreHook;      // CF-DV P5: post-decode I-only DV debander (colour.dm_pre)
	DmPreDeband::Decision m_dmPreDecision;
	std::string m_dmPreStatus = "DV deband: off (setting off)", m_dmPreLogged;
	bool m_dmPreConfigured = false;
	Cam16LutCache::Cache m_appearanceLut;    // W4-6.6: declared before m_appearanceHook so hooks release before LUT textures
	CustomHookChain::Chain m_appearanceHook; // CAM-3: the CAM16 appearance pass
	RoomLight::Smoother m_roomSmoother;      // CAM-3: the appearance path's own minutes-scale room adaptation
	AppearanceStage::Decision m_appearanceDecision;
	std::string m_appearanceStatus = "appearance: off";
	mutable std::mutex m_appearanceShownMutex;
	std::string m_appearanceShown = "appearance: off";   // FIX1 SHOULD 5: read by the status thread
	bool m_appearanceConfigured = false;
	bool m_appearanceWanted = false;
	bool m_dmWantsLutAfter = false;    // CF1-FIN SHOULD A (PrepareToneAndTrims)
	std::string m_appearanceLogged;     // CAM-4: the status last logged (on change)
	uint64_t m_cutsSeen = 0;
	Engage m_engage;
	Release m_release;
	bool m_trimsConfigured = false;
	std::string m_trimsLogged;          // the state / reason last logged (on change)
	std::string m_trimsParamsLogged;    // the parameters last logged (at most every 10 s)
	ULONGLONG m_trimsParamsTick = 0;
	// feat/dv-l8: the trim level in use (the DV ingress / Ctrl+I line), the last choice for the
	// DV comparison capture (off unless VP_DV_COMPARE_PATH; DvCompareCapture.h).
	std::string m_trimsStatus = "DV trims: off";
	DvTrimSelection::Selection m_trimsSelection;
	bool m_trimsEvaluated = false, m_trimsWillRun = false;
	double m_trimsTargetNits = 0.0;
	double m_trimAuthoredTargetNits = 0.0;
	double m_trimsSaturationGain = 1.0;
	// feat/dv-l8 task 5: the Dolby-style DV tone mapping (dv_tone_mapping), its status, and the
	// reference viewing conditions of the last DV picture (for the later CAM16 stage).
	DvDolbyStyle::ToneSwitch m_toneSwitch;
	DmCurve::MapSwitch m_mapSwitch;   // CF-1 P4
	DvHostFidelity::ColorMapSwitchState m_fidelitySwitch;
	DvHostFidelity::FrameState m_fidelityFrame;
	DvFidelity::Switches m_fidelitySwitches;
	double m_lutKey[5] = {};
	bool m_lutKeyValid = false;
	DvDolbyStyle::Curve m_lastToneCurve;
	DmCurve::LutChoice m_lutChoice;
	std::string m_recoveryStatus, m_lutStatus;
	bool m_toneDolbyRunning = false;
	std::string m_toneStatus = "DV tone mapping: libplacebo";
	DvDolbyStyle::ReferenceConditions m_referenceConditions;
	bool m_trimsShaderMissing = false;  // the last trims attempt found shaders/DV trims.glsl missing
	bool m_debandSkipped = false;       // DvTunnelPolicy: libplacebo deband dropped for this DV picture
	bool m_vpDebandSkipped = false;     // DvTunnelPolicy: VP's deband skipped for this DV picture
	bool m_debandSkipLogged = false;
	int m_toneL1Logged = -1;            // audit 7: L1 reaching libplacebo, logged on change
	uint64_t m_lastProjectionEpoch = 0; // W23-DV-H1: reset tone/map switches when projection epoch advances
	// HDR10+ (SMPTE ST 2094-40) display mapping curve, LUT cache, DTM fallback tracker, and visible fallback latches.
	struct Hdr10PlusLutKey
	{
		bool valid = false;
		bool sceneValid = false;
		bool sceneMaxPresent = false;
		double sceneMinNits = 0.0;
		double sceneMaxNits = 0.0;
		double displayMinNits = 0.0;
		double displayPeakNits = 0.0;
		bool ootfPresent = false;
		bool ootfMonotonic = true;
		float ootfTargetLuma = 0.0f;
		float ootfKneeX = 0.0f;
		float ootfKneeY = 0.0f;
		uint8_t ootfNumAnchors = 0;
		float ootfAnchors[SceneHdr10PlusOotf::kMaxAnchors] = {};
		bool Matches(const Hdr10PlusLutKey& o) const;
	};
	Hdr10PlusLutKey m_hdr10PlusLutKey;
	DmCurve::LutChoice m_hdr10PlusLutChoice;
	Hdr10PlusCurve::Curve m_lastHdr10PlusCurve;
	Hdr10PlusDtmFallback::Tracker m_hdr10PlusDtmFallback;
	bool m_hdr10PlusToneRunning = false;
	bool m_hdr10PlusMetadataEngaged = false;
	bool m_hdr10PlusFallbackEngaged = false;
	bool m_hdr10PlusLutEngaged = false;
	std::string m_hdr10PlusStatus = "HDR10+: off";
	mutable std::mutex m_hdr10PlusShownMutex;
	std::string m_hdr10PlusShown;
	std::string m_hdr10PlusLutStatus;
	void PublishHdr10PlusStatus(const std::string& status, bool showInCtrlI);
};

template<class DolbyMetaT>
inline bool DolbyVisionTunnelR10SdrPassthrough(VideoFrameEncoding e, const DolbyMetaT& d) {
	return (e == VideoFrameEncoding::R10b || e == VideoFrameEncoding::R10l) && !d.valid && d.allowSdrFallback && (d.rgbBitAlignment == 1 || d.rgbBitAlignment == 2);
}
