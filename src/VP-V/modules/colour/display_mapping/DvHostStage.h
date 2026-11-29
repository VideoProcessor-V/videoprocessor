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
#include <VP-V/modules/colour/display_mapping/DolbyVisionTrims.h>
#include <VP-V/modules/colour/display_mapping/DvDolbyStyle.h>
#include <VP-V/modules/colour/display_mapping/DmCurve.h>
#include <VP-V/modules/colour/display_mapping/DmContainer.h>
#include <VP-V/modules/colour/display_mapping/DmPreDeband.h>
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
		const DolbyVisionTunnelFrameMetadata* dm;   // the picture's DM, or null (no converted payload)
		double outputGamma;                   // the output transfer's gamma (host: LedDisplayGamma)
		const VideoState& state;              // for the comparison capture
		const VideoFrame* rawFrame;           // the raw capture frame, or null
		uint64_t counter;                     // the frame counter
		bool trimsStageRuns = true;           // the colour.dm_trims slot runs this frame (CF-1 P3; trailing so older initialisers compile)
		const SourceIdentity::QualityView* quality = nullptr;   // CF-1 P4: the P14 view for the contrast-recovery need (null = leave libplacebo's value)
		const DvFidelity::FrameExtension* dvFidelity = nullptr; // Tier 1 DV fidelity sidecar (scene_refresh_flag, L9 custom primaries, separate L8 trims, L3 offsets)
	};

	// R2-FIX-DVFID H1: the frame's first DV call latches the switches (all off = the base) for PrepareToneAndTrims.
	void PrepareDvFidelityFrame(pl_frame& renderImage, const DvHostFidelity::FrameInputs& in)
	{
		m_fidelitySwitches = in.switches; DvHostFidelity::PrepareDvFidelityFrame(m_fidelityFrame, renderImage, in);   // VPV-FALLBACK DV metadata switches (M3)
		if (m_fidelityFrame.heldByTemporal) m_engage("DV metadata switches", "held off: the temporal renderer (smooth motion / deinterlace) keeps the source metadata"); else m_release("DV metadata switches");
	}
	void NoteL5Used(bool used) { m_fidelityFrame.l5Used = used; }
	bool HasAuthoritativeDvL1() const { return m_fidelityFrame.authoritativeDvL1; }
	bool LastFrameSceneRefresh() const { return m_fidelityFrame.lastFrameSceneRefresh; }
	void ApplyL5PeakDetectCrop(bool trustedAvail, int tL, int tT, int tR, int tB, const DolbyVisionTunnelFrameMetadata* dm, int w, int h, pl_render_params& fp, const pl_rect2df* imageCrop = nullptr) { DvHostFidelity::ApplyL5PeakDetectCrop(trustedAvail, tL, tT, tR, tB, dm, w, h, m_fidelityFrame.peakDetectScratch, fp, imageCrop); }
	void OnDvResyncRelatch(pl_renderer processingRenderer = nullptr) { m_lutKeyValid = false; m_lastToneCurve = DvDolbyStyle::Curve(); m_toneSwitch.Reset(); m_mapSwitch.Reset(); DvHostFidelity::OnDvResyncRelatch(m_fidelityFrame, m_fidelitySwitch, processingRenderer); }

	DvHostStage(CustomHookChain::Loader loader, Engage engage, Release release)
		: m_trimsHook(loader), m_dmPreHook(loader), m_appearanceHook(std::move(loader)), m_engage(std::move(engage)), m_release(std::move(release)) {}

	// Per picture, once the tunnel state is known: test/dv-synthetic 2026-10-24 (owner rule: no
	// silent fallbacks): the tunnel's automatic degradations are listed under "Fallbacks engaged"
	// while they last; none outside a tunnel. DV open item (2026-10-24): a rejected DM silently kept
	// the previous one; now visible. feat/dv-l8: held briefly, then static metadata
	// (DvMetadataHold.h), counted on the DV line.
	void OnTunnelState(bool tunnelActive, const DolbyVisionTunnelFrameMetadata* dm)
	{
		std::string dvMetadataReason;
		if (tunnelActive && dm && DvMetadataHold::FallbackReason(*dm, dvMetadataReason))
			m_engage("DV metadata", dvMetadataReason);
		else
			m_release("DV metadata");
		if (!tunnelActive)
		{
			m_release("Dolby Vision metadata");
			m_release("Dolby Vision source range");
			m_release("Dolby Vision scene metadata");
			m_release("Dolby Vision trims");
		}
	}

	// CF-1 FIX1 MUST 3: per picture, before PrepareToneAndTrims. Returns whether VP's DV mapping runs (dv_display_mapping not
	// original and the capture container can carry it); an R12B / R12L tunnel picture steps back to libplacebo's mapping,
	// listed under "Fallbacks engaged" (refs/125 s5), never silently.
	bool SyncContainer(bool dolbyVisionTunnel, const std::string& containerName, const std::string& dvDisplayMapping)
	{
		const FallbackCatalog::Decision row = DmContainer::ContainerRow(dolbyVisionTunnel, containerName, dvDisplayMapping);
		// VPV-FALLBACK DV display mapping: container
		if (row.engaged) m_engage(row.id.c_str(), row.reason); else m_release(row.id.c_str());
		return DmContainer::VpMapping(dolbyVisionTunnel, containerName, dvDisplayMapping);
	}
	// CF-1 FIX1 MUST 3: per frame, once the host knows whether VP's calibration LUT stage holds a LUT: calibration_lut_stage
	// auto moved it to VP's last step (the display mapping acts before it), listed while it lasts.
	void SyncCalibrationLut(const std::string& configuredStage, const std::string& resolvedStage, bool lutThisFrame)
	{
		const FallbackCatalog::Decision row = DmContainer::LutRow(configuredStage, resolvedStage, lutThisFrame);
		// VPV-FALLBACK calibration LUT: display mapping
		if (row.engaged) m_engage(row.id.c_str(), row.reason); else m_release(row.id.c_str());
	}

	// The tail of the ingress status line for a DV tunnel picture (+ the DV metadata switches on; none = the base's line).
	std::string IngressSuffix(const DolbyVisionTunnelFrameMetadata& dm) const
	{
		const std::string fidelity = DvHostFidelity::StatusText(m_fidelitySwitches, m_fidelityFrame, m_fidelitySwitch);
		return "; " + m_trimsStatus + "; " + m_toneStatus + DvMetadataHold::StatusSuffix(dm) +
			DvTunnelPolicy::DebandStatus(m_debandSkipped, m_vpDebandSkipped) + (fidelity.empty() ? std::string() : "; " + fidelity);
	}

	// feat/dv-l8 (owner 2026-10-24, DvTunnelPolicy.h): VP's debander works on the source planes, which
	// for the DV tunnel are the 12-bit opponent planes before libplacebo's decode - skipped there,
	// visibly. Sets debandState when skipped; returns whether it is. vpDebandOn: deband_vp is on AND
	// the repair.deband slot runs (host: pipelineSlots.Runs(RepairDeband)) - with the slot off there
	// is nothing to skip and nothing is listed.
	bool SkipVpDeband(bool dolbyVisionPicture, bool vpDebandOn, std::string& debandState)
	{
		m_vpDebandSkipped = DvTunnelPolicy::SkipVpDeband(dolbyVisionPicture, vpDebandOn);
		if (m_vpDebandSkipped)
		{
			debandState = "VP deband: off on Dolby Vision tunnel pictures (12-bit opponent planes before the decode)";
			m_engage("VP deband", "off on the DV tunnel planes (no deband after decode yet)");
		}
		else
			m_release("VP deband");
		return m_vpDebandSkipped;
	}

	// feat/dv-l8 WIP (DvTunnelPolicy.h): no libplacebo plane deband on the raw DV tunnel planes
	// (opponent codes before the decode; its fp16 plane pass moved saturated near-zero channels by
	// up to 3.6 codes). Returns true when the host must drop this frame's deband parameters.
	// tunnelFixes (dv_tunnel_fixes; integ/batch1 dc149284): off - and so on the Original pathway -
	// Bill's deband is kept.
	bool SkipPlaneDeband(bool tunnelFixes, bool dolbyVisionPicture, bool debandRequested)
	{
		m_debandSkipped = tunnelFixes && DvTunnelPolicy::SkipPlaneDeband(dolbyVisionPicture) && debandRequested;
		if (m_debandSkipped)
		{
			if (!m_debandSkipLogged)
				DebugLog::Log("libplacebo deband: off on Dolby Vision tunnel pictures (12-bit opponent planes before the decode; DvTunnelPolicy.h)");
			m_debandSkipLogged = true;
		}
		return m_debandSkipped;
	}

	// The hooks go with the device.
	void ReleaseHooks() { m_trimsHook.Clear(); m_trimsConfigured = false; m_dmPreHook.Clear(); m_dmPreConfigured = false; m_appearanceHook.Clear(); m_appearanceConfigured = false; m_appearanceLut.Release(); m_trimsShaderMissing = false; }

	// Called right after ConfigureRenderParams replaces colorMapParams with a fresh configured projection.
	void ResetParameterSwitches() { m_toneSwitch.Reset(); m_mapSwitch.Reset(); DvHostFidelity::ResetColorMapSwitch(m_fidelitySwitch); }
	void SyncProjectionEpoch(uint64_t epoch) { if (epoch != m_lastProjectionEpoch) { m_lastProjectionEpoch = epoch; ResetParameterSwitches(); } }

	// CF-DV P5 (colour.dm_pre): post-decode I-only DV debander (DmPreDeband.h, shaders/vp_dm_pre_deband.glsl).
	CustomHookChain::Chain& DmPreDebandHook() { return m_dmPreHook; }
	const std::string& DmPreDebandStatus() const { return m_dmPreStatus; }
	const DmPreDeband::Decision& DmPreDebandDecision() const { return m_dmPreDecision; }
	const DmPreDeband::Decision& PrepareDmPreDeband(const DmPreDeband::Inputs& in, const CustomHookChain::TemplateValues& hookTemplates)
	{
		m_dmPreDecision = DmPreDeband::Decide(in);
		if (m_dmPreDecision.active) { if (!m_dmPreConfigured) { ConfiguredShaderRule r; r.name = "vp_dm_pre_deband"; r.filename = "vp_dm_pre_deband.glsl"; m_dmPreHook.Configure({ r }); m_dmPreConfigured = true; } m_dmPreHook.Ensure(hookTemplates); }
		return m_dmPreDecision;
	}
	void FinishDmPreDeband(size_t collected)
	{
		const bool missing = m_dmPreDecision.active && collected == 0;
		const FallbackCatalog::Decision fb = FallbackCatalog::DvPostDecodeDeband(m_dmPreDecision.fallbackEngaged || missing, missing ? "shaders\\vp_dm_pre_deband.glsl did not load" : m_dmPreDecision.reason);
		if (fb.engaged) m_engage(fb.id.c_str(), fb.reason); else m_release(fb.id.c_str());   // VPV-FALLBACK DV deband
		m_dmPreStatus = missing ? "DV deband: off (shaders\\vp_dm_pre_deband.glsl did not load)" : m_dmPreDecision.status;
		if (m_dmPreStatus != m_dmPreLogged) { m_dmPreLogged = m_dmPreStatus; DebugLog::Log("%s", m_dmPreStatus.c_str()); }
	}

	// The DV comparison capture (dv_compare_capture) is the WP-17 diagnostics adapter's
	// (VpDiagnostics::RenderedFrameCaptures, the one caller in the host, group D 2026-10-25). It reads
	// this frame's trim choice from here: the selection once per evaluation (null when none), and
	// the display peak it was chosen for.
	const DvTrimSelection::Selection* TakeTrimsSelection()
	{
		return std::exchange(m_trimsEvaluated, false) ? &m_trimsSelection : nullptr;
	}
	double TrimsTargetNits() const { return m_trimsTargetNits; }
	// W23-DV-H1: authored target peak of the selected/interpolated trim (used by AppearanceStage Lw_ref).
	double TrimAuthoredTargetNits() const { return m_trimAuthoredTargetNits; }
	// FIX1 SHOULD 2 / S2-M1: the trim's largest saturation gain this frame (1 = none) and whether the shader will run.
	double TrimsSaturationGain() const { return m_trimsSaturationGain; } bool TrimsWillRun() const { return m_trimsWillRun; }

	// The reference viewing conditions of the last DV picture (for the later CAM16 stage).
	const std::string& ContrastRecoveryStatus() const { return m_recoveryStatus; }
	const std::string& ToneLutStatus() const { return m_lutStatus; }
	const DvDolbyStyle::ReferenceConditions& ReferenceConditions() const { return m_referenceConditions; }
	const std::string& TrimsStatus() const { return m_trimsStatus; }
	const std::string& ToneStatus() const { return m_toneStatus; }

	// The trims' hook chain. The S2 output segment (OutputColourSegment) is its ONE emitter: it
	// collects the hook into the frame, tags it to colour.sdr_tone_shape and sets the parameters
	// PrepareToneAndTrims supplies. DvHostStage never pushes hooks itself (group D, 2026-10-25).
	CustomHookChain::Chain& TrimsHook() { return m_trimsHook; }

	// CF-1 CAM-3 (colour.appearance): the CAM16 pass's chain, decision and status. The stage rides on this adapter only because
	// it already owns the hook loader and runs beside the trims; it is the S2 segment (OutputColourSegment) that emits the hook.
	//   PrepareAppearance (phase 1, with PrepareToneAndTrims): decide, configure and ensure the hook when it will run;
	//   FinishAppearance  (phase 2, with FinishTrims): the shader-missing fallback and the status line.
	CustomHookChain::Chain& AppearanceHook() { return m_appearanceHook; }
	const std::string& AppearanceStatus() const { return m_appearanceStatus; }   // render thread
	// CF-1 FIX1 SHOULD 5: the same line for the status thread (Ctrl+I "Appearance:"), copied under its own lock.
	std::string AppearanceStatusShown() const
	{
		std::lock_guard<std::mutex> guard(m_appearanceShownMutex);
		return m_appearanceShown;
	}
	const AppearanceStage::Decision& AppearanceDecision() const { return m_appearanceDecision; }
	Cam16LutCache::Cache& AppearanceLut() { return m_appearanceLut; }
	const Cam16LutCache::Cache& AppearanceLut() const { return m_appearanceLut; }
	// CF1-FIN SHOULD A: this frame's DV picture wants VP's display mapping (trims or the Dolby-style curve) after the LUT.
	bool DisplayMappingWantsLutAfter() const { return m_dmWantsLutAfter; }
	// displayedCuts: the intent interpreter's running count of displayed cuts (a change = the room change may land now).
	const AppearanceStage::Decision& PrepareAppearance(AppearanceStage::Inputs in, const CustomHookChain::TemplateValues& hookTemplates,
		uint64_t displayedCuts, pl_gpu gpu = nullptr, bool dvSceneRefresh = false)
	{
		in.atCut = (displayedCuts != m_cutsSeen) || dvSceneRefresh;
		m_cutsSeen = displayedCuts;
		m_appearanceDecision = AppearanceStage::Decide(in, m_roomSmoother);
		if (m_appearanceDecision.active)
		{
			if (!m_appearanceConfigured) { ConfiguredShaderRule rule; rule.name = "vp_cam16_appearance"; rule.filename = "vp_cam16_appearance.glsl"; m_appearanceHook.Configure({ rule }); m_appearanceConfigured = true; }
			m_appearanceHook.Ensure(hookTemplates);
			if (gpu) m_appearanceLut.Ensure(gpu, m_appearanceDecision.parameters);
		}
		m_appearanceWanted = in.on;
		return m_appearanceDecision;
	}
	void FinishAppearance(size_t collected)
	{
		const bool shaderMissing = m_appearanceDecision.active && collected == 0;
		auto sync = [this](const FallbackCatalog::Decision& d) { if (d.engaged) m_engage(d.id.c_str(), d.reason); else m_release(d.id.c_str()); };
		const bool live = m_appearanceDecision.active && !shaderMissing;
		const RoomLight::Resolved& room = m_appearanceDecision.room;
		// VPV-FALLBACK Colour appearance
		sync(FallbackCatalog::AppearanceShader(shaderMissing));
		// VPV-FALLBACK room light sensor
		sync(FallbackCatalog::RoomLightSensor(live && room.sensorHeld, live && room.sensorDecaying, live && room.sensorMissing));
		// VPV-FALLBACK appearance: L11 reference mode / calibration LUT / output transfer / 3D LUT
		sync(FallbackCatalog::AppearanceL11Reference(m_appearanceWanted && m_appearanceDecision.l11Ignored));
		sync(FallbackCatalog::AppearanceCalibrationLut(m_appearanceWanted && m_appearanceDecision.lutConflict));
		sync(FallbackCatalog::AppearanceOutputTransfer(m_appearanceWanted && m_appearanceDecision.transferUnsupported));   // VPV-FALLBACK appearance: output transfer
		const std::string& lutFb = m_appearanceLut.LastFallbackReason(); const bool lutFallback = live && !lutFb.empty(); sync(FallbackCatalog::AppearanceLut(lutFallback, lutFb));   // VPV-FALLBACK appearance: 3D LUT
		m_appearanceStatus = shaderMissing ? "appearance: shader missing (shaders\\vp_cam16_appearance.glsl did not load)" : (m_appearanceWanted ? (lutFallback ? m_appearanceDecision.status + " [analytic fallback: " + lutFb + "]" : m_appearanceDecision.status) : std::string("appearance: off"));
		if (m_appearanceStatus != m_appearanceLogged)   // on change only
		{
			{ std::lock_guard<std::mutex> guard(m_appearanceShownMutex); m_appearanceShown = m_appearanceStatus; }
			m_appearanceLogged = m_appearanceStatus;
			DebugLog::Log("%s%s", m_appearanceStatus.c_str(), m_appearanceWanted ? " (replaces the gamma boost and saturation steps)" : "");
		}
	}

	// The DV shader parameters in the order the host always set them (selection, ICtCp, then the
	// fixed five): the segment's ParameterList.
	using ParameterList = std::vector<std::pair<const char*, double>>;
	// GEM-016 (Gemini PERF-6, as written): the member ParameterList the host swaps into the frame's trims parameters and
	// back after the segment collected, so the list keeps its capacity across frames (no per-frame heap growth).
	ParameterList& TrimsParameterBuffer() { return m_trimsParameterBuffer; }

	// PRE_OUTPUT, phase 1 (before the S2 segment collects): the Dolby-style curve hook, the trims
	// decision and their parameters (trimsWanted / trimsParams, for the segment's ColourFrame),
	// and the DV comparison capture. Phase 2 is FinishTrims(collected) after the segment ran.
	void PrepareToneAndTrims(const Frame& f, pl_color_map_params& colorMapParams,
		const CustomHookChain::TemplateValues& hookTemplates, bool& trimsWanted, ParameterList& trimsParams)
	{
		m_pending = Pending(); m_trimsWillRun = false; m_trimsSaturationGain = 1.0; m_trimAuthoredTargetNits = 0.0;
		trimsWanted = false; trimsParams.clear();   // GEM-016: the caller may hand in last frame's buffer (TrimsParameterBuffer)
		m_pending.trims = f.trims;
		m_pending.trimsStageRuns = f.trimsStageRuns;   // GEM-004 part 2 (AMEND: the dm_trims slot, CF-1 P3)
		if (!f.trims)
			m_trimsShaderMissing = false;   // GEM-009 (Gemini SHOULD-4, as written): dv_trims off clears the missing-shader flag
		m_pending.lut = f.target.lut != nullptr;
		m_pending.dm = f.dm;
		m_pending.dvFidelity = f.dvFidelity;
		m_pending.libplaceboCurve = f.libplaceboCurve;
		// dv_trims (owner 2026-10-17; default on since the DV synthetic validation 2026-10-24): the Dolby Vision L2 trim for the
		// display's peak, after libplacebo's tone mapping (PRE_OUTPUT, before
		// the LED stages). Tunnel pictures with DM only; not after a
		// calibration LUT; PQ or gamma outputs. Non-certified (DolbyVisionTrims.h).
		// feat/dv-l8 task 5 (DvDolbyStyle.h): dv_tone_mapping dolby_style - the Dolby-style curve for DV pictures and
		// the trims in ICtCp; when it cannot run: bt2390 + the luminance trims, under "Fallbacks engaged".
		const pl_frame& renderImage = f.image;
		const pl_frame& target = f.target;
		// F-12 (owner rule, 2026-10-25): the slot switched off (pipeline_slots_off / Original pathway)
		// is OFF, not a fallback: the configured libplacebo curve runs and nothing is listed, exactly
		// as without the slot. (Before: "DV tone mapping: the colour tone-shape slot is off: bt2390".)
		const bool dvToneDolby = f.colourStageRuns && DvDolbyStyle::ParseMode(f.toneMappingMode) == DvDolbyStyle::Mode::DolbyStyle;
		const bool dvTonePicture = renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION && f.dm && f.dm->valid;
		m_pending.dvTonePicture = dvTonePicture;
		const std::string dvToneFallback = DvDolbyStyle::CannotRun(dvToneDolby && dvTonePicture, target.lut != nullptr, target.color.transfer, f.colourStageRuns, f.trims && m_trimsShaderMissing);
		m_toneDolbyRunning = dvToneDolby && dvTonePicture && dvToneFallback.empty();
		m_dmWantsLutAfter = dvTonePicture && ((f.trims && f.trimsStageRuns) || dvToneDolby);
		m_toneSwitch.Apply(colorMapParams, m_toneDolbyRunning ? &DvDolbyStyle::Function() : !dvToneFallback.empty() ? &pl_tone_map_bt2390 : nullptr);
		pl_color_space display = target.color; pl_color_space_infer(&display);
		const DvFidelity::GamutClass displayGamut = DvHostFidelity::GamutFromPlPrimaries(display.primaries);
		DvTrimSelection::Selection preSelection;
		const bool hasPreSelection = dvTonePicture && (m_toneDolbyRunning || f.trims);
		if (hasPreSelection) preSelection = DvTrimSelection::Select(*f.dm, display.hdr.max_luma, displayGamut, f.dvFidelity, &m_fidelitySwitches);
		// C1 MUTANT (red evidence only, never merged): H1 order broken, the film_strength rule runs before the P4 recovery.
		const bool dvL1Valid = dvTonePicture && f.colourStageRuns && !m_fidelityFrame.heldByTemporal && DvSignalLevels::ComputeEffectiveL1(*f.dm, m_fidelitySwitches.l3SceneMin ? f.dvFidelity : nullptr).valid;
		DvHostFidelity::ApplyColorMapSwitch(m_fidelitySwitch, colorMapParams, m_fidelitySwitches.l1CieY && dvL1Valid, m_fidelitySwitches.l1Authority && m_toneDolbyRunning && !m_fidelityFrame.heldByTemporal);
		// CF-1 P4 (DmCurve.h) + T1.5: LUT size from interpolation measurement and contrast recovery from ms_weight / P14 need.
		{
			DmCurve::LutChoice lutChoice;
			if (m_toneDolbyRunning)
			{
				pl_color_space srcSpace = renderImage.color, screen = target.color;
				pl_color_space_infer_map(&srcSpace, &screen);
				const pl_hdr_metadata& src = srcSpace.hdr;
				// W23-DV-M2: the inferred src.min_luma MapLut sees (its PL_COLOR_HDR_BLACK floor = 0 only with dv_l3_scene_min).
				const double sMin = (m_fidelitySwitches.l3SceneMin && src.min_luma <= PL_COLOR_HDR_BLACK) ? 0.0 : DvMath::PqFromNits(src.min_luma);
				const double sMax = src.max_pq_y > 0.0f ? src.max_pq_y : DvMath::PqFromNits(src.max_luma);
				const double key[5] = { sMin, src.avg_pq_y, sMax, DvMath::PqFromNits(screen.hdr.min_luma), DvMath::PqFromNits(screen.hdr.max_luma) };
				if (!m_lutKeyValid || !std::equal(key, key + 5, m_lutKey)) { std::copy(key, key + 5, m_lutKey); m_lutKeyValid = true; m_lastToneCurve = DvDolbyStyle::Build(key[0], key[1], key[2], key[3], key[4]); m_lutChoice = DmCurve::ChooseLutSize(m_lastToneCurve); }
				lutChoice = m_lutChoice;
			}
			DmCurve::Recovery recovery;
			// R2-FIX-DVFID H5: the P14 need decides (CF-1 P4); dv_ms_weight may only lower it; no view = configured (base).
			const int dvMsWeight = (m_fidelitySwitches.msWeight && hasPreSelection && preSelection.level != DvTrimSelection::Level::None) ? preSelection.msWeight : DmCurve::kMsWeightUnspecified;
			const bool useRecovery = m_toneDolbyRunning && f.quality != nullptr;
			if (useRecovery)
				recovery = DmCurve::RecoveryFromNeed(*f.quality, m_mapSwitch.ConfiguredRecovery(colorMapParams), dvMsWeight);
			m_mapSwitch.Apply(colorMapParams, m_toneDolbyRunning, lutChoice.size, useRecovery, recovery.value);
			m_recoveryStatus = recovery.status;
			m_lutStatus = m_toneDolbyRunning && lutChoice.size > 0 && !lutChoice.withinBudget ? "DV tone LUT: largest size misses the interpolation budget" : std::string();
			if (!m_recoveryStatus.empty()) m_engage("DV contrast recovery", m_recoveryStatus); else m_release("DV contrast recovery");
			if (!m_lutStatus.empty()) m_engage("DV tone LUT", m_lutStatus); else m_release("DV tone LUT");
		}
		// T1.1: CIE_Y on valid L1 (dv_l1_cie_y); beta dolby_style + dv_l1_authority: dynamic_target / film_strength. Off / held = configured.
		if (!dvToneFallback.empty()) m_engage("DV tone mapping", dvToneFallback + ": " + DvDolbyStyle::FallbackName(f.trims)); else m_release("DV tone mapping");
		const bool dvToneL1Missing = m_toneDolbyRunning && !(renderImage.color.hdr.max_pq_y > 0.0f && renderImage.color.hdr.avg_pq_y > 0.0f);
		if (dvToneL1Missing) m_engage("DV tone mapping scene values", "L1 missing: the Dolby-style curve uses mid-range scene values"); else m_release("DV tone mapping scene values");
		if (m_toneDolbyRunning && static_cast<int>(dvToneL1Missing) != m_toneL1Logged)
		{
			m_toneL1Logged = dvToneL1Missing ? 1 : 0;
			// VPV-FALLBACK DV tone mapping scene values (engaged above)
			DebugLog::Log("DV tone mapping (Dolby-style): libplacebo %s the scene values (hdr.max_pq_y=%.4f avg_pq_y=%.4f)%s", dvToneL1Missing ? "does NOT receive" : "receives",
				renderImage.color.hdr.max_pq_y, renderImage.color.hdr.avg_pq_y, dvToneL1Missing ? "; L1 missing -> mid-range fallback" : "");
		}
		m_toneStatus = DvDolbyStyle::StatusText(dvToneDolby ? DvDolbyStyle::Mode::DolbyStyle : DvDolbyStyle::Mode::Libplacebo,
			m_toneDolbyRunning, f.libplaceboCurve, dvToneFallback, f.trims, dvToneL1Missing);
		if (f.trims || !m_trimsLogged.empty())
		{
			m_pending.ran = true;
			std::string state;
			const bool dvPicture = state.empty() && renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION &&
				f.dm && f.dm->valid;
			const ExtendedRange::OutputTransfer trimsTrc = ExtendedRange::DescribeOutputTransfer(target.color);
			const bool pq = trimsTrc.pq, gammaSignal = trimsTrc.supported && !trimsTrc.pq;
			std::string params;
			DvTrimSelection::Selection selection;   // feat/dv-l8: L8, else L2, else none
			if (!f.trims || !f.trimsStageRuns)
				state = "off";
			else if (!dvPicture)
				state = "idle (no Dolby Vision picture with DM)";
			else if (target.lut)
				state = "off with a calibration LUT (it would act after the LUT)";
			else if (!pq && !gammaSignal)
				state = "off for this output transfer (PQ, gamma, BT.1886 or sRGB outputs only)";
			else
			{
				selection = hasPreSelection ? preSelection : DvTrimSelection::Select(*f.dm, display.hdr.max_luma, displayGamut, f.dvFidelity, &m_fidelitySwitches);
				m_trimsSelection = selection; m_trimsEvaluated = true;
				m_trimsTargetNits = display.hdr.max_luma;
				if (!selection.apply)
					state = std::string("neutral: ") + selection.reason;
				else
				{
					if (!m_trimsConfigured) { ConfiguredShaderRule rule; rule.name = "dv_trims"; rule.filename = "DV trims.glsl"; m_trimsHook.Configure({ rule }); m_trimsConfigured = true; }
					m_trimsHook.Ensure(hookTemplates);
					const bool trimsLoaded = m_trimsHook.SubmittedCount(false) > 0;
					m_trimsWillRun = trimsLoaded; m_trimsSaturationGain = trimsLoaded ? DvTrimSelection::PeakSaturationGain(selection.params) : 1.0;   // S2-M1 / FIX1 SHOULD 2
					m_trimAuthoredTargetNits = trimsLoaded ? selection.targetMaxNits : 0.0;   // W23-DV-H1
					// Review C4: the luminance coefficients of the output's own primaries.
					// GEM-016 (Gemini colour-dv-hdr PERF-6, as written): kr / kg / kb and the toLms / fromLms parameters
					// cached, keyed by display.primaries (and the ICtCp switch), instead of recomputed (a matrix inversion) per frame.
					if (!m_primariesCache.valid || m_primariesCache.primaries != display.primaries ||
						m_primariesCache.ictcp != m_toneDolbyRunning)
					{
						const pl_raw_primaries* prim = pl_raw_primaries_get(display.primaries);
						double kr = LumaCoeff::kBt709Kr, kg = LumaCoeff::kBt709Kg, kb = LumaCoeff::kBt709Kb;
						if (prim)
						{
							const double red[2] = { prim->red.x, prim->red.y }, green[2] = { prim->green.x, prim->green.y };
							const double blue[2] = { prim->blue.x, prim->blue.y }, white[2] = { prim->white.x, prim->white.y };
							DolbyVisionTrims::LuminanceWeights(red, green, blue, white, kr, kg, kb);
						}
						m_primariesCache.valid = true;
						m_primariesCache.primaries = display.primaries;
						m_primariesCache.ictcp = m_toneDolbyRunning;
						m_primariesCache.kr = kr;
						m_primariesCache.kb = kb;
						m_primariesCache.ictcpParams = DvDolbyStyle::ShaderParameters(m_toneDolbyRunning, prim);   // dv_space + output RGB -> LMS
					}
					const double kr = m_primariesCache.kr, kb = m_primariesCache.kb;
					const ParameterList& ictcp = m_primariesCache.ictcpParams;
					// The parameters in the order the host always set them; the S2 segment sets them.
					trimsWanted = true;
					DvTrimSelection::AppendShaderParameters(selection.params, trimsParams);   // GEM-016: into the reused buffer
					trimsParams.insert(trimsParams.end(), ictcp.begin(), ictcp.end());
					trimsParams.push_back({ "dv_signal_pq", pq ? 1.0 : 0.0 });
					trimsParams.push_back({ "dv_gamma", f.outputGamma });
					trimsParams.push_back({ "dv_trc_kind", static_cast<double>(trimsTrc.kind) });   // GEM-008: 0 power, 1 BT.1886, 2 sRGB
					trimsParams.push_back({ "dv_trc_param", trimsTrc.param });                      // GEM-008: BT.1886 black offset b
					trimsParams.push_back({ "dv_peak_nits", display.hdr.max_luma });
					// GEM-012 (AMEND): the per-pixel constants once per frame on the CPU, from the CPU reference's own maths.
					trimsParams.push_back({ "dv_peak_pq", DvMath::PqFromNits(display.hdr.max_luma) });
					trimsParams.push_back({ "dv_near_black_nits", DvMath::NitsFromPq(DolbyVisionTrims::kNearBlackPq) });
					trimsParams.push_back({ "dv_kr", kr });
					trimsParams.push_back({ "dv_kb", kb });
					// R2-FIX-DVFID H1: T2.1 / T2.2 shader paths only with their switches (0 = the base's maths).
					DvHostFidelity::AppendToneCurveParams((m_fidelitySwitches.toneChroma && m_toneDolbyRunning) ? m_lastToneCurve.ToToneCurveParams() : DvFidelity::ToneCurveParams(), trimsParams);
					trimsParams.push_back({ "dv_hue_ictcp", m_fidelitySwitches.ictcpHue ? 1.0 : 0.0 });
					m_pending.collect = true;   // state and params once the segment has collected
				}
			}
			m_pending.state = state;
			m_pending.params = params;
			m_pending.selection = selection;
			m_pending.dvPicture = dvPicture;
			m_pending.pq = pq;
			m_pending.gammaSignal = gammaSignal;
			m_pending.peak = display.hdr.max_luma;
		}
		// The comparison capture runs in the host through the WP-17 adapter (TakeTrimsSelection).
	}

	// PRE_OUTPUT, phase 2: after the S2 segment collected (collected = how many trims hooks it
	// added): the trims' state, status, fallback entry, logs, and the reference conditions.
	void FinishTrims(size_t collected)
	{
		const Pending& p = m_pending;
		// Audit M-3 (2026-10-25): the reference conditions (curve, L6 / L0 mastering, L9, L11, the
		// trims when they ran) for EVERY DV picture with DM - the CAM16 stage needs them with or
		// without dv_trims.
		if (p.dvTonePicture) {
			m_referenceConditions = DvDolbyStyle::Conditions(*p.dm, p.selection, m_toneDolbyRunning, p.libplaceboCurve, p.selection.l8FromExtension ? p.dvFidelity : nullptr);
			if (!m_trimsWillRun || (p.collect && collected == 0)) m_referenceConditions.trimApplied = false;
		} else m_referenceConditions = DvDolbyStyle::ReferenceConditions(); // no DV reference after DV -> HDR10 (bug hunt 37 S10)
		if (!p.ran)
			return;
		std::string state = p.state;
		std::string params = p.params;
		const DvTrimSelection::Selection& selection = p.selection;
		const bool dvPicture = p.dvPicture, pq = p.pq, gammaSignal = p.gammaSignal, lut = p.lut, trims = p.trims;
		if (p.collect)
		{
			state = collected == 0 ? "NOT applied (shaders\\DV trims.glsl did not load)" :
				std::string("active: ") + selection.reason;
			if (collected > 0)
				params = DvTrimSelection::Describe(selection);
		}
		{
			// test/dv-synthetic 2026-10-24 (no silent fallbacks): dv_trims on, a DV picture with DM,
			// but the trim cannot act (a calibration LUT, an unsupported output transfer, the shader
			// missing): listed. Neutral (no L2 for this picture) is the trims' own answer, not a fallback.
			// GEM-004 (Gemini MUST-4 part 2, AMEND): the dm_trims slot switched off is OFF, not a fallback (F-12).
			const bool trimsEffective = p.trims && p.trimsStageRuns;
			m_trimsStatus = DvTrimSelection::StatusText(trimsEffective, selection);
			m_trimsShaderMissing = state.compare(0, 11, "NOT applied") == 0;
			// Audit 5: L8 present but every L8 target unknown and no L2: nothing applies - listed too.
			const bool dvTrimsUnknownTargets = dvPicture && selection.level == DvTrimSelection::Level::None && selection.l8Unresolved > 0;
			if (trimsEffective && dvPicture &&
				(lut || (!pq && !gammaSignal) || m_trimsShaderMissing || dvTrimsUnknownTargets))
				m_engage("Dolby Vision trims", dvTrimsUnknownTargets && !lut && (pq || gammaSignal) && !m_trimsShaderMissing ?
					"L8 trims present but every L8 target is unknown (no L10, not a known preset) and no L2: none applied" : state);
			else
				m_release("Dolby Vision trims");
			// Review S5: the reason on change; the parameters (they follow the
			// scene) at most every 10 s, and only when they changed.
			if (state != m_trimsLogged)
			{
				m_trimsLogged = trims ? state : std::string();
				DebugLog::Log("Dolby Vision trims (non-certified): %s (display peak %.1f nits)", state.c_str(),
					static_cast<double>(p.peak));
			}
			const ULONGLONG trimsNow = GetTickCount64();
			if (!params.empty() && params != m_trimsParamsLogged &&
				(m_trimsParamsTick == 0 || trimsNow - m_trimsParamsTick >= 10000))
			{
				m_trimsParamsLogged = params;
				m_trimsParamsTick = trimsNow;
				DebugLog::Log("Dolby Vision trims (non-certified): %s", params.c_str());
			}
		}
	}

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
		const DolbyVisionTunnelFrameMetadata* dm = nullptr;
		const DvFidelity::FrameExtension* dvFidelity = nullptr;
	};
	Pending m_pending;
	// GEM-016: the output primaries' luminance weights and ICtCp matrices, recomputed only when the primaries change.
	struct PrimariesCache
	{
		bool valid = false;
		pl_color_primaries primaries = PL_COLOR_PRIM_UNKNOWN;
		bool ictcp = false;
		double kr = 0.0, kb = 0.0;
		ParameterList ictcpParams;
	};
	PrimariesCache m_primariesCache;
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
};

template<class DolbyMetaT>
inline bool DolbyVisionTunnelR10SdrPassthrough(VideoFrameEncoding e, const DolbyMetaT& d) { return (e == VideoFrameEncoding::R10b || e == VideoFrameEncoding::R10l) && !d.valid && d.allowSdrFallback && (d.rgbBitAlignment == 1 || d.rgbBitAlignment == 2); }
