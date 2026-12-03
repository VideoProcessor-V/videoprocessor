#pragma once
/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// F-8 (m2-dv findings, owner rule vp-either-or-overlaps): the either/or between VP's HDR inference
// (HdrInferenceTracker: BT.2020 at 10/12-bit or 8-bit with an LLDV indication, DV-tunnel and
// explicit-settings gates, signal epochs, the picture-statistics SDR veto) and Bill's candidate
// decision (BT.2020 + SDR EOTF + no HDR InfoFrame, confirmed after 1.5 s; used only while both HDR
// modes are Follow input (LLDV), as upstream). The dialog flow around the decision stays VP's.
//
// Key: [vpv] hdr_inference = vp | original (default vp: the behaviour since 2026-10-17).
// The selection is gated through the slot registry on input.signal: the Original pathway puts
// input.signal in its upstream form (PipelineSlots::Registry::UpstreamForm), which selects Bill's
// heuristic whatever the key says; so does input.signal not running. (input.signal is a host slot
// that pipeline_slots_off cannot switch off today, so in practice the gate is the Original
// pathway; the check stays general.)
//
// Both sides keep [general] newlldv as the master switch (it is Bill's key) and newlldv_sdr_veto
// (VP's veto; inert in the original heuristic, which has none).
//
// Used by the GUI start-up (VideoProcessorApp: /hdr_inference <effective>) and by the renderer's
// settings dump / status. Header-only, C++14.
#include <ConfigFile.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>

#include <string>

namespace HdrInferenceChoice
{
	enum class Mode { Vp, Original };

	constexpr const char* kKey = "hdr_inference";
	constexpr const char* kSection = "vpv";

	inline const char* Name(Mode mode) { return mode == Mode::Original ? "original" : "vp"; }

	// "vp" / "original" (case and separators as ConfigFile normalises them); anything else: false.
	inline bool Parse(const std::string& text, Mode& mode)
	{
		const std::string value = ConfigFile::NormalizeName(text);
		if (value == "vp") { mode = Mode::Vp; return true; }
		if (value == "original") { mode = Mode::Original; return true; }
		return false;
	}

	// The mode in effect: the setting, unless the registry has input.signal in its upstream form
	// (Original pathway) or not running - then Bill's heuristic.
	inline Mode Effective(Mode setting, const PipelineSlots::Registry& registry)
	{
		if (registry.UpstreamForm(PipelineSlots::Id::InputSignal) || !registry.Runs(PipelineSlots::Id::InputSignal))
			return Mode::Original;
		return setting;
	}

	struct Resolved
	{
		Mode setting = Mode::Vp;      // what the key says (default vp)
		Mode effective = Mode::Vp;    // after the slot gate
		bool originalPathway = false; // [vpv] pipeline_original_pathway = on
		std::string problem;          // an unreadable value (kept at the default, reported)
	};

	// From the configuration file the way the renderer reads the VP-V globals ([vpv], then
	// [vprenderer] for older files).
	inline Resolved FromConfig(const ConfigFile& config)
	{
		Resolved r;
		std::string raw;
		if (config.TryGetString(kSection, kKey, raw) || config.TryGetString("vprenderer", kKey, raw))
			if (!Parse(raw, r.setting))
				r.problem = std::string(kKey) + " '" + raw + "' (vp|original)";
		std::string pathway;
		if (config.TryGetString(kSection, "pipeline_original_pathway", pathway) ||
			config.TryGetString("vprenderer", "pipeline_original_pathway", pathway) || config.TryGetString("vpvr.display", "pipeline_original_pathway", pathway) || config.TryGetString("display", "pipeline_original_pathway", pathway))
			r.originalPathway = ConfigFile::NormalizeName(pathway) == "on";
		PipelineSlots::Registry registry;
		if (r.originalPathway)
			registry.ApplyOriginalPathway();
		r.effective = Effective(r.setting, registry);
		return r;
	}

	// One line for logs and the state report.
	inline std::string Describe(const Resolved& r)
	{
		std::string text = std::string("HDR inference: ") + (r.effective == Mode::Original ?
			"Bill's candidate decision (original newlldv heuristic)" : "VP inference");
		if (r.effective != r.setting)
			text += " (hdr_inference " + std::string(Name(r.setting)) + "; the Original pathway selects Bill's)";
		if (!r.problem.empty())
			text += "; invalid " + r.problem + ", kept vp";
		return text;
	}

	// Whether a confirmed candidate may be USED (PQ applied) under the current HDR modes, exactly
	// as each side decides it: Bill's isHDFuryLLDV needs both modes "Follow input (LLDV)"
	// (IsNewLldvModeSelected); VP's inference uses its own HdrSettingsPermitInference result. The
	// candidate itself is tracked independently of the modes on both sides, so a mode change never
	// resets it and PQ applies as soon as the modes allow it.
	inline bool ModesPermit(bool originalHeuristic, bool lldvModesSelected, bool vpModesPermit)
	{
		return originalHeuristic ? lldvModesSelected : vpModesPermit;
	}

	// From sibling vpv.cfg (with non-destructive legacy fallback to VideoProcessor.cfg when vpv.cfg
	// does not exist; fail-closed if vpv.cfg exists on disk with load/parse errors).
	inline Resolved Load()
	{
		ConfigFile hostConfig;
		ConfigFile effectiveConfig;
		if (hostConfig.Load(ConfigFile::DEFAULT_FILENAME, ConfigFile::ReadPolicy::Fresh))
		{
			std::string sidecarErr;
			if (!Vpv::SidecarConfig::LoadEffective(hostConfig, effectiveConfig, nullptr, &sidecarErr))
			{
				Resolved r;
				r.problem = sidecarErr.empty() ? std::string("vpv.cfg load failed") : sidecarErr;
				return r;
			}
			return FromConfig(effectiveConfig);
		}
		const std::string hostHint = !hostConfig.GetLoadedPath().empty()
			? hostConfig.GetLoadedPath()
			: std::string(ConfigFile::DEFAULT_FILENAME);
		if (Vpv::SidecarConfig::SidecarExistsFor(hostHint))
		{
			const std::string vpvPath = Vpv::SidecarConfig::ResolveVpvConfigPath(hostHint);
			if (!effectiveConfig.Load(vpvPath, ConfigFile::ReadPolicy::Fresh) ||
				!effectiveConfig.GetWarnings().empty())
			{
				Resolved r;
				r.problem = !effectiveConfig.GetWarnings().empty()
					? ("vpv.cfg parse warning: " + effectiveConfig.GetWarnings().front())
					: ("vpv.cfg load failed: " + vpvPath);
				return r;
			}
			return FromConfig(effectiveConfig);
		}
		return Resolved();
	}

	// The start-up log line (no silent override, audit 3): what runs, and why when the selection on
	// the command line differs from the configuration or the Original pathway overrode the key.
	inline std::string StartupLine(bool selectedOriginal, const Resolved& fromConfig)
	{
		const Mode selected = selectedOriginal ? Mode::Original : Mode::Vp;
		if (selected == fromConfig.effective)
			return Describe(fromConfig);
		return std::string("HDR inference: ") + (selectedOriginal ? "Bill's candidate decision (original newlldv heuristic)" :
			"VP inference") + " (/hdr_inference on the command line; the configuration says " + Name(fromConfig.effective) + ")";
	}
}
