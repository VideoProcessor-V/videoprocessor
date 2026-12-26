// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// WP-15 (integration batch 1): the Dynamic Drive host adapter, render-thread side.
//
// The renderer's Impl owns one DynamicDriveFrame. It holds what the render path used to keep
// for the LED drive (the module pointer the outer host publishes, the measurement hook, the
// LED compensation hook chain, the hook parameters, the once-only log latches) and does the
// per-frame work that used to sit inline in the render function:
//
//   DecideFrame      gain in: BeginFrame / BeginFrameAhead, the look-ahead's raw transfer,
//                    the measurement geometry (active picture, peak boxes, picture-only masks,
//                    grain map) and this frame's S2 decisions (which LED stages run, the
//                    compensation parameters). The S2 segment emits the hooks (merge audit C1);
//   AfterCollect     with S2's compensation-hook count: whether the compensation ran (module
//                    findings item 1; compensate holds full drive while nothing compensates or
//                    nothing measures, visibly: "Fallbacks engaged: LED drive ...");
//   OnHookErrors     libplacebo's disabled hooks (the compensation chain, the measurement pass);
//   CollectMeasurements  stats out: finished readbacks to the module.
//
// The host keeps one call per hook point (docs/design/wp15-led-callsites.md). Pixel work stays
// in the S2 stages (LedMeasurementHook, "LED compensation.glsl"); nothing here touches pixels.
// Threading: render thread, except the DynamicDriveShared calls (Publish*, Module,
// WantedLookaheadFrames), which any thread may make (atomics, as before).
// VP-only (not upstreamable).

#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveHost.h>
#include <VP-V/modules/drive/led_measure/LedMeasurementHook.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <vprenderer/HdrPeakAnalysisCrop.h>
#include <VP-V/modules/scaling/output/NlsMaskMapping.h>
#include <VP-V/core/lib/QueuedFrameStatistics.h>
#include <SubtitleBoxDetector.h>
#include <SubtitleCutPaste.h>
#include <video_frame_formatter/IVideoFrameFormatter.h>

#include <libplacebo/renderer.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct VpvDolbyVisionMetadata;

namespace LedDrive
{
	class LedDriveModule;

	// The facts of one frame the per-frame work reads; filled by the host from its locals.
	struct DynamicDriveFrameInputs
	{
		const pl_frame* image = nullptr;           // the frame as rendered (colour, crop)
		const pl_frame* target = nullptr;          // this frame's target (colour, shown crop)
		const pl_frame* screen = nullptr;          // the whole output (the script's screenshot)
		const pl_render_params* params = nullptr;  // colour-map parameters
		const CustomHookChain::TemplateValues* hookTemplates = nullptr;
		const std::string* sourceRange = nullptr;  // "full" / "limited" / anything else = unknown
		// The gamma this frame's output is encoded for (the host's LedDisplayGamma of the target
		// transfer): the gamma boost's base (delta 4), not the projector's compensation_eotf.
		double displayGamma = 2.2;
		// FIX1 MUST 6: colour.appearance runs this frame; it owns the screen-brightness correction, so gamma_boost steps aside.
		bool appearanceActive = false;
		double captureRateHz = 0.0;                // measured (film rate under a pulldown lock)
		double nominalSourceRateHz = 0.0;
		// The render-ahead schedule's next vsync in QPC seconds, when render-ahead plans this
		// frame (renderAheadActive); the gain and drive then use the refresh it lands on.
		bool renderAheadActive = false;
		double renderAheadNextVsyncSeconds = 0.0;
		uint64_t sourceSequence = 0;
		const HdrPeakAnalysisCrop::TrustedPicture* trustedPicture = nullptr;
		// led_picture_only: the detected subtitle and a moved subtitle's places (source raster).
		const SubtitleBoxResult* subtitle = nullptr;
		int sourceWidth = 0;
		int sourceHeight = 0;
		SubtitleBoxPadding subtitlePadding{};
		bool subtitleComposed = false;
		const SubtitleCutPasteGeometry* relocatedSubtitle = nullptr;
		// NLS warps the picture before the scaler (masks follow its map when it is known).
		bool nlsSubmitted = false;
		std::function<NlsMaskMapping::Mapping()> nlsMapping;   // asked only for picture-only masks under NLS
		// Delta 8 R2: the adaptive downscaler's grain map when it was used this frame, else null.
		pl_tex grainMap = nullptr;
		float grainFloor = 0.0f;
		// Which LED slots the registry runs this frame.
		bool measureSlotRuns = false;
		bool compensationSlotRuns = false;
		// T2.3: DV L5 active-area metadata for frame-0 cold-start bar exclusion before automatic_crop settles.
		const VpvDolbyVisionMetadata* dvMetadata = nullptr;
		// F131: true when the host is redrawing a non-video frame rather than a new video frame.
		// Currently wired for the idle-restore neutral repaint only (host menu redraw is not connected).
		// Non-video redraws do NOT reset the led_idle_restore_s timer; during an idle-restore neutral repaint
		// they emit gain = 1.0 and trigger the deferred projector light raise once presented.
		bool nonVideoRedraw = false;
		// F55 / F74: resolved output bit depth override from OutputDepthPolicy::Resolve (0 = use target.repr).
		int resolvedOutputBitDepth = 0;
		// Audit C S1: true on a confirmed scene cut so ActiveRectSettler adopts a new valid bar rect immediately.
		bool sceneCut = false;
		// Audit C S1 / B4: true when P4 stats confirm a readable full-frame picture with no black bars
		// (releases previously settled bars at a cut or after kDefaultSettleFrames; dark/unreadable stays false).
		bool readableNoBars = false;
	};

	class DynamicDriveFrame : public DynamicDriveShared
	{
	public:
		// walkObserver: the Impl's statistics observer of the queued-frame walk (DynamicDriveShared);
		// fallbacks: the Impl's "Fallbacks engaged" registry; loader: the Impl's GLSL hook loader
		// (for "LED compensation.glsl").
		DynamicDriveFrame(std::shared_ptr<QueuedFrameStatistics::IObserver>& walkObserver,
			FallbackStatus::Registry& fallbacks, CustomHookChain::Loader loader);
		DynamicDriveFrame(const DynamicDriveFrame&) = delete;
		DynamicDriveFrame& operator=(const DynamicDriveFrame&) = delete;

		// Published by the outer host (any thread): see DynamicDriveShared.

		// --- render thread ---
		// The intent interpreter's LED limits; true when they reached a module (the caller then
		// records them as sent).
		bool SendIntentLimits(double shadowMinimumShare, double ambientBlackNits, double displayBlackNits);
		// Gain in and this frame's LED decisions for the S2 segment (integration group C, merge
		// audit C1): fills colour.ledBlock / ledMeasure / ledCompensation and the compensation
		// parameters. The S2 segment (OutputSegments::OutputColourSegment, built on Measurement()
		// and Compensation()) is the ONLY emitter of the measurement and compensation hooks.
		void DecideFrame(const DynamicDriveFrameInputs& in, OutputSegments::ColourFrame& colour);
		// R3 (resync_event on), before DecideFrame on the frame that carries the change: a FULL
		// resync restarts the LED's look-ahead, holds the gain until the new source's first
		// measurement and puts CNTR at its baseline (LedDriveModule::OnSourceRestart); a timing
		// event restarts the frame-period smoothing. A continuity slip holds (nothing). Returns
		// whether a module received it.
		bool OnResync(bool full, bool timing, uint64_t sourceSequence, double sourceRateHz);
		// F140: Decoupled seek scene-jump hook so Dynamic Drive restarts even when resync_event is off.
		bool OnSeekSceneJump(uint64_t sourceSequence, double sourceRateHz);
		// After S2's Collect, with the compensation hooks it pushed (ColourCounts::ledCompensation)
		// and optionally how many were loaded (ColourCounts::ledCompensationLoaded, for GEM-200 identity skip):
		// the compensation-unavailable / measurement-off holds, the gamma-boost entry and the
		// module's fallback entries.
		void AfterCollect(const DynamicDriveFrameInputs& in, size_t compensationHooks, size_t compensationLoaded = 0);
		// The hook objects the S2 segment holds by reference.
		MeasurementHook& Measurement() { return measurement; }
		CustomHookChain::Chain& Compensation() { return compensation; }
		// libplacebo's disabled hooks after the render (pl_renderer_get_errors).
		void OnHookErrors(const uint64_t* disabledSignatures, int count);
		// Stats out: finished measurements (a few frames old; never waits). Audit fix 4 (fx/dv-frame-quiet): while the frame is
		// armed (DeferredCopies) the readback Map is recorded and runs after the frame's submit, not inside libplacebo's frame.
		void CollectMeasurements();
		// The measurement pass (the de-judder extras leave it out).
		const pl_hook* MeasurementHookPointer() const { return measurement.Hook(); }
		// True when DecideFrame used DV L5 cold-start bounds for LED measurement on this frame.
		bool LastFrameUsedL5() const { return frameUsedL5; }
		// Audit C S1: most recent temporally settled active picture rectangle used for LED measurement.
		const VpUnit::SourceStats::ValidatedActivePicture& SettledActivePicture() const { return activeRectSettler.Settled(); }
		// F131: call after a neutral non-video repaint has been rendered/shown (also called automatically at
		// the end of CollectMeasurements) to complete a deferred idle-restore light raise.
		void NotifyNeutralRedrawShown();
		// Renderer teardown / GPU reset: hooks released, the chain reconfigured on next use.
		void Release();

		// The picture-only masks (Bug hunt 2, led_picture_only): output-relative rectangles for
		// the GPU pass and source-raster rectangles for the look-ahead. Returns the count.
		static int PictureOnlyMasks(const DynamicDriveFrameInputs& in, MeasurementRect* masks,
			PixelRect* sourceMasks);
		// Module findings 2026-10-24 item 1: the reason the compensation cannot run this frame
		// (empty = it runs). collected: hooks the chain submitted; runtimeDisabled: libplacebo
		// disabled the chain's hook.
		static std::string CompensationUnavailable(bool slotRuns, size_t collected, bool runtimeDisabled);
		// Owner decision 2026-10-25: the reason compensate holds full drive for its measurement
		// (empty = the measurement runs).
		static std::string MeasurementUnavailable(bool slotRuns, bool passDisabled);

		// Fallback ids this adapter engages in the host's registry.
		static constexpr const char* kMeasurementFallbackId = "LED measurement";
		static constexpr const char* kBoostFallbackId = "gamma boost";
		static constexpr const char* kConfigFallbackId = "Dynamic Drive";   // bug hunt 31 H1
		static constexpr const char* kProfileFallbackId = "Dynamic Drive profile"; // D4 #4
		// Bug hunt 31 H1: the "Dynamic Drive" entry's text for a rejected configuration ("" = released).
		static std::string RejectionReason(const std::string& validationError);
		// D4 #4: the "Dynamic Drive profile" entry's text for an invalid/missing profile_file ("" = released).
		static std::string ProfileProblemReason(const std::string& problem);

	private:
		void CollectMeasurementsNow();
		static void CollectDeferredThunk(void* self, int);
		std::shared_ptr<int> collectAlive = std::make_shared<int>(0);   // the deferred collection is skipped if this object is gone
		void Engage(const char* id, const std::string& reason);
		void ReleaseFallback(const char* id);
		void MergeModuleFallbacks(const std::shared_ptr<LedDriveModule>& led);
		void UpdateMeasurementFallback();

		FallbackStatus::Registry& fallbacks;
		MeasurementHook measurement;
		CustomHookChain::Chain compensation;
		bool compensationConfigured = false;
		bool compensationRuntimeDisabled = false;   // libplacebo disabled the chain's hook (until Release)
		uint64_t rawTransferSignature = 0;
		bool boostMissingLogged = false;
		bool measurementDisabledLogged = false;
		double lastLoggedBoostExponent = 1.0;
		uint64_t lateNoteTick = 0;               // GetTickCount64 of the last readback-ring note
		std::string readbacksReason;             // that note, without counts
		std::string readbacksEngagedReason;      // the text the entry shows now
		bool readbacksLosing = false;
		bool boostEngaged = false;
		uint64_t rejectionSeen = 0;              // the RejectionGeneration last shown (bug hunt 31 H1)
		uint64_t profileProblemSeen = 0;         // the ProfileProblemGeneration last shown (D4 #4)
		bool readbackDowngraded = false;         // the measurement's non-blocking readback failed (bug hunt 31 M1)
		// DecideFrame -> AfterCollect (render thread, one frame).
		std::shared_ptr<LedDriveModule> frameModule;
		double frameBoostExponent = 1.0;
		bool frameCompensationIdentity = false;
		bool frameBlock = false;             // the gamma boost entry is engaged (audit N1)
		bool frameUsedL5 = false;            // T2.3: L5 cold-start bounds actually seeded LED measurement this frame
		bool frameCompletesIdleNeutralRedraw = false; // F131: current non-video redraw completes deferred idle light raise
		VpUnit::SourceStats::ActiveRectSettler activeRectSettler; // Audit C S1: steady measurement picture rect
		std::vector<std::string> mergedModuleFallbackIds; // module entry ids engaged last frame (audit N1; GEM-185)
		std::vector<FallbackStatus::Entry> scratchModuleEntries;
		std::vector<std::string> scratchModuleIds;
	};
}
