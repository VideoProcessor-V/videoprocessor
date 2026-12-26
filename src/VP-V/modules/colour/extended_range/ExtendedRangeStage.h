// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>

#include <libplacebo/renderer.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// vprenderer/PassTimerHook.h: the renderer's shared pass timer (A2 status line).
namespace PassTimerHook
{
	class Hook;
}

// WP-13 (integration batch 1): the colour.extended_range glue that lived in the renderer host
// (LibplaceboVideoRenderer.cpp RenderLocked, the hook-failure scan and the crossfade's late
// restore) as one VP-V stage object. The host keeps one call per hook point:
//
//   extendedRange.Prepare(frame, renderImage.color, target.color, frameHooks)   per frame
//   extendedRange.NoteDisabledHooks(errors.disabled_hooks, errors.num_disabled_hooks)
//   extendedRange.LateRestore()                                                 crossfade mix
//   extendedRange.Release()                                                     GPU teardown
//
// The decision, the colour relabel, the hook placement and the log lines are exactly today's
// (moved, not changed): the move commit is byte-identical. The maths stays in ExtendedRange.cpp.
// Threading: render thread only (as the host code it replaces), except StatusShown (A2): the status thread stores the
// pass-timer pointer atomically (release/acquire) and copies the line under its own lock; every read of the timer stays on the render thread.
namespace ExtendedRangeStage
{
	// What the host knows about this frame (all plain values; the stage reads no host state).
	struct Frame
	{
		bool preserve = false;              // activeSettings.preserveExtendedRange
		bool moreCases = false;             // activeSettings.extendedRangeMoreCases
		bool hdrDynamicToneMapping = false; // renderParams.peak_detect_params != nullptr
		bool temporalActive = false;        // temporalRenderer.Active()
		bool temporalMixing = false;        // temporalRenderer.Mixing()
		bool singlePlaneRgb = false;        // renderImage.num_planes == 1 (the carry's texture form)
		const pl_custom_lut* targetLut = nullptr;          // target.lut
		enum pl_lut_type targetLutType = PL_LUT_UNKNOWN;   // target.lut ? target.lut_type : UNKNOWN
		// The slot switch (pipeline_slots_off, Original pathway): off decides exactly as
		// preserve_extended_range off (no relabel, no hooks): byte-identical to the switch off.
		bool slotRuns = true;
		// F53: optional HDR/DV-to-SDR remainder space & float-input facts (default off = legacy behavior).
		bool hdrToSdr = false;
		ExtendedRange::HdrRemainderSpace hdrRemainderSpace = ExtendedRange::HdrRemainderSpace::None;
		bool hdrSourceIsFloat = false;
	};

	// The ExtendedRange::Settings today's host code builds from the two keys and the peak detection.
	ExtendedRange::Settings SettingsFor(const Frame& frame);

	// F53: populate HDR/DV-to-SDR remainder space & float-input facts directly from the live pl_frame + target color space.
	void PopulateHdrToSdrFacts(Frame& frame, const pl_frame& sourceFrame, const pl_color_space& targetColor);

	// F53: build the complete host Stage::Frame from live renderer state + pl_frame/target.
	Frame BuildHostFrame(bool preserve, bool moreCases, bool hdrDynamicToneMapping,
		bool temporalActive, bool temporalMixing,
		const pl_frame& sourceFrame, const pl_frame& targetFrame, bool slotRuns);

	class Stage
	{
	public:
		// Decides on this frame's source and target, relabels sourceColor when active and places the
		// carry/restore hooks in `hooks` (ExtendedRange::Prepare). Returns true when sourceColor was
		// relabelled (the temporal renderer's retained frames then get the same label).
		bool Prepare(const Frame& frame, pl_color_space& sourceColor, const pl_color_space& targetColor,
			std::vector<const pl_hook*>& hooks);

		// libplacebo's disabled-hook list after a render: a disabled carry/restore turns the
		// feature off until the hooks are rebuilt (Release; logged once; visible through Fallback()).
		void NoteDisabledHooks(const uint64_t* disabled, int count);

		const pl_hook* LateRestore() const { return hooks.LateRestore(); }
		void Release();

		// The last frame's decision and whether libplacebo's frame mix clipped BTB on it.
		const ExtendedRange::Decision& LastDecision() const { return decision; }
		bool MixClipsBtb() const { return mixClipsBtb; }
		bool HookFailed() const { return hookFailed; }
		// ADR-0001/0002: the "Fallbacks engaged" decision for the last frame (the wording lives in
		// FallbackCatalog::BtbWtw). Design exclusions (HDR source, output primaries, ...) are not
		// downgrades and stay status-only.
		// A slot switched off is a choice, not a downgrade (released).
		FallbackCatalog::Decision Fallback(bool preserveRequested) const;

		// A2 (OD 11-11 15:09 "BTB/WTW shown as a status line with its cost, no viewer off switch"): the Ctrl+I "BTB/WTW:"
		// line. Status thread: `timers` (the renderer's pass timer, alive as long as the renderer) is published atomically
		// (release/acquire), and the line Prepare last published is returned: "kept (GPU <x> ms avg per timed frame, 1 in <N> sampled)",
		// "kept (cost not measured yet)", "not needed: <reason>", "off (...)" or the clipped text; empty on the Original
		// pathway (preserve off) and before the first Prepare (or after Release).
		std::string StatusShown(const PassTimerHook::Hook* timers) const;

		// The carry/restore hook objects (status readouts; WP-5 idle release once it lands).
		ExtendedRange::Hooks& CarryHooks() { return hooks; }
		const ExtendedRange::Hooks& CarryHooks() const { return hooks; }

	private:
		ExtendedRange::Hooks hooks;
		ExtendedRange::Decision decision{};
		bool hasDescribedDecision = false;
		ExtendedRange::Decision lastDescribeDecision{};
		std::string cachedDescription;
		int logged = -1;            // the last logged decision
		std::string described;      // the last logged description (audit 2026-10-16)
		bool hookFailed = false;    // libplacebo disabled a hook: off until Release() (SCO-C-5)
		bool mixLogged = false;     // hunt 2 (08 #2): BTB lost in libplacebo's frame mix, logged
		bool mixClipsBtb = false;
		bool slotRuns = true; const pl_custom_lut* scannedLut = nullptr; uint64_t scannedLutSignature = 0;
		// A2 status line: render thread builds it (PublishStatus, end of Prepare); the status thread reads `shown`.
		void PublishStatus(bool preserve);
		mutable std::atomic<const PassTimerHook::Hook*> statusTimers{ nullptr };   // release in StatusShown/Release, acquire in PublishStatus
		mutable std::mutex shownMutex;
		std::string shown;          // under shownMutex
		std::string published;      // render thread: the last line given to `shown`
		bool statusPublishedValid = false;
		bool publishedPreserve = false;
		bool publishedSlotRuns = false;
		FallbackCatalog::BtbWtwClip publishedClip = FallbackCatalog::BtbWtwClip::None;
		ExtendedRange::Reason publishedReason = ExtendedRange::Reason::Off;
		std::string costText;       // render thread: the last cost figure read from the pass timer
		double costNextSeconds = 0.0;
	};
}
