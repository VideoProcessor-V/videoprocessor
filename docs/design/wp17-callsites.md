# WP-17: VP diagnostics and captures behind one adapter (call sites)

Work package WP-17 of `docs/design/integration-batch-plan.md` (branch `docs/integration-batch-plan`).
Branch `feat/wp17-diag`, from `chore/early-migrations` ac49a1de. **VP-ONLY** (nothing here is offered
upstream).

The rule is "host = call sites only": the adapter, the moved files and the tests are committed on
this branch; the changes to Bill's files are this patch, `wp17-callsites.patch`, for the integrator.

## Apply

```
git apply --check --cached docs/design/wp17-callsites.patch   # passes at the commit that adds it
git apply docs/design/wp17-callsites.patch
```

Generated against this branch (base files of `chore/early-migrations` ac49a1de plus this branch's
moves). On a later base use `git apply -3`. Files: `LibplaceboVideoRenderer.cpp`,
`VideoProcessorDlg.cpp`, `VideoProcessorDlg.h`. No plugin API change, no new export, no new setting.

## Commits on the branch

| Commit | What |
|---|---|
| d5ab5a9a | M2 move: `DiagnosticHistory.h`, `RendererDiagnosticCodes.h`, `StoreZipWriter.h` -> `src/VP-V/modules/control/diagnostics/` (forwarders at the two old paths Bill's files include) |
| 8d73eb9f | M2 move: `RawCaptureRecorder.h/.cpp`, `RawCaptureCorpus.h` -> same folder (forwarder for `RawCaptureRecorder.h`) |
| c4328ba7 | `DiagnosticsAdapter.h` (renderer side), `DiagnosticsReportRun.h` (GUI side), `tests/DiagnosticsAdapterTests.cpp`, README pass, slots/manifest keys |
| this one | `wp17-callsites.patch` + this file |

All moved files are VP's: none exists in `origin/v1.4.02-beta` (`git cat-file -e`), the drift
guard passes. `RawCaptureRecorder.*` / `RawCaptureCorpus.h` carry a copied "Bill Slack / GPL-3.0-only"
header although they were written for VP (048b8477); the move leaves it unchanged (owner decision).

## What the patch changes (hook points)

### LibplaceboVideoRenderer.cpp (+56 / -186)

| Hook point | Before | After |
|---|---|---|
| include | the codes header through its forwarder | `VP-V/modules/control/diagnostics/DiagnosticsAdapter.h` (brings the codes) |
| env-gated test switch | `ScreenshotDirectory`, `ReadUserShader`, `ShaderCacheTestFolder`: three inline `GetEnvironmentVariable` blocks | `VpDiagnostics::TestFolderOverride(...)` each |
| env-gated test switch | `VP_TEST_ADAPTER`: 24-line DXGI enumeration in device creation | `VpDiagnostics::TestAdapterFromEnvironment(&testAdapter)` |
| capture requested | rendered-output capture sidecar: VP's `scene_min_present` / `scene_min_nits` expression inside Bill's JSON chain | `<< VpDiagnostics::DvSceneMinFields{...}` in the same chain (same stream, same locale/precision) |
| frame rendered | `DejudderHold`: row + decision block, per-reason pending list, 5 s tick, `FlushDejudderHolds` loop; three members | `RecordDejudderHold({...}, diagLastHoldCode)` + `dejudderHoldLog.OnHold(...)`; one member `VpDiagnostics::HoldLog`; `FlushDejudderHolds()` is one line |
| frame rendered | `LogEntranceCounters`: 17 lines | one call with the counters (the interval stays one per module, as the function-local static was) |
| frame rendered | presented row: 40-line `FrameRecord` build | `PresentedFacts` fields from the values at hand + `RecordPresented` (flag/latency logic in the adapter) |
| frame rendered | `RecordRendererFrame` (anonymous namespace) | `using VpDiagnostics::RecordRendererFrame;` (the 12 call sites unchanged) |
| frame rendered | drift-correction repeat row (11 lines) | `RecordCadenceRepeat(...)` |
| state report | `WriteDiagnosticHistory` body | `VpDiagnostics::WriteRendererHistory(...)` |

### VideoProcessorDlg.cpp / .h (+15 / -242)

| Hook point | Before | After |
|---|---|---|
| state report requested | `MaybeAutoReport`: busy/limiter checks + logs | `m_reportRun.AllowAutomatic(...)` |
| state report requested | `SaveStateReport`: busy flag with 2-min expiry, rings, crash state, binaries, config files, recent log, thumbnail request, `VP_TEST_SCREENSHOT_DIR`, the 70-line worker thread | `TryBegin`, `NewInputs`, the dialog's own facts (build identity, live settings: unchanged lines), `RequestThumbnail`, `Start` |
| state report done | `OnStateReportDone` body | `m_reportRun.Finish(lParam)` -> toast |
| exit | worker cancel + bounded wait | `m_reportRun.WaitForExit(deadline, timeoutMs)` |
| members (.h) | limiter, busy flag, busy-since, `StateReportWorkerState`, worker pointer | `VpDiagnostics::ReportRun m_reportRun` |
| helpers | `ExecutableFolder`, `WidenAnsi`, `NewestScreenshotSince` (anonymous namespace) | in the adapter |

Unchanged in the dialog (already one line each): the raw capture feed (`OnCardState`,
`OnVideoState`, `OnFrame`, `SetProcessingNote`), the `DiagnosticHistory::Global().Record...` capture
events and the 1 Hz stats row, the crash-state `SetValue` calls (WP-11 moves those keys).

### Effect on the patch set against Bill (end-state rule: smaller or no larger)

Host lines: -357 net (renderer -130, dialog/header -227). Our diff against Bill's beta in these
files shrinks by the same amount; what remains per hook point is one call.

## Byte identity

`src/VP-V/modules/control/diagnostics/tests/DiagnosticsAdapterTests.cpp` holds verbatim copies of
the replaced host code and compares:

- the sidecar `dolby_vision` tail for DV on/off x scene-minimum present/absent x 8 values, in a
  stream with the capture's state (classic locale, precision 10, after a hex/fill section): equal
  strings. The rest of the sidecar is Bill's code, untouched, so the whole sidecar keeps its
  content and order;
- presented, renderer (ingest/drop) and cadence-repeat rows: `memcmp` of the ring records;
- de-judder hold rows and decisions over reason changes and the 5 s interval (stamped `qpc`
  excluded), and the "De-judder: hold" lines including the teardown flush (DebugLog sink);
- the "Entrance cost" / "Entrance stages" lines over first-run, batch and interval triggers;
- the test-switch reads (unset, set, 1024+ characters) for all three folder variables;
- report run: busy expiry at exactly 120000 ms vs 120001 ms, automatic-report skips (busy: no slot
  spent; rate limit) with their exact log lines, `Finish` texts and log line, thumbnail file search.

The raw capture's `capture.txt` / `frames.csv` and the report bundle are produced by moved files
whose source is byte-identical (pure `git mv`); `DvRawCorpusTests` and `StateReportTests` cover them.

Behaviour notes (deliberate, not visible in any output):

- `dejudderHoldsNotLogged` was counted and reset but never read: dropped.
- The report's config-file list and recent-log text are now taken in `NewInputs`, i.e. before the
  dialog collects its live settings instead of after (same order between themselves). The live
  settings collection calls status getters that do not log, so the recent-log text is the same.
- `VP_TEST_SCREENSHOT_DIR` is read through the same adapter call in the renderer and the GUI.

## Conflicts to expect at integration

- **WP-11** (`wp11-callsites.patch`) replaces the renderer-status block in `SaveStateReport` with
  `VpvGui::AppendBundleSettings(...)`. Its trailing context is the config-file block this patch
  removes: apply both with `git apply -3`; the result keeps WP-11's line and none of the removed
  block. WP-11's `VpStatusAdapter.h` includes `<RawCaptureRecorder.h>`: the forwarder keeps it
  building; switch it to `<VP-V/modules/control/diagnostics/RawCaptureRecorder.h>` when convenient.
  WP-11 already routes the `state_report` shortcut to `SaveStateReport`; nothing to change.
- **WP-7 / motion-timing**: no overlapping hunk (checked against `motion-timing-callsites.patch`).
  `LogRenderAhead` (the `Render-ahead:` line) stays in the host for WP-7: its ~30 inputs are the
  render-ahead state that WP-7 extracts; the line moves with it.
- **WP-8 (S1 entrance)**: if the entrance counters move into S1, pass them to
  `VpDiagnostics::LogEntranceCounters` from there.

## Plan goal items not in this patch

- Render-ahead logs: `LogRenderAhead` stays for WP-7 (above).
- Crash-state contributions of VP modules: the crash-state keys move with WP-11's GUI status
  adapter (`RecordCrashState`); the crash state itself is this module (migrated earlier).
- B3 history-break counter readout: no such counter exists at ac49a1de (B3's downgrades are
  `Fallbacks engaged` entries and the entrance counters above). Nothing to move; a future counter
  should be a `VpDiagnostics` row or decision, not host code.
- The dialog header now includes `DiagnosticsReportRun.h` instead of `StateReport.h` (audit LOW-6:
  a forward-declared `unique_ptr` member would need constructor/destructor edits in Bill's files for
  a small compile-time gain; not done).
- Audit: `D:\codex\videoprocessor\skeleton-notes\audit-feat-wp17-diag.md` (0 HIGH, 3 MED, 8 LOW);
  fixes in the commit after this file's first version.

## After feat/dv-l8 merges (DV comparison capture)

feat/dv-l8 keeps `DvCompareCapture::Recorder dvCompare` in `Impl`, calls it at three places and adds
`ToggleDvCompareCapture` (API 43). With this adapter:

1. In `src/VP-V/modules/input/signal/` add a small `DvCompareCaptureSink : VpDiagnostics::RenderedFrameCapture`
   holding the `Recorder`: `Command()` = `"dv_compare_capture"`, `Configure` -> `Recorder::Configure`,
   `Enabled` -> `Recorder::Enabled`, `OnFrameRendered(f)` -> `Recorder::OnRender(*f.state, f.rawFrame,
   f.counter, f.dvMetadata, f.dvTrimsEnabled, f.dvTrims, f.targetNits)`, `Toggle` -> `Recorder::Toggle`.
2. Host: `VpDiagnostics::RenderedFrameCaptures captures;` replaces `dvCompare`; the constructor
   registers `std::make_unique<DvCompareCaptureSink>(DvCompareCapture::Options::FromEnvironment())`.
3. The render hook keeps dv-l8's side effect order (`std::exchange(dvTrimsEvaluated, false)` runs
   only while a capture is enabled). Register only in the constructor: the capture list is then
   read-only and needs no lock (each capture locks its own state; one more `Enabled()` lock per
   rendered frame than dv-l8 while a capture is on, none extra when off beyond `AnyEnabled`):
   ```
   captures.Configure("dv_compare_capture", activeSettings.dvCompareCaptureFolder);
   if (captures.AnyEnabled())
       captures.OnFrameRendered({ &state, convertedPayload ? convertedPayload->rawFrame.get() : nullptr,
           videoFrame.GetCounter(), convertedPayload && state.dolbyVisionTunnel ? &convertedPayload->dolby : nullptr,
           activeSettings.dvTrims, std::exchange(dvTrimsEvaluated, false) ? &dvTrimsSelection : nullptr,
           dvTrimsTargetNits });
   ```
4. `ToggleDvCompareCapture` body -> `captures.Invoke("dv_compare_capture", reply)`; with WP-11's
   generic entry it is answered by `InvokeModuleCommand("vp", "dv_compare_capture", reply)` and the
   virtual can leave the vtable (WP-11 step 3).

I will cut this as part of the rebase onto `integ/batch1` once dv-l8 is in it.

## Forwarding headers (removed in M2 step 0 with their includers)

The three listed in the module's MANIFEST.json `forwarding_headers`: the `DiagnosticHistory.h` forwarder
(included by `IRenderer.h`, `VideoProcessorDlg.cpp`), the `RendererDiagnosticCodes.h` forwarder
(`LibplaceboVideoRenderer.cpp`; this patch removes that includer) and the `RawCaptureRecorder.h`
forwarder (`VideoProcessorDlg.cpp`, dv-l8's `DvCompareCapture.h`, WP-11's `VpStatusAdapter.h`).
Old-to-new paths: `docs/design/migration-path-map.md`.

## Verify

- Build (Release x64, slot runner): moves alone: Lib, Test, GUI, VPRenderer clean
  (`D:\codex\videoprocessor\wp17-build1.log`); with the adapter and this patch applied: Test, GUI,
  VPRenderer (+Beta) clean (`wp17-build2.log`).
- CPU tests: `DiagnosticsAdapterTests` (+ the moved files' classes) and the filtered CPU suite after
  the audit fixes; results in the branch's last commit.
- Not run here (GPU / on-screen, list for WP-20): Ctrl+Alt+D bundle with a running renderer (the
  bundle's VP sections: state-history rows from both modules), report thumbnail, a rendered-output
  capture on DV content (sidecar fields), `VP_TEST_ADAPTER` on the two-GPU laptop.
