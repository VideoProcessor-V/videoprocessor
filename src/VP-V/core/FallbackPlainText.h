// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <string>

// One plain sentence per FallbackCatalog id, for the one-time on-screen notice (ADR-0001: no
// silent fallbacks). The ids are the stable names in FallbackCatalog.h (not edited here); the
// catalog's own reasons stay the technical text for Ctrl+I and the log. Header-only, pure, C++14.
namespace FallbackPlainText
{
	// The sentence for an id, or "" when the id is not in the catalog.
	inline const char* Sentence(const std::string& id)
	{
		struct Entry { const char* id; const char* text; };
		static const Entry table[] = {
			{ "dither", "The smooth-gradient dither was replaced by the standard one" },
			{ "dither vectors matcher", "The smooth-gradient dither is following motion from this frame's own estimate" },
			{ "dither vectors on demand", "The smooth-gradient dither is following motion estimated at the last moment" },
			{ "dither vectors own search", "The smooth-gradient dither is finding the motion in the picture itself" },
			{ "dither motion compensation", "The smooth-gradient dither is not following motion for now (the motion is not known)" },
			{ "dither vectors unvalidated", "The smooth-gradient dither reuses motion that could not be fully checked" },
			{ "BTB/WTW", "Blacker-than-black and whiter-than-white detail is being clipped" },
			{ "re-base", "Picture scaling is using the native frame for now" },
			{ "source resolution held", "An unusual source size was found; the picture keeps its native size instead of re-scaling" },
			{ "source geometry detect", "Some source sizes named in the detection setting are unknown and were ignored" },
			{ "re-base warm-up", "A resolution change is waiting for its shaders; the picture stays as it was" },
			{ "detail pulse", "The detail stabiliser was skipped for this frame" },
			{ "texture restore", "The texture restore was skipped for this frame" },
			{ "grain_sep.repeat_gate_off", "Paused or repeated frames are not left out of the grain separation, so their grain can be averaged away" },
			{ "deband", "The standard debander is being used instead of VP's" },
			{ "vp deband", "VP's debander failed, so the picture is rendered without it" },
			{ "motion", "The motion engine is not running, so motion-based steps are off" },
			{ "motion consumers", "Motion-based steps are showing the source frame instead" },
			{ "timeline", "The per-refresh motion timeline is off; frames are shown at their own times" },
			{ "presentation", "Frames are being presented in a simpler way than requested" },
			{ "refresh rate", "The display refresh rate could not be switched as requested" },
			{ "calibration LUT", "The calibration table was switched off after a drawing error" },
			{ "occlusion mask", "The de-judder occlusion mask was switched off after a drawing error" },
			{ "calibration patch", "The calibration patch is drawn full field" },
			{ "output range", "The automatic limited output range is not available" },
			{ "output request", "The requested output format was rejected by the display path" },
			{ "geometry", "The picture is using a safe fit instead of the requested shape" },
			{ "subtitle detection", "Subtitle detection is falling behind and skipping work" },
			{ "skeleton_scene_veto", "Motion matching is not stopped at scene changes on this renderer; only its own continuity checks apply" },
			{ "skeleton_scene_no_grid", "Scene changes in this small picture are judged by the simpler two-frame test" },
			{ "SDR tone shape", "The SDR tone shape was not applied" },
			{ "calibration LUT: display mapping", "The calibration table is applied as VP's last colour step so the Dolby Vision mapping acts before it" },
			{ "DV display mapping: container", "The Dolby Vision display mapping cannot read this capture format, so the standard mapping runs" }, { "DV deband", "Post-decode Dolby Vision debanding is off" },
			{ "output scaling", "The output scaler was replaced by a simpler one" },
			{ "Colour appearance", "The room and screen colour adaptation could not run (its shader did not load)" },
			{ "room light sensor", "The room light sensor is not giving a live reading, so the room adaptation uses a held or dark value" },
			{ "appearance: L11 reference mode", "The picture asks for reference viewing conditions, so the room light is ignored and the reference room (dim, no veil) is used; the screen-white step still runs" },
			{ "ambient_adapt: replaced by appearance", "The older room-light correction is off because the colour appearance setting is on and does that job" },
			{ "room-light: LED shadow cap", "The older room-light correction is back for this picture, but the LED shadow limit still follows its saved (off) setting" },
			{ "gamma boost: replaced by appearance", "The gamma boost is not applied because the colour appearance setting is on and does that job" },
			{ "saturation: replaced by appearance", "The saturation setting is not applied because the colour appearance setting is on and does that job" },
			{ "appearance: calibration LUT", "The room and screen colour adaptation is off because the calibration table is applied before it" },
			{ "appearance: output transfer", "The room and screen colour adaptation is off because the output transfer is not supported (PQ, gamma, BT.1886 or sRGB only)" }, { "appearance: 3D LUT", "The colour appearance 3D table could not run; using the slower analytic shader instead" },
			{ "native readback", "Some graphics-card readbacks use a simpler ready check, so analysis results may arrive later" },
			{ "early upload", "Early upload of frames to the graphics card is off" },
			{ "early upload frames", "Early upload is holding fewer frames than requested" },
			{ "picture precision", "The picture is processed in 16-bit float steps (below 12-bit precision)" },
			{ "libplacebo errors", "The graphics library hit an internal error and is drawing a simpler picture" },
			{ "capture extension", "The capture card's frames are converted on the processor instead of the graphics card" },
			{ "vector_engine", "The motion vector engine is not serving the steps that need it" },
			{ "vector_engine_producer", "The motion vector engine is skipping work to keep up" },
			{ "vector_engine_global", "Global motion detection is not keeping up and is off" },
			{ "vector_engine_hook", "Camera-guided motion matching was skipped after an error" },
			{ "vector producer", "The motion look-ahead stopped and is restarting" },
			{ "motion engine", "The motion engine is off or reduced, so steps that reuse its motion use their simpler path" },
			{ "motion look-ahead", "Some frames went without optical-flow look-ahead" },
			{ "motion_lookahead_capped", "The motion look-ahead covers fewer frames than its depth asks for" },
			{ "composed vectors", "Motion followed across several frames reaches fewer frames than asked; the steps that use it work from fewer frames" },
			{ "source resolution look-ahead", "Some frames had their source resolution judged on arrival only" },
			{ "skeleton_admission", "In this low-latency mode the temporal detail results are not made, so the steps that read them run without them" },
			{ "skeleton_overload", "GPU load is over budget; optional extras or temporal detail were stepped down to keep frames on time" },
			{ "motion.pair_global_unavailable", "Whole-frame motion could not be measured for this frame, so motion estimation was skipped" },
			{ "motion.u7_scene", "Scene-change guidance is temporarily unavailable, so motion estimation uses its own continuity checks" },
			{ "nvof temporal hints", "Optical-flow temporal hints follow the active motion setting for all motion steps" }, { "vector producer behind", "The motion look-ahead is running behind the frame rate and may skip work" }, { "motion ahead P1", "Motion look-ahead skipped frames whose shared P1 analysis was not ready in time" }, { "skeleton_tap_source", "Shared frame analysis is falling back to a simpler source tap" }, { "motion_field_ahead", "The motion look-ahead field ring dropped or overwrote ahead pairs" },
		};
		for (const Entry& e : table)
			if (id == e.id)
				return e.text;
		return "";
	}

	// The plain sentence plus " (" + short reason + ")" when a reason is given.
	inline std::string FallbackNoticeText(const std::string& id, const std::string& reason)
	{
		const std::string sentence = Sentence(id);
		if (sentence.empty())
			return "A processing step was switched off: " + id;
		return reason.empty() ? sentence : sentence + " (" + reason + ")";
	}
}

using FallbackPlainText::FallbackNoticeText;
