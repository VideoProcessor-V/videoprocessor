// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstddef>
#include <utility>
#include <string>

// The ORIGINAL PATHWAY baseline as data (ADR-0019; skeleton audit item 7, 2026-10-24).
//
// pipeline_original_pathway = on must reproduce Bill's pathway: every VP addition off and every
// slot that exists upstream in its upstream form. This table is the one list of what that means
// in renderer settings (verified against origin/v2.0.11-beta @ 246353416:
// docs/design/original-pathway-verified.md).
// - Upstream-owned Bill v2.0.11-beta keys (including auto_raster_diagnostics, assume_p3_mastering,
//   picture_alignment_mode, subtitle_in_picture_aspect_max, ar_oscillation_protection_seconds, and
//   screen_edge_padding [-100000..100000]) MUST NEVER appear in Overrides() or be clobbered on Original.
// - The renderer's ApplyOriginalPathwaySettings sets exactly these keys; each of its lines carries
//   a "key=<name>" comment, and tools/check_module_manifests.py fails when the two disagree or
//   when docs/design/slots.json names a key that is not here.
// - The CPU test checks every key/value with the configuration validator (a key that does not
//   exist, or a value it refuses, fails), so the table cannot name non-keys.
// - The projector (RS-232 LED/CNTR drive) is not a renderer setting: in the Original pathway the
//   renderer does not start the LED drive at all (slot drive.projector_control is off).
//
// Header-only, C++14.
namespace OriginalPathway
{
	struct Override
	{
		const char* key;
		const char* value;
		const char* slot;   // the slot whose VP additions it removes (slots.json id)
	};

	namespace Detail
	{
		// True when any row has a null key, value or slot (a value-initialised row from a size/row mismatch).
		template <size_t N>
		constexpr bool HasNullField(const Override (&rows)[N])
		{
			for (size_t i = 0; i < N; ++i)
				if (rows[i].key == nullptr || rows[i].value == nullptr || rows[i].slot == nullptr)
					return true;
			return false;
		}

		template <size_t N, size_t... I>
		constexpr std::array<Override, N> ToArray(const Override (&rows)[N], std::index_sequence<I...>)
		{
			return std::array<Override, N>{ { rows[I]... } };
		}
	}

	// The table's size is the number of rows written below (deduced, never declared), and a null field fails to compile.
	inline const auto& Overrides()
	{
		static constexpr Override rows[] = {
			{ "capture_path", "standard", "input.capture" },
			{ "capture_upload", "render", "input.capture" },
			{ "native_rgb_ingest", "off", "input.capture" },
			{ "dv_tunnel_gpu_unpack", "off", "input.signal" },
			{ "dv_tunnel_fixes", "off", "input.signal" },
			{ "hdr_inference", "original", "input.signal" },   // F-8: Bill's newlldv heuristic
			{ "dv_compare_capture_folder", "", "input.signal" },   // feat/dv-l8: the diagnostic off
			{ "dv_trims", "off", "colour.dm_trims" },
			{ "dv_tone_mapping", "libplacebo", "colour.dm_curve" },   // feat/dv-l8
			{ "dv_display_mapping", "original", "colour.dm_curve" },   // CF-1 P3: the either/or master (vp | original)
			{ "dv_post_decode_deband", "off", "colour.dm_pre" },   // CF-DV P5: post-decode I-only DV debander
			{ "dv_l1_authority", "off", "colour.dm_curve" },   // R2-FIX-DVFID H1: the DV metadata switches
			{ "dv_l1_cie_y", "off", "colour.dm_curve" },
			{ "dv_l3_scene_min", "off", "colour.dm_curve" },
			{ "dv_l9_primaries", "off", "colour.dm_curve" },
			{ "dv_scene_refresh_reset", "off", "colour.dm_curve" },
			{ "dv_l5_bounds", "off", "colour.dm_curve" },
			{ "dv_ms_weight", "off", "colour.dm_curve" },
			{ "dv_l8_targets", "off", "colour.dm_trims" },
			{ "dv_l8_gamut_match", "off", "colour.dm_trims" },
			{ "dv_l254_trim_level", "off", "colour.dm_trims" },
			{ "dv_trims_ictcp_hue", "off", "colour.dm_trims" },
			{ "dv_trims_tone_chroma", "off", "colour.dm_trims" },
			{ "dv_l11_whitepoint", "off", "colour.appearance" },
			{ "dv_resync_relatch", "off", "colour.dm_curve" },
			{ "queue_timing_fixes", "off", "input.queue_timing" },
			{ "pulldown_fixes", "off", "input.queue_timing" },
			{ "timing_continuity_fixes", "off", "input.queue_timing" },
			{ "cadence_class_fixes", "off", "input.queue_timing" },
			{ "general_rate_fixes", "off", "input.queue_timing" },
			{ "efficiency_fixes", "off", "input.capture" },
			{ "source_resolution", "native", "input.source_analysis" },
			{ "rebase_kernel_match", "off", "scaling.rebase" },
			{ "entrance_gpu_drain", "off", "scaling.rebase" },
			{ "source_coding_fixes", "off", "input.source_analysis" },
			{ "frame_analysis_store", "off", "input.source_analysis" },   // WP-23: Bill's own decodes only
			{ "resync_event", "off", "input.signal" },   // R1: no resync shadow
			{ "source_resolution_latch_fixes", "off", "input.source_analysis" },
			{ "source_resolution_cut_fixes", "off", "input.source_analysis" },
			{ "source_resolution_frame_bound", "off", "input.source_analysis" },
			{ "source_geometry_detect", "all", "input.source_analysis" },
			{ "deband_vp", "off", "repair.deband" },
			{ "deband_vp_exclusive", "off", "repair.deband" },
			{ "deband_grain", "on", "repair.deband" },
			// Bill merge 2026-10-31 (settings bug hunt 32 items 1 and 4): Bill's chroma default, VP-only overrides neutral.
			{ "chroma_upscaler", "bicubic", "scaling.chroma_upscale" },
			{ "chroma_repair", "off", "repair.encoding" },
			{ "chroma_upscale_vp", "off", "scaling.chroma_upscale" },
			{ "source_range", "auto", "input.signal" },
			{ "upscale_light", "linear", "scaling.output" },   // Bill merge 2026-10-31: Bill's deband keeps libplacebo's grain
			{ "detail_pulse_stabilise", "off", "repair.texture_restore" },
			{ "texture_restore", "off", "repair.texture_restore" },
			{ "dejudder_strength", "0", "motion.consumers" },
			{ "dejudder_strength_even", "0", "motion.consumers" },
			{ "interpolation", "off", "motion.consumers" },
			{ "interpolation_fill_gaps", "off", "motion.consumers" },
			{ "occlusion_mask", "off", "motion.consumers" },
			{ "repeat_render_reuse", "off", "output.presentation" },
			{ "optical_flow", "off", "motion.estimation" },
			{ "motion_ahead_frames", "0", "motion.estimation" },
			{ "motion_history_fixes", "off", "motion.estimation" },
			{ "vector_demand", "off", "motion.estimation" },
			{ "dejudder_source_warp_filter", "bilinear", "motion.consumers" },
			{ "nls_sampling", "bilinear", "scaling.geometry" },
			{ "adaptive_downscale", "off", "scaling.output" },
			{ "adaptive_upscale", "off", "scaling.output" },
			{ "upscale_route", "off", "scaling.route_4k" }, { "upscale_sharp_antiring", "0.5", "scaling.output" },
			{ "upscale_sharp", "lanczos3", "scaling.output" }, { "upscale_safe", "catmull_rom", "scaling.output" },
			{ "ssim_bitrate_aware", "off", "scaling.output" },
			{ "downscale_light", "linear", "scaling.output" },
			{ "fbo_float32", "off", "scaling.output" },
			{ "preserve_extended_range", "off", "colour.extended_range" },
			{ "extended_range_more_cases", "off", "colour.extended_range" },
			{ "sdr_tone_shape", "off", "colour.sdr_tone_shape" },
			{ "sdr_white_headroom", "0", "colour.sdr_tone_shape" },
			{ "intent_content", "off", "control.config" },
			{ "intent_motion", "off", "control.config" },
			{ "intent_display", "off", "control.config" },
			{ "intent_black", "off", "control.config" },
			{ "appearance", "off", "colour.appearance" },        // CF-1 CAM-4: VP addition, never in Bill's pathway
			{ "appearance_room", "cinema", "colour.appearance" },
			{ "temporal_dither", "libplacebo", "output.dither" },
			{ "output_segments_merged", "off", "output.dither" },   // VP's merged output hooks: never in Bill's pathway
			{ "dither_need", "off", "output.dither" },   // per-block extra dither amplitude: VP addition, not in Bill's pathway
			{ "render_ahead", "off", "output.presentation" },
			{ "calibration_lut_stage", "libplacebo", "output.calibration_lut" },
			// Settings audit 2026-10-24: VP additions the first table missed (absent from Bill's v1.4.02-beta).
			{ "active_picture_startup_hold", "off", "input.source_analysis" },
			{ "low_bitrate_handling", "off", "repair.deband" },
			{ "ssim_residual_stabilise", "off", "scaling.output" },
			{ "cnn_residual_stabilise", "off", "scaling.output" },
			{ "sharp_residual_stabilise", "off", "scaling.output" },
			{ "residual_stabilise_grain_guard", "off", "scaling.output" },
			{ "adaptive_motion", "off", "scaling.output" },   // the motion-adapted blend (2026-10-31)
			{ "dejudder_estimate_ahead", "off", "motion.estimation" },
			{ "dejudder_est_still_zero", "off", "motion.estimation" },
			{ "interpolation_fallback", "hold", "motion.consumers" },
		};
		static_assert(!Detail::HasNullField(rows), "OriginalPathway::Overrides(): a row has a null key, value or slot");
		static const auto table = Detail::ToArray(rows, std::make_index_sequence<sizeof(rows) / sizeof(rows[0])>());
		return table;
	}

	// GEM-031 (config-schema MUST-1, owner Q4 2026-11-21): Bill's own five chroma filters (his Scaling
	// page). On the Original pathway a saved one of them stays as chosen, as in Bill's program; any other
	// value (unset "auto", or VP-only "catmull_rom" / "upscaler") takes the table's chroma_upscaler.
	inline bool IsBillChromaFilter(const std::string& v)
	{
		return v == "ewa_lanczossharp" || v == "ewa_lanczos" || v == "lanczos" ||
		       v == "bicubic" || v == "bilinear";
	}

	// The Original pathway's chroma_upscaler override for the host's value (nullptr = keep the host's; no host
	// value given = the table's bicubic, as before GEM-031).
	inline const char* ChromaOverride(const std::string* hostChromaUpscaler)
	{
		return hostChromaUpscaler && IsBillChromaFilter(*hostChromaUpscaler) ? nullptr : "bicubic";
	}
}
