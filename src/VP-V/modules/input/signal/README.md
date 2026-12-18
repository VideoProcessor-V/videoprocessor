# Signal (`input.signal`)

Unit: **input** | side: input | order: 20 | status: **built** | hook point: host

## Purpose / why

Identify the signal (SDR / HDR10 / LLDV / DV tunnel), its metadata and its colorimetry, and unpack the DV tunnel, so every later stage knows what the pixels mean.

## Contract

- Input: capture state + InfoFrames / DV RPU
- Output: signal descriptor (transfer, primaries, range, HDR metadata, DV state) attached to each frame
- Geometry: n/a
- Delay share: 0 frames
- Look-ahead: none

## Settings

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `dv_tunnel_handoff` | general (startup) | bool | true, false | true | VP-V > System > Capture & Signal Bridges > Hand LLDV / HDR10 sent as RGB to the normal path | n/a (VP-only); acts on both pathways | With DV Tunneling, a signal with no tunnel metadata for about a second that is 10-bit RGB or BT.2020 RGB without an HDR flag leaves the tunnel path and is shown as PQ HDR; a later tunnel takes it back. Applies live on Apply (no restart needed). | not tiered |
| `newlldv_sdr_veto` | general (startup) | bool | true, false | true | VP-V > System > Capture & Signal Bridges > Return real SDR to SDR from the picture (SDR veto) | n/a (VP-only); extends Bill's Alternate LLDV detection (newlldv) | With Bill's alternate LLDV detection, SDR sent as BT.2020 returns to SDR when the picture shows SDR highlights (at a cut, after evidence in two shots, once per signal). Applies live on Apply (no restart needed). | not tiered |
| `dv_compare_capture_folder` | profile ([vprenderer.Default] and matching profiles) | string | a folder path without a double quote; empty = off | empty (off) | VP-V > Developer > Readouts (diagnostics) | Original pathway clears it (ADR-0019) | Diagnostic: folder for the Dolby Vision comparison capture shortcut (or a RECORD file) recording a short labelled clip of raw frames plus decoded metadata; empty falls back to the VP_DV_COMPARE_PATH environment variable, else off | same on all (not tiered) |
| `dv_tunnel_fixes` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | on | VP-V > Proposed retirement > Proven fixes (all on by default) | Original pathway sets `off` (ADR-0019) | Tunnel fixes: whole-raster SDR alignment probe, grey SDR exit, loss limit in source pictures and L2 trims before L8; off = before them. proposed for retirement (group A) | same on all (not tiered) |
| `dv_tunnel_gpu_unpack` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | on | VP-V > Input > Main > Capture | Original pathway sets `off` (ADR-0019) | The Dolby Vision tunnel's 12-bit picture unpacked on the GPU (bit-exact with the CPU); the CPU still reads the DM packet; a failed unpack falls back to the CPU for the session. status line: Dolby Vision GPU unpack: CPU unpack for the session: <error> | same on all (not tiered) |
| `hdr_inference` | [vpv] (global; also read from the profile) | enum | vp, original | vp | VP-V > Pipeline (expert) (stored in [vpv]) | Original pathway sets `original` (ADR-0019) | Who decides that a BT.2020 signal without an HDR flag is HDR: vp = VP's inference tracker (with its DV-tunnel and picture-statistics SDR gates), original = Bill's candidate heuristic (confirmed after 1.5 s). Read from [vpv]; the Original pathway selects original | same on all (not tiered) |
| `resync_event` | [vpv] (global; also read from the profile) | enum | off, shadow, on | off | VP-V > Pipeline (expert) (stored in [vpv]) | Original pathway sets `off` (ADR-0019) | Central resync / discontinuity event: shadow detects events for the status line and problem report only (picture unchanged); on (expert) drives the timing-family readers, the libplacebo flush and the re-base decision (R3, L1, R4a) | same on all (not tiered) |
| `source_range` | profile ([vprenderer.Default] and matching profiles) | enum | auto, full, limited | auto | VP-V > Input > Main > Signal and content | Original pathway sets `auto` (ADR-0019) | The captured signal's range: auto = from the capture format (YCbCr and 10-bit RGB limited, 8- and 12-bit RGB full); full / limited override it for a source that sends otherwise. The picture and the LED drive follow it. status line: Dolby Vision GPU unpack: CPU unpack for the session: <error> | same on all (not tiered) |


- Existing keys: `newlldv` (Bill's key, enables VP's inference), `newlldv_sdr_veto`, `dv_tunnel_handoff` (all `[general]`), `dv_tunnel_gpu_unpack`, `dv_tunnel_fixes`, `dv_compare_capture_folder` (renderer profile)
- Keys: `resync_event` (off | shadow | on; R1 shadow mode, no behaviour change; R3/L1/R4a `on`: the Indicator drives the readers' resets, expert until the R5 gate)
- Tiers: not tiered

## Fallbacks

- "Fallbacks engaged" entries: `Dolby Vision GPU unpack: CPU unpack for the session: <error>`, `DV metadata: <held | static>`
- Behaviour: a failed DV tunnel GPU unpack switches the session to the CPU unpack (visible); a rejected DM is held briefly, then static metadata, then black.

## Net fingerprint / upstream

- Fingerprint: (none)
- Upstream modules: `input.capture`

## How to build / test

Build the solution via the shared build-slot runner (see AGENTS.md); tests single-threaded; GPU tests only on mains with `VP_TEST_ADAPTER=NVIDIA`.

Placeholder tests:
- (none yet)

Isolation tests:
- DV tunnel unpack reference tests
- HdrInference tests

Contract tests:
- nets never run on raw DV IPT (net slots bypass on DV IPT input)

Chain tests:
- chain gate: SDR / HDR10 / LLDV / tunnel

## DV metadata additions (feat/dv-l8, 2026-10-24)

- `DvSignalLevels.h`: L9 (source primary index) and L10 (custom target displays) parsed into the
  DM, so L8 trims can be resolved (`colour/sdr_tone_shape/DvTrimSelection.h`).
- `DvMetadataHold.h` (no silent fallbacks): a picture whose DM is rejected keeps the previous DM
  only for a bounded hold (0.25 s at the measured rate). After it: TRANSPORT damage (CRC / length
  / continuation failures, truncation) shows static/base metadata (matrices, source range,
  L5/L6/L9/L10/L11 kept; L1 and trims dropped), also past the ~1 s loss limit while headers stay
  CRC-valid, capped at the SDR-exit window (2 s), then black; an UNSUPPORTED / MALFORMED body
  (e.g. a same-mode title change VP cannot decode) is black once the hold expires - never the
  old title's matrices; no valid header: black at the loss limit. Every rejected picture is counted ("DV metadata: N rejected pictures" on the DV status
  line); "Fallbacks engaged: DV metadata" while held or static; behind `dv_tunnel_fixes`.
- `DvCompareCapture.h` (diagnostic, off unless `VP_DV_COMPARE_PATH` or `dv_compare_capture_folder`; the
  `dv_compare_capture` shortcut toggles a recording): a RECORD file in that folder
  records a short labelled clip (raw frames + dv-frames.jsonl: per-picture DM, hold phase, the
  trim level / parameters, target nits) for `tools/dv_compare/dv_pair_compare.py`, which pairs an
  LLDV clip with a tunnel clip by picture fingerprint and scores PSNR / Delta E ITP / stops.
  Captured film frames are never committed.
  `DvCompareCaptureSink.h` wraps the recorder as a `VpDiagnostics::RenderedFrameCapture` (WP-17): the renderer
  calls it through its `RenderedFrameCaptures` (frame rendered, and `ToggleDvCompareCapture` -> `Invoke("dv_compare_capture")`).
- `DvTunnelPolicy.h` (WIP until its GPU check): no libplacebo plane deband on tunnel pictures (it
  ran on the 12-bit IPT planes before the decode and moved saturated near-zero channels by up to
  3.6 codes), and no VP deband there either (deband_vp also works on the source planes before
  the decode; "Fallbacks engaged: VP deband" when it is on). KNOWN GAP / queued: a post-decode DV
  deband (intensity in PQ before tone mapping).
  The libplacebo skip runs only with `dv_tunnel_fixes` on, so the Original pathway keeps Bill's
  libplacebo deband (integ/batch1 merge audit). Its DV ingress status suffix is a policy line, not
  a downgrade, so it is not listed under "Fallbacks engaged".

## How the code works

Checked against the code 2026-10-25 (WP-14 / M2 step 14, `feat/m2-dv`).

**Public API**
- `HdrInference.h/.cpp` - `HdrInferenceTracker` (newlldv: BT.2020, 10/12-bit (8-bit with an LLDV
  indication), no HDR InfoFrame -> PQ after a confirmation time; the SDR veto armed by
  per-shot evidence and committed at a cut), `EvaluateHdrInferenceEligibility`,
  `MeasureHdrVetoGrid`, `SampleHdrVetoGrid`, `HdrVetoCutDetector`.
- `HdrInferenceSignalBuilder.h` - `BuildHdrInferenceSignalFromState` (the GUI's signal builder,
  shared with the tests).
- `HdrVetoCaptureGate.h` - moves the veto switch onto the capture thread and the cut frame.
- `ResyncEvent.h` - the resync detector (pure): classifies each enqueued frame as FULL / MINOR / timing
  (`Detector::OnEnqueue`), the lock-free arm box, the refusal note and the storm window.
- `ResyncShadow.h` - resync shadow mode (R1): feeds the detector, writes the central Indicator, and summarises
  it as the Ctrl+I "Resync:" line and the Ctrl+Alt+D `resync` / `resync_events` lines; Off costs one atomic load.
  Q0-A part 1 additions (no sink / Off / Shadow = unchanged behaviour): the B2 enqueue cursor (`NoteEnqueued`,
  `PulldownCursorSeq`, `ResetCursor`; reset on restart); the G8/D4 storm hold (`StormHold`, `StormSafeSettings`,
  `StormNotice`: engages on more than 3 counted FULL in 10 s, held until 10 s with no FULL, true ONLY in On; Shadow keeps
  the "would hold" status text; notice text from `FallbackCatalog::ResyncStorm`, id `resync_storm`); and the unthrottled
  `SetEventSink` that emits one `VPEV1 t=<ms> kind=resync level=full|minor|timing cause=<token> seq gap mode readers=pending`
  line per recorded event (readers act at the seal, so `pending`; no sink = no string built). Tests:
  `tests/ResyncShadowQ0Tests.cpp` (to be registered by the integrator).
- `ResyncDrive.h` - resync_event `on` (R3): the readers the Indicator drives (render-ahead, timeline, sigma-delta carry,
  scene detector, source-resolution monitor, Dynamic Drive, libplacebo flush, re-base P0) with their per-counter
  policies, sealed and observed at the render loop's dequeue; the capture-thread Cursor for the pulldown detector.
- `SettingsStamp.h` (Q0-A part 2) - per-domain (motion, rebase, analysis, output) FNV-1a settings hashes; `Configure` records on the first call and Advances only changed domains (`SettingsApply`); `AdvanceGraph` (`GraphRebuild`). `ResyncInject.h` - test-only fault injection (`resync.inject`), armed only by env `VP_RESYNC_INJECT=1`, inert otherwise. Tests: `tests/ResyncQ0Tests.cpp` (to be registered by the integrator). Inert until a call site uses them.
- `ResyncInject.h` (item 14) also takes `dv_switch tunnel|lldv|hdr10|sdr`, `rpu_loss n`, `rpu_return`, `tunnel_handoff`, `signal_loss ms`, `signal_return`, `minor [n]`, `full`, `overflow n` (adapter accessors `TakeDvSwitch`, `RpuLossFramesToDrop`, `RpuReturnPending`, `TakeTunnelHandoff`, `TakeSignalLossMs`, `SignalReturnPending`, `TakeOverflowFrames`), and a deterministic SCHEDULE: `LoadSchedule(text, error)` (`seed N`, `at <sec>s|#<n>|seq <n> <kind> [arg]`, same parser/caps as Invoke, non-decreasing per clock, <= 100000 entries), `Release(sourceSeconds, seq)` (due entries into the pending queue in file order, `injected = true` and the line number; a full queue counts `ScheduleBlocked`), `ScheduleRemaining`, `ScheduleSeed`. Generator: `tools/soak/resync_schedule.py`. Tests: `tests/ResyncInjectScheduleTests.cpp` (to be registered by the integrator). Inert unarmed.
- `ResyncEventMetrics.h` (item 15) - `VpResync::EventMetrics`: tracks each FULL resync until it settles (due readers acted, vectors valid again, pulldown relocked) and emits ONE `resync_settle` vp-event line (settle_ms in source ms, settle_frames, drops, repeats, relock, vectors); abandon after 10 s of measured frames (counted `Unsettled`); bounded ring of 64 pending (overflow counted); `StatusText()` for Ctrl+Alt+D. Fed by Shadow's record path (`OnEvent`), the FrameSeal fan-out (`OnSealed`), reader acks, and the renderer's drop/repeat/vectors/relock. Tests: `tests/ResyncEventMetricsTests.cpp` (to be registered). Inert until a call site feeds it.
- `DvResyncReader.h` / `DvFallbacks.h` (item 16) - the `dv-metadata` reader of the central Indicator (F -> Relatch, M -> Hold, settings[output] -> Relatch; latches on registration, acts once per carrying frame) with generic hooks. The production drop of the formatter's held DM on a FULL is `VpvDvTunnelSession::EnsureFormatterLocked` at the queue-generation boundary (conversion thread); the render-thread relatch resets only the renderer's DV state. The reader holds no metadata. `DvFallbacks.h` gives the "Dolby Vision metadata" row id and its constant reason (`DvMetadataBlackReason`); `DvHostStage::OnTunnelState` (from `PlanOutputs`) engages or releases the row. Tests: `tests/DvResyncReaderTests.cpp` (to be registered). Inert until a call site registers it.
- `ResyncCallSites.h` - the renderer's call-site glue (reader generation key, carry validity, mode from the setting).
- `DolbyVisionTunnelGate.h`, `DolbyVisionTunnelHandoff.h` - which captured signals the DV tunnel
  formatter may claim (`dv_tunnel_handoff`), and the hand-off of an RGB LLDV signal to the tunnel.
- `GpuDolbyVisionTunnelUnpack.h/.cpp` - the tunnel's RGB8-in-r210 container unpacked to 12-bit
  4:2:2 planes on the GPU (one compute pass); `DolbyVisionTunnelUnpackReference.h` is its exact CPU
  transcription (also used by Bill's `AnalysisFrame.cpp` / `AnalysisLumaSource.cpp` through the
  forwarding header).
- `DvGpuUnpackSession.h` (WP-14) - the renderer's glue around that unpack (per-device object,
  logs, the one-time session fallback).
- `DvSignalLevels.h` (L9 / L10 parsing), `DvMetadataHold.h` (bounded hold, then static
  metadata), `DvCompareCapture.h` (diagnostic recorder), `DvTunnelPolicy.h` (which plane stages
  may touch the raw tunnel planes).

**Data flow.** In: the capture `VideoState` (colorimetry, EOTF, InfoFrames, bit depth, DV VSIF) and,
for the tunnel, the raw r210 / R10b / R10l frame. Out: the signal decision the GUI pushes to the
renderer (PQ inferred or not; tunnel claimed or handed off), the tunnel's DM per picture
(parsed by Bill's `CRGBDolbyVisionTunnelFormatter`, which calls `DvSignalLevels` and
`DvMetadataHold::Tracker` from inside his file) and, with `dv_tunnel_gpu_unpack`, the tunnel planes
unpacked on the GPU instead of by the CPU formatter.

**Threading.** `HdrInferenceTracker`, the tunnel gate and hand-off: the GUI thread
(`VideoProcessorDlg`). `HdrVetoCaptureGate`: armed on the GUI thread, observed on the capture
thread (pure apart from the state pointer). DV metadata parsing and the hold: the conversion
thread (inside the formatter). `GpuDolbyVisionTunnelUnpack` / `DvGpuUnpackSession`: the render
thread; the session-wide "failed" and "wanted" flags are atomics in the host, read by the frame
preparation on the conversion thread. `DvCompareCapture::Recorder`: render thread plus a mutex
for the GUI toggle.

**Config keys the code reads**
- `[general]` (passed to the GUI as switches, `ConfigBoolSwitches.h`): `newlldv` (Bill's key; it
  enables VP's `HdrInferenceTracker`, which replaced his heuristic in his dialog - see the
  findings), `newlldv_sdr_veto`, `dv_tunnel_handoff`.
  These GUI-side switches are outside the renderer's Original pathway table (`OriginalPathway.h`
  lists renderer keys only). `dv_tunnel_handoff` is the exception handled in the GUI: with
  `pipeline_original_pathway` on, `CVideoProcessorDlg::SelectOriginalNewLldvHeuristic` (via
  `HdrInferenceChoice::Resolved::originalPathway`) makes the hand-off inactive
  (`DvTunnelHandoffActive()`), so the tunnel gate is Bill's `DolbyVisionTunnelCanEnable` over the
  byte-preserving R210 / ARGB / BGRA layouts exactly (no probe, no YCbCr decline). With the
  Original pathway off, the VP-V gate (`DolbyVisionTunnelGate.h`) also takes the RGB8 layouts
  (while `rgbTunnelBytesPreserved`), ANDed with Bill's predicate, and the hand-off probe runs on
  them. `CRGBDolbyVisionTunnelFormatter::SetAcceptR10Containers` (DIV-DV-08, wired from
  `dv_tunnel_fixes`) admits R10b/R10l only on the VP-V side.
- Renderer profile sections (`[vprenderer.*]`, host settings reader until WP-18):
  `dv_tunnel_gpu_unpack` (default on), `dv_tunnel_fixes` (default on; switches the formatter's
  bug-hunt fixes and the metadata hold), `dv_compare_capture_folder` ("" = `VP_DV_COMPARE_PATH`
  or off).
- Environment (diagnostics only): `VP_DV_COMPARE_PATH`, `VP_TEST_DV_UNPACK_FAIL`.

**Fallbacks a user sees**
- `Dolby Vision GPU unpack: CPU unpack for the session: <error>` (the GPU unpack failed on a
  rendered frame; released when the device is recreated).
- `DV metadata: packet rejected: the previous picture's DM held` / `...: static metadata (no
  scene L1, no trims)`.
- `Dolby Vision metadata`: engaged while a confirmed tunnel picture is black for a lost DM or header
  (released, with `DV metadata`, on the first trusted picture; the black before lock is not listed).
- `Dolby Vision source range`, `Dolby Vision scene metadata` (host, tunnel pictures with invalid
  source range / no L1); all released outside a tunnel.
- The SDR veto and the inference itself are decisions, not fallbacks (shown on the HDR status).

**To lift the module:** the DV glue patch applied (`DvHostStage`, `DvGpuUnpackSession`); the DV
code inside Bill's formatter (L9/L10 parse, the hold tracker) turned into a hook his formatter
calls (a patch-set item to offer upstream); the HDR inference and tunnel decisions out of
`VideoProcessorDlg.cpp` into a VP-V signal adapter (WP-16/18) with an either/or setting against
Bill's own newlldv heuristic; the settings readers in VP-V's config (WP-18).

**Test it standalone** (CPU):

```
vstest.console.exe x64\Release\VideoProcessor-Test.dll /Platform:x64 /Logger:trx /Tests:HdrInferenceTests,DvIncomingHdrModeTests,DvTunnelHandoffTests,DvTunnelLoopbackTests,DolbyVisionTunnelGpuUnpackReferenceTests,DvSignalL8HoldTests,DvSyntheticCorpusTests,DvHostStageTests
```

GPU (not run by agents): `GpuDolbyVisionUnpack*` in `LibplaceboLutParserTests`, the DV autotest /
loopback (`test/dv-tunnel-auto`), the renderer harness with `VP_TEST_DV_UNPACK_FAIL=1`.

- `ResyncExtension.{h,cpp}` (resync Q1, plan 50 Q1 / doc 57 section 1) - the FIRST ISkeletonModule of the VP-V ExtensionHub (registered in `core/hub/HubBootstrap.cpp`). The renderer's resync lines are now generic hook calls: ingress (`OnIngress` -> `Shadow::OnEnqueue` + the B2 pulldown cursor `NoteEnqueued`), `BeginQueueGeneration` (`QueueEvent::Flush`: arm by reason + the real queue capacity for the ring, G5, applied on the render thread), the two late slips (`QueueEvent::Drop`, cause 1 kept-run hole / 2 drift drop), `OnVideoState` (`Lifecycle::StateRefused` code 0 classify / 1 init race / 2 settings rebuild, `StateAccepted`), settings apply (`Lifecycle::SettingsApplied`: subject = resync_event, code = Original pathway, value = motion look-ahead), frame begin (`FramePhase::Begin`: the ONE `FrameSeal` per frame, G3; providers resync-drive + dv-metadata + motion (W1-C2a: binds the host's VectorEngine validity to the era's Indicator at the era start; an era with no engine is counted, shown as ` | motion: N era(s) with no vector engine` in the events line and as the `resync_motion: ...` fallback), subscribers resync-drive + event-metrics), the pulldown signal rate (`Resolve::SourceSignalRate` -> `PulldownSignalHz`, `on` only), status (`StatusKind::Lines` as `resync=` / `resync_events=` lines; `StatusKind::Fallbacks`: storm notice + seal fallback + `resync_motion`, `on` only; contained callback exceptions as the single id `resync_fault (N resync callback exception(s) contained; ...)`) and `resync.inject` (`OnCommand`, armed only with `VP_RESYNC_INJECT=1`; minor/full carried out at the next frame begin, the other kinds refused visibly as not available in this build until the renderer control hook / P13 formatter extension). The renderer keeps owning `Shadow` + `Drive` (its readers still `Take` at their sites, doc 52 D2 alias) and declares one `HostBinding` keyed by itself; state is found through a lock-free 16-slot table and released only with that renderer. Off / Original: every callback returns at the top. Later packages add seal providers via `Query("vpv.resync/1")` / `ResyncExtension::SealFor(host)` (P5a motion readers, SK-W lane, P10 early upload). Tests: `tests/ResyncExtensionTests.cpp`; `tests/ResyncInjectionTests.cpp` (W1-C2a A6: FULL / seek / gap injected end to end, on and off, per consumer: vector pairs, gap seed, skeleton lane regulator + ahead stamp, camera P2 claim, de-judder snapshot lease, motion record, guidance adapter, no-engine status, deferred request at unbind; CPU only).

## Known issues / open items

- internal software DV pathway for synthetic RPU tests (item 60)

## Where the code lives (live file list)

Code location: **partly migrated** (M2 step 14). Bill's files (`HDRData.cpp`, `ColorSpace.cpp`, `EOTF.cpp`, `vprenderer/Bt2020SignalController.h`; present in origin/v1.4.02-beta) are code this slot uses, not owned, and never move. The authoritative list is `live_files` in [MANIFEST.json](MANIFEST.json).

VP files (in this folder):

- `src/VP-V/modules/input/signal/HdrInference.h`
- `src/VP-V/modules/input/signal/HdrInference.cpp`
- `src/VP-V/modules/input/signal/HdrInferenceSignalBuilder.h`
- `src/VP-V/modules/input/signal/HdrVetoCaptureGate.h`
- `src/VP-V/modules/input/signal/DolbyVisionTunnelGate.h`
- `src/VP-V/modules/input/signal/DolbyVisionTunnelHandoff.h`
- `src/VP-V/modules/input/signal/GpuDolbyVisionTunnelUnpack.h`
- `src/VP-V/modules/input/signal/GpuDolbyVisionTunnelUnpack.cpp`
- `src/VP-V/modules/input/signal/DvTunnelGlsl.h`
- `src/VP-V/modules/input/signal/DolbyVisionTunnelUnpackReference.h`
- `src/VP-V/modules/input/signal/DvSignalLevels.h`
- `src/VP-V/modules/input/signal/DvMetadataHold.h`
- `src/VP-V/modules/input/signal/DvCompareCapture.h`
- `src/VP-V/modules/input/signal/DvTunnelPolicy.h`

Bill's files used (stay):

- `src/VideoProcessor-Lib/HDRData.cpp`
- `src/VideoProcessor-Lib/ColorSpace.cpp`
- `src/VideoProcessor-Lib/EOTF.cpp`
- `src/VideoProcessor-Lib/vprenderer/Bt2020SignalController.h`

Forwarding headers (removed in M2 step 0) stay at the old paths of the seven moved headers for the renderer host and Bill's files (`VideoProcessorDlg.cpp`/`.h`, `ConfigFileTests.cpp`, `AnalysisFrame.cpp`, `AnalysisLumaSource.cpp`, `LibplaceboLutParserTests.cpp`, `DolbyVisionTunnelFormatterTests.cpp`); listed in the MANIFEST.

## Migration directive

Code moves into this folder only when this slot is touched (opportunistic until M1, a dedicated phase after M1, finished by M2). A move = `git mv` + project/include updates + this module's `live_files` + `docs/design/components-master.json` (regenerate with `python tools/check_module_manifests.py --write`) in the SAME commit, with the build, this module's tests and the chain-gate subset passing. Never leave a copy behind; one module per change; never during a release/deploy window. Update this README in the same commit as any slot change.

## Links

- Design: [VP-pipeline-final.md](../../../../../docs/design/VP-pipeline-final.md)
- Slot data: [slots.json](../../../../../docs/design/slots.json)
- Decisions: (none) in [docs/decisions](../../../../../docs/decisions/README.md)

<!-- vpv-settings-tests:begin (generated by tools/vpv_tests/seed_module_readmes.py) -->

## Settings

- Keys: `newlldv`, `newlldv_sdr_veto`, `dv_tunnel_handoff`, `dv_tunnel_gpu_unpack`, `dv_tunnel_fixes`, `dv_compare_capture_folder`, `hdr_inference`, `resync_event`.
- Tiers: not tiered.
- VP-V page, Input tab: individual settings with GPU cost marks (+/++/+++; no tier slider).
- VP-V toggles on this tab: `dv_tunnel_gpu_unpack`, `source_range`.
- Plain-language guide: [docs/settings/VP-settings-reference.md#2-input](../../../../../docs/settings/VP-settings-reference.md#2-input).
- Fallback entry ("Fallbacks engaged"): `Dolby Vision GPU unpack: CPU unpack for the session: <error> | DV metadata: <held | static>`.

## Tests

- Placeholder (byte-identity on/off, zero cost): n/a.
- Isolation (fixed inputs, expected outputs, cost): DV tunnel unpack reference tests; HdrInference tests.
- Contract (formats, geometry, fallback entry): nets never run on raw DV IPT (net slots bypass on DV IPT input).
- Chain (total delay at the 4/3/2-frame budgets): chain gate: SDR / HDR10 / LLDV / tunnel.
- Combinations: pairwise / high-risk / random lines in `tests/vpv/` that set this slot's unit (`tools/run_combinations.ps1`); matrix: `docs/design/slot-test-matrix.md`.

<!-- vpv-settings-tests:end -->

### Audit-1 additions (resync Q0)
- `Shadow`: the enqueue cursor is reset by `Configure` when it builds a new Indicator. The storm hold is a decision in `on`; by default it runs on the caller's steady clock, `SetStormSourceTime(true)` + `OnEnqueue/OnLateSlip(..., sourceSeconds)` + `AdvanceStormClock` move it to source time for reproducible runs (events without source time are counted and shown). No `shared_ptr` atomic on the no-sink path of `EmitEventLine`.
- `Indicator::AnyCauseOtherThanIn` backs the pulldown rule: absorb only when EVERY FULL in the interval was a LiveQueueReset (an interval older than the ring resets).
- Tests: `ResyncAuditTests.cpp` (Indicator query, pulldown mixed interval, cursor reset, storm on source time, motion readers re-arming on a new era), plus the lane/FrameSeal/stress classes in `src/VP-V/tests/AnalysisLaneTests.cpp` (`AnalysisLaneAuditTests`, `ResyncStressTests`).
- `VP_RESYNC_SCHEDULE=<path>` (read only when `VP_RESYNC_INJECT=1`): the loop test tier hands the stress schedule (`tools/soak/resync_schedule.py` output) to `ResyncInject`, which loads it at construction (`LoadScheduleFile`); a missing or invalid file is shown in `StatusText` ("NOT loaded"), never silent. Unarmed: the variable is not read.

## DvTunnelGlsl.h (D5-QK K1, rules 1 and 20)

`DvTunnelGlsl::kHeader` is the one copy of the DV tunnel GLSL (`dv_word`, `dv_intensity`, `dv_chroma`, `dv_u16`; HDMI 1.4a 6.5.4), moved verbatim out of `GpuDolbyVisionTunnelUnpack.cpp`. Both the DV kernel and the P13 luma kernel (`SourceUnpackGpu`, capture module) set it as `custom.header`; the texture is `raw`, the uniform `big_endian`.

## DvTunnelTapLaw.h (refs/116b)

The 12-bit analysis tap of a packed Dolby Vision tunnel frame, read through `DvTunnelTapLaw::SourceTap12` from the same frame bytes as `AnalysisLumaSource` (whose 10-bit luma is untouched: rule 32, no hook sites). `Code12` is the unpack reference's intensity >> 4; full range maps through `FullLumaToLimited12` (black 256, white 3760); `Legacy10` = tap12 >> 2 (exact when limited, within one code when full range). `BuildRangeTable` is the GPU's table. `VpFrameAnalysis::SourceViewOf12` wraps it as a `SourceFrameView` (msbShift 4). Tests: `DvTunnelTapLawTests` and `DvTunnelTapLawExhaustiveTests` (every 12-bit intensity x container x alignment x range against the unpack reference, the legacy ten-bit tap, random padded frames, the range table, Supports).

- P6-PULLDOWN: `PulldownResyncStep` (resync_event = on) now applies `PulldownResyncPolicy::DecideFromIndicator`: a seek-class FULL (every FULL in the interval a LiveQueueReset) sets `PulldownStep::absorb` (lock kept, discontinuity marked); any other FULL, the renderer's reset request and the on -> off/shadow edge (`ModeEdgeLatch`, once) reset; a timing event re-derives the rate (the detector's `RelatchSignalHz` drops the lock beyond its resolution). Counts show in the `resync_events=` line as `pulldown: N seek(s) absorbed, M rate lock drop(s)`. Off/Shadow/Original unchanged.
