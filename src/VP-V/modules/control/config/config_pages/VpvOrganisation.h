// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V Config organisation (organisation passes 1 and 2, 2026-10-24; docs/settings/organisation.md).
// Pure data, no Qt: where every VP setting lives, and which control is the MASTER of which settings.
//
// Each unit tab has two sub-pages:
//   Main     - the unit's summary, then the cards of masters and switches a viewer might use
//              (every costed setting edited directly with +/++/+++ GPU cost marks when measured);
//   Advanced - the settings derived from a master on Main (greyed "Set by <master>" until Custom is
//              ticked, or "Used only when <master> is on"), the measured internals, the planned
//              settings and the unit's stages.
// The same card order on every unit (Main: feature switches, taste master, switch cards; Advanced:
// set by a slider, feature tuning, measured internals, planned, stages).
//
// A card holds, in order:
//   Toggle  - a VP-V toggle of that unit (vpv-tiers.json "toggles"), by key;
//   Section - a whole upstream Rendering-page section, by its id ("rendererSection.<id>"); it keeps
//             its own form, so its own show/hide logic keeps working;
//   Row     - one upstream Rendering-page row, by renderer key (every row whose control is named
//             "config.vprenderer.<key>" or "config.vprenderer.<key>.<part>");
//   Hide    - upstream rows hidden while the VP-V pathway is on (headings of hidden rows);
//   Note    - a line of help text.
// Where these cards live (updated 2026-12-05; the earlier "upstream controls MOVE onto the VP-V
// page" model is superseded): the cards are shown in the detached VP-V settings dialog (backed by
// vpv.cfg), never on Bill's Rendering/Queue pages, and nothing is added to Bill's navigation.
// Bill controls that VP-V manages stay on Bill's page, greyed with a pointer ("Managed by VP-V:
// change it on the VP-V page"; ManagedBillGrey in VpvSection.cpp, VpvQueueBillGrey.h for Queue).
// Row/Section/Hide items are looked up in the dialog's upstreamRoot and are listed as "missing"
// when that root does not hold them. The Original pathway shows Bill's page exactly.
//
// A card's lock (the master -> derived rule):
//   Slider   - locked to an upstream slider (masterKey = the slider's name label, resetKey = its
//              reset button); Custom unlocks (ticked by itself when the slider reads Custom);
//   Feature  - usable only while masterKey's effective value is not one of offValues
//              (comma separated; the key's built-in default when unset is fallback);
//   Defaults - locked at the built-in defaults; Custom unlocks; unticking Custom clears the keys.
// lockKeys (optional): lock only these keys' controls in place (a moved section whose other rows
// stay editable); otherwise the whole card body is locked.

#include <string>
#include <vector>

namespace Vpv
{
	// Elsewhere: a toggle of this unit shown in another place (named in the note), not on this card.
	// Text: a VP-V text row of a renderer-profile key, built by the VP-V page itself (VpvSection.cpp TextRowSpec; no
	// row on Bill's pages), bound to the profile the VP-V picker shows.
	// Number: a validated VP-V numeric spin-box row of a renderer-profile key (VpvSection.cpp NumberRowSpec).
	enum class ItemKind { Toggle, Section, Row, Hide, Note, Elsewhere, Text, Number };
	struct CardItem { ItemKind kind; const char* id; };
	enum class LockKind { None, Slider, Feature, Defaults, ReplacedBy };
	struct Lock
	{
		LockKind kind = LockKind::None;     // None when the card has no lock (value-initialised)
		const char* master = nullptr;       // plain name of the master, for "Set by ..." / "Used only when ... is on"
		const char* masterKey = nullptr;    // Slider: the slider's name label part; Feature/ReplacedBy: the renderer key
		const char* resetKey = nullptr;     // Slider: the slider's reset button part
		const char* offValues = nullptr;    // Feature: values that mean off; ReplacedBy: values that mean active/replacing
		const char* fallback = nullptr;     // Feature/ReplacedBy: the built-in value when unset
		std::vector<const char*> lockKeys;  // lock only these keys' controls (empty: the whole card)
		const char* replacedByKey = nullptr;  // optional secondary ReplacedBy master key (locks when active)
		const char* replacedByName = nullptr; // plain name of the replacing feature
	};
	struct Card
	{
		const char* unit;          // unit id (vpv-tiers.json), "retirement", or "developer"
		const char* id;            // object name part: vpv.<unit>.card.<id>
		const char* title;
		const char* help;          // may be nullptr
		bool advanced;             // on the unit's Advanced sub-page
		bool collapsed;            // closed until opened (measured internals)
		std::vector<CardItem> items;
		Lock lock;
	};

	inline const std::vector<Card>& Organisation()
	{
		using K = ItemKind;
		using L = LockKind;
		static const std::vector<Card> cards = {
			// ---- Input ----
			{ "input", "capture", "Capture", "How the picture comes in from the capture card.", false, false, {
				{ K::Toggle, "capture_path" }, { K::Toggle, "native_rgb_ingest" }, { K::Toggle, "dv_tunnel_gpu_unpack" } } },
			{ "input", "signal", "Signal and content", "What kind of signal it is, and labels the profile rules can use.", false, false, {
				{ K::Toggle, "source_range" }, { K::Toggle, "intent_content" } } },
			{ "input", "latency", "Latency mode",
				"Chooses between normal constant-delay cinema viewing and low-latency modes for video games (Games keeps one frame queued; Competitive queues zero frames and turns motion processing off).", false, false, {
				{ K::Toggle, "latency_mode" }, { K::Toggle, "td_games_mode" },
				{ K::Note, "Latency mode applies per Rendering profile and coordinates with Queue target and low latency below (per Queue profile): Games and Competitive drop future look-ahead to match a low-latency queue, while Standard and AVR-safe follow the Queue profile's target delay." } },
				{ L::Feature, "Latency mode (Games)", "latency_mode", nullptr, "!games", "standard", { "td_games_mode" } } },
			{ "input", "plumbing", "Capture plumbing (expert)", "When each captured frame is copied to the GPU. Normal viewing never needs it.", true, false, {
				{ K::Toggle, "capture_upload" } } },
			{ "input", "subtitles", "Subtitle detection",
				"How long a detected subtitle box is kept, and how near a black bar its text must be to count as a bar subtitle.",
				true, false, {
				{ K::Number, "subtitle_hold_ms" }, { K::Number, "subtitle_near_bar_px" } } },
			{ "input", "content_tuning", "Content labels: tuning", "How long a label (film, video, sports) is held before it may change.", true, false, {
				{ K::Row, "intent_content_hold_seconds" } },
				{ L::Feature, "Content labels", "intent_content", nullptr, "off", "off" } },

			// ---- Motion ----
			{ "motion", "engine", "Motion engine",
				"One switch for all motion work (de-judder, hiccup repair, motion-aware scaling and dither). On: motion is "
				"measured when something needs it. Off: those features use their non-motion path.", false, false, {
				{ K::Toggle, "vector_demand" } } },
			{ "motion", "estimation", "Motion estimation",
				"Where motion vectors come from, how far ahead they look, and sub-pixel / block-split detail. "
				"Each setting is edited directly and carries a GPU cost mark (+/++/+++) when measured.", false, false, {
				{ K::Row, "optical_flow" }, { K::Row, "motion_ahead_frames" }, { K::Row, "dejudder_est_qpel" },
				{ K::Row, "dejudder_est_split" },
				{ K::Hide, "motion_source_heading" }, { K::Hide, "hiccup_repair_heading" }, { K::Hide, "interpolation_heading" },
				{ K::Hide, "interpolation_note" } },
				{ L::Feature, "the motion engine", "vector_demand", nullptr, "off", "on",
					{ "optical_flow", "motion_ahead_frames", "dejudder_est_qpel", "dejudder_est_split" } } },
			{ "motion", "taste", "De-judder amount (your taste)",
				"How much film judder is smoothed: your taste. Motion estimation above chooses how motion is measured; it never "
				"changes the amount (As shot = no motion processing).", false, false, {
				{ K::Row, "motion_preset_box" } },
				{ L::Feature, "the motion engine", "vector_demand", nullptr, "off", "on", { "motion_preset_box" } } },
			{ "motion", "hiccup", "Hiccup repair",
				"How dropped or repeated frames are repaired.", false, false, {
				{ K::Toggle, "interpolation_fill_gaps" }, { K::Toggle, "interpolation" }, { K::Toggle, "interpolation_fallback" } },
				{ L::Feature, "the motion engine", "vector_demand", nullptr, "off", "on",
					{ "interpolation_fill_gaps", "interpolation", "interpolation_fallback" } } },
			{ "motion", "render_ahead", "Render ahead (under test)", "Default off. Draws de-judder frames early to absorb timing hiccups.", false, false, {
				{ K::Toggle, "render_ahead" } },
				{ L::Feature, "the motion engine", "vector_demand", nullptr, "off", "on", { "render_ahead" } } },
			{ "motion", "easing", "Per-shot easing", "Lowers the de-judder on shots that need less (never raises it).", false, false, {
				{ K::Toggle, "intent_motion" } },
				{ L::Feature, "the motion engine", "vector_demand", nullptr, "off", "on", { "intent_motion" } } },
			{ "motion", "fast_objects", "Fast objects",
				"Protects small, fast-moving objects such as sports balls from motion-smoothing blur or distortion. Off by default (uses zero GPU work and zero memory when off).", false, false, {
				{ K::Toggle, "fast_objects" }, { K::Number, "fast_object_storm_ceiling" } },
				{ L::Feature, "Fast objects", "fast_objects", nullptr, "off", "off", { "fast_object_storm_ceiling" } } },
			{ "motion", "taste_keys", "Set by the de-judder amount", "The eight fields the de-judder amount slider sets.", true, false, {
				{ K::Row, "dejudder_strength" }, { K::Row, "dejudder_strength_even" }, { K::Row, "dejudder_even_rates" },
				{ K::Row, "dejudder_object_strength" }, { K::Row, "dejudder_motion_rolloff" }, { K::Row, "dejudder_roll_floor" },
				{ K::Row, "dejudder_roll_lo" }, { K::Row, "dejudder_roll_hi" } },
				{ L::Slider, "the de-judder amount", "motion_preset_name", "motion_preset_reset" } },
			{ "motion", "shaping", "De-judder shaping (yours; the slider does not set these)",
				"Fade matching, pulldown handling and the motion-vector options: independent of the amount.", true, false, {
				{ K::Section, "dejudder" }, { K::Toggle, "dejudder_estimate_ahead" }, { K::Toggle, "optical_flow_on_demand" },
				{ K::Toggle, "motion_estimate_ahead_spare" },
				{ K::Row, "optical_flow_global" }, { K::Row, "optical_flow_global_fallback" }, { K::Row, "optical_flow_fb_check" },
				{ K::Row, "source_class" } } },
			{ "motion", "render_ahead_tuning", "Render ahead: tuning", "How render ahead budgets its early frames. Used only while render ahead is on.", true, false, {
				{ K::Row, "dejudder_gate" }, { K::Row, "render_ahead_utilisation" }, { K::Row, "render_ahead_queue_credit" } },
				{ L::Feature, "Render ahead", "render_ahead", nullptr, "off", "off" } },
			{ "motion", "easing_tuning", "Per-shot easing: tuning", "How strongly and how quickly the de-judder eases per shot. Used only while easing is on.", true, false, {
				{ K::Row, "intent_motion_policy" }, { K::Row, "intent_motion_min" }, { K::Row, "intent_motion_min_shot_s" },
				{ K::Row, "intent_ease_s" } },
				{ L::Feature, "Per-shot easing", "intent_motion", nullptr, "off", "off" } },

			// ---- Repair ----
			{ "repair", "temporal_detail", "Temporal detail",
				"Peak-frame blending that cleans compression banding and softens keyframe pulsing while leaving film grain untouched. "
				"Off by default (read path and picture pass connected).", false, false, {
				{ K::Toggle, "temporal_detail" }, { K::Toggle, "td_lookahead_frames" }, { K::Toggle, "td_limit_kappa" }, { K::Toggle, "td_mode" }, { K::Toggle, "td_overlay" } },
				{ L::Feature, "Temporal detail", "temporal_detail", nullptr, "off", "off",
					{ "td_lookahead_frames", "td_limit_kappa", "td_mode", "td_overlay" } } },
			{ "repair", "grain_separation", "Grain separation",
				"Multi-frame grain and fine-texture separation using the skeleton's retained per-frame D planes and composed vectors. Off by default.", false, false, {
				{ K::Toggle, "grain_separation" } } },
			{ "repair", "deband", "Deband",
				"VP's debander: removes banding from compressed sources and leaves film grain alone.", false, false, {
				{ K::Row, "deband_vp" },
				{ K::Toggle, "deband_vp_grain_guard" }, { K::Toggle, "deband_vp_exclusive" }, { K::Toggle, "low_bitrate_handling" },
				{ K::Note, "libplacebo's own debander (Deband strength) is Bill's: VP Renderer > Scaling / Quality. "
					"With VP's debander on it is replaced (the switch above)." } },
				{ L::Feature, "VP's debander", "deband_vp", nullptr, "off", "off",
					{ "deband_vp_grain_guard", "deband_vp_exclusive", "low_bitrate_handling" } } },
			{ "repair", "restore", "Detail pulse and texture restore",
				"Optional repair stages (off by default): detail-pulse stabilisation and statistical texture restore.", false, false, {
				{ K::Row, "detail_pulse_stabilise" }, { K::Row, "texture_restore" } } },
			{ "repair", "limits", "Texture restore and detail pulse: limits",
				"Each limit is used only while its stage is on (greyed otherwise).", true, false, {
				{ K::Row, "detail_pulse_cap" }, { K::Row, "texture_restore_cap" } } },
			// C5 batch B (owner 2026-11-15 08:35 U7 Q4; settings register row 9): the switch belongs to its owner unit, Repair
			// (repair.texture_restore reads it; the scene/fade detector itself stays automatic with no setting, owner 12:20).
			{ "repair", "scene_events", "Scene changes: soft reset",
				"12-bit scene detection is active on VP-V. At a confirmed cut detail pulse and texture restore start over; on a fade they shrink their history. "
				"With soft reset on, a high-confidence near-cut shrinks it too; below the bar nothing happens. "
				"Used only while detail pulse or texture restore is on.", true, false, {
				{ K::Toggle, "cut_soft_reset" } },
				{ L::Feature, "detail pulse or texture restore", "detail_pulse_stabilise|texture_restore", nullptr, "off", "off" } },
			{ "repair", "temporal_detail_tuning", "Temporal detail: tuning",
				"Modular algorithm and ablation switches for Temporal detail v2. Used only while Temporal detail is shadow or on; "
				"forced inert when off or on the Original pathway.", true, true, {
				{ K::Toggle, "td_solver" }, { K::Toggle, "td_quality_signal" }, { K::Toggle, "td_stats_pooling" },
				{ K::Toggle, "td_anchored_carry" }, { K::Toggle, "td_smooth_warp" }, { K::Toggle, "td_hard_fb_gate" },
				{ K::Toggle, "td_chroma_weights" }, { K::Toggle, "td_smooth_grain_guard" }, { K::Toggle, "td_subpixel_debias" },
				{ K::Toggle, "td_edge_upsample" }, { K::Toggle, "td_neighborhood_clamp" },
				{ K::Toggle, "td_region_tailoring" }, { K::Toggle, "td_bokeh_match_delta" }, { K::Toggle, "td_region_deband" },
				{ K::Toggle, "td_h_band_top_sigma" } },
				{ L::Feature, "Temporal detail", "temporal_detail", nullptr, "off", "off" } },
			{ "repair", "grain_separation_tuning", "Grain separation: tuning",
				"Overload step-down budget threshold, repeated-frame filter, neighbour window, DCT shifts, and kappa for multi-frame grain separation. Used only while Grain separation is on.", true, false, {
				{ K::Number, "grain_separation_stepdown_share" }, { K::Toggle, "grain_sep_repeat_gate" },
				{ K::Toggle, "grain_sep_neighbours" }, { K::Toggle, "grain_sep_dct_shifts" },
				{ K::Number, "grain_sep_kappa" } },
				{ L::Feature, "Grain separation", "grain_separation", nullptr, "off", "off" } },

			// ---- Scaling ----
			{ "scaling", "rebase", "Re-base (your picture slider)",
				"Finds a picture that was upscaled before VP (a 1080p film sent at 4K) and works from its real size. "
				"Set Source resolution to auto to enable re-base; the slider sets how much evidence it needs.", false, false, {
				{ K::Row, "source_resolution" },
				{ K::Row, "picture_preset_box" }, { K::Toggle, "source_resolution_text_guard" },
				{ K::Toggle, "source_resolution_mixed_guard" } },
				{ L::Feature, "Re-base (Source resolution = auto)", "source_resolution", nullptr, "!auto", "auto",
					{ "picture_preset_box", "source_resolution_text_guard", "source_resolution_mixed_guard" } } },
			{ "scaling", "grain", "Grain-aware downscale", "VP's downscale blend that keeps film grain true.", false, false, {
				{ K::Row, "adaptive_downscale" }, { K::Row, "adaptive_w_base" },
				{ K::Toggle, "adaptive_faithful" }, { K::Toggle, "adaptive_grain_map" }, { K::Toggle, "ssim_bitrate_aware" } },
				{ L::Feature, "Grain-aware downscale", "adaptive_downscale", nullptr, "off", "off",
					{ "adaptive_faithful", "adaptive_grain_map", "ssim_bitrate_aware" } } },
			{ "scaling", "upscale", "Grain-aware upscale", "For sources smaller than the projector.", false, false, {
				{ K::Toggle, "adaptive_upscale" }, { K::Toggle, "upscale_route" },
				{ K::Note, "The scaler filters themselves (upscaler, downscaler, chroma) are Bill's: VP Renderer > Scaling / Quality." } } },
			{ "scaling", "slider_keys", "Re-base evidence", "The values the picture slider sets.", true, false, {
				{ K::Row, "source_resolution_auto_min_confidence" }, { K::Row, "source_resolution_evidence_seconds" },
				{ K::Row, "source_resolution_evidence_shots" } },
				{ L::Slider, "the picture slider", "picture_preset_name", "picture_preset_reset" } },
			{ "scaling", "rebase_timing", "Re-base timing", "How quickly re-base engages and fades, plus kernel matching and size recognition.", true, false, {
				{ K::Row, "source_resolution_engage_max_wait_s" }, { K::Row, "source_resolution_crossfade_s" },
				{ K::Row, "source_resolution_release_fade_s" }, { K::Toggle, "source_resolution_frame_bound" },
				{ K::Toggle, "rebase_kernel_match" }, { K::Text, "source_geometry_detect" } },
				{ L::Feature, "Re-base (Source resolution = auto)", "source_resolution", nullptr, "!auto", "auto" } },
			{ "scaling", "adaptive_motion", "Motion-adapted scaling",
				"Keeps the sharper scaler on steady, confidently tracked areas and eases toward the faithful scaler on fast or uncertain motion.", true, false, {
				{ K::Row, "adaptive_motion" }, { K::Row, "adaptive_motion_speed_lo" },
				{ K::Row, "adaptive_motion_speed_hi" }, { K::Row, "adaptive_motion_floor" },
				{ K::Row, "adaptive_motion_smooth_ms" } } },
			{ "scaling", "upscale_branches", "Hybrid upscaler branches",
				"Kernel choices and anti-ringing for the sharp and alias-safe branches of the hybrid upscaler (scaling.output and scaling.route_4k). Used while grain-aware upscale or 4K route pre-render upscale is on.", true, false, {
				{ K::Toggle, "upscale_sharp" }, { K::Toggle, "upscale_safe" },
				{ K::Number, "upscale_sharp_antiring" } },
				{ L::Feature, "grain-aware upscale or 4K route pre-render upscale", "adaptive_upscale|upscale_route", nullptr, "off", "off" } },
			{ "scaling", "steadiness", "Scaler steadiness (expert)",
				"Keeps the SSIM and sharp upscaler branches' added detail steady along motion. Normal viewing never needs these.", true, false, {
				{ K::Toggle, "ssim_residual_stabilise" }, { K::Toggle, "sharp_residual_stabilise" },
				{ K::Row, "ssim_bitrate_floor" } } },

			// ---- Colour ----
			{ "colour", "dv", "Display mapping", "How Dolby Vision and HDR10+ pictures are mapped to your display. VP's mapping is an approximation, not certified; Original uses libplacebo's own mapping.", false, false, {
				{ K::Toggle, "dv_display_mapping" }, { K::Toggle, "dv_trims" }, { K::Row, "dv_tone_mapping" }, { K::Row, "dv_post_decode_deband" }, { K::Toggle, "hdr10_plus" } } },
			// R2-FIX-DVFID H1 (owner rule 115 COLOUR 23): one switch per DV metadata behaviour, all off until judged.
			{ "colour", "dv_metadata", "Dolby Vision metadata (under test)", "Each switch turns on one way VP reads the Dolby Vision metadata. All off by default: the picture is then VP's mapping as before. Judge one at a time against the LLDV picture of the same title.", true, true, {
				{ K::Toggle, "dv_l1_authority" }, { K::Toggle, "dv_l1_cie_y" }, { K::Toggle, "dv_l3_scene_min" }, { K::Toggle, "dv_l9_primaries" }, { K::Toggle, "dv_scene_refresh_reset" }, { K::Toggle, "dv_l5_bounds" }, { K::Toggle, "dv_ms_weight" }, { K::Toggle, "dv_l8_targets" }, { K::Toggle, "dv_l8_gamut_match" }, { K::Toggle, "dv_l254_trim_level" }, { K::Toggle, "dv_trims_ictcp_hue" }, { K::Toggle, "dv_trims_tone_chroma" }, { K::Toggle, "dv_l11_whitepoint" }, { K::Toggle, "dv_resync_relatch" } } },
			{ "colour", "range", "Range and precision", "Keeps every value the source carries.", false, false, {
				{ K::Note, "Below-black and above-white (BTB/WTW) are kept for SDR on the VP-V pathway (no off switch; cost +, under "
					"0.5 ms at the 4K30 reference). HDR and Dolby Vision to SDR are currently clipped in this build; "
					"preserving them is planned for a later update. Other clipped frames are listed under Fallbacks engaged." }, { K::Elsewhere, "fbo_float32" },
				{ K::Note, "Full precision (32-bit float intermediates) is chosen once for the profile on the Overview tab." } } },
			{ "colour", "sdr", "SDR tone shape", "A gentle highlight knee for SDR sources.", false, false, {
				{ K::Toggle, "sdr_tone_shape" } } },
			{ "colour", "saturation", "Saturation", "Colour saturation offset for this profile (replaced when CAM16 appearance is on).", false, false, {
				{ K::Row, "saturation" } } },
			{ "colour", "appearance", "Room and appearance (experimental)",
				"Adapts the picture to the room and to the screen white (CAM16). While on it replaces the gamma boost and the saturation steps.", false, false, {
				{ K::Toggle, "appearance" }, { K::Toggle, "appearance_room" }, { K::Number, "appearance_strength" }, { K::Number, "appearance_screen_white_nits" },
				{ K::Note, "@appearance_status" },
				{ K::Note, "Room light sensor mode, lux thresholds and serial port are on the System > Room Light Sensor card." } },
				{ L::Feature, "CAM16 Appearance", "appearance", nullptr, "off", "off",
					{ "appearance_room", "appearance_strength", "appearance_screen_white_nits" } } },
			{ "colour", "upstream", "Tone mapping and display (Bill's pages)", "Where the colour settings that are not VP-V's live.", false, false, {
				{ K::Note, "Tone mapping, HDR target, gamut and output gamma: VP Renderer > Tone Mapping and "
					"VP Renderer > Color / Output. The calibration LUT file: Color / Output; where it runs: Output > Advanced." },
				{ K::Note, "Colour space, HDR luminance and video conversion of the INPUT are set once on General > Input "
					"processing. The VP Renderer and DirectShow pages can override them for one renderer; they say "
					"\"Inherited\" while they follow General." } } },
			{ "colour", "sdr_tuning", "SDR tone shape: values", "Where the highlight knee starts and how strong it is. Used only while SDR tone shape is on.", true, false, {
				{ K::Section, "sdrHighlights" } } },
			{ "colour", "room_tuning", "Room light: values", "How the room light sensor reading becomes a screen veil and how fast it is followed. "
				"Read by CAM16 appearance and by the LED shadow cap (black protection: protect shadows from LED dimming).", true, false, {
				{ K::Row, "ambient_screen_reflect" }, { K::Row, "ambient_max_black_nits" },
				{ K::Row, "ambient_tau_up_s" }, { K::Row, "ambient_tau_down_s" } } },
			{ "colour", "appearance_tuning", "Room and appearance: tuning", "Measurement and reference-mode options for CAM16 appearance. Used only while CAM16 Appearance is on.", true, false, {
				{ K::Toggle, "appearance_screen_white_measured" }, { K::Toggle, "appearance_honour_l11" } },
				{ L::Feature, "CAM16 Appearance", "appearance", nullptr, "off", "off" } },

			// ---- Dynamic Drive ----
			{ "drive", "black_protection", "Black protection", "Protects near-black detail (report or LED shadow cap).", true, false, {
				{ K::Row, "intent_black" } } },

			// ---- Output ----
			{ "output", "output_depth", "Output depth",
				"Matches final output quantization and dithering to the real HDMI link bit depth reported by the display driver, or locks to a chosen bit depth.", false, false, {
				{ K::Toggle, "output_depth" } } },
			{ "output", "dither", "Temporal dither",
				"Choose between libplacebo's dither and VP's motion-aware sigma-delta dither (auto = VP-V default sigma-delta).", false, false, {
				{ K::Row, "temporal_dither" },
				{ K::Toggle, "occlusion_mask" } },
				{ L::Feature, "VP's sigma-delta dither", "temporal_dither", nullptr, "off,libplacebo", "auto",
					{ "occlusion_mask" } } },
			{ "output", "presentation", "Presentation and delay", "Where libplacebo's dithering and the total delay are set.", false, false, {
				{ K::Note, "libplacebo's dithering (used when VP's is off) is on VP Renderer > Scaling / Quality; "
					"Bill's Dither target depth (Scaling / Quality) is used only on the Original pathway. The total delay: Input tab (Total delay) and the Queue page." } } },
			{ "output", "dither_tuning", "Temporal dither: tuning", "How much grain the dither tolerates before it backs off.", true, false, {
				{ K::Row, "dither_grain_tolerance_scale" },
				{ K::Note, "It also follows the grain map (Scaling > Grain-aware downscale)." } },
				{ L::Feature, "VP's sigma-delta dither", "temporal_dither", nullptr, "off,libplacebo", "auto" } },

			// ---- Developer: diagnostics, measured internals and drafts ----
			{ "developer", "input_diagnostics", "Readouts (diagnostics)", "Shown in the stats overlay; they change nothing in the picture.", true, true, {
				{ K::Row, "intent_display" }, { K::Row, "dv_compare_capture_folder" }, { K::Row, "source_id_save_suspicious_clips" } } },
			{ "developer", "motion_internals", "Motion estimator (measured, leave alone)",
				"The estimator's measured internals. Normal viewing never needs these.", true, true, {
				{ K::Section, "dejudderEstimation" } } },
			{ "developer", "scaling_internals", "Grain-aware scaler thresholds (measured, leave alone)",
				"Measured thresholds and weights. Normal viewing never needs these.", true, true, {
				{ K::Section, "adaptiveDownscale" }, { K::Section, "adaptiveUpscale" }, { K::Hide, "upscale_light" } } },
			{ "developer", "output_reuse", "Output reuse (developer)",
				"Reuses the previous frame's rendered picture on unchanged cadence repeats.", true, true, {
				{ K::Row, "repeat_render_reuse" } } },

			// ---- Proposed retirement: the candidates' controls (they still work until approved) ----
			{ "retirement", "fixes", "Proven fixes (all on by default)",
				"Each fix replaced older behaviour and has been on for weeks. Retiring them keeps them on.", false, true, {
				{ K::Row, "pulldown_fixes" }, { K::Row, "timing_continuity_fixes" }, { K::Row, "cadence_class_fixes" },
				{ K::Row, "motion_history_fixes" }, { K::Row, "queue_timing_fixes" }, { K::Row, "general_rate_fixes" },
				{ K::Row, "efficiency_fixes" }, { K::Row, "source_coding_fixes" }, { K::Row, "source_resolution_latch_fixes" },
				{ K::Row, "source_resolution_cut_fixes" }, { K::Row, "active_picture_startup_hold" },
				{ K::Row, "extended_range_more_cases" }, { K::Row, "dv_tunnel_fixes" }, { K::Row, "residual_stabilise_grain_guard" } },
				{ L::Defaults, "the proven-fixes setting (all on)", nullptr, nullptr, nullptr, "on" } },
			{ "retirement", "experiments", "Experiments that lost, and superseded switches",
				"Each still works as before until you decide.", false, true, {
				{ K::Row, "optical_flow_cost_trust" }, { K::Row, "dejudder_source_warp_filter" },
				{ K::Row, "nls_sampling" }, { K::Row, "deband_grain" },
				{ K::Section, "dejudderExperiments" } } },
		};
		return cards;
	}

	// Bill's sections of the Rendering profile: they stay where they are, as his themed cards.
	inline const std::vector<const char*>& UpstreamRenderingSections()
	{
		static const std::vector<const char*> ids = {
			"toneMapping", "toneCurves", "tonePeak" };
		return ids;
	}

	// The Dynamic Drive page's Advanced LED card, regrouped (organisation pass 2). Every group is set
	// by the master "Advanced LED values" (your script's values, or Custom); a group a command source
	// does not use is greyed too (mode: "internal_script" / "compensate" / nullptr = both).
	// "Set by" for the Advanced LED groups: the LED profile (your script's built-in values, or a
	// profile file) and, once Custom is ticked, you.
	struct LedGroup { const char* id; const char* title; const char* help; const char* mode; std::vector<const char*> keys; };
	inline const std::vector<LedGroup>& LedAdvancedGroups()
	{
		static const std::vector<LedGroup> groups = {
			{ "tables", "Light curve, steps and ramps (your script's tables)", "Which LED level each picture brightness gets, and how big each LED step is.", nullptr,
				{ "curve", "steps_up_dark", "steps_up_bright", "steps_up_split_apl", "steps_down", "anti_pump_band", "apl_weights",
					"led_ceiling" } },
			{ "highlights", "Highlights", "What counts as a highlight that the LED must keep bright, and for how long.", nullptr,
				{ "highlight_percentile", "highlight_persist_ms", "highlight_area_small", "highlight_area_large", "highlight_release_ms" } },
			{ "cuts", "Cuts and fades", "How the LED follows a scene cut or a fade (cuts come from the shared scene judge; cut_threshold is the brightness step that starts an early ramp).", nullptr, { "cut_jump", "cut_threshold", "fade_ms", "fade_min_slope" } },
			{ "script", "Script mode only (VP's copy of your script)", "Timing of VP's copy of your dimming script.", "internal_script", { "tick_ms", "script_highlight_code" } },
			{ "compensate", "Compensate mode only", "How VP's own controller holds the LED steady and treats bright cuts.", "compensate",
				{ "deadband", "knee", "apl_persist_ms", "early_ramp", "bright_cut_dump", "ftb_black_ms" } },
		};
		return groups;
	}
	// ---- Config usability package (2026-10-25) ----

	// The Dynamic Drive page's MAIN sub-page holds only these controls (owner decision 2026-10-25): on / off,
	// the command source, the LED profile, the LED speeds preset and the projector link (protocol, port, test).
	// Everything else is on Advanced. Each entry is the key part of a control named
	// "config.led_drive.default.<key>" or "config.projector.default.<key>" (helper parts such as ".buttons",
	// ".reset" or ".result" belong to the same control). Pure data: the Config tests read it.
	inline const std::vector<const char*>& DriveMainKeys()
	{
		static const std::vector<const char*> keys = {
			"enabled", "command_source", "profile_file", "profile_browse", "profile_builtin", "profile_status", "rate_preset",
			"protocol", "port", "connection_test" };
		return keys;
	}

	// The owner's decision for a retirement group A-D (Proposed retirement tab): stored in [vpv] as
	// retirement_a .. retirement_d = approve | keep (key names are case-insensitive; absent = not decided yet).
	// A UI-only record: nothing in the renderer reads it, nothing is hidden or removed by it (a later clean-up
	// run reads it), so it has no Original-pathway entry.
	enum class Decision { NotDecided, Approve, Keep };
	inline const char* DecisionKey(char group)
	{
		switch (group)
		{
		case 'A': return "retirement_a";
		case 'B': return "retirement_b";
		case 'C': return "retirement_c";
		case 'D': return "retirement_d";
		default: return "";
		}
	}
	inline Decision ParseDecision(const char* text)
	{
		const std::string v = text ? text : "";
		std::string lower;
		for (char c : v) if (c != ' ' && c != '\t') lower += static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
		return lower == "approve" ? Decision::Approve : lower == "keep" ? Decision::Keep : Decision::NotDecided;
	}
	inline const char* DecisionValue(Decision d)
	{
		return d == Decision::Approve ? "approve" : d == Decision::Keep ? "keep" : "";
	}

	// The LED switches proposed for retirement (group A): one master "LED fixes under test".
	inline const std::vector<const char*>& LedFixKeys()
	{
		static const std::vector<const char*> keys = { "led_peak_full_coverage", "led_picture_only", "script_resend_failed_writes",
			"correction_weight_by_time", "preposition_black_only", "led_landing_ms", "led_wtw_passthrough", "led_btb_passthrough",
			"cntr_pair_predict" };
		return keys;
	}
}
