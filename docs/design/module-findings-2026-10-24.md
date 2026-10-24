# Module findings 2026-10-24: fixes and renderer hand-off

The documentation pass on the nine early-migrated modules (commit "Module READMEs checked against
the code") found baseline loose ends. Each is fixed on `chore/early-migrations` as a separate
`fix:` commit after the behaviour-free migration commits, one finding per commit, in the files this
branch may touch. Some parts need files that other active branches are changing:
`LibplaceboVideoRenderer.cpp`/`.h`, `ConfigEditorWindow.cpp`, `VideoProcessorDlg.cpp`/`.h`,
`IRenderer.h`, `RendererProfileConfig.h`, `docs/design/slots.json` and the other files on their
change lists. For those parts this document gives **the exact change needed**, for the skeleton
lead (or whoever owns the file) to apply.

Status key: **done** (fixed on this branch, with a test where feasible), **hand-off** (exact
change below), **done + hand-off** (module side done, wiring below).

## 1. The LED drive must never dim without compensation (done + hand-off)

**Problem.** In mode `compensate`, the LED dims because the compensation hook brightens the
picture by the same amount. If the shader fails to load, libplacebo disables it, or
`pipeline_slots_off` turns `drive.led_compensation` off, `LedDriveModule` is never told. It keeps
dimming and the picture goes dark. slots.json says "Failure -> drive held at full"; nothing
implemented that.

**Module side (done).** `LedDriveModule` (src/VP-V/modules/drive/led_compensation):

- `SetCompensationAvailable(bool available, reason)`: while unavailable in mode `compensate`, the
  LED is held at `led_ceiling`. The hold is the intent floor at the ceiling, so it reaches every
  controller target, the cut jumps and the custom-dim fade. When the hold starts, the LED jumps
  straight to full drive instead of ramping.
- Mode `script` is not held: its dimming is paired with the projector's own CNTR, and it only
  loses `script_smoothing`.
- `CompensationUnavailableReason(slotOn, shaderLoaded, shaderEnabled)` builds the reason string.
- `FallbackEntries()` returns the module's entries. While the hold is on, that is
  `LED drive (held at full: picture compensation unavailable (<reason>))`.
- Default: available, so behaviour is unchanged until the renderer calls it.
- Tests (LedIntentLimitsTests):
  - `CompensationUnavailableHoldsFullDriveAndShowsTheFallback`
  - `CompensationLostWhileDimmedJumpsToFullDrive`
  - `CompensationHoldIsCompensateOnlyWithReasons`

**Slot rule.** The auto-hold covers `drive.led_compensation` being switched off alone: the
renderer reports the slot state as one of the three facts. No order rule is needed.
`OrderValidator` checks order, and the hold makes the switch safe.

**Renderer change needed (LibplaceboVideoRenderer.cpp):**

1. In the per-frame LED block, where the LED compensation hook is pushed (or skipped), after
   `BeginFrame*`, tell the module whether its compensation will run this frame:

   ```cpp
   // module findings 2026-10-24 item 1: compensate holds full drive while nothing compensates.
   const bool slotOn = /* the registry runs drive.led_compensation this frame */;
   const bool shaderLoaded = /* the "LED compensation" shader is in the hook chain */;
   const bool shaderEnabled = /* libplacebo has not disabled it (pl hook status) */;
   const std::string why = LedDrive::LedDriveModule::CompensationUnavailableReason(slotOn, shaderLoaded, shaderEnabled);
   ledDrive->SetCompensationAvailable(why.empty(), why);   // cheap; returns at once when unchanged
   ```

   This must also run when the hook is skipped (slot off, or shader missing), not only when it
   is pushed. A Dynamic Drive module that is adopted from the hold-over keeps the last state
   until the next frame sets it.

2. Where the renderer publishes its heading (`GetFallbacksStatus`, the `fallbacks` registry), merge
   the module's entries every time it publishes:

   ```cpp
   for (const char* id : { LedDrive::LedDriveModule::kHoldFallbackId, LedDrive::LedDriveModule::kDryRunFallbackId })
   {
       const auto entries = ledDrive ? ledDrive->FallbackEntries() : std::vector<FallbackStatus::Entry>();
       const auto it = std::find_if(entries.begin(), entries.end(), [&](const FallbackStatus::Entry& e) { return e.id == id; });
       if (it != entries.end()) EngageFallback(id, it->reason); else ReleaseFallback(id);
   }
   ```

   (`EngageFallback` exists; add a `ReleaseFallback` that calls `fallbacks.Release(id)`.) The GUI's
   one-time notice then comes for free.

## 5. Crash state: a lock failure must not create false crash states (done)

**Problem.** If `CrashState::Recorder::Start` could not create its instance lock, it carried on
as if it had. Another instance's `PreserveLeftover` then saw a live file with no held lock and
filed the running instance's state as a fake "crash state (N)". The per-instance lock (SH12)
exists to prevent exactly that.

**Fix.** `Start` retries the lock three times, 50 ms apart. If it still fails, it logs the error and
names the live files `crash-state-<id>.unlocked.txt` / `.dmp`, which `PreserveLeftover` never
treats as leftovers. `InstanceLocked()` reports the failure. The trade-off, documented in the
header: an unlocked instance's own crash is not kept as a numbered crash state.

The header comments are also corrected: the live name is `crash-state-<id>.txt`, and
`LinesSource` is also called on the caller's thread (`Text()`, `Stop`).

Test: `CrashStateTests::UnlockedInstanceIsNeverKeptAsAFalseCrash`.

**Optional GUI follow-up (VideoProcessorDlg.cpp, on dv-l8's change list):** show
`CrashState::Global().InstanceLocked() == false` as a state line, e.g.
`crash state: unlocked (not kept after a crash)`.

## 6. `diagnostic_allow_full_g22` had no effect (done + hand-off)

**Finding.** `MakePlan` never reads `Request::allowFullG22Experiment` and never sets
`Plan::strictContract`, so every strict-contract branch in `Finalize` was dead. History: the strict
Full/pure-2.2 experiment (e8d5d077) was superseded upstream by Bill in 9941b80c. A Full-range
gamma 2.2 display is now an ordinary display target (`TargetTransfer::GAMMA22` under the standard
Full/sRGB declaration), and the flag was left behind.

**Done (LibplaceboOutputPolicy, behaviour unchanged).** The dead strict-contract branches are
removed from `Finalize`. The two fields are documented as "no effect" and "always false". They
stay only because the renderer still sets and reports them.

Test: `LibplaceboOutputPolicyTests::AllowFullG22ExperimentHasNoEffect`, which checks that the plan
is identical with and without the flag across gamma and range.

**Hand-off (retire the key):**

- `LibplaceboVideoRenderer.cpp`: stop reading `diagnostic_allow_full_g22` (settings struct, the
  `readBoolean` / `TryGetDisplayBool` sites, the settings hash) and stop setting
  `outputRequest.allowFullG22Experiment` / `requestedTransport.allowFullG22Experiment`. Drop
  `status.strictContract` and the `outputPlan.strictContract` log field.
- `RendererOutputContractStatus.h`: remove `strictContract`.
- `ConfigEditorWindow.cpp`: remove the "Full-range 2.2 transport experiment (Bill, diagnostic)"
  control and the key from its lists.
- `VideoProcessorDlg.cpp`: remove its `SetKnown(section, "diagnostic_allow_full_g22", ...)`.
- `RendererConfigView.h` and `ConfigurationApplyPolicy.h`: move the key to the retired-keys list,
  so old files load silently and Config drops it on save.
- Then remove `allowFullG22Experiment` and `strictContract` from LibplaceboOutputPolicy.h.

## 7. Smaller items

- **`.ccss` letter case (done).** `CalibrationController::CreateMeter` matched only ".ccss" and
  ".CCSS", so ".Ccss" got past the "takes only .ccmx" refusal. Now `IsSpectralSampleFile`, which
  ignores case. Test: `SpectralSampleFileIsRecognisedInAnyCase`.
- **Look-ahead measuring with `lookahead: off` (done).** `LedDriveModule::WantsPredictions`
  returned true for compensate even with `lookahead: off`, so the renderer's queued-frame walk
  measured every new raw frame (about 2–3 ms per 4K frame) for predictions nothing read. It now
  returns `LookaheadWantedLocked()`. The renderer already re-reads `WantsPredictions` on every
  `Reconfigure`. Test: `CompensateWithoutLookaheadWantsNoPredictions`.
- **Subtitle temporal-fill margins (done).** `SubtitleTemporalFill::Matches` searched ±192 / ±120
  px around the cleanup box with a 4 px guard, whatever the resolution. The window is now a
  fraction of the picture (`SearchMarginX` / `SearchMarginY` / `GuardBand`). It is identical at
  1920x1080 and scales elsewhere. The 120 / 32 thresholds are 10-bit code differences, not
  pixels, and are unchanged. Test: `TemporalFillWindowScalesWithTheSource`.
  **Hand-off:** the renderer's default `subtitleNearBarDistance = 20` source pixels
  (LibplaceboVideoRenderer.cpp, `RendererSettings`) has the same problem. Derive it from the source
  height, e.g. `(20 * height + 540) / 1080` at the point it is applied, or document it as a source
  pixel count chosen at 1080p.
- **Misleading comment in `CalibrationLutStage.h` (done).** It said `OutputHookOrder` ranks the hook
  after the user shaders and before the de-judder cache. That position actually comes from the
  render path's push order, and `pipeline_order` can move this slot ahead of LED compensation. The
  comment now says so. Whether `output.calibration_lut` should be movable at all is an owner
  question; the slot rule lives in `slots.json` / `SlotContracts.h`, both on other branches' change
  lists.
- **Misleading comment in `RendererProfileConfig.h` (hand-off; dv-l8 changes that file).** Above
  `MIN_SUBTITLE_HOLD_SECONDS`, "sampled every third rendered frame" is wrong. Replace it with:
  "subtitle detection inspects every new source frame on the measurement worker
  (`SubtitleBoxDetector::Detect`)".
- **LED measurements stamped at collection time (deferred; needs a build to validate).**
  `LedDriveModule::SubmitMeasurement` builds `FrameStats` with `NowMs()`, so frames collected
  together share a time, and under render-ahead it is not the display time. The fix is to stamp
  with the frame clock time `BeginFrame*` recorded for that sequence: a small bounded map
  sequence -> frame time, falling back to `lastFrameMs` for sequence 0. But it changes the time base
  of every persistence and fade window, and the LED tests feed synthetic frame times. It needs the
  LED test classes run while it is being written, so it is left for a session with builds.
- **`CalibrationController::Start` blocks the RPC thread (deferred).** `FindSpotread` (drive and
  profile scans) runs synchronously on the RPC thread, and `worker` / `currentVpRoot` are written
  outside `mutex`. The fix is to move discovery and session construction onto the worker, report
  "starting" immediately, and guard `worker` / `currentVpRoot` with `mutex`. That restructures the
  start path and its error reporting (the RPC currently returns the start error synchronously),
  so it needs Config-side agreement and the calibration tests. Not done blind.
- **Calibration config path (hand-off; VideoProcessorDlg.cpp, dv-l8).** In
  `HandleCalibrationRpc`, set `hooks.configPath = [this] { return <the path VP loaded its config
  from>; };` so the controller never falls back to `ConfigFile::DEFAULT_FILENAME` relative to the
  working directory.
- **`MeasurementHook::Dropped()` is never read (hand-off; LibplaceboVideoRenderer.cpp).** In the LED
  block after `Collect`, when `Dropped()` grows, log it once per change. If it keeps growing
  (readbacks lost every frame), engage `LED measurement` / "readbacks dropped: the LED follows the
  last statistics".

## 2. Every listed fallback visible (partly done, rest hand-off)

**Done in module code:** the LED dry run. `LedDriveModule::Run`, which used to log only "continuing
as a dry run", now engages `projector (not connected: <error>; LED drive off (dry run))` in the
module's `FallbackEntries()`. It was committed with item 1, which adds the module's fallback list,
and the renderer merges it as in item 1.

**Hand-off (all in LibplaceboVideoRenderer.cpp, which owns the registry).** Each line below is a
log-only downgrade today. Add the `EngageFallback` call shown next to the existing log line, and
`ReleaseFallback` where it recovers:

| Site | Engage |
|---|---|
| `RejectDisplayLutAfterRenderFailure` | `EngageFallback("calibration LUT", "dropped after a render error: <error>; no projector LUT for this renderer")` |
| `PresentCalibrationPattern`, windowed patch falls back to full field | `EngageFallback("calibration patch", "full field (window unavailable: <why>); LCD/OLED readings are affected")`, and report `windowed = false` in the pattern result so `CalibrationSession` records it per patch |
| `EnsureAutoLimitedFallback` | `EngageFallback("output range", "AUTO Limited unavailable: composed Full/sRGB swapchain (<reason>)")` |
| Initialise: rejected or unsupported output request renders on Full/sRGB | `EngageFallback("output request", "<requested> rejected: Full/sRGB (<Actual.reason>)")` |
| Re-base failure pause ("Re-base failed ...", 5 s doubling to 60 s) | `EngageFallback("re-base", "paused after a failure: native frame for <n> s (<error>)")`; release when a pass succeeds |
| NLS hook failure (`SetShaderStatus("NLS: Safe fit (hook failure)")` in the `RenderOwned` callback) | `EngageFallback("geometry", "NLS safe fit (hook failure)")` |
| Subtitle cue lost: `Consume` reset with "preview-unavailable"; jobs dropped at `SubtitleMeasurementWorker::Submit` capacity; exceptions swallowed in `SubtitleMeasurementWorker::Run` | `EngageFallback("subtitle detection", "worker late: cue dropped")` (or "jobs dropped" / "worker error"), released at the next good cue; the counters already exist |

**Listed entries that can never occur.** Remove them from slots.json `fallback.entry` and the
manifests' `fallback_entry`, or keep them marked "planned":

- `Tone map: libplacebo (combined LUT missing)`: there is no combined LUT yet; mark planned.
- `Source analysis: labels unknown (<reason>)`: labels are not implemented; mark planned.
- `Re-base: off (<reason>)`: replace with the real `re-base precision` entry, plus the pause entry
  above.
- `Calibration LUT: libplacebo target LUT (VP stage unavailable)`: the code's entry is
  `calibration LUT (the VP stage failed; libplacebo's target LUT (before the LED compensation))`.
  Use that text.
- `LED: drive held (measurement unavailable)` (`drive.led_measure`): no code produces it. Either add
  it with the `Dropped()` hand-off (item 7), or remove it.
- `LED compensation: off (shader did not load)` (`drive.led_compensation`): superseded by item 1's
  `LED drive (held at full: picture compensation unavailable (...))`. Use that.
- `Projector: not connected (LED drive off)` (`drive.projector_control`): now produced as
  `projector (not connected: ...)`. Align the text.

slots.json is on dv-l8's change list and in the skeleton worktree, so these edits are handed off.
After editing slots.json, run `python tools/check_module_manifests.py --write` and
`python -I tools/vpv_tests/seed_module_readmes.py`.

## 3. VP LUT stage status (hand-off)

LibplaceboVideoRenderer.cpp, render path:

- `targetLutApplied` / `calibrationLutAttached` is computed from `target.lut != nullptr`. With
  `calibration_lut_stage = vp`, `target.lut` is null on purpose, so the LUT reads as not attached
  in `ActiveProfileStatus`, the Ctrl+I limited-range text, the "(inactive: calibration LUT)" marker,
  and Config's `liveCalibrationLutAttached_` / `usableLut`.
  Change: `calibrationLutAttached = target.lut != nullptr || <the VP calibration LUT hook was
  pushed this frame>`. The render path already knows when it pushes `calibrationLutStage`; set a
  local flag there.
- `ConfigureDisplayLutForTarget` writes `displayLutStatus = "Active (VP stage): ..."` every frame,
  which overwrites `Active (reload rejected: ...)`. Change: keep the libplacebo branch's guard, and
  only write the VP-stage text when the status does not already carry `reload rejected`.

## 4. slots.json and manifest key lists (hand-off; slots.json is on dv-l8's list)

The drift check requires each manifest's `config_keys` to equal slots.json `settings_keys` +
`planned_keys`, so both change together in one commit. Proposed lists (the "Config keys actually
read" sections of the module READMEs on this branch hold the full detail):

| Slot | Remove | Add | Move |
|---|---|---|---|
| `drive.projector_control` | `led_compensation` (only a shader rule name) | `projector` (the `[projector.default]` group) | |
| `drive.led_measure` | `led_compensation`, `led_protect` (a value of `intent_black`) | `lookahead`, `led_lookahead_ms`, `highlight_percentile`, `highlight_persist_ms`, `apl_persist_ms`, `cut_threshold`, `fade_ms`, `led_peak_full_coverage`, `led_picture_only`, `led_highlight_grain_suppress` | |
| `drive.led_compensation` | `led_compensation` | `led_drive` (the `[led_drive.default]` group), `adaptive_gamma`, `gamma_boost`, `shadow_lift_ansi`, `intent_black` | |
| `output.calibration_lut` | `calibration_lut` (no such key), `calibration_lut_input_gamma` (retired) | `calibration_lut_bt709`, `calibration_lut_p3_d65`, `calibration_lut_bt2020` | `calibration_lut_stage`: planned -> settings (implemented) |
| `scaling.geometry` | `nls_active`, `nls_curve`, `nls_geometry`, `nls_protect`, `nls_scale` | `nls_sampling`, `screen_aspect` (`nls` stays: the selection group) | |
| `colour.tone_gamut` | `tone_mapping_tuning` (a log name) | `output_presentation`, `output_range`, `output_gamma`, `output_transport_gamma`, `sdr_target_primaries`, `report_bt2020_to_display`, `sdr_adjust_gamma`, `sdr_input_transfer`, `hdr_tone_map_target_gamma` | |
| `control.diagnostics` | | `state_report`, `auto_report`, `report_thumbnail` | |
| `input.source_analysis` | `subtitle_type` (the real key is `type` in `[vprenderer.subtitles.*]`), `subtitle_reposition` (parsed and ignored) | `subtitle_near_bar_px`, `subtitle_hold_ms`, `subtitle_script_hint` | |
| `scaling.rebase` | | | `entrance_rebase` stays planned (not read) |

**`subtitle_detection_optimization` (hand-off; decision: remove).** It is parsed from legacy rule
and display sections, then reset to the default by the renderer's "Discard legacy subtitle
settings" block. So `SetOptimizationMode` always gets 0, while Config still accepts the key.
Making it work would revive a setting upstream deliberately discarded, so remove it:
- delete its validation in `RendererProfileConfig.h` (`ValidateProfileSetting`);
- move it to the retired keys (`RendererConfigView.h` / `ConfigurationApplyPolicy.h`) so old files
  load silently;
- drop the dead parse in LibplaceboVideoRenderer.cpp.
`SubtitleDetectionOptimization.h` can then go.

## 8. README settings-guide link (done)

`tools/vpv_tests/seed_module_readmes.py` generated `../../../../docs/settings/...` from
`src/VP-V/modules/<unit>/<slot>/`, which resolves under `src/`. It now uses `../../../../../`, and
the 27 affected generated blocks are regenerated. `run_chain_gate.ps1` runs `seed --check`. After
merging a branch that changes slots.json, re-run the seed script.

## 9. LED module boundaries (done, in the M2 plan)

See "LED module boundaries" in `migration-m2-plan.md`: `projector_control` becomes transport
only, `led_compensation` becomes control (with `LedController`), and `led_measure` becomes
measurement, with `FrameStats` split out and an `IPredictionSink` interface.
