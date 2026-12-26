// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#pragma detect_mismatch("vpv_schema_hooks", "2")   // 2: host-only pass (HostOnlyScope), WithVpKeys, WithExpressionVariables, AppendLegacyDisplayRules

// The VP-V renderer profile keys and the [vpv] section check, moved out of RendererProfileConfig.h (M2 P3-7).
// ProfileSchemaHooks.h includes this header INSIDE namespace RendererProfileConfig when the build defines
// PROFILE_SCHEMA_EXTENSION_HEADER (Directory.Build.targets), after the Is*/Parse* helpers it uses; the host
// asks it only about a key its own validators rejected (ValidateProfileSetting) or does not know
// (ValidateBaseSetting). Each group answers exactly the keys the old if-chains of that group answered, so
// the per-group result of every key is unchanged (src/VP-V/tests/golden/schema-validation.golden.txt).
// The host also keeps RetiredSettings.h included (the input group answers a retired key with "valid").
//
// Group of a key (R2 GroupOf): input = tone/colour/de-judder/optical-flow/intent/render-ahead/fixes/adaptive
// keys, motion = motion_engine, scaling = chroma_upscale_vp, downscale_light, upscale_light, deband_grain,
// viewport = blank_*, queue = target_latency_ms, low_latency_path, base (outside any group) = the pipeline
// keys and the retirement decisions. Known global keys of [vpv] are listed in IsKnownGlobalKey.

#include <ConfigFile.h>
#include <ConfigSchema.h>
#include <RendererProfileConfig.h>
#include <VP-V/core/ActivityToastModel.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>

namespace RendererProfileConfig
{
namespace ProfileSchemaHooks
{
	enum class Verdict { NotMine, Valid, Invalid };

	// True while a HostOnlyScope exists on this thread: the VP-V keys are accepted unchecked, so a pass under it
	// can report only the host's faults (RendererProfileConfig::Read re-runs under it after any fault, so the
	// host's validation order decides which fault is reported - owner decision 2026-11-07, Bill-identical).
	inline bool& HostOnlyFlag()
	{
		static thread_local bool flag = false;
		return flag;
	}

	struct HostOnlyScope
	{
		HostOnlyScope() : previous_(HostOnlyFlag()) { HostOnlyFlag() = true; }
		~HostOnlyScope() { HostOnlyFlag() = previous_; }
		HostOnlyScope(const HostOnlyScope&) = delete;
		HostOnlyScope& operator=(const HostOnlyScope&) = delete;
	private:
		bool previous_;
	};

	namespace Detail
	{
		inline Verdict V(bool valid) { return valid ? Verdict::Valid : Verdict::Invalid; }

		inline Verdict Input(const std::string& key, const std::string& value)
		{
			// Pruning 2026-10-17: a retired key loads with any value and is ignored (logged by the renderer).
			if (RetiredSettings::FindKey(key) || RetiredSettings::FindVpvKey(key)) return Verdict::Valid;
			if (key == "saturation")
			{
				int parsed = 0;
				return V(ParseInteger(value, -100, 100, parsed));
			}
			// Stage 6: motion-compensated de-judder (0 = off, today's path) and
			// its own match tolerance (mean luma difference, 8-bit codes).
			if (key == "dejudder_strength") return V(IsNumberInRange(value, 0.0, 1.0));
			// Delta 10: even (2:2) cadences, and which rates take it.
			if (key == "dejudder_strength_even") return V(IsNumberInRange(value, 0.0, 1.0));
			// "30" / "30_and_29.97": retired spellings, still loaded (RetiredSettings migrates them).
			if (key == "dejudder_even_rates") return V(IsChoice(value, { "whole", "whole_and_1001", "30", "30_and_29.97" }));
			if (key == "dejudder_match_tolerance") return V(IsNumberInRange(value, 0.5, 16.0));
			// 6b-2: below this share of trusted blocks a frame is held whole
			// (a cut between A and B).
			if (key == "dejudder_frame_trust") return V(IsNumberInRange(value, 0.0, 1.0));
			// 6c: the de-judder's occlusion mask for the sigma-delta (works
			// with dejudder_strength 0: mask-only mode).
			if (key == "occlusion_mask") return V(IsChoice(value, { "on", "off" }));
			// WP-24: captured repeats drawn from the rendered-picture cache (OUTPUT stage only).
			if (key == "repeat_render_reuse") return V(IsChoice(value, { "on", "off" }));
			// 6d: the extras warp A's rendered picture, or a warped source.
			if (key == "dejudder_warp_stage") return V(IsChoice(value, { "rendered", "source" }));
			// Refinements (docs/VP-build-plan-refinements.md): D1 global prior,
			// D3 vector smoothing, D5 occlusion fill; D2 motion-scaled strength
			// (source px per source frame, hi 0 = off); D4 trust-adaptive
			// strength (share at full strength, 0 = off); S1 the sigma-delta's
			// tolerance on grain (1 = off).
			if (key == "dejudder_global_prior" || key == "dejudder_vector_smooth" || key == "dejudder_occlusion_fill" ||
				key == "dejudder_est_candidates" || key == "dejudder_est_qpel" || key == "dejudder_est_still_zero" || key == "dejudder_est_gate" ||
				key == "dejudder_est_split" || key == "dejudder_block_taper" || key == "dejudder_estimate_ahead" ||
				key == "dejudder_motion_rolloff" || key == "dejudder_global_two" || key == "dejudder_regional_hold" ||
				key == "dejudder_fade_match" || key == "dejudder_verify" || key == "dejudder_pixel_trust" ||
				key == "dejudder_landing_check" || key == "dejudder_pulldown" || key == "native_rgb_ingest" ||
				key == "dv_tunnel_gpu_unpack" || key == "dv_trims" ||
				key == "dv_tunnel_fixes" || key == "dv_l1_authority" || key == "dv_l1_cie_y" || key == "dv_l3_scene_min" || key == "dv_l9_primaries" ||
					key == "dv_scene_refresh_reset" || key == "dv_l5_bounds" || key == "dv_ms_weight" || key == "dv_l8_targets" || key == "dv_l8_gamut_match" ||
				// restore switch 2026-10-17; R2-FIX-DVFID DV metadata switches
					key == "dv_l254_trim_level" || key == "dv_trims_ictcp_hue" || key == "dv_trims_tone_chroma" || key == "dv_l11_whitepoint" || key == "dv_resync_relatch")
				return V(IsChoice(value, { "on", "off" }));
			// Motion fixes (owner 2026-10-13 night): M1 texture tolerance, M3's
			// cut test, the coarse search range, the forward/backward agreement.
			if (key == "dejudder_texture_tolerance") return V(IsNumberInRange(value, 0.0, 4.0));
			if (key == "dejudder_cut_histogram") return V(IsNumberInRange(value, 0.0, 2.0));
			if (key == "dejudder_search_range") {
				int n = 0;
				return V(ParseInteger(value, 1, 16, n));
			}
			if (key == "dejudder_consistency_px") return V(IsNumberInRange(value, 0.5, 8.0));
			if (key == "dejudder_fade_floor") return V(IsNumberInRange(value, 0.0, 1.0));
			if (key == "dejudder_verify_share") return V(IsNumberInRange(value, 0.02, 1.0));
			if (key == "dejudder_pixel_trust_lo") return V(IsNumberInRange(value, 0.25, 16.0));
			if (key == "dejudder_pixel_trust_hi") return V(IsNumberInRange(value, 0.5, 32.0));
			// Stage 11a E1: the smoothness penalty (codes per source pixel).
			if (key == "dejudder_est_lambda") return V(IsNumberInRange(value, 0.0, 8.0));
			// Owner 2026-10-13: the de-judder matcher one level coarser (4K).
			if (key == "dejudder_low_res") return V(IsChoice(value, { "off", "search", "all" }));
			// Owner 2026-10-13: the capture path (gpu = the low-latency GPU unpack).
			if (key == "capture_path") return V(IsChoice(value, { "standard", "gpu" }));
			if (key == "capture_upload") return V(IsChoice(value, { "auto", "render", "early" }));
			if (key == "dv_display_mapping") return V(IsChoice(value, { "vp", "original" })); // CF-1 P3 / CF-DV P5
			if (key == "dv_post_decode_deband") return V(IsChoice(value, { "auto", "off" }));
			if (key == "dv_tone_mapping") return V(IsChoice(value, { "libplacebo", "dolby_style" }));   // feat/dv-l8
			if (key == "hdr10_plus") return V(IsChoice(value, { "off", "auto" }));   // Wave B (T-A6): HDR10+ ST 2094-40 dynamic display mapping
			if (key == "dv_compare_capture_folder") return V(value.find('"') == std::string::npos);   // feat/dv-l8 WIP: a folder, "" = off
			if (key == "source_range") return V(IsChoice(value, { "auto", "full", "limited" }));
			// native | auto | any height in lines (general: not a fixed list).
			if (key == "source_resolution")
			{
				if (IsChoice(value, { "native", "auto" })) return Verdict::Valid;
				auto lines = [](const std::string& v, double hi) {
					return !v.empty() && v.find_first_not_of("0123456789") == std::string::npos && IsNumberInRange(v, 144, hi); };
				// A height, or WIDTHxHEIGHT / WIDTHXHEIGHT (per axis: a source upscaled in one direction).
				const size_t x = value.find_first_of("xX");
				return V(x == std::string::npos ? lines(value, 8640) : lines(value.substr(0, x), 17280) && lines(value.substr(x + 1), 8640));
			}
			if (key == "source_resolution_auto_min_confidence") return V(IsNumberInRange(value, 0.0, 1.0));
			// The Picture slider's evidence: whole shots 1..10, seconds 2..120.
			if (key == "source_resolution_evidence_shots")
				return V(!value.empty() && value.find_first_not_of("0123456789") == std::string::npos && IsNumberInRange(value, 1, 10));
			if (key == "source_resolution_evidence_seconds") return V(IsNumberInRange(value, 2.0, 120.0));
			// Hunt 2: subtitle detection hold (0..1000 ms) and near-bar distance (0..200 source px),
			// matching RendererProfileConfig.h:635-636,708-709,900-901.
			if (key == "subtitle_hold_ms") {
				int parsed = 0;
				return V(ParseInteger(value, 0, 1000, parsed));
			}
			if (key == "subtitle_near_bar_px") {
				int parsed = 0;
				return V(ParseInteger(value, 0, 200, parsed));
			}
			// Wave B: live Fast Objects / Sports Ball tracker enable (off | on; default off; Original pathway forces off).
			if (key == "fast_objects") return V(IsChoice(value, { "off", "on" }));
			// FC #10: the fast-object storm ceiling, whole 1..kMaxBlobs (32).
			if (key == "fast_object_storm_ceiling")
				return V(!value.empty() && value.find_first_not_of("0123456789") == std::string::npos && IsNumberInRange(value, 1, 32));
			if (key == "deband_vp") return V(IsChoice(value, { "off", "auto", "on" }));
			// CR-B slot 70: chroma_repair lives in Detail::Input() beside deband_vp (no Detail::Repair() group exists).
			if (key == "chroma_repair") return V(IsChoice(value, { "off", "baseline" }));
			if (key == "low_bitrate_handling") return V(IsChoice(value, { "auto", "off", "on" }));
			// Wave B (T-A3): Game / Competitive low-latency mode (standard | avr_safe | games | competitive; default standard).
			if (key == "latency_mode") return V(IsChoice(value, { "standard", "avr_safe", "games", "competitive" }));
			// Wave B (T-A4): live multi-frame temporal grain separation (off | auto | full | lean | minimal + aliases 8+4/8/6; step-down 1..50%; repeat gate auto | off).
			if (key == "grain_separation") return V(IsChoice(value, { "off", "auto", "full", "lean", "minimal", "8+4", "8", "6" }));
			if (key == "grain_separation_stepdown_share") {
				int n = 0;
				return V(ParseInteger(value, 1, 50, n));
			}
			if (key == "grain_sep_repeat_gate") return V(IsChoice(value, { "auto", "off" }));
			if (key == "grain_sep_neighbours") return V(IsChoice(value, { "auto", "6", "8", "12" }));
			if (key == "grain_sep_dct_shifts") return V(IsChoice(value, { "2", "4" }));
			if (key == "grain_sep_kappa") return V(value.find('/') == std::string::npos && IsNumberInRange(value, 0.5, 3.0));
			if (key == "source_id_save_suspicious_clips") return V(IsChoice(value, { "on", "off" }));
			// Wave B (T-A5): HDMI link-depth auto-match (auto | 8 | 10 | 12; default auto).
			if (key == "output_depth") return V(IsChoice(value, { "auto", "8", "10", "12" }));
			// Temporal Detail v2 (TD-S7 + TD-U1..U5 + Wave B T-A3/T-A7; off by default; Original pathway forces off).
			if (key == "temporal_detail") return V(IsChoice(value, { "off", "shadow", "on" }));
			if (key == "td_lookahead_frames") return V(IsChoice(value, { "4", "6" }));
			if (key == "td_games_mode") return V(IsChoice(value, { "off", "on" }));
			if (key == "td_limit_kappa") return V(value.find('/') == std::string::npos && value.find("0x") == std::string::npos && value.find("0X") == std::string::npos && IsNumberInRange(value, 1.0, 3.0));
			if (key == "td_h_band_top_sigma") return V(value.find('/') == std::string::npos && value.find("0x") == std::string::npos && value.find("0X") == std::string::npos && IsNumberInRange(value, 0.0, 1.0, false));
			if (key == "td_mode") return V(IsChoice(value, { "cell", "strict" }));
			if (key == "td_overlay") return V(IsChoice(value, { "off", "weights", "maps", "focus", "motion" }));
			if (key == "td_solver") return V(IsChoice(value, { "active_set", "legacy_clip" }));
			if (key == "td_quality_signal") return V(IsChoice(value, { "aligned_a2e", "non_block_step", "legacy_block_8px" }));
			if (key == "td_stats_pooling") return V(IsChoice(value, { "band_shrink", "two_frame_same_role", "legacy_1x1" }));
			if (key == "td_chroma_weights") return V(IsChoice(value, { "independent", "reuse_luma" }));
			if (key == "td_anchored_carry" || key == "td_smooth_warp" || key == "td_hard_fb_gate" ||
				key == "td_smooth_grain_guard" || key == "td_subpixel_debias" ||
				key == "td_edge_upsample" || key == "td_neighborhood_clamp" ||
				key == "td_region_tailoring" || key == "td_region_deband")
				return V(IsChoice(value, { "on", "off" }));
			if (key == "td_bokeh_match_delta")
				return V(IsChoice(value, { "off", "0.125", "0.25", "0.375" }));
			if (key == "sharp_residual_stabilise" || key == "cnn_residual_stabilise" || key == "ssim_residual_stabilise" ||
				key == "ssim_bitrate_aware") return V(IsChoice(value, { "on", "off" }));
			if (key == "ssim_bitrate_floor") return V(IsNumberInRange(value, 0.0, 1.0));
			// docs/VP-nvof-ahead.md (owner 2026-10-16): optical-flow frames ahead, 0..4 (whole frames).
			if (key == "motion_ahead_frames") return V(IsChoice(value, { "0", "1", "2", "3", "4" }));
			// The optical-flow engine: the default; off = the matcher only.
			if (key == "optical_flow") return V(IsChoice(value, { "on", "off" }));
			if (key == "optical_flow_global") return V(IsChoice(value, { "on", "off" }));
			// The engine's extras (2026-10-17): D1's fallback to the search, cost and forward/backward trust.
			if (key == "optical_flow_global_fallback" || key == "optical_flow_cost_trust" || key == "optical_flow_fb_check")
				return V(IsChoice(value, { "on", "off" }));
			// W2-C5b: render-time pairs on the producer's session while idle (auto = not on the low-latency path).
			if (key == "optical_flow_on_demand") return V(IsChoice(value, { "auto", "on", "off" }));
			// CFA-3B: P3 made once per queued pair in the post-present slot (auto = off until the S1 acceptance row).
			if (key == "motion_estimate_ahead_spare") return V(IsChoice(value, { "auto", "on", "off" }));
			// VP's 50/60p frame interpolation (docs/VP-interpolator-50-60-plan.md): off by default.
			if (key == "interpolation") return V(IsChoice(value, { "off", "auto", "always" }));
			if (key == "interpolation_fallback") return V(IsChoice(value, { "hold", "blend" }));
			if (key == "interpolation_fill_gaps") return V(IsChoice(value, { "off", "on" }));
			// Film grain (owner 2026-10-17; docs/audit/grain-audit-2026-10-17.md).
			if (key == "interpolation_grain") return V(IsChoice(value, { "preserve" }) || RetiredChoice::Find(key, value));   // D11: blend migrates
			if (key == "dejudder_source_warp_filter") return V(IsChoice(value, { "catmull", "bilinear" }));
			if (key == "nls_sampling") return V(IsChoice(value, { "catmull", "bilinear" }));   // hunt 2 M1
			if (key == "residual_stabilise_grain_guard") return V(IsChoice(value, { "on", "off" }));
			// on = the grain split (hunt 2 07-scaling H1), veto = the 2026-10-17 spatial-share veto.
			if (key == "deband_vp_grain_guard") return V(IsChoice(value, { "on", "veto", "off" }));
			// 15-intent C14: libplacebo's automatic deband off while VP's grain-guarded debander runs.
			if (key == "deband_vp_exclusive") return V(IsChoice(value, { "on", "off" }));
			// Detail pulse stabilisation and texture restore (docs/VP-detail-restore.md, 2026-10-17):
			// the caps are the module headers' ranges.
			if (key == "detail_pulse_stabilise") return V(IsChoice(value, { "on", "off" }));
			if (key == "detail_pulse_cap") return V(IsNumberInRange(value, 1.0, 1.5));
			if (key == "detail_pulse_fast") return V(IsChoice(value, { "on", "off" }));
			if (key == "texture_restore") return V(IsChoice(value, { "off", "statistical" }));
			if (key == "texture_restore_cap") return V(IsNumberInRange(value, 1.0, 2.0));
			if (key == "cut_soft_reset") return V(IsChoice(value, { "on", "off" }));   // C5 batch B: soft reset on high-confidence non-cuts
			if (key == "source_class") return V(IsChoice(value, { "legacy", "measured" }));
			// Content recognition (intent interpreter item 1, 2026-10-17): default off;
			// a new class is taken after this many seconds, at a cut.
			if (key == "intent_content") return V(IsChoice(value, { "off", "on" }));
			if (key == "intent_content_hold_seconds") return V(IsNumberInRange(value, 1.0, 60.0));
			// Intent remainder (2026-10-17): motion intent, ambient adaptation, black protection and
			// display mapping readout; all experimental, default off.
			if (key == "intent_motion") return V(IsChoice(value, { "off", "on" }));
			if (key == "intent_motion_policy") return V(IsChoice(value, { "display", "ease_fast", "ease_slow", "visibility", "metadata" }));
			if (key == "intent_motion_min") return V(IsNumberInRange(value, 0.0, 1.0));
			if (key == "intent_motion_min_shot_s") return V(IsNumberInRange(value, 0.5, 30.0));
			if (key == "intent_ease_s") return V(IsNumberInRange(value, 0.0, 5.0));
			if (key == "ambient_screen_reflect") return V(IsNumberInRange(value, 0.0, 1.0));
			if (key == "ambient_max_black_nits") return V(IsNumberInRange(value, 0.0, 10.0));
			if (key == "ambient_tau_up_s") return V(IsNumberInRange(value, 1.0, 600.0));
			if (key == "ambient_tau_down_s") return V(IsNumberInRange(value, 1.0, 1800.0));
			// CF-1 CAM-4 (colour.appearance, refs/125): the CAM16 room and screen adaptation.
			if (key == "appearance") return V(IsChoice(value, { "off", "on" }));
			if (key == "appearance_strength") return V(IsNumberInRange(value, 0.0, 1.0));
			if (key == "appearance_room") return V(IsChoice(value, { "cinema", "living_low", "living_lit", "auto" }));
			if (key == "appearance_screen_white_nits") return V(IsNumberInRange(value, 1.0, 1000.0));
			if (key == "appearance_screen_white_measured") return V(IsChoice(value, { "off", "on" }));
			if (key == "appearance_honour_l11") return V(IsChoice(value, { "off", "on" }));
			if (key == "intent_black") return V(IsChoice(value, { "off", "report", "led_protect" }));
			if (key == "intent_display") return V(IsChoice(value, { "off", "report" }));
			if (key == "temporal_dither") return V(IsChoice(value, { "auto", "off", "libplacebo", "sigma_delta" }));
			if (key == "rebase_kernel_match") return V(IsChoice(value, { "on", "off" }));
			if (key == "source_resolution_text_guard") return V(IsChoice(value, { "on", "off" }));
			if (key == "source_resolution_mixed_guard") return V(IsChoice(value, { "on", "off" }));
			if (key == "source_coding_fixes") return V(IsChoice(value, { "on", "off" }));   // hunt 2 M2/M3
			// Latch review 2026-10-17: the latch fixes and the switch timing (seconds).
			if (key == "source_resolution_latch_fixes") return V(IsChoice(value, { "on", "off" }));
			if (key == "source_resolution_cut_fixes") return V(IsChoice(value, { "on", "off" }));
			if (key == "source_geometry_detect") return V(value.find_first_of("\"=") == std::string::npos);   // SID r2: all | conventional | ids (unknown ids: a status line)
			if (key == "source_resolution_frame_bound") return V(IsChoice(value, { "on", "off" }));
			if (key == "active_picture_startup_hold") return V(IsChoice(value, { "on", "off" }));
			if (key == "source_resolution_engage_max_wait_s") return V(IsNumberInRange(value, 0.0, 600.0));
			if (key == "source_resolution_crossfade_s") return V(IsNumberInRange(value, 0.0, 10.0));
			if (key == "source_resolution_release_fade_s") return V(IsNumberInRange(value, 0.0, 0.25));
			if (key == "pulldown_fixes") return V(IsChoice(value, { "on", "off" }));
			if (key == "timing_continuity_fixes") return V(IsChoice(value, { "on", "off" }));   // Bug hunt 2026-10-17
			if (key == "cadence_class_fixes") return V(IsChoice(value, { "on", "off" }));   // Hunt 2 2026-10-17
			if (key == "motion_history_fixes") return V(IsChoice(value, { "on", "off" }));   // Hunt 2 fix group 5
			if (key == "vector_demand") return V(IsChoice(value, { "on", "off" }));   // vector engine on demand
			if (key == "queue_timing_fixes") return V(IsChoice(value, { "on", "off" }));   // Hunt 2 group 5 (queue/cadence timing)
			if (key == "general_rate_fixes") return V(IsChoice(value, { "on", "off" }));   // fixed-constant batch 2026-10-18
			if (key == "efficiency_fixes") return V(IsChoice(value, { "on", "off" }));   // efficiency round 2026-10-18
			// Render-ahead (docs/VP-render-ahead-design.md, 2026-10-17): queued extras, the
			// de-judder's gate per source period, its GPU budget and the queue credit.
			if (key == "render_ahead" || key == "render_ahead_queue_credit") return V(IsChoice(value, { "on", "off" }));
			if (key == "dejudder_gate") return V(IsChoice(value, { "auto", "period", "refresh" }));
			if (key == "render_ahead_utilisation") return V(IsNumberInRange(value, 0.5, 1.0));
			// Stage 11a E2: the split threshold (0 = the match tolerance).
			if (key == "dejudder_est_split_sad") return V(IsNumberInRange(value, 0.0, 16.0));
			// Delta 14: R-A's roll-off (source px per source frame; floor as a
			// share of the strength) and R-B's object strength (1 = off).
			if (key == "dejudder_roll_lo") return V(IsNumberInRange(value, 0.0, 200.0));
			if (key == "dejudder_roll_hi") return V(IsNumberInRange(value, 0.0, 400.0));
			if (key == "dejudder_roll_floor" || key == "dejudder_object_strength") return V(IsNumberInRange(value, 0.0, 1.0));
			// Delta 9: H1 feather (output px, 0 = off), H2 hysteresis (source
			// frames, 1 = off), H3 taper end (codes, 0 = 2 x match tolerance).
			if (key == "dejudder_hold_feather_px") return V(IsNumberInRange(value, 0.0, 16.0));
			if (key == "dejudder_hold_hysteresis") {
				int n = 0;
				return V(ParseInteger(value, 1, 8, n));
			}
			if (key == "dejudder_taper_sad") return V(IsNumberInRange(value, 0.0, 32.0));
			if (key == "dejudder_motion_scale_lo") return V(IsNumberInRange(value, 0.0, 16.0));
			if (key == "dejudder_motion_scale_hi") return V(IsNumberInRange(value, 0.0, 32.0));
			if (key == "dejudder_trust_scale") return V(IsNumberInRange(value, 0.0, 1.0));
			if (key == "dither_grain_tolerance_scale") return V(IsNumberInRange(value, 1.0, 8.0));
			if (key == "dither_vectors") return V(IsChoice(value, { "auto" }) || RetiredChoice::Find(key, value));   // D11: own migrates
			// S2: every FBO in 32-bit float (auto: on, off with Low_Latency).
			if (key == "fbo_float32") return V(IsChoice(value, { "auto", "on", "off" }));
			// Stage 8-2 / Q2-B3: adaptive downscale and hybrid upscaler keys.
			if (key == "adaptive_downscale" || key == "adaptive_chroma_ssim" || key == "adaptive_grain_map" || key == "adaptive_upscale" ||
				key == "adaptive_upscale_superres_scale") return V(IsChoice(value, { "on", "off" }));
			if (key == "adaptive_upscale_w_base" || key == "upscale_sharp_antiring") return V(IsNumberInRange(value, 0.0, 1.0));
			if (key == "upscale_route") return V(IsChoice(value, { "off", "rebased_only", "always_4k" }));
			if (key == "upscale_sharp") return V(IsChoice(value, { "lanczos3", "ewa_lanczossharp", "catmull_rom", "lanczos2", "lanczos4", "bicubic" }));
			if (key == "upscale_safe") return V(IsChoice(value, { "hermite", "lanczos3", "catmull_rom", "ewa_lanczossharp", "bicubic", "bilinear" }));
			// "polar": retired 2026-10-17 (runs as auto), still loaded.
			if (key == "adaptive_faithful") return V(IsChoice(value, { "polar", "ortho", "auto" }));
			if (key == "adaptive_w_base" || key == "adaptive_grain_floor" || key == "adaptive_grain_shadow_bias")
				return V(IsNumberInRange(value, 0.0, 1.0));
			if (key == "adaptive_edge_lo" || key == "adaptive_edge_hi") return V(IsNumberInRange(value, 0.0, 255.0));
			if (key == "adaptive_grain_lo" || key == "adaptive_grain_hi") return V(IsNumberInRange(value, 0.0, 64.0));
			if (key == "adaptive_grain_smooth_ms" || key == "adaptive_grain_map_smooth_ms")
				return V(IsNumberInRange(value, 0.0, 10000.0));
			// The motion-adapted blend (VP-V scaling.output: off | on | 0.0..1.0 continuum strength).
			if (key == "adaptive_motion") return V(IsChoice(value, { "on", "off" }) || IsNumberInRange(value, 0.0, 1.0));
			if (key == "adaptive_motion_speed_lo" || key == "adaptive_motion_speed_hi") return V(IsNumberInRange(value, 0.0, 10.0));
			if (key == "adaptive_motion_floor") return V(IsNumberInRange(value, 0.0, 1.0));
			if (key == "adaptive_motion_smooth_ms") return V(IsNumberInRange(value, 0.0, 10000.0));
			// Stage 10: BTB/WTW always kept (preserve_extended_range is retired: RetiredSettings.h); its wider cases.
			if (key == "extended_range_more_cases") return V(IsChoice(value, { "on", "off" }));
			// Delta 13: the SDR tone shape and headroom.
			if (key == "sdr_tone_shape") return V(IsChoice(value, { "off", "knee" }));
			if (key == "sdr_white_headroom") return V(IsNumberInRange(value, 0.0, 0.5));
			if (key == "sdr_knee_start") return V(IsNumberInRange(value, 0.5, 0.99));
			if (key == "sdr_knee_strength") return V(IsNumberInRange(value, 0.0, 1.0));
			if (key == "sdr_contrast_recovery") return V(IsChoice(value, { "auto", "off" }) || IsNumberInRange(value, 0.0, 2.0));
			return Verdict::NotMine;
		}

		inline Verdict Motion(const std::string& key, const std::string& value)
		{
            // VP's motion handling or libplacebo's smooth motion, one or the
            // other (owner 2026-10-15); auto = whichever is configured, VP's when both.
            if(key=="motion_engine")return V(IsChoice(value,{"auto","vp","smooth_motion"}));
			return Verdict::NotMine;
		}

		inline Verdict Scaling(const std::string& key, const std::string& value)
		{
			// VP-V extends Bill's 5-choice chroma_upscaler with auto / upscaler / catmull_rom.
			// Return Valid only for the 3 VP-V extras and NotMine otherwise so Bill's validator
			// owns his 5 choices and exact invalid-value error text (HostOnlyFlag never swallows typos).
			if (key == "chroma_upscaler" && IsChoice(value, { "auto", "upscaler", "catmull_rom" }))
				return Verdict::Valid;
			// 2026-12-26 RELEASE scaling.chroma_upscale (slot 120): STEADY default ON, BasicChroma Lanczos 3 fallback/selectable, off = libplacebo.
			if (key == "chroma_upscale_vp") return V(IsChoice(value, { "off", "steady", "lanczos3" }));
			// Stage 8-1: the light domain of downscaling frames.
			if (key == "downscale_light") return V(IsChoice(value, { "linear", "gamma" }));
			if (key == "upscale_light") return V(IsChoice(value, { "linear", "gamma" }));
			// Owner 2026-10-17 (grain audit): libplacebo's deband adds grain (off: none; VP's dither).
			if (key == "deband_grain") return V(IsChoice(value, { "on", "off" }));
			return Verdict::NotMine;
		}

		inline Verdict Viewport(const std::string& key, const std::string& value)
		{
			if ((key == "blank_left" || key == "blank_top" ||
				key == "blank_right" || key == "blank_bottom"))
			{
				int parsed = 0;
				return V(ParseInteger(value, 0, 4000, parsed));
			}
			return Verdict::NotMine;
		}

		inline Verdict Queue(const std::string& key, const std::string& value)
		{
			int parsed = 0;
			if (key == "target_latency_ms")
				return V(ParseInteger(value, 0, 1000, parsed));
			if (key == "low_latency_path") return V(IsChoice(value, { "on", "off" }));
			return Verdict::NotMine;
		}

		// Keys that belong to no group: the pipeline skeleton and the retirement decisions.
		inline Verdict Base(const std::string& key, const std::string& value)
		{
			// Pipeline skeleton (design freeze 2026-10-24): the Original pathway baseline (ADR-0019),
			// the module order (ADR-0021; slot names, validated by the renderer's registry, an invalid
			// order never runs), slot-level switches and where the calibration LUT runs (R1).
			if (RetiredSettings::FindVpvKey(key)) return Verdict::Valid;                       // retired keys accept any value without blocking reload (F108/F171)
			if (key == "pipeline_original_pathway") return V(IsChoice(value, { "on", "off" }));
			if (key == "pipeline_entrance_once") return V(IsChoice(value, { "on", "off" }));   // B3 (ADR-0024)
			if (key == "resync_event") return V(IsChoice(value, { "off", "shadow", "on" }));   // R1 shadow; R3/L1/R4a on
			if (key == "entrance_gpu_drain") return V(IsChoice(value, { "off", "flush", "finish" }));   // expert workaround
			if (key == "dither_need") return V(IsChoice(value, { "off", "auto" }));   // output.dither per-block extra amplitude
			// Config usability (2026-10-25): the owner's Approve / Keep decision per retirement group (A-D; keys retirement_a .. retirement_d, names are case-insensitive), recorded by the VP-V page's
			// Proposed retirement tab. A UI-only record: nothing in the renderer reads it and nothing is hidden or removed by it.
			if (key == "retirement_a" || key == "retirement_b" || key == "retirement_c" || key == "retirement_d")
				return V(IsChoice(value, { "approve", "keep" }));
			if (key == "pipeline_order" || key == "pipeline_slots_off")
				return V(ConfigFile::NormalizeName(value).find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_.,;> ") == std::string::npos);
			if (key == "calibration_lut_stage") return V(IsChoice(value, { "libplacebo", "vp", "auto" }));
			if (key == "output_segments_merged") return V(IsChoice(value, { "on", "off" }));   // output segments S2/S3 (draft)
			if (key == "hdr_inference") return V(IsChoice(value, { "vp", "original" }));   // F-8 (HdrInferenceChoice.h)
			return Verdict::NotMine;
		}
	}

	// `group` is the host's profile group name; "base" asks about a key outside any group.
	inline Verdict Validate(const std::string& group, const std::string& key, const std::string& value)
	{
		Verdict verdict = Verdict::NotMine;
		if (group == "input") verdict = Detail::Input(key, value);
		else if (group == "motion") verdict = Detail::Motion(key, value);
		else if (group == "scaling") verdict = Detail::Scaling(key, value);
		else if (group == "viewport") verdict = Detail::Viewport(key, value);
		else if (group == "queue") verdict = Detail::Queue(key, value);
		else if (group == "base") verdict = Detail::Base(key, value);
		// Host-only pass: an owned key is accepted whatever its value.
		if (verdict == Verdict::Invalid && HostOnlyFlag()) return Verdict::Valid;
		return verdict;
	}

	// The variables the VP-V profile rules (when=) may read, added to the host's list.
	inline std::set<std::string> WithExpressionVariables(std::set<std::string> host)
	{
		for (const char* variable : { "hdr_inferred", "ambient", "content", "source" })
			host.insert(variable);
		return host;
	}

	// The VP-V keys the legacy [display] section accepts besides the host's own set; each is validated like
	// the same key anywhere else (accepted unchecked in a host-only pass).
	inline void AppendLegacyDisplayRules(std::vector<ConfigSchema::KeyRule>& rules)
	{
		for (const char* key : { "chroma_upscaler", "deband_grain", "downscale_light", "upscale_light", "pipeline_original_pathway" })
		{
			const std::string name = key;
			ConfigSchema::KeyRule rule;
			rule.key = name;
			if (!HostOnlyFlag())
				rule.validator = [name](const std::string& value) {
					return Validate("base", name, value) == Verdict::Valid ||
						Validate("scaling", name, value) == Verdict::Valid ||
						ValidateBaseSetting(name, value);
				};
			rule.expected = "a valid renderer value";
			rules.push_back(std::move(rule));
		}
	}

	// The global keys of the [vpv] section (ADR-0023): not per renderer profile, so Config's profile
	// migrations never move them.
	inline bool IsKnownGlobalKey(const std::string& section, const std::string& key)
	{
		if (section != "vpv") return false;
		static const char* const vpvKeys[] = { "pipeline_original_pathway", "pipeline_order",
			"pipeline_slots_off", "calibration_lut_stage", "pipeline_entrance_once", "output_segments_merged", "resync_event", "entrance_gpu_drain",
				"dither_need", "hdr_inference" };
		bool known = false;
		for (const char* candidate : vpvKeys) known = known || key == candidate;
		for (const char* candidate : {
				"retirement_a", "retirement_b", "retirement_c", "retirement_d",
				"activity_toast", "activity_toast_corner", "activity_toast_seconds",
				"rpc_sidecar_allow_lan" })
			known = known || key == candidate;   // UI-only decisions, activity toast, sidecar LAN switch (GUI-only, not a renderer key)
		return known;
	}

	// The [vpv], [vpv.camera], and [vpv.skeleton] sections (W23-CFG-H2): validate every key and value
	// so typos and invalid values never pass schema validation silently.
	inline bool ValidateSections(const ConfigFile& config, std::string& error)
	{
		if (HostOnlyFlag()) return true;   // host-only pass: the host's own checks only
		if (const auto* vpvValues = config.GetSectionValues("vpv"))
			for (const auto& value : *vpvValues)
			{
				if (!IsKnownGlobalKey("vpv", value.first) && !RetiredSettings::FindVpvKey(value.first))
				{
					error = "[vpv] unknown key '" + value.first + "'";
					return false;
				}
				if (value.first == "rpc_sidecar_allow_lan")
				{
					if (!IsBoolean(value.second))
					{
						error = "[vpv] invalid " + value.first + " '" + value.second + "'";
						return false;
					}
					continue;
				}
				if (value.first == "activity_toast")
				{
					VpvActivityToast::Mode mode = VpvActivityToast::Mode::Off;
					if (!VpvActivityToast::ParseMode(value.second, mode))
					{
						error = "[vpv] invalid " + value.first + " '" + value.second + "'";
						return false;
					}
					continue;
				}
				if (value.first == "activity_toast_corner")
				{
					VpvActivityToast::Corner corner = VpvActivityToast::Corner::BottomLeft;
					if (!VpvActivityToast::ParseCorner(value.second, corner))
					{
						error = "[vpv] invalid " + value.first + " '" + value.second + "'";
						return false;
					}
					continue;
				}
				if (value.first == "activity_toast_seconds")
				{
					int seconds = 0;
					if (!VpvActivityToast::ParseSeconds(value.second, seconds))
					{
						error = "[vpv] invalid " + value.first + " '" + value.second + "'";
						return false;
					}
					continue;
				}
				if (Validate("base", value.first, value.second) != Verdict::Valid)
				{
					error = "[vpv] invalid " + value.first + " '" + value.second + "'";
					return false;
				}
			}
		return Vpv::Schema::ValidateExtraSections(config, error);
	}

	template <typename ModelT>
	inline bool RunRead(const ConfigFile& config, ModelT& model, std::string& error,
		bool (*readHost)(const ConfigFile&, ModelT&, std::string&))
	{
		using ReadHostFn = bool (*)(const ConfigFile&, ModelT&, std::string&);
		using ProfileFaultFn = bool (*)(const ConfigFile&, std::string&);
		static thread_local ReadHostFn sReadHost = nullptr;
		struct ReadScope
		{
			ReadHostFn& hostSlot;
			ReadHostFn prevHost;
			ProfileFaultFn prevFault;
			ReadScope(ReadHostFn& slot, ReadHostFn nextHost, ProfileFaultFn nextFault)
				: hostSlot(slot)
				, prevHost(slot)
				, prevFault(MainConfigSchema::SchemaHooks::ProfileFault())
			{
				hostSlot = nextHost;
				MainConfigSchema::SchemaHooks::ProfileFault() = nextFault;
			}
			~ReadScope()
			{
				MainConfigSchema::SchemaHooks::ProfileFault() = prevFault;
				hostSlot = prevHost;
			}
			ReadScope(const ReadScope&) = delete;
			ReadScope& operator=(const ReadScope&) = delete;
		};
		const ReadScope readScope(
			sReadHost,
			readHost,
			[](const ConfigFile& cfg, std::string& hostErr) -> bool {
				const HostOnlyScope scope;
				ModelT probe;
				return sReadHost && !sReadHost(cfg, probe, hostErr);
			});
		if (HostOnlyFlag())
			return readHost(config, model, error);
		std::string firstError;
		if (!readHost(config, model, firstError))
		{
			std::string hostError;
			{
				const HostOnlyScope scope;
				ModelT probe;
				if (!readHost(config, probe, hostError))
				{
					error = hostError;
					return false;
				}
			}
			std::string mainError;
			{
				const MainConfigSchema::SchemaHooks::HostOnlyScope mainScope;
				if (!MainConfigSchema::Validate(config, mainError))
				{
					error = mainError;
					return false;
				}
			}
			error = firstError;
			return false;
		}
		if (!ValidateSections(config, firstError))
		{
			std::string mainError;
			{
				const MainConfigSchema::SchemaHooks::HostOnlyScope mainScope;
				if (!MainConfigSchema::Validate(config, mainError))
				{
					error = mainError;
					return false;
				}
			}
			error = firstError;
			return false;
		}
		return true;
	}
}
}
