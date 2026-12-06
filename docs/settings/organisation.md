# Settings organisation (updated 2026-12-06: Blueprint 5 Tier-Slider Removal)

A one-page map of where every setting lives and **which control sets which**. Nothing was removed:
every control still exists exactly once, and all saved `vpv.cfg` values load unchanged.

## The idea in four rules

1. **One master per group.** Where several settings move together (a slider, a feature's
   on/off, a set of fixes), the master is on the unit's **Main** page and the settings it sets are on
   **Advanced**, greyed with "Set by <master>". Tick **Custom** on that card to change them by hand;
   untick it and the master's values come back. A feature's tuning is greyed "Used only when
   <feature> is on" while the feature is off.
2. **One live control per key.** A VP-V switch owns its key; the old duplicate control elsewhere is
   hidden in both pathways. In the **Original pathway** every VP addition is off, so the whole VP-V
   page is disabled (with a note saying so); Bill's own settings stay live on his pages. None of
   Bill's keys is on the VP-V page (checked against billslack2 v1.4.02-beta).
3. **Individual settings with GPU cost marks (no tier sliders, OD:148 / OD:474 / CR:CF-C5 / CR:CF-C6).**
   The global preset card and the 4 unit tier sliders (`Motion`, `Repair`, `Scaling`, `Output`) are
   removed. Former tier-controlled settings are directly editable individual controls on their unit's
   Main tab, annotated with GPU cost marks (`+` < 0.5 ms, `++` 0.5–2.0 ms, `+++` > 2.0 ms at 4K30
   laptop; blank when untimed) from `VpSkeleton::Admission::CostMark`, and summarised in the Overview
   **Estimated GPU Budget** bar (`sum_ms` + `+ N untimed`). "Reset" is the one word for every taste
   slider's reset; Custom is always a check box.
4. **Same order everywhere.** Main: summary, primary switches, taste master, switch cards, where the
   rest is. Advanced: set by a slider, feature tuning, measured internals (collapsed), planned
   (collapsed), stages (collapsed).

## Page tree

**VP-V** (sidebar): Pathway, Profile (the same one the Rendering page shows), Overview (**Live Pipeline
Status** + Fallbacks engaged, **Estimated GPU Budget (4K30 Laptop Reference)** running total + untimed
count + migration notice, **32-bit High-Precision Processing** on by default, Dedicated VP-V Pages);
then one tab per unit, each with **Main | Advanced**.

| Tab | Main | Advanced |
|---|---|---|
| Input | Capture; Signal and content; Latency mode (`latency_mode`, `td_games_mode`); Total delay | Capture plumbing (expert); Subtitle detection; Content labels: tuning |
| Motion | Motion engine (the one on/off switch; greys dependent cards when off); Motion estimation (`optical_flow`, `motion_ahead_frames`, `dejudder_est_qpel`, `dejudder_est_split`); De-judder amount (your taste); Hiccup repair; Render ahead; Per-shot easing; Fast objects (`fast_objects`, `fast_object_storm_ceiling`); Global Camera Model | Set by the de-judder amount (the 8 slider fields); De-judder shaping (yours: fade matching, pulldown, vector options); Render ahead: tuning; Per-shot easing: tuning |
| Repair | Temporal detail (`temporal_detail`, `td_lookahead_frames`, `td_limit_kappa`, `td_mode`, `td_overlay`); Grain separation (`grain_separation`); Deband (`deband_vp` + dependent switches); Detail pulse and texture restore (`detail_pulse_stabilise`, `texture_restore`) | Texture restore and detail pulse: limits; Scene changes: soft reset; Temporal detail: tuning; Grain separation: tuning (`grain_separation_stepdown_share`, `grain_sep_repeat_gate`) |
| Scaling | Re-base (`source_resolution` + your picture slider & guards); Grain-aware downscale (`adaptive_downscale`, `adaptive_w_base` + dependent switches); Grain-aware upscale; Chroma and scaling light | Re-base evidence; Re-base timing (`source_resolution = auto`); Motion-adapted scaling; Hybrid upscaler branches; Scaler steadiness (expert); VP chroma upscale (planned) |
| Colour | Display mapping (Dolby Vision + `hdr10_plus`); Range and precision; SDR tone shape; Room and appearance (experimental); Tone mapping and display (Bill's pages) | Dolby Vision metadata (under test); SDR tone shape: values; Room light: values; Room and appearance: tuning |
| Dynamic Drive | Dedicated Dynamic Drive page (below) | - |
| Output | Output depth (`output_depth`); Temporal dither (`temporal_dither` + `occlusion_mask`); Adaptive dither (Q9); Presentation and delay | Temporal dither: tuning (sigma-delta; also follows the grain map) |
| System (both pathways) | Room Light Sensor; Capture & Signal Bridges; File Playback; Global Shortcuts & Problem Reports; Quick Profile Rules | - |
| Developer (hidden until enabled) | Pipeline & Diagnostics; Measured Internals; Pipeline Inspector; Retirement Manager | - |

**Bill's pages:** General (Input processing now says "set these four here once"), Queue, DV,
Shaders, Actions, Shortcuts, Calibration, Logs, Updates, DirectShow - unchanged. **VP Renderer >
Rendering**: profile settings, Tone Mapping (General / Spline / Other curves / Peak detection /
Highlight response), Processing, and a line pointing to VP-V. The "All raw settings (expert)" group
appears only while it holds a shown control; after this pass it holds none (every VP control has its
home on VP-V), so it is not shown.

**Dynamic Drive** (ours, its own page) now uses the same scheme, **Main | Advanced**:
- Main (owner decision 2026-10-25): ONLY on/off and the command source (your script, VP's compensate
  or none), the LED profile, the LED speeds preset and the projector link (protocol, port, test
  button). The list is `DriveMainKeys()` in `VpvOrganisation.h`, and a test checks the page holds
  nothing else.
- Advanced: Dynamic Drive: behaviour and tuning (adaptive gamma, look-ahead, how low the LED may
  dim, the gamma boost, shadow lift, script pacing); Projector link: timing and replies (the two
  response times, reading the replies); LED speeds: values (set by the preset until Custom); Contrast and cuts; Advanced LED (its
  two masters); Light curve, steps and ramps; Highlights; Cuts and fades; Script mode only; Compensate
  mode only (each its own small card, set by "Advanced LED values" until Custom); Projector response;
  Advanced projector; Experimental. Cards the chosen source does not use stay hidden, as before.
- Every greyed control says why: a banner above the tabs while Dynamic Drive is off, a reason in the
  tooltip of each greyed control ("Greyed: used only when Adaptive gamma is on ..."), and a line in
  the behaviour card listing what is greyed. "Contrast where white clips" and "Highest useful
  contrast" stay visible with another command source, greyed, saying they are for Compensate.

## Master -> derived groups

| Master (where) | Sets (where) | Rule |
|---|---|---|
| Latency mode (`latency_mode = games`, Input > Main) | `td_games_mode` | used only while Games mode is selected |
| Fast objects (`fast_objects`, Motion > Main) | `fast_object_storm_ceiling` | used only while on |
| Motion engine (`vector_demand`, Motion > Main) | De-judder amount, Hiccup repair, Render ahead, Per-shot easing, Global Camera Model | used only while on |
| De-judder amount slider (Motion > Main) | dejudder_strength, _strength_even, _even_rates, _object_strength, _motion_rolloff, _roll_floor/_lo/_hi (Advanced > De-judder fields) | greyed until Custom (ticked by itself when the slider reads Custom); untick = the slider's Reset |
| Render ahead (Motion > Main) | dejudder_gate, render_ahead_utilisation, render_ahead_queue_credit | used only while on |
| Per-shot easing (Motion > Main) | intent_motion_policy, _min, _min_shot_s, intent_ease_s | used only while on |
| VP's debander (`deband_vp`, Repair > Main) | grain guard, replaces libplacebo's, reacts to compression | used only while it is on |
| Detail pulse / texture restore (Repair > Main) | detail_pulse_cap, texture_restore_cap, cut_soft_reset | used only while their stage is on |
| Temporal detail (Repair > Main) | `td_lookahead_frames`, Temporal detail: tuning (`td_*`) | used only while shadow or on |
| Grain separation (`grain_separation`, Repair > Main) | Grain separation: tuning (`grain_separation_stepdown_share`, `grain_sep_repeat_gate`) | used only while not off |
| Re-base (`source_resolution = auto`, Scaling > Main) | picture slider, text/mixed guards, Re-base timing (engage wait, crossfade, fade back, kernel match, size recognition) | used only while re-base is automatic |
| Picture slider (Scaling > Main) | source_resolution_auto_min_confidence, _evidence_seconds, _evidence_shots | greyed until Custom; the slider itself greyed when re-base is not auto |
| Grain-aware downscale (`adaptive_downscale`, Scaling > Main) | grain-true filter, grain map, gentler on poor streams | used only while it is on |
| VP's sigma-delta (`temporal_dither`, Output > Main) | no smear where new picture appears (`occlusion_mask`); grain tolerance | used only unless the dither is libplacebo's or off |
| SDR tone shape (Colour > Main) | sdr_white_headroom, sdr_knee_start, _knee_strength, sdr_contrast_recovery | used only while on |
| Room light sensor filter (Colour > Main) | ambient_screen_reflect, _max_black_nits, _tau_up_s, _tau_down_s (ambient_adapt and ambient_adapt_strength retired 2026-12-05) | used only while appearance or led_protect reads room light |
| Content labels (Input > Main) | intent_content_hold_seconds | used only while on |
| Proven fixes: all on (Retirement tab) | the 14 renderer fix switches | greyed until Custom; untick = all back to their default (on) |
| Dynamic Drive command source (Dynamic Drive page) | which cards and rows show (Contrast and cuts, LED speeds, Experimental, LED profile, pacing rows, ...) | unchanged show/hide |
| Advanced LED values (Advanced LED card) | 5 groups: Light curve, steps and ramps; Highlights; Cuts and fades; Script mode only; Compensate mode only (28 keys) | greyed at your script's values until Custom; choosing the script's values again resets every field; a group the chosen source does not use stays greyed |
| LED fixes under test (Advanced LED card) | the 9 LED fix switches (in Dynamic Drive, Contrast and cuts, Experimental) | greyed on until Custom; back to all on |
| LED speeds preset (Dynamic Drive > Main) | rate_gain/min/max up and down, recovery rates (Advanced > LED speeds: values) | greyed until Custom; unticking puts every field back to "preset" |
| Queue policy (Queue page) | queue_size, lead_frames, target_frames, reset % | unchanged (Advanced shows the values) |
| Total delay (Queue page target delay) | frames and padding per frame rate | shown on Input > Total delay |

## Still not final (for your review)

- The VP-V and Dynamic Drive pages fit the default window (a test checks it with the Windows fonts);
  with large text scaling they may still need scrolling.
- `sdr_input_transfer` exists in both Rendering and Color / Output profiles (Bill's; left alone).
- The LED fix switches stay in their cards on the Dynamic Drive page (greyed by their master in the
  Advanced LED card) rather than moving to the Proposed retirement tab, so their context stays.

One table (P8-3): the module README `Config placement` cells for the Motion unit are derived from this table and checked by
`tools/check_config_placement.py` (see `docs/settings/README.md`). The retirement tab's `dejudderExperiments` section stays
where it is (moving it would change the page, not just the docs).

Source: `src/VP-V/modules/control/config/config_pages/VpvOrganisation.h` (the table: cards, masters, locks, LED groups),
`src/VP-V/modules/control/config/config_pages/VpvSection.cpp` (cards, moves, locks, the raw group, the Dynamic Drive regrouping,
the fit), one lookup change in `ConfigEditorWindow.cpp` (commented).
