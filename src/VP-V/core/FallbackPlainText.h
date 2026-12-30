// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/FallbackCatalog.h>

#include <algorithm>
#include <string>

// One plain sentence per FallbackCatalog id, for the one-time on-screen notice (ADR-0001: no
// silent fallbacks). The ids are the stable names in FallbackCatalog.h; the catalog's own reasons
// stay the technical text for Ctrl+I and the log.
namespace FallbackPlainText
{
	// The sentence for an id, or "" when the id is not in the catalog.
	inline const char* Sentence(const std::string& id)
	{
		struct Entry { const char* id; const char* text; };
		static const Entry table[] = {
			{ "dither", "The smooth-gradient dither was replaced by the standard one" },
			{ "dither need", "Adaptive dither detection fell back to standard dithering" },
			{ "dither vectors matcher", "The smooth-gradient dither is following motion from this frame's own estimate" },
			{ "dither vectors on demand", "The smooth-gradient dither is following motion estimated at the last moment" },
			{ "dither vectors own search", "The smooth-gradient dither is finding the motion in the picture itself" },
			{ "dither motion compensation", "The smooth-gradient dither is not following motion for now (the motion is not known)" },
			{ "dither vectors unvalidated", "The smooth-gradient dither reuses motion that could not be fully checked" },
			{ "BTB/WTW", "Blacker-than-black and whiter-than-white detail is being clipped" },
			{ "re-base", "Picture scaling is using the native frame for now" },
			{ "re-base factor", "The source-resolution re-base is not applied while smooth motion or deinterlacing runs" },
			{ "source resolution GPU", "The source-resolution measurement hit a graphics-card error and is paused for a minute at a time" },
			{ "source resolution held", "An unusual source size was found; the picture keeps its native size instead of re-scaling" },
			{ "invalid setting value", "A saved setting has a value VP-V does not recognise, so the previous value is kept; open Config and fix it" },
			{ "retired setting value", "A saved setting used a choice that was removed, so its default is used; open Config and save to update the file" },
			{ "source geometry detect", "Some source sizes named in the detection setting are unknown and were ignored" },
			{ "re-base warm-up", "A resolution change is waiting for its shaders; the picture stays as it was" },
			{ "detail pulse", "The detail stabiliser was skipped for this frame" },
			{ "detail pulse scene judge", "Detail pulse scene detection fell back to basic frame comparison" },
			{ "texture restore", "The texture restore was skipped for this frame" },
			{ "texture restore scene judge", "Texture restore scene detection fell back to basic frame comparison" },
			{ "custom hooks", "One or more custom shader hooks were skipped due to a load error" },
			{ "repair.temporal_detail.unwired", "Temporal detail is switched on, but this build does not run it, so it has no effect" },
			{ "deband", "The standard debander is being used instead of VP's" },
			{ "deband.grain_products_missing", "VP debanding paused on this picture: the shared grain measurements are not available" },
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
			{ "DV display mapping: container", "The Dolby Vision display mapping cannot read this capture format, so the standard mapping runs" },
			{ "DV deband", "Post-decode Dolby Vision debanding is off" },
			{ "output.encoding_repair", "The output range and encoding fix was switched off by the renderer, so levels may look wrong after some shaders" },
			{ "output scaling", "The output scaler was replaced by a simpler one" },
			{ "output scaling: GPU failure", "The output scaler failed on the graphics card, so a simpler one is used" },
			{ "output scaling: missing input", "The output scaler is missing an input for this frame (scene, grain or motion data), so it uses a safe weight" },
			{ "Colour appearance", "The room and screen colour adaptation could not run (its shader did not load)" },
			{ "room light sensor", "The room light sensor is not giving a live reading, so the room adaptation uses a held or dark value" },
			{ "appearance: L11 reference mode", "The picture asks for reference viewing conditions, so the room light is ignored and the reference room (dim, no veil) is used; the screen-white step still runs" },
			{ "room-light: LED shadow cap", "The LED shadow limit has no room light reading, so it makes no ambient raise" },
			{ "gamma boost: replaced by appearance", "The gamma boost is not applied because the colour appearance setting is on and does that job" },
			{ "saturation: replaced by appearance", "The saturation setting is not applied because the colour appearance setting is on and does that job" },
			{ "appearance: calibration LUT", "The room and screen colour adaptation is off because the calibration table is applied before it" },
			{ "appearance: output transfer", "The room and screen colour adaptation is off because the output transfer is not supported (PQ, gamma, BT.1886 or sRGB only)" },
			{ "appearance: 3D LUT", "The colour appearance 3D table could not run; using the slower analytic shader instead" },
			{ "native readback", "Some graphics-card readbacks use a simpler ready check, so analysis results may arrive later" },
			{ "early upload", "Early upload of frames to the graphics card is off" },
			{ "early upload reader detach", "The second reader of the early-upload frames did not finish in time when it stopped, "
				"so those frames stay held until the graphics card is done with them" },
			{ "early upload frames", "Early upload is holding fewer frames than requested" },
			{ "early upload pool full", "Some frames found every early-upload slot busy and were uploaded at render time instead" },
			{ "picture precision", "The picture is processed in 16-bit float steps (below 12-bit precision)" },
			{ "libplacebo errors", "The graphics library hit an internal error and is drawing a simpler picture" },
			{ "capture extension", "The capture card's frames are converted on the processor instead of the graphics card" },
			{ "vector_engine", "The motion vector engine is not serving the steps that need it" },
			{ "vector_engine_producer", "The motion vector engine is skipping work to keep up" },
			{ "vector_engine_global", "Global motion detection is not keeping up and is off" },
			{ "vector_engine_hook", "Camera-guided motion matching was skipped after an error" },
			{ "vector producer", "The motion look-ahead stopped and is restarting" },
			{ "vector producer behind", "The motion look-ahead is running behind the frame rate and may skip work" },
			{ "motion engine", "The motion engine is off or reduced, so steps that reuse its motion use their simpler path" },
			{ "motion engine pressure", "Motion processing was reduced temporarily due to heavy load" },
			{ "motion look-ahead", "Some frames went without optical-flow look-ahead" },
			{ "motion snapshot", "Motion snapshot capture was skipped for this frame" },
			{ "motion_lookahead_capped", "The motion look-ahead covers fewer frames than its depth asks for" },
			{ "motion ahead P1", "Motion look-ahead skipped frames whose shared P1 analysis was not ready in time" },
			{ "motion_field_ahead", "The motion look-ahead field ring dropped or overwrote ahead pairs" },
			{ "bill settings replaced", "VP-V is using its own choice in place of an explicit chroma upscaler or dithering setting from the player configuration" },
			{ "source resolution look-ahead", "Some frames had their source resolution judged on arrival only" },
			{ "source_stats_walk", "Source statistics look-ahead walk is paused" },
			{ "nvof sessions", "Hardware optical flow reached its session limit; using fallback motion" },
			{ "nvof camera session", "The camera fit could not open its own optical-flow session, so it is paused; other motion steps are unaffected" },
			{ "nvof temporal hints", "Optical-flow temporal hints follow the active motion setting for all motion steps" },
			{ "diagnostic override", "A diagnostic override is active and altering normal processing" },
			{ "resync_seal", "Analysis resynchronised after a stream jump; one frame used fallback" },
			{ "resync_storm", "Repeated stream discontinuities paused background analysis briefly" },
			{ "analysis_lane", "Background picture analysis is paused; processing continues on the main path" },
			{ "analysis_lane_determinism", "Deterministic analysis mode fell back to standard scheduling" },
			{ "analysis_seal_lag_zero", "Zero-lag analysis handoff was unavailable; using normal frame handoff" },
			{ "camera_link", "Camera-motion sharing is off; steps are running independently" },
			{ "skeleton_overload", "GPU load is over budget; optional extras or temporal detail were stepped down to keep frames on time" },
			{ "skeleton_lane", "The background analysis lane is inactive; steps run on demand" },
			{ "frame_pattern_lead_reduced", "Frame-role detection used fewer frames ahead than it needs; roles are provisional" },
			{ "skeleton_lane_lead", "Look-ahead analysis could not run ahead of playback on this frame" },
			{ "skeleton_lead_chain", "Multi-frame look-ahead analysis chain is paused" },
			{ "skeleton_engine_feed", "Background analysis feed is unavailable; running without look-ahead data" },
			{ "skeleton_gpu_device", "Graphics device sharing for background analysis is unavailable" },
			{ "skeleton_gpu_shadow", "Background analysis comparison mode was paused" },
			{ "skeleton_gpu_live", "Live background graphics analysis fell back to on-demand work" },
			{ "skeleton_gpu_gap", "Background graphics analysis is running in idle gaps ahead of display" },
			{ "skeleton_gpu_gap_off", "Graphics idle-gap scheduling is switched off" },
			{ "skeleton_gpu_shed", "Optional background graphics work was shed to prevent frame drops" },
			{ "skeleton_gpu_memory", "Graphics memory is tight; optional background analysis was paused" },
			{ "skeleton_gpu_failed", "A background graphics analysis pass failed; continuing safely without it" },
			{ "skeleton_gpu_light_pending", "Background light analysis is still warming up for this scene" },
			{ "skeleton_gpu_chroma", "Shared chroma analysis on the graphics card is off; using standard path" },
			{ "skeleton_tap_source", "Shared frame analysis is falling back to a simpler source tap" },
			{ "skeleton_history", "Shared frame history is temporarily unavailable after a reset" },
			{ "skeleton_queue", "Analysis queue tracking fell back to single-frame mode" },
			{ "skeleton_queue_starve", "Playback queue ran low; optional look-ahead analysis was paused" },
			{ "skeleton_regulator", "Load regulator is in observe-only mode (frame timing logged, nothing reduced)" },
			{ "skeleton_settings", "An invalid pipeline analysis setting was ignored; using safe default" },
			{ "skeleton_vram_known", "Some features have not yet reported their graphics memory use to the budget" },
			{ "skeleton_vram_users", "Shared graphics memory accounting fell back to per-step limits" },
			{ "motion.pair_global_unavailable", "Whole-frame motion could not be measured for this frame, so motion estimation was skipped" },
			{ "motion.grain_level", "Motion estimation has no shared film-grain level for this frame, so it uses its own unknown-grain path" },
			{ "motion.u7_scene", "Scene-change guidance is temporarily unavailable, so motion estimation uses its own continuity checks" },
			{ "input.scene_cut_u7_unknown",
				"Scene-change detection has no answer for now, so the noise, crop and subtitle resets that follow scene changes see no cuts" },
			// Host, module, and segment runtime fallback IDs engaged directly outside FallbackCatalog::AllIds().
			{ "global shortcuts", "Global keyboard shortcuts could not be registered" },
			{ "de-judder pair unpack", "Some frames used for smooth motion could not be unpacked on the graphics card, so they are shown without that pair" },
			{ "hiccup repair", "Hiccup repair cannot act on 10-bit P010 or P210 video playback yet; lost frames are not filled" },
			{ "de-judder", "De-judder cannot show in-between pictures right now" },
			{ "skeleton tap ring", "Shared frame analysis needed more tap slots than the current cap, so the tap ring was clamped" },
			{ "S2 placeholder stage", "A processing step is switched on but has no stage to run yet, so it is not applied" },
			{ "entrance GPU drain", "The entrance processing waits on the graphics card in a slower, safer way" },
			{ "grain split fill", "The film-grain split could not be computed for this frame" },
			{ "grain split storage", "The film-grain split ran out of graphics memory for its working storage and is off" },
			{ "grain split unit6", "The film-grain split could not use the shared grain measurement and runs its own" },
			{ "grain split (chroma-from-luma)", "Chroma upscaling could not use the shared film-grain split and acquired its own memo variant" },
			{ "grain split (temporal detail)", "Temporal detail could not use the shared film-grain split and acquired its own memo variant" },
			{ "Chroma upscale", "VP's chroma upscaler could not run for this frame, so the standard upscaler is used" },
			{ "light_level_display", "The light measurement uses default display facts until the display information arrives" },
			{ "light_level_frame", "The whole-frame light measurement is unavailable for this frame" },
			{ "light_level_smoothing", "The light measurement smoothing was reset unexpectedly" },
			{ "motion long pair", "Long-range motion between distant frames is unavailable, so no long-range correction is applied" },
			{ "motion refinement", "Motion vectors are used without their refinement step" },
			{ "motion warm-up", "Motion estimation is still preparing its shaders, so motion-based steps wait" },
			{ "contrast recovery warm-up", "Contrast recovery is preparing its shaders; keeping the current setting for a moment" },
			{ "shader warm-up teardown", "A background shader warm-up worker is still finishing cleanup after a stop" },
			{ "pipeline order", "The custom step order was not accepted, so the designed order is used" },
			{ "pipeline settings", "Some pipeline settings were not accepted and were ignored" },
			{ "product textures", "A shared analysis picture could not be allocated on the graphics card, so the steps using it fall back" },
			{ "region_stats_bands", "Picture-region statistics have no bands, so grain, texture, ringing and banding read as unknown" },
			{ "region_stats_display", "Picture-region statistics use default display facts" },
			{ "region_stats_source_bits", "Picture-region statistics use an assumed source bit depth" },
			{ "scratch_arena", "A temporary working buffer was unavailable, so a step ran without it for this frame" },
			{ "skeleton_gpu", "A shared analysis product on the graphics card was refused, so the steps using it fall back" },
			{ "live configuration reload", "The changed vpv.cfg was not applied; the previous settings stay in force" },
			{ "frame analysis", "Background frame analysis fell behind and skipped work" },
			{ "entrance segment S1", "Merged entrance processing fell back to separate shader steps" },
			{ "output segment S2", "Merged output processing fell back to separate shader steps" },
			{ "output segment S3", "Merged final output processing fell back to separate shader steps" },
			{ "entrance once", "Per-source entrance processing fell back to per-picture steps" },
			{ "entrance once fill", "Source-warp occlusion fill is off on pre-processed frames" },
			{ "re-base precision", "Resolution re-basing is running at lower intermediate precision" },
			{ "ingress switches", "Capture-thread settings switches could not be updated; keeping built-in defaults" },
			{ "crossfade mix", "Source-resolution crossfade is using the simpler frame mixer (black and white extremes are clipped), or the change is shown at once" },
			{ "extended range one-pass carry", "Extended-range highlight and shadow protection is running in multi-pass fallback" },
			{ "temporal entrance", "Temporal entrance history was paused for this frame" },
			{ "presentation owner", "Every-refresh presentation was withheld for this frame" },
			{ "repeat reuse", "Repeated-frame reuse fell back to full rendering" },
			{ "LED measurement", "Dynamic drive light measurement fell back to a simpler readback" },
			{ "gamma boost", "Dynamic drive gamma boost was not applied; using plain output gamma" },
			{ "Dynamic Drive", "Dynamic drive settings fell back to safe defaults" },
			{ "LED drive", "Dynamic Drive is held at full brightness" },
			{ "LED restore", "The projector light could not be returned to its level from before VP started, so it was set to the configured ceiling" },
			{ "projector", "Projector connection is unavailable; Dynamic Drive is running in dry-run mode" },
			{ "projector connection", "Projector serial connection was lost; Dynamic Drive paused at safe level" },
			{ "HDR output", "Dynamic Drive is holding full light because the output is HDR without a measured projector HDR curve" },
			{ "Invalid crop geometry", "An invalid or out-of-range crop rectangle was rejected; using safe scaler geometry" },
			{ "LED cut judge", "Scene-change detection for Dynamic Drive is unavailable on this frame" },
			{ "LED look-ahead cut judge", "Look-ahead scene-change prediction for Dynamic Drive is unavailable" },
			{ "projector framing", "Projector command framing fell back to script mode after no response" },
			{ "nets: bypassed", "One or more neural-network passes were bypassed" },
			{ "nets: degraded", "One or more neural-network passes are running in a degraded mode" },
			{ "rate assumed in the player", "A frame rate in the player is not measured yet, so a typical rate is assumed until it is" },
			{ "rate assumed", "A frame rate is not measured yet, so a typical rate is assumed until it is" },
			{ "capture GPU unpack", "Capture-card frames are being unpacked on the processor instead of the graphics card" },
			{ "source range override",
				"Your source range setting is not applied on the processor conversion path; the format's own range is used" },
			{ "native RGB CPU conversion", "A native RGB capture frame could not be converted on the processor and was dropped" },
			{ "native RGB GPU unpack", "Native RGB capture frames are being converted on the processor instead of the graphics card" },
			{ "delay budget", "Playback queue timing was adjusted to stay within the delay budget" },
			{ "look-ahead", "Playback look-ahead is holding fewer frames than the full design depth" },
			{ "queue analysis floor", "The playback queue floor was raised to give frame analysis enough headroom" },
			{ "render-ahead", "Render-ahead is limited or switched off because its requested depth or delay budget could not be applied" },
			{ "calibration LUT BTB/WTW", "The calibration table could not preserve blacker-than-black and whiter-than-white detail" },
			{ "calibration LUT stage", "VP's calibration table stage was disabled" },
			{ "calibration LUT slope", "Calibration table edge-slope extension was unavailable" },
			{ "vector_engine_refined_field", "Refined optical-flow vectors were unavailable for this frame" },
			{ "vector_engine_long_pair", "Long-range optical-flow vectors were unavailable for this frame" },
			{ "grain_level_temporal", "Temporal film-grain tracking fell back to single-frame measurement" },
			{ "Dolby Vision metadata", "Dolby Vision metadata was missing or invalid; presenting safely until it recovers" },
			{ "Dolby Vision source range", "Dolby Vision source range metadata was invalid; using the static range" },
			{ "Dolby Vision scene metadata", "Per-scene Dolby Vision light metadata was absent; using static tone mapping" },
			{ "Dolby Vision GPU unpack", "Dolby Vision tunnel unpacking fell back from the graphics card to the processor" },
			{ "Dolby Vision trims", "Dolby Vision trims shader could not be applied" },
			{ "DV tone mapping", "Dolby Vision tone mapping fell back to the standard path" },
			{ "VP deband", "VP's debander failed, so the picture is rendered without it" },
			{ "4K route", "4K upscaling route fell back to the safe default scaler" },
			{ "display repeat", "Fixed every-refresh presentation was paused while the motion timeline schedules refreshes" },
			{ "input.hdr_veto_unsupported",
				"The check that stops wrongly detected HDR on standard-range pictures cannot read this picture format, so it is not acting" },
			{ "input.hdr_veto_diffuse", "The picture has bright highlights, but its diffuse white is too low for standard-range video, so it stays treated as HDR" },
			{ "input.hdr_veto_cut_law", "The HDR check used its own scene-change test because the shared scene verdict was not available" },
			// D4 #4 + D6 #17: Dynamic Drive profile fallback and extension-module StatusKind::Fallbacks IDs.
			{ "Dynamic Drive profile", "The Dynamic Drive LED profile file could not be loaded; using built-in values" },
			{ "compute-once", "The compute-once diagnostic detector found duplicate or unattributed processing work" },
			{ "resync_fault", "A stream resynchronisation callback hit an error and was contained" },
			{ "resync_teardown_in_section", "Renderer teardown ran while a resynchronisation reader was active; state was parked safely" },
			{ "resync_slow_teardown", "Renderer teardown waited over two seconds for an active resynchronisation reader" },
			{ "resync_leaked_snapshot", "Renderer teardown ended with a resynchronisation snapshot still held" },
			{ "resync_host_table", "Resynchronisation is off for this renderer because the internal host table is full" },
			{ "resync_motion", "Stream resynchronisation could not reset motion state cleanly" },
			{ "ingress policy", "Playback ingress policy (pulldown, film clock, and stale-gap detection) is off because the renderer was not registered" },
			{ "ingress_fault", "Pulldown or film-clock detection hit an error and was restarted" },
			{ "skeleton_queue_window", "Some queue-window measurements are not being delivered yet and read as zero" },
			{ "skeleton_memo", "Dropped frames exceeded the per-event cap and were not all discarded from the analysis cache" },
			{ "p11_crop_owner_unregistered", "Active-picture crop analysis could not register its shared owner fill" },
			{ "p12_crop_owner_unregistered", "Active-picture region evidence could not register its shared owner fill" },
			{ "p12_crop_smoothing_reset", "Active-picture region evidence smoothing was reset" },
			{ "p9_camera_smoothed_unregistered", "Smoothed camera-motion analysis could not register its shared owner fill" },
			{ "p9_camera_smoothed_declined", "Smoothed camera-motion analysis declined one or more fills" },
			{ "grain_level_declined", "Film-grain level analysis declined one or more fills" },
			{ "grain_level_unregistered", "Film-grain level analysis could not register its shared owner fill" },
			{ "grain_split_owner_unregistered", "Film-grain split luma analysis could not register its shared owner fill" },
			{ "grain_split_chroma_owner_unregistered", "Film-grain split chroma analysis could not register its shared owner fill" },
			{ "edge_map_owner_unregistered", "Edge-map analysis could not register its shared owner fill" },
			{ "edge_map_cpu_owner_unregistered", "Edge-map CPU analysis could not register its shared owner fill" },
			{ "remote control", "Remote control listener or state handoff hit an error and fell back to safe local defaults" },
			{ "vpv.cfg uncopied host keys", "VideoProcessor.cfg still contains VP-V settings not yet copied into vpv.cfg; review migration in Config" },
			{ "fast objects active tile cap", "Too many moving regions competed for the ball scan budget; locked balls were kept first and extra search spots were skipped" },
			{ "fast objects camera", "Ball protection is paused because the camera movement could not be measured for this frame" },
			{ "fast objects evaluation camera", "A test-only camera estimate is in use for the ball tracker (evaluation, not for normal viewing)" },
			{ "fast objects evaluation noise", "A test-only noise estimate is in use for the ball tracker (evaluation, not for normal viewing)" },
			{ "fast objects no look-ahead", "Ball movement is only predicted (no frames ahead), so it is not used to move the ball; the ball is still protected from smearing" },
			{ "fast objects noise", "Ball protection is paused because the picture's noise level is not available for this frame" },
			// Wave A (T-A3 / T-A4): low-latency scheduler/slip and live temporal grain tier ladder fallback IDs.
			{ "low_latency_mode", "Low-latency mode is active; look-ahead and high-latency steps are scaled back to hold the latency target" },
			{ "low_latency_slip", "Low-latency playback slipped to a newer source frame to prevent latency from building up" },
			{ "grain_separation_stepdown", "Temporal film-grain separation stepped down a tier to stay within graphics-card frame time" },
			{ "grain_separation_queue_clamp", "Temporal film-grain separation narrowed its look-ahead window to match the active playback queue" },
			{ "grain_sep_repeat_gate", "Film-grain repeat-frame detection is switched off; repeated frames are re-analysed" },
			{ "grain_level_temporal_error", "Temporal film-grain separation hit a graphics-card error and fell back to single-frame measurement" },
			{ "grain_separation_d_owner", "Film-grain separation refused to run for this frame; its reason is shown alongside this notice" },
			{ "fast objects gpu", "Fast-object GPU detection is unavailable or failed; ball tracking is paused" },
			{ "fast objects async", "Fast-object tracking fell behind or its shared analysis host is unavailable" },
			// Wave B (T-B2): VP-V NLS substitute, output-depth auto-match, and HDR10+ dynamic display mapping fallback IDs.
			{ "vp_nls_shader", "VP-V's active-range NLS shader could not be loaded; using the standard NLS shader instead" },
			{ "dv12_tap_fallback", "Dolby Vision 12-bit luma tap could not be acquired; skipped tap delivery to avoid mixing 10-bit shift-6 data into a 12-bit shift-4 stream" },
			{ "tap_msb_shift_mismatch", "Source luma tap bit-alignment did not match the expected shift contract; skipped tap delivery" },
			{ "output_depth_mismatch", "The chosen output bit depth does not match the display HDMI link or swapchain container" },
			{ "output_depth_query", "The display HDMI link bit depth could not be queried; following the swapchain bit depth" },
			{ "HDR10+ metadata", "HDR10+ dynamic scene metadata was invalid or out of range and fell back to safe mapping" },
			{ "HDR10+ DTM fallback", "HDR10+ dynamic metadata is absent or dropped; using measured-luminance dynamic tone mapping" },
			{ "HDR10+ tone LUT", "The HDR10+ tone-mapping lookup table exceeded its interpolation error budget at the largest size" },
			// Camera extension, skeleton fault/acquire, and extension hub runtime fallback IDs.
			{ "camera_fault", "A camera-motion callback hit an error and was contained" },
			{ "camera_engine", "The camera-motion fitter is waiting for an active motion vector engine" },
			{ "camera_fit", "Global camera-motion fitting is paused or skipped for this pair" },
			{ "camera_graph", "The camera-motion analysis pipeline could not publish its inputs" },
			{ "camera_gpu", "The camera-motion fitter has no render graphics device to read vector fields" },
			{ "camera_guidance", "Camera-guided motion search is unavailable for this frame" },
			{ "camera_scene", "Camera-motion pairs ran without a shared scene-change record" },
			{ "camera_lag_bridge", "Camera-motion fitting is running on its private lag bridge instead of on-time shared slots" },
			{ "camera_settings", "An invalid camera-motion setting was ignored and kept at its safe default" },
			{ "camera_model", "The camera-motion model is switched on, but its link or vector engine is not active yet" },
			{ "camera_model_overlay", "The camera-motion diagnostic overlay cannot draw in the current state" },
			{ "camera_dump", "The camera-motion diagnostic dump writer fell behind and dropped items" },
			{ "camera.no_model.late", "Camera-motion fit arrived too late for this frame, so steps ran without a camera model" },
			{ "camera.no_model.ambiguous", "Camera-motion fit was ambiguous on this frame, so steps ran without a camera model" },
			{ "camera.no_model.timing", "Camera-motion timing was incomplete for this pair, so steps ran without a camera model" },
			{ "camera.no_model.readback", "Camera-motion vector readback was unavailable, so steps ran without a camera model" },
			{ "camera.no_model.slip", "Camera-motion sequence slipped, so steps ran without a camera model for one pair" },
			{ "camera.no_model.depth0", "Playback look-ahead depth is zero, so ahead camera-motion fitting is off" },
			{ "camera.no_model.queue", "Playback queue depth was too low for ahead camera-motion fitting" },
			{ "camera.photometric.not_running", "Photometric camera-motion refinement is not running; using geometric fit only" },
			{ "camera.photometric.gpu_failed", "Photometric camera-motion refinement failed on the graphics card; using geometric fit" },
			{ "camera.photometric.gpu_late", "Photometric camera-motion refinement finished late; using geometric fit for this pair" },
			{ "camera.guidance.escalations_high", "Camera-guided narrow motion search paused briefly after high escalation counts" },
			{ "camera.guidance.refused", "Camera-guided motion search was refused on recent pairs due to low confidence" },
			{ "camera.guidance.narrow_idle", "Camera-guided narrow search is idle while optical-flow hints seed the matcher" },
			{ "camera.guidance.unguided", "Camera-guided motion pairs fell back to unguided matching at the frame seal" },
			{ "camera.ahead.no_target", "Ahead camera-motion fitting has no active shared lane target to publish into" },
			{ "camera.smoothed.causal", "Camera-motion smoothing fell back to causal past-only frames" },
			{ "skeleton_fault", "A shared analysis module callback hit an error and was contained" },
			{ "host hook fault", "A background processing hook hit an error and was skipped safely" },
			{ "hub", "An extension module callback hit an error and was contained by the hub" },
		};
		for (const Entry& e : table)
			if (id == e.id)
				return e.text;
		if (const FallbackCatalog::ProductEntry* pe = FallbackCatalog::FindProductEntry(id.c_str()))
			return pe->text;
		if (id.compare(0, 17, "skeleton acquire ") == 0 && id.size() > 17)
			return "A shared picture-analysis product was unavailable and fell back";
		if (id.compare(0, 13, "grain split (") == 0 && id.size() > 13)
			return "A processing step could not use the shared film-grain split and acquired its own memo variant";
		if (id.compare(0, 16, "camera.no_model.") == 0)
			return "Camera-motion fitting was unavailable for this frame, so steps ran without a camera model";
		if (id.compare(0, 19, "camera.photometric.") == 0)
			return "Photometric camera-motion refinement fell back to the geometric camera fit";
		if (id.compare(0, 16, "camera.guidance.") == 0)
			return "Camera-guided motion search fell back to standard unguided matching";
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

	// Extracts the top-level parenthesised reason for `id` from a FallbackStatus::Format() heading
	// ("Fallbacks engaged: id1 (reason1); id2 (reason2)"), respecting nested parentheses and "; " inside reasons.
	inline std::string ExtractReasonFromHeading(const std::string& id, const std::string& heading)
	{
		if (id.empty() || heading.empty())
			return std::string();
		const std::string prefix = FallbackStatus::kHeading;
		std::string body = heading.compare(0, prefix.size(), prefix) == 0 ? heading.substr(prefix.size()) : heading;
		if (body.empty() || body == FallbackStatus::kNone)
			return std::string();
		auto trim = [](const std::string& s) -> std::string {
			const size_t start = s.find_first_not_of(' ');
			if (start == std::string::npos)
				return std::string();
			const size_t end = s.find_last_not_of(' ');
			return s.substr(start, end - start + 1);
		};
		int depth = 0;
		bool inReason = false;
		std::string curId;
		std::string curReason;
		for (size_t i = 0; i <= body.size(); ++i)
		{
			const bool atEnd = (i == body.size());
			const bool atSep = (!atEnd && depth == 0 && body[i] == ';' && i + 1 < body.size() && body[i + 1] == ' ');
			if (atEnd || atSep)
			{
				if (trim(curId) == id)
					return trim(curReason);
				curId.clear();
				curReason.clear();
				inReason = false;
				if (atSep)
					++i;
				continue;
			}
			const char c = body[i];
			if (c == '(')
			{
				if (depth++ == 0 && !inReason)
				{
					inReason = true;
					continue;
				}
				if (inReason)
					curReason += c;
				continue;
			}
			if (c == ')')
			{
				if (depth > 0)
				{
					--depth;
					if (depth == 0)
						continue;
				}
				if (inReason)
					curReason += c;
				continue;
			}
			if (depth == 0 && !inReason)
				curId += c;
			else if (depth > 0 && inReason)
				curReason += c;
		}
		return std::string();
	}

	// Formats a user-facing plain-English notice for `id` using its matching reason from `heading` (if any).
	inline std::string FormatHeadingNotice(const std::string& id, const std::string& heading)
	{
		return FallbackNoticeText(id, ExtractReasonFromHeading(id, heading));
	}
}

using FallbackPlainText::FallbackNoticeText;
