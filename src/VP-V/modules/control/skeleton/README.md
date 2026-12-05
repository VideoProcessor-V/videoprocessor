<!-- Copyright(C) 2026 VP-V contributors -->
<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Skeleton activation (`control.skeleton`)

Switches the analysis lane (`core/AnalysisLane.h`) on through the VP-V hub, one lane per renderer, and (70b G5) hosts the render-thread
GPU dispatcher for the GPU products P10 / P11 / P12. **Off by default** (OD 11-29 (1), restoring OD 11-11: it turns on with the camera, after its cost and P1-skip frequency are measured; W6-1 S-3a had flipped it on): with `[vpv.skeleton] analysis_lane = off` (the default, and always in the Original
pathway) there is no state, no thread, no source tap, no seal provider, no dispatcher and no status line; the renderer behaves byte for
byte as before.

Unit: control/skeleton

## Current Architecture / Teardown & Compute-Once Summary

- **Compute-once (`SkeletonAcquire` / `SkeletonModule`):** `Acquire(id, seq, AcquireForm::Cpu | Gpu, VariantKey)` (`src/VP-V/core/SkeletonAcquire.h/.cpp`) checks lane slot -> frame memo spot -> one owner fill (`RegisterOwnerFill`), keeping `Computed() <= 1` per `(frame, product, variant)`. Wave P3 (`SkeletonAcquire.cpp`) removed hot-path `Acquire` heap allocations, and `SkeletonModule.cpp` adds Q6 depth-scaled `LaneSlot` P10 reuse for uncropped 8/12-bit limited-range UNORM sources.
- **Strict `OnGpuReleased` teardown contract (`VpvRenderer.cpp` -> `LvrHostAccess.inl` -> `SkeletonModule.cpp`):**
  1. Derived `~Vpv::Renderer()` drains `IngressGate`, then `BeforeRendererDestroying` / `BeforeBuild` (`src/VP-V/host/LvrHostAccess.inl`) joins worker/render/conversion threads and calls `VpvHostAccess::OnGpuReleased(m_impl.get())` **while `m_impl` and `d3d11->gpu` are still live** (before `ImplState` destruction), so `Lifecycle::GpuReleased` tears down `SkeletonGpuDispatcher` cleanly and `ComputeOnce` prints its shutdown summary without a `pl_gpu` UAF or stale pointer across `ImplState` address reuse; base `~LibplaceboVideoRenderer() -> RetireOutput() -> OnGpuReleased` is then an idempotent no-op (`FindImpl == nullptr`).
  2. Inside `SkeletonModule::OnLifecycle` (`GpuReleased` / `Shutdown`, 4-step order): (1) clear `rec->plGpu`, `sealObserver`, `externalLiveFill`; (2) under `ownerFillsMutex_`, `DetachMemoGpu(*mh, true)` frees memo GPU spots and `OwnerGpuDevice` textures while `pl_gpu` is live; (3) `Teardown(st, false, true)` joins worker threads and releases `SkeletonGpuDispatcher`; (4) `records_.Remove`, `EraseExternal`, clear store/seal demand, `CodingEvidence::GpuRegistry::ClearHost`, `SceneRecordReader::ClearCaptureSequences`, and `EraseRaiseSeen` (`externalErasures_` stays bounded at 64). On dead-renderer address reuse without `GpuReleased`, `BeforeBuild`/`AfterRetire` destroy stale `ImplState` and `GpuCreated` / `Reconcile` abandon (`dispatcher->Abandon()`, `DetachMemoGpu(*mh, false)`) without touching the dead `pl_gpu`.
  3. Settings (CORE-3): `SettingsApplied` carries the renderer's own `[vpv.skeleton]` / `[vpv.camera]` maps (`LifecycleFacts::appliedSections`, `AppliedVpvSections`; filled from `Fields::vpvSkeletonValues` / `vpvCameraValues`). The module parses them with `Skeleton::ParseSection` (no file access) and caches the result per host beside `originalFlag` (`RaiseSeen::settings`, under `externalMutex_`); every later `Reconcile` (GpuCreated, raise change, tap loss, dead renderer) reuses the cache, so a changed or rejected file never leaks in. The configuration file is read only as the fallback when no sections were delivered (tests, standalone, a `loader_`): once per `SettingsApplied` and once while no cache exists, logged as "settings read from the configuration file". The cache goes with `EraseRaiseSeen` (GpuReleased step 4) and with a dead-renderer rebuild.

## Settings

Keys of `[vpv.skeleton]` in `VideoProcessor.cfg`. The file is read at `GpuCreated` and at every `SettingsApplied` (`code != 0` = the Original
pathway = off), on the render thread. An invalid value keeps the default and is shown under Fallbacks (`skeleton_settings`), never log-only.
"Original (Bill)" is the Original pathway: the lane is off, no state, thread, tap, dispatcher or status line.

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `analysis_lane` | [vpv.skeleton] | enum | off, shadow, on | off | VP-V > Developer > Pipeline & Diagnostics | off (nothing built) | `analysis_lane` (reduced / forced live / at minimum), `skeleton_lane` (waiting for seal or `frame_analysis_store=on`), `skeleton_gpu_shadow` ("shadow: GPU products skipped"), `skeleton_gpu_device` ("GPU products: no render device"), Ctrl+I line, Ctrl+Alt+D | shipping default is off until camera acceptance (OD 11-29 (1)); with `on` the lane runs CPU work (`skeleton_gpu_gap = off`; GPU lane work is opt-in via `skeleton_gpu_gap = after_render`); shadow = CPU lane only, no GPU dispatcher; on + a render device builds the dispatcher (see the shed order under Status and fallbacks) |
| `analysis_lane_chunk_us` | [vpv.skeleton] | int | 0..4000000 (0 = derived from the frame period) | 0 | not in Config (cfg-only until the M2 Config page) | n/a (VP-only) | invalid value: `skeleton_settings`, default kept | same on all |
| `analysis_lane_deterministic` | [vpv.skeleton] | enum | auto, on, off | auto | not in Config (cfg-only until the M2 Config page) | n/a (VP-only) | `analysis_lane_determinism` when frames miss the bounded wait | same on all |
| `analysis_lane_test_wait_ms` | [vpv.skeleton] | int | 0..4000000 | 0 | not in Config (cfg-only until the M2 Config page; test only) | n/a (VP-only) | invalid value: `skeleton_settings` | same on all |
| `camera_link` | [vpv.skeleton] | enum | off, report | off | VP-V > Developer > Pipeline & Diagnostics | off (no state, no line) | `camera_link` when asked to report but unable (no store, no seal); status line when on | same on all |
| `skeleton_gpu_gap` | [vpv.skeleton] | enum | off, after_render | off | not in Config (cfg-only until the M2 Config page) | n/a (VP-only; off in the Original pathway) | after_render: `skeleton_gpu_gap` ("GPU lane work runs ahead of the present"); off with a dispatcher: `skeleton_gpu_gap_off`; invalid value: `skeleton_settings` | off: the GPU products get no lane producer (in-render-only, live form deferred); after_render: P10/P11/P12 lane jobs run in the AfterRender gap, chunked by the gap budget (one chunk per pass); the CPU products' gap is unchanged either way |
| `grain_split_storage` | [vpv.skeleton] | enum | full, compact | compact | not in Config (cfg-only until the M2 Config page) | n/a (VP-only) | `grain_split_storage` entry of the kernel (Compact refused for the plane -> Full, with the reason; Compact granted -> Released); invalid value: `skeleton_settings` | P10 storage either/or; Compact is also the governor's visible budget step (Compact -> Full / Full -> Compact is shown by the kernel's decision, never silent) |
| `lane_tap_source` | [vpv.skeleton] | enum | auto, cpu | auto | not in Config (cfg-only until the M2 Config page) | n/a (VP-only) | `skeleton_tap_source` entry (per-frame CPU-tap fallbacks of an auto setting, with cause counts: upload pending, no early slot, rgb, dolby vision, full range, size mismatch, not in source ring ...); Ctrl+Alt+D `tap source` line (the Ctrl+I line and the one-time notice arrive with phase C, when the GPU reader counts); invalid value: `skeleton_settings` | P10 D5 (refs/118): the lane tap reads the queued frame's early-upload slot on the GPU (auto) or always the CPU tap (cpu); the Original pathway forces cpu. Phase A feeds the source ring only; the GPU reader lands in phase C (counters stay 0 until then) |
| `source_stats_walk` | [vpv.skeleton] | enum | original, lane | original | not in Config (cfg-only until the M2 Config page) | Bill's active-picture walk | `source_stats_walk` entry when the lane's source stats are unavailable; invalid value: `skeleton_settings` | same on all |
| `pipeline_entrance_once` | [vpv] (global; also read from the profile) | bool | on, off | on | VP-V > Pipeline (expert) (a test key; stored in [vpv]) | Original pathway sets `off` (ADR-0019) | B3 (ADR-0024): the motion consumers warp or blend the processed A and B (the entrance stages run once per source frame) instead of re-running the stages for every picture; off = per-picture stages (a diagnostic) | same on all (not tiered) |
| `pipeline_order` | [vpv] (global; also read from the profile) | string | slot names in the registry's syntax (letters, digits, _ . , ; > and space); validated by the renderer, an invalid order never runs | empty (the designed order) | VP-V > Pipeline (expert) (stored in [vpv]) | Original pathway clears it (the designed order, ADR-0019) | Moves slots within their zone (ADR-0021) | same on all (not tiered) |
| `pipeline_original_pathway` | [vpv] (global; also read from the profile) | bool | on, off | off | VP-V > Pathway (stored in [vpv] as vpv.pathway) | n/a (VP-only): unchanged by the Original pathway | The Original pathway baseline (ADR-0019): every VP addition is switched off and every slot that exists upstream runs in its upstream form, reproducing Bill's original pathway | same on all (not tiered) |
| `pipeline_original_pathway` | [vpvr.display] | bool | on, off | off | Legacy fallback section for `[vpv] pipeline_original_pathway` | n/a (VP-only): unchanged by the Original pathway | Legacy VP Renderer display-profile fallback for `[vpv] pipeline_original_pathway` when absent from `[vpv]`/`[vprenderer]` | same on all (not tiered) |
| `pipeline_original_pathway` | [display] | bool | on, off | off | Legacy fallback section for `[vpv] pipeline_original_pathway` | n/a (VP-only): unchanged by the Original pathway | Legacy display-profile fallback for `[vpv] pipeline_original_pathway` when absent from `[vpv]`/`[vprenderer]`/`[vpvr.display]` | same on all (not tiered) |
| `pipeline_slots_off` | [vpv] (global; also read from the profile) | string | slot names in the registry's syntax (as pipeline_order) | empty | VP-V > Pipeline (expert) (stored in [vpv]) | n/a (VP-only): unchanged by the Original pathway | Slots switched off at slot level; motion and queue/timing slots switched off run in their upstream form | same on all (not tiered) |

`source_stats_walk` is parsed through `LaneSettings::Parse` alongside the other lane keys in `SkeletonSettings.h` and validated in `VpvSchemaValidation.cpp` (`original | lane`, default `original`). `skeleton_gpu_gap` and `grain_split_storage` are parsed in `SkeletonSettings.h` with the same problem-reporting style as the lane keys.
`camera_link = report` only creates the camera link core and its status line; there is no vector engine yet, so it never feeds a consumer.

Controls without a settings key (P6 rest audit S2): `SkeletonModule::SetRegulatorGate` - no settings key; default `Observe` (the
host-measured render-only span is recorded and shown, the regulator is not fed); set by the TD/owner wiring (no production caller yet).
`VpFixedBudgetPolicy::SetRaiseQueueForAnalysis` - no settings key; default off; set by the TD/owner wiring together with the presentation
module's `Presenter::floorPolicy = RaiseQueue` (see output/presentation/README.md). The VP queue target (`QueueTargetVp`, S2 seam R19) publishes the floor to the Presenter; no product declares a lead yet.

Host footprint (P6 rest audit S5): none on this branch (r2/p6-core). The host-measured render-only span and its fan-out come with the
seam rework (refs/107); until then `NoteRenderOnlyMs` has no production caller and the regulator is not fed.

## Environment and diagnostics

| Name | Purpose | Default | Scope |
|---|---|---|---|
| Ctrl+I (status overlay) | one `skeleton=analysis lane <mode> <w>x<h>, ...` line while the lane runs | off with the lane | runtime |
| Ctrl+Alt+D (diagnostics) | the full status text and every engaged fallback of this module (`OnCommand("skeleton","status")` returns the same text) | n/a | runtime |
| `VP_TEST_GPU` | `hardware` runs the GPU tests of the dispatcher and the three kernels on the real adapter instead of WARP | WARP | test |

No `VP_*` variable changes the module's behaviour.

## Data sources

* **Source frames:** `VpFrameAnalysis::SourceFrameTap` (owner key = the renderer identity `host`). The frame-analysis worker decodes the shared
  luma plane for a registered sink and delivers it as a `SourceFrameView` (10-bit sampler codes, `msbShift` 6, `keepAlive` = the plane). Needs
  `frame_analysis_store = on`; without it the module shows `skeleton_lane: no source frames: needs frame_analysis_store=on`.
* **The one seal:** `ResyncExtension::SealFor(host)` (a `FrameSeal` provider rebinding the lane to each new-era Indicator and a subscriber calling
  `OnSealed`). Needs `resync_event = on`; otherwise `skeleton_lane: waiting: resync_event=on required`. The hooks are added once per renderer;
  switching the lane on after the first frame counts as a late provider (the lane binds at the next era; shown).
* **Queue phase:** hub `OnFrame(CollectAhead)` (raised by the motion look-ahead copy every render-loop pass (MotionAheadWalk.h), B1 amend; `phaseData` = `QueueView`) -> the lane-lead term: `QueueView::size` = frames queued
  ahead of the render. Inert while the lane is off or in the Original pathway.
* **Render phases:** hub `OnFrame(Begin)` -> `OnRenderStart` (lazy `Configure` once the source size is known / changes; never GPU work here:
  Begin runs before the render lock); `OnFrame(AfterRender)` -> deferred releases + dispatcher `Configure` (GPU-legal) -> post-submit gap (half the
  measured frame period; skipped and counted while it is unknown) -> `OnFrameRetired`; `AfterRender` also feeds the S5 regulator (`AnalysisLane::OnFrameTiming`,
  see "Regulator input" below); `OnQueue(Drop)` -> `OnFrameDropped` (applied at the next Begin).
* **Render device:** `LifecycleFacts::gpu` (the renderer's `pl_gpu`) is stored at `GpuCreated` (per-host aux slot) and read when the dispatcher is
  decided; `LifecycleFacts::device` serves `IDXGIAdapter3::QueryVideoMemoryInfo` at each lane `Configure` (a failure leaves zeros and is shown).

## GPU products and the dispatcher (70b G5)

* A `SkeletonGpuDispatcher` (own `pl_dispatch` on the renderer's `pl_gpu`) with `GrainSplitKernel` (storage per `grain_split_storage`),
  `RegionStatsKernel` and `LightLevelKernel` exists per renderer **only** while the lane is wanted AND `analysis_lane = on` AND a `pl_gpu` was given.
  Shadow, Off, the Original pathway and a missing/unusable render device construct none: no GPU call is ever made (tested), and the status says why.
* The Bundle (built when the source size is known) registers the three `GpuComputeLaneJob`s (`FixedStepsTag`, steps = `StepsFor(id, dims)`) as lane
  producers before the worker threads start, only with `skeleton_gpu_gap = after_render`; P12 carries a `LightLevelBeginGate` on `ReadOf(P12, seq-1)`
  ("waits for P12(N-1)"). A previous frame whose live fill is still *pending* for the Entrance phase is read as not made until G6 drives `RunDeferredLive` (the gate must never wait for work nothing runs): P12(N) then starts without a previous frame and the one-pole resets, shown as `light_level_smoothing`. Their predicted cost is the larger of the dispatcher's measured time and a conservative figure derived from the
  declaration's reference ms and the pixel count (never a fixed resolution or rate). The lane is configured on `TapFormProducts(SkeletonProducts(compact))`
  when a dispatcher is wired (the plain registry otherwise): P13 (RenderOnly, never filled) is dropped from P10/P11 or P10 would be InputMissing every frame.
* The declining live fill is installed only when there is no dispatcher (a live fill would win over it). With a dispatcher the lane defers GPU live
  fills (`SetGpuLiveDeferred`); `RunDeferredLive` is not called before the Entrance phase (M2 P4), so the status shows `live: waits for the Entrance phase (M2 P4)`.
* Textures are allocated at `Configure` (never per frame) in AfterRender, before the gap; the previous set is destroyed at the next AfterRender
  (`FlushReleases`) or at `GpuReleased` / switch-off (`Release`).
* With `skeleton_gpu_gap = off` the GPU products have no lane producer (in-render-only); until the Entrance phase exists nothing makes them, which the
  status states (`skeleton_gpu_gap_off`, `skeleton_gpu_live`).
* **Record histories follow the queue (owner ruling 2026-11-07):** the quality-pattern and td trail-summary depths are
  `max(floor seconds, queue multiple x (render-ahead + lane lead + look-ahead frames) x measured source period)`, floors 2.0 s and 0.25 s,
  queue multiple 1 for both today. The three queue terms are one atomic snapshot (`SkeletonModule::PublishQueue`, any thread; the render thread
  reads it once per frame in `Begin()`), and a change reconfigures the graph at the next frame, as for a moved source period. The
  look-ahead walk is delivered by the host's `SettingsApplied` lifecycle call (`LifecycleFacts::value` = `motion_ahead_frames`: 0 or the default
  depth; `PublishLookAheadWalk`). The other two terms are live feeds (owner decision 2026-11-07: **no new setting**; the lane lead is the number of frames
  actually queued ahead of the output, measured live, shown in Ctrl+I, and a drop in it is visible):
  * **Lane lead** = the input queue's size at the `CollectAhead` phase (`PublishLaneLead`, called by `OnCollectAhead`). The value published is the
    lowest size over the last half second of source time (a fall is taken at once, a rise only when the whole window is above it) so the graph is not
    rebuilt for every wobble of the queue. It is stored as fed (0..255) and capped when the graph is built: `RingSlotBudget()` frames (27 today:
    `kRingHeadroomFrames` minus the queue, span and largest lead-read slots) are shared by render-ahead + lane lead, because a ring that needs more than
    255 slots rejects the graph and the lane would be lost. A cap that bites is shown (`skeleton_lane_lead`, Ctrl+I "lane lead N (fed M, capped)").
    Memory beyond the slot count is the VRAM governor's: it sheds record history depth first, visibly.
  * **Render-ahead depth** = planned lead / source period (`PublishRenderAhead`, rounded up), delivered by ONE generic host call at the renderer's
    render-ahead plan block (`RendererExtension::Lifecycle::QueueDepth`). Until a render-ahead plan has run (render-ahead off, or not planned yet) the
    term is "not fed" and shown so.
  * **Feed rule:** every feed compare-and-swaps ITS term into the one snapshot (`MergeTerm`) and never calls `PublishQueue` with a fresh `QueueShape`
    (that would erase the other terms). `PublishQueue` and `SetQueueForTesting` are test entry points.
  * **Queue starve:** a lane lead in use below the best it had since the lane was built is `skeleton_queue_starve` (lead, peak, falls, and the
    look-ahead products that fell back to their causal substitute, if the graph has any); it releases when the queue recovers. Ctrl+I carries
    `lane lead N` and Ctrl+Alt+D the "Skeleton queue:" line (render-ahead, lane lead, look-ahead walk, queued ahead of output, falls).
  Undelivered terms sit at their defaults, the depths at their floors, and Fallbacks says so:
  `skeleton_queue: record history: queue not yet wired (render-ahead depth, lane lead); floors in use` (it names only the terms still undelivered).
  `SetQueueForTesting` is test-only and single-threaded; it is not a feed.
* **Regulator input (S5): observe only until a render-only span is measured.** `AfterRender` records the span from the end of `Begin` to the entry of
  `AfterRender` (slack = period - span, "over the period" = span above the period) and shows it ("Skeleton regulator input: derived from render time
  (observe only ...)", `skeleton_regulator`), but does NOT feed it to `AnalysisLane::OnFrameTiming`: that span contains the render lock wait and the
  pacing sleeps, so a regulator acting on it would shed because of waits (test: a span with a wait of 5 periods inside sheds nothing). The regulator
  acts only on `SkeletonModule::NoteRenderOnlyMs(host, seq, ms)`, a render-only time the HOST measured (the PassTimers render span; the host call site is
  not in this package). Plausibility: the observed span is the idle-inclusive frame time (a frame that renders in 10 ms in a 40 ms cadence shows about
  30 ms of slack by the observed form too, but so does one that waits 30 ms); with measured spans the figure is the real headroom. Until one arrives
  the line says "(none: shedding off)" and the Fallbacks entry stays.
  B4 S2 (doc 96 section 4): `NoteRenderOnlyMs` passes the span to the regulator only with `SetRegulatorGate(RegulatorGate::Act)`. The
  default gate is Observe: the span is recorded (`TimingFeed::noted`, `notedMsSum`, `lastNotedMs`; the `skeleton_regulator` entry says
  "observe only (gate): N host-measured render-only frame(s) recorded"; Ctrl+Alt+D "Skeleton regulator gate: observe ...") and nothing is shed,
  until the owner decides the regulator's role. B4 S3: a step-down taken without the feed (indicator change, cut, storm hold) recovers after one
  regulator window of rendered frames with no feed and no hold (`Regulator::OnUnfedFrame`, called by `AnalysisLane::OnRenderStart`); before, it
  stayed (a standing "forced live") until a graph rebuild, which a FULL resync does not cause.
* **Audit fixes (stage A-C).** The lane-lead window is timestamped: every `CollectAhead` call is one sample, the window is the last 0.5 s of REAL time
  whatever the call rate (call contract: any thread, any rate; a host that stops calling leaves the last value, which then ages out through the starve peak).
  The starve peak is the best lead of the last 10 s (it decays to the lead in use; not a permanent high-water mark). The render-ahead term is unwired
  (never left wired with an old value) when the host passes no value (`QueueDepth` with a negative value: no source period) and when no `QueueDepth` fact came
  for 8 source periods (the plan stopped). `Declare` runs only when a module's held size changed. The producers' readback staging copies are system
  RAM and are not in the VRAM ledger; the ledger prints MiB. A stepped user that the plan sheds but that still holds its texture is planned as transient
  until its module frees it (`VramPendingFreeOf`). `skeleton_vram_known` names the users that hold video memory and declare none yet. Ctrl+Alt+D shows
  how many cost rows were posted and dropped ("Skeleton cost rows").
* **GPU product cost (measured, status line):** `SkeletonGpuDispatcher::CostOf(id)` (`gpu/GpuProductCost.h`) adds every timed pass of every frame of P10 / P11 / P12 (pl_timer, device ns) and counts the frames the lane job or the live fill completed. Ctrl+I / Ctrl+Alt+D shows `GPU cost P10 grain split: mean X ms/frame over N frames, worst pass Y ms, worst frame Z ms`. It is read-only (nothing branches on it). `MeasuredMs()` and the lane job's `costUs` keep the last single pass only, so for the five-pass P10 they read about one fifth of its frame cost; the planner still uses them unchanged (a behaviour change is a separate decision). Cost of the timer: one extra integer add per timer result, no extra GPU work.
* **Capped record history (visible):** the depths are bounded so every ring fits 255 slots (223 frames). When the rate asks for more,
  `skeleton_history: quality pattern history capped at 223 frames (source rate above 111.5 fps)` appears in Fallbacks; when the queue asks for
  more, `... (the configured queue asks for N frames)`. A graph whose slot counts still overflow is rejected (analysis lane unavailable, with
  the reason), never clamped.

## VRAM users and motion costs (MV7)

* **Declared VRAM users.** At every graph configure `SkeletonModule` reads `VpSkeleton::VramUsers::Instance().Take()` (core/VramUsers.h): the users outside the
  product catalog become `TierInput::otherUsers` and their held bytes `ownUsageBytes` (inside `CurrentUsage`, so VP's own: re-planned, never counted twice). The
  graph is re-planned when the declarations changed (`VramUsers::Version()`), at most once per `kReconfigureMinFrames` frames. Ctrl+Alt+D lists each declared user
  ("VRAM T0 optical-flow engines: N MiB level L"); a user below level 0 has its governor notice in the "Analysis:" status line. The `VramLedgerLines` rows (core/
  GpuAllocator.h) list every governor grant, so a declared user has a row there too. BasicChroma's kept output texture (`BasicChroma::Gpu::DeclaredUser`, luma-size
  rg16, 4 B/px = 31.6 MiB (33.2 MB) at 3840x2160: the real allocation, not the 66 MB RGBA16F estimate of the tracking note) is a stepped user (T1, lossy, shed first) declared
  before any call site exists; the owner-waived `PrivateTextureScan` entry is untouched.
* **Motion GPU job timings.** The NVOF producer times 1 pair in N (the GPU idle first, then the engine's completion, on the worker's own device) and posts it to
  `PassTimers::Inbox::Motion()` ("motion: NVOF producer engine (idle to completion)"). The skeleton prints the cumulative figures itself ("Skeleton motion GPU
  job ..."); the render thread's pass-timer readout drains the inbox from the VP-V core segment (`PassTimers::Inbox::Motion().DrainInto(passTimerHook.acc)`
  in `src/VP-V/segments/CoreSegments.inl:104`, invoked from the single core-segment hook site).
  DejudderWarp's own `SetPassSampling` / `TakePassGpuMs` have no caller yet: the same host site.

## Demand and products from outside the lane (SK-W stage D: what the camera link ports to)

| API (all `Vpv::Skeleton::SkeletonModule` unless noted) | Meaning |
|---|---|
| `SetExternalDemand(host, owner, consumers, publishedOutside)` / `ClearExternalDemand(host, owner)` | the camera extension declares its consumers (`CameraLink::DeclareCameraConsumers`: P7 / P8 / P9 / p7g with P2 / P3 / P4 as inputs) and the products it publishes itself. The next Begin reconfigures the lane graph (`externalVersion_`), which then holds them. Consumer ids must be unique (first wins; duplicates are counted and shown) |
| `SetRaisingExternalDemand(host, owner, consumers, publishedOutside, reason)` (15c-c8; `IExternalDemand`, default = the plain call) | CONSUMER DEMAND turns on what the consumer needs (the TD fill rule's shape, `core/AdmissionTable.h` `Admit`: "TD OFF ... filled FOR that consumer"). The same entry, but while it holds a consumer the host's EFFECTIVE lane mode is the configured one raised to On (Shadow's results are not used, so On is the least that serves) and the frame-analysis store is raised (`SourceFrameTap::SetStoreDemand` -> `VpFrameAnalysis::Host::ApplyDemand`: the store runs while `frame_analysis_store` OR demanded; without it the lane gets no source frames). A raised lane has no GPU dispatcher and its `skeleton.report` reads only P1 / P4 (no consumer of P10-P12: nothing turns on without one). Applied on the render thread at the host's next Begin (`raiseVersion_` -> `ReconcileIfRaiseMoved` -> `Reconcile`; one atomic load while no raising declaration was ever made); `ClearExternalDemand` / GpuReleased withdraw it the same way. Never in the Original pathway (the renderer's word at SettingsApplied, kept per host for these reconciles). Configuration never changed. Ctrl+I: `skeleton=analysis lane on (demand: LED drive) ...; frame-analysis store on (demand: LED drive)`; Ctrl+Alt+D: "Analysis lane: on (demand: LED drive; analysis_lane = off in the configuration, unchanged)" and "Frame-analysis store: on (demand: ...)". Raising consumers (U7 demand-driven, owner 2026-12-05 10:18): the LED drive (`LedDriveModule::DeclareSceneDemand`, reason "LED drive"), the dither need, the P6-CUTLAW scene seam (reason "scene cuts (Bill resets)") and the three `Vpv::Skeleton::SceneDemand` users (`SceneDemand.h`: `Ensure` / `Clear` / `Active` / `Host`; consumer ids 0x5352 "SR", 0x4D56 "MV", 0x4856 "HV"): the source-resolution monitor ("source-resolution latch", `SourceResolutionMonitor::Monitor::SyncSceneDemand`, held while the monitor is fed on the VP-V pathway), the motion cut veto ("motion cut veto", `VectorEngine::SyncSceneDemand`, held while the engine produces / estimates or the de-judder synthesis runs; it serves the matcher's U7 read AND `MotionValidity`'s confirmed-cut veto) and the HDR SDR veto ("HDR veto", `HdrInference::SyncSceneDemand`, held while the veto measures pictures; keyed by the one registered renderer). Reasons of one host are deduplicated and comma-joined on Ctrl+I; the scene-veto StoreOff text names "no consumer demand". The camera keeps the plain call. Tests: `SkeletonDemandRaiseTests` |
| `VpSkeleton::SceneRecordReader::CutOf(seq, cut)` (`SceneRecordReader.h`) | row 2: the content classifier (`ContentIntent::Measure`, queue look-ahead walk) takes the cut of the pair `seq - 1 -> seq` from the published Scene record (`PeekScene`, the one cut judge: P4 `ClassifyEvents` / `CutFadeJudge`) instead of its private histogram rule, through `SourceFrameTap::SingleStore()` (exactly one registered owner, else no record). It never classifies and never starts anything. Record absent (not published yet or the slot left the ring; the epoch is not checked, see the header) / several owners / a sequence gap: the old private rule runs, counted in the content-intent status (`sceneRecordPairs` / `privateCutPairs`) and the `Content intent: cut source ...` log line. The Scene record has no "held": a hold stays the classifier's own (free, summed in the pass it already makes). Tests: `SceneRecordAbsentKeepsThePreviousBehaviour`, `SceneRecordSuppliesTheCutAndTheHoldStaysPrivate`, `SceneRecordAgreesWithThePrivateRuleOnTheClipSet` |
| `Query(kExternalDemandQueryId)` -> `IExternalDemand*` (`SkeletonFacts.h`, id `"vpv.skeleton.external_demand.v1"`) | the two calls above for a component that does not include this module: the camera extension will find them through the hub at SK-W2 (declaring `CameraLink::LiveCameraDemand`, P7 (+ P8) published outside the lane). Not called yet: until the lagged seal exists the declared P7 / P8 would be sealed absent every frame (camera link README "No skeleton demand yet"). Test: `TheExternalDemandQueryGivesTheModulesOwnSetAndClear`. Every entry of a host is erased at its GpuReleased / Shutdown and when a new renderer is found at a dead one's address (`ExternalEntriesOf`; test `AReleasedHostLosesItsExternalDemandSoARecreatedOneStartsClean`) |
| `LaneOf(host)->Lease(kP7CameraFit)` (`core/LaneLease.h`; `LaneOf(host)->State()->table` is the same table) | where the camera fit worker publishes P7 / P8 / p7g (`Claim` -> `LaneAncestors` -> `Publish`, as `CameraLane` did in its own table). The lane REPLACES its state at every rebuild (external demand, VRAM re-plan, queue, period): an outside worker holds a LEASE (shared hold of the state + the product's bytes ring + the Indicator + the state generation), never a raw `SlotTable*`; see the camera link README "Holding the lane" (`CameraLinkCore::AttachLane`, `CameraFitWorker::Rebind`) |
| `AnalysisLane::SetExternalProducts` (set by the module from `publishedOutside` and, with an external consumer that reads P2 / P2m / P3 or a camera product, P2 / P2m / P3: the engine feed runs only then; 15c-c8, so the LED drive's P4-only demand starts no feed and shows no "engine feed" notice) | the seal's live fill DECLINES these products (counted, "Analysis: products published outside the lane: ..."): the lane never makes them, a frame the outside producer did not publish in time is Unavailable and its readers fall back |
| `IVectorEngine::SetCameraFitWanted(bool)` (engine interface) and `VectorDemand::Consumer::CameraFit` | an external consumer that reads P7 / P8 / P9 / p7g starts the engine: the module calls it (render thread, on change); the engine merges the want into its next `VectorDemand::DecideForHost` (source-field consumer: producer + render-time estimate). Withdrawn when the demand is cleared |
| the ENGINE FEED: `FeedCountersOf`, `EngineFieldFactsOf(host, seq, EngineFieldFacts&)` | at AfterRender (retried at Begin) the module takes `LatestVerifiedFieldSeq()`; unless `PairSpansSlip(from, to)` it publishes the P2m / P3 slots (P2 only with an engine session and a valid `EngineGlobal`) of frame `seq` = pairTo under `hdr.honoured = VerifiedField::stamp` (the engine's `MotionValidity::StampAt`); `FieldEra()` changes forget what was pending. The frame's own seal at its Begin accepts or rejects them. Facts: pair, grid, block size, scale, stamp, `EngineGlobal` (`SkeletonFacts.h`). The inputs of a slot (P1, P2m) are pinned BEFORE the slot is claimed: a claim abandoned for a missing input leaves the slot Abandoned for that frame and the retry then found it Stale (the retry could never succeed). A slot that cannot be claimed because the frame left the ring counts in `claimFailed` and gets the explanation line "Skeleton engine feed: N pair(s) arrived after the seal of their frame (backward / low-latency mode ...; expected in this mode)" (lane lead 0) or "... not published because their frame had already left the ring ..." (`ClaimFailedNote`). THREADING: `FeedCountersOf` / `EngineFieldFactsOf` are RENDER THREAD ONLY (plain fields written by Begin / AfterRender); other threads read the status text. `SceneFactsOf` / `SceneOf` may be called off the render thread (the LED look-ahead walk, 15c-code): the P4 pair goes through the memo's Acquire and the U7 tracker's records (`ReadP4`) are the lane's published copies there (C5 composition fix); on the render thread `ReadP4` stays a lane peek |
| `SceneFactsOf(host, seq, SceneFacts&)` | cut / cut-possible / fade / flash and the raw record values derived from P4(seq) and P4(seq-1) by `VpUnit::CutFadeJudge::ClassifyEvents` (the classification only; scene events are scene facts. The SCENE record below stores the cut / fade verdict), and Bill's picture rectangle. It reads NO validity source: no `VpIndicator::TemporalValid`, no Indicator (`SceneFacts::fullBetween` / `continuityBetween` are reserved and always false); whether a vector pair is usable across a resync comes ONLY from the P5a `MotionValidity` facade (`tools/test_check_shared_units.py` `test_scene_facts_reads_no_validity_source`). Fade gain / offset: run `CutFadeJudge::FadeFit` on the given means and spreads with the reader's own scaling. `fade` (U7 unit version 3 -> 5, 102b U7-MULTIFRAME-FADE-LAW) = the pair law's fade OR the multi-frame law's (`CutFadeJudge::FoldFadeRun` over the run that ends at P4(seq-1)): the module keeps the run per classified frame in a small ring (`sceneRuns`, `kSceneRunRing`, guarded by `sceneRunMutex`), used only when the entry ends at that very record (a seek that restarts the numbering never continues an old run); a missing entry is rebuilt forward in `SceneRunBefore` from the older P4 records the lane still holds (get-or-compute, rule 2; passing a shared `AlignedPairCache` per pair), else the pair starts a new run. Thread ownership of `SceneRunBefore`: called primarily synchronously on the Renderer render thread via `Begin -> FillScene -> SceneFactsFor` (under `sceneRunMutex`), plus render-thread `SceneOf` consumers and possible off-thread queries (e.g. LED look-ahead walk). The seal classifies every frame in order while the store is on, so the ring is the normal path (zero clock overhead on ring hits). The rebuild equals the ring path only when it joins a ring entry or reaches the first frame; otherwise its run starts at most `kSceneRunRing - 1` = 7 pairs back (REDUCED evidence: a slow fade can be found later). Both are counted (`SceneCounters::fadeRunRebuilt` / `fadeRunReduced`, published with release/acquire ordering after timing updates) along with ring-miss-only rebuild timing (`SceneCounters::fadeRunRebuildUsTotal` / `fadeRunRebuildUsMax` / `fadeRunRebuildUsLast`) and shown on the Ctrl+Alt+D `"Skeleton scene: U7 fade run missing for N frame(s) ..."` line with `"; rebuild time mean %.2f ms, max %.2f ms, last %.2f ms"` (rule 5). Provisional cuts (`cutHere` while `!confirmed`) that become `!cut` on confirmation (e.g. D6 fade-in-from-black emergence veto) are counted visibly via `SceneCounters::provisionalCutWithdrawn` and surfaced on the Ctrl+Alt+D `"Skeleton scene:"` line (`"; %llu provisional cut(s) withdrawn on confirmation"`). `fadeKeep` (U7 v3, the partial reset on fades, owner 2026-11-15) = `CutFadeJudge::FrameFadeKeep` of the same fold (1 on a frame that is no fade), published as `FrameAnalysis::Scene::fadeKeep`; fades with a keep below 1 are counted (`SceneCounters::fadePartial`). Tests: `SkeletonModuleTests` (`ASlowFadeThroughTheSceneProductEqualsTheStreamFold`, D10 rebuild telemetry & D6 provisional-cut withdrawal tests) |
| the SCENE record (W1-C7): `SceneOf(host, seq)` -> `SceneAnswer` (`known`, `cut`, `fade`, `from` = Store / Live), `SceneCountersOf` | a skeleton product, sealed per frame: at the frame's Begin (after the seal) the module classifies once (`FillScene` = `SceneFactsOf`) and writes the frame-analysis store's scene group (`FrameAnalysis::Store::PublishScene`, origin Vp) when the store is ENABLED and holds the frame's record. Skipped when the group is already there (compute-once; a value another producer wrote first, e.g. a labelled Bill copy, is kept). With `frame_analysis_store=false` the Host still registers its store but DISABLED: the seal tests `Enabled()` first and does nothing (counters all zero). An enabled store with no record for the frame counts `notReady` once and classifies nothing at the seal. `SceneOf` is the one reader: the store's scene group first (`PeekScene`), else the same classification live, kept for that frame only (a second call for the same frame is a `cacheHits`, not a second classification) and written to the store when it is enabled and holds the record: the same cut / fade with the store off. Module code outside the skeleton reaches it through `IExternalDemand::SceneOf` (`Vpv::Skeleton::SceneOf` / `SceneGroupOf`, SkeletonAccess.h; C5, owner 2026-11-14 17:38 "Ask the skeleton for it same as everything else"): a scene consumer reads its CURRENT frame's scene there, never with a store Peek (detail pulse / texture restore via SceneRestart.h; the adaptive downscale's grain-term cut via AdaptiveDownscaleCut.h, whose scan of skipped frames stays a Peek). The Peek-then-Publish pair is not atomic; the skeleton is the only scene producer today, so a race could at worst write the same value twice. The camera extension's `ReadScene` (Read(kIdentity), then `valid & kScene`) can see this group; switching it to `SceneOf` is a lane C3 follow-up (CameraExtension.cpp is not edited here), so its `camera_scene` count falls only for pairs described after their frame's seal. The CADENCE group is NOT published: no host sets `FrameContext.cadenceRepeat` and the skeleton is given no film rate; it is deferred to wave-5 item C7b (a feed from queue_timing, lane A4's integrator; `IngressPolicy.inl` stays with that lane) |
| `PassTimers::Inbox::Motion().PostCameraFit(ms)` / `PostCameraReadback(ms)` (`core/PassTimerInbox.h`) | the `camera.fit` (CPU work) and `camera.readback` (CPU wait) rows; the skeleton prints them ("Skeleton cost row ..."), the host drain puts them in the pass-timer readout |

**What the module does NOT do (named gaps).** (1) The CONTENT of P3 / P2m is the engine's texture (rgba32f, 16 x 16 source-pixel blocks); the P3 declaration is one texel per 8 x 8 block and a GPU product has no CPU buffer, so the slot is a published, sealed, stamp-checked marker plus the facts above, not a copy of the field: copying needs a resample kernel on the GPU-work hook. A reader that needs the pixels asks the engine (`FieldOf`) on the render thread, as the camera's readback ring does. (2) The seal of frame N is at the Begin of N (the hub's "BeforeRender": `NotifyFrame(Begin)`, after ResyncExtension's FrameSeal, already dispatched at LVR; the release is `AfterRender` -> `OnFrameRetired`, also dispatched), so a product that needs frames AFTER N to exist (the camera fit, which finishes a few frames after the engine made the field) cannot be sealed for N: its seal would have to lag by k frames with the frame's own stamp and its ancestors kept k frames longer. That is a core change (a per-node seal lag in `SlotTable::Resolve` / `AnalysisLane`, ring headroom of renderAhead + lag), not a host line; it is NOT in this stage and needs a decision (the camera keeps `CameraLane`'s lagged seal until then). (3) The `skeleton.report` consumer is unchanged; with external demand the governor also plans P2m / P3 / P7 / P8 rings, which cost memory the lane never fills for P2m / P3 (a few MB at 4K).

## Products

| Id | Unit version | Fill rule | Consumer fallback when absent |
|---|---|---|---|
| P1 half luma, P4 source stats | catalog | CPU producers on the lane's CPU worker; a late or missing result is filled live in the render, bit-identical (`ComputeHalfLuma` / `ComputeSourceStats`) | consumers compute their own |
| P10 grain split (GPU) | 5 (`kExpectedGrainSplitUnit`; v3 law + frame NLF cap, refs/116b: half-resolution base and low bands; unit 5: STATS per chunk + REDUCE, refs/127 A1); tap form `kTapFormUnitVersion` = 1 | lane: tap bands, extend, seven unit-5 splitter passes HALF, DOWN, STATS, REDUCE, LEVEL, NMIN, APPLY (one chunk per pass); live: the same steps at once (Entrance, deferred); storage Full or Compact (`grain_split_storage`, default compact) | `CheckFit` returns WrongSize / Stale and the reader falls back visibly: a reader that keeps its own split runs it; temporal detail has none (L-B2) and reads the variant owner's memo variant or refuses the frame visibly |
| P11 region block stats (GPU) | 2 (`kExpectedRegionUnit`); tap form 1 | one pass on the extended tap plane; band energies from P10 Compact; without P10 / Compact: "P11 without bands" (re_have_split 0); display facts = shown defaults | regional repairs use their own local statistics (`product.region_evidence`) |
| P12 light level (GPU) | 3 (`kExpectedLightLevelUnit`) | one pass; reads P11 S0/S3/S4 and its own previous frame; no P11: frame level from P4's APL ("P12 frame-level"); CPU LUT built at Prepare / settings generation | light-level users use the global level (`product.light_level`) |
| P10c grain split chroma | n/a | **declined**: "P10c declined: chroma needs the source ring (M2 P10)" | chroma upscale runs a lower tier without the grain guard (`product.chroma_cfl`) |

**Tap form (70b section 3):** until the source ring (P13, M2 P10) exists, P10 and P11 read the *tap plane*: the lane's analysis luma (studio codes << msbShift: 10-bit << 6, a packed DV tunnel source's 12-bit tap << 4,
R16 unorm, uploaded in row bands). Unit version `VpLaneProducts::kTapFormUnitVersion` = 1, provenance `VpLaneProducts::kTapProvenance`. At the migration to
P13 both change, and every consumer's `CheckFit` falls back visibly (WrongSize / Stale) instead of reading a plane of another provenance.
Nothing reads P10-P12 yet (the `skeleton.report` consumer only declares them).

## Acquire: get-or-compute-and-publish (B1, refs/126 s1.2)

The one access path to a shared product (owner rule 2026-11-12: reuse if computed for that frame, else the OWNING unit
computes it once and publishes it into the skeleton spot; nobody computes privately). Code: `core/SkeletonAcquire.h`
(`SkeletonMemo`), `core/SkeletonAcquireLane.h` (`BindLaneToMemo`); the module owns ONE MEMO PER RENDERER (`MemoOf(host)`,
`MemoFor(host, seq)`), with or without the lane (L-CORE, below).

- `Acquire(id, seq, AcquireForm::Cpu | Gpu, VariantKey = {})` -> `AcquireResult` {status Reused / FilledAtRead / Unavailable,
  cause, source LaneSlot / Memo, cpu + bytes or `GpuMemoHandle`, `pin`}. Order: the lane's slot (default variant; a GPU
  lane product returns its dispatcher texture + producer fence) -> the frame's memo spot (a fill in flight is waited for) ->
  the one owner fill, run once outside the lock and published. The pointers stay valid while the reader holds `pin`.
- `RegisterOwnerFill(id, form, unit, fill)`: one fill per (product, form); `unit` must be the catalog's owning unit
  (`ProductRows`, e.g. P1 / P4 = `input/source_analysis/lane`, P10 = `repair/grain_split`). Another unit, a product not in
  the catalog, or a second registration is refused and counted; a replacement is explicit (`ReplaceOwnerFill`). The lane's
  CPU live computes are the owner fills of their products (the seal's own law, `AnalysisLane::RunCpuLive`).
- Nested (owner 2026-11-13, recursive rule): an owner fill obtains every prerequisite through `Acquire` (computed by ITS owner
  and published on the way). No lock is held across a fill; the re-entrancy guard is per key and cycles are detected by
  key, on one thread or across threads waiting for each other's fills: the closing request is `Reentrant`, never a deadlock.
- Variants: the owner declares the axes it serves (plane, size, scale, code unit, sigma, precision) and its own form; keys
  are canonical (the owner's own value = default). An undeclared axis is refused: no private "does not fit" variant.
- Lifetime: per frame. `OnSeal(seq)` (called after the lane's seal) releases the previous frame's spots; a released frame is
  refused, never recomputed; frame numbers going back release everything. A GPU spot with a recorded read
  (`NoteGpuRead`) is retired only after that fence completes (`SetFenceCompleted`).
- Budget: GPU spots are reserved, before the fill, against the VRAM ledger grant of the memo's own ledger user
  (`kUserSkeletonMemo`, `SetGpuBudget` at each Configure; the scratch arena's `kUserScratchArena` + `kUserScratchArenaExtra` grants remain the arena's). No grant = no GPU spot.
- The seal reuses a default-variant CPU frame an Acquire reader published before it (copied, counted
  `SealReusedPublished()`), only when no input is missing at the seal. `SealReusedPublished()` also counts the seals that
  accept a frame an Acquire had the lane make ahead through `RunAheadNow` (QKP design s9.4 b; that share is `AheadSealReused()`).

Fallbacks (G5): while a product's last Acquire was Unavailable, the entry `skeleton acquire <product token>` is engaged
with `<cause>, frame <seq>` (Ctrl+I line, Config status, Ctrl+Alt+D; released when it is served again). Causes: no owner
fill, no GPU dispatcher, owner fill declined (false or an exception), dropped by the regulator, frame released, variant not
served by the owner, VRAM ledger grant exceeded, no VRAM ledger grant, lane live fill pending, lane live fill failed, lane
GPU texture not reachable, owner fill asked for its own product.

Status lines (Ctrl+Alt+D), one per product asked:
`skeleton acquire: <token> <n> reused (lane <a>, memo <b>), <f> filled at read, <u> unavailable; <cause> <count>...`,
plus `skeleton acquire: owner registrations refused <n> (<last>)` and `skeleton acquire: <n> released GPU spot(s) held for
a pending read fence`. Tests: `src/VP-V/tests/SkeletonAcquireTests.cpp`.

## L-CORE: current frame, memo without the lane, axes, thread contract, P13 views (2026-11-14)

Contract: `D:/codex/vp-handover/lead8/iface-L-CORE.md` (frozen v1). Zero Bill lines; no hook site, no hook-file line.

- **Current frame** (`core/hub/CurrentFrame.h`): `ExtensionHub::OnFrame` records, before the fan-out, the frame a renderer is
  rendering (host, seq, nextSeq, generation, phase, serial) on Begin / PlanOutputs / Entrance / CollectHooks / Draw /
  AfterRender / AfterPresent. `Hub::ThisThreadFrame()` (sticky per thread: a hook's Run() inside the render sees it) and
  `Hub::CurrentFrameOf(host)` (any thread, torn-free).
- **Memo access** (`SkeletonAccess.h`): `Vpv::Skeleton::CurrentFrameMemo()` (render thread) and `MemoForHost(host, seq)`
  (producer threads) over `IExternalDemand::MemoFor(host, seq)` -> `FrameMemo {memo (shared), host, seq, nextSeq, gpu}`.
  Empty in the Original pathway (no memo is ever made there) and without the skeleton module.
- **Without the lane**: the renderer's memo is made on the first `MemoFor` (or the first lane build) and sealed at EVERY Begin
  (with a bound lane after the lane's seal, else directly). Owner fills are registered MODULE-WIDE through
  `IExternalDemand::RegisterOwnerFill` (catalog unit only, one per (product, form), stage-0 defaults) and installed in every
  memo, now and later; so a product with an owner fill is fillable on demand with analysis_lane off. A lane BINDS the memo
  (`SkeletonMemo::BindLane`, token = the lane): its slots are the first source and its CPU live computes the fills while bound;
  `StopBundle` / a rebuild's new bind / the bundle's end unbind by token (the module registrations stay). A graph rebuild and a
  new resync era `Clear()` the memo. The memo's Unavailable entries are on the Fallbacks status with or without the lane;
  `OnCommand("skeleton","status")` lists its counters when the lane is off. A GPU fill that allocates still needs the lane's
  dispatcher and ledger grant: without a lane it is `no GPU dispatcher` (visible); views (`view`) need neither.
- **Axes**: STAGE (`StageAfter(PipelineSlots::Id)`, 0 = source planes = every owner's default), CROP (source-pixel rectangle;
  full frame / zero side = none), PARAM0 / PARAM1 (owner-defined thresholds), PRECISION values `kPrecisionUnorm16`,
  `kPrecisionFloat32`, `kPrecisionFloat16` (not 12-bit safe; EVERY owner refuses it with `VariantUndeclared`, visibly, and the ledger has no format for it). `VariantKey::Hash()` is the
  stable variant id (compute-once counters). `core/VariantShape.h` derives a variant's dims, ledger format and reserve bytes.
- **Thread contract**: the render thread is declared at every Begin. CPU forms from any thread (pinned); a lane CPU product off
  the render thread is its PUBLISHED bytes copied out through the lane lease (`reusedLaneCopy`), never a slot pointer and never
  a recompute; GPU forms, render-bound fills (`renderThreadOnly`: the lane's CPU live computes) and lane slot reads off the render
  thread are `WrongThread` (visible). The per-key guard is per memo instance. A fill must not hand a nested Acquire to another
  thread and wait for it (a pool thread is not in the wait graph). Nested-fill input pins are held until the fill returns; a
  lane-slot result pins the lane BUFFERS (a ring slot's content is the frame's while it is in the ring).
- **Fill flags**: `frameScoped` (a one-render-frame VIEW, released at the next seal: P13), `view` (0 bytes: no dispatcher, no
  grant), `keepFrames` (per-fill keep: 1 = the previous frame stays readable, e.g. the P1 GPU A/B pair), `declineReason`.
- **GPU retire**: `SetFenceCompleted` is wired to "always complete": memo GPU spots are owner-made `pl_tex` objects on the
  D3D11 backend, whose release with reads still queued is safe (the runtime keeps a resource alive until the GPU finished
  with it), so a noted read never holds a spot past its release. `NoteGpuRead` stays the reader's call for a future backend.
- **CPU memo spots** stay heap vectors made by the fill (G0 audit S6b): a fill runs only when the lane did not make the frame
  (rare by design), the size is the owner's, and the arena is GPU-side; recorded in refs/102b (B1-MEMO-CPU-ARENA) with the
  trigger "a CPU owner fill runs on > 1 % of frames on a real-clip replay (compute-once counters)".
- **Seal ledger** (audit M5): the bound lane's seal reuses an Acquire publication (`sealReused`) and, when it computes, its slot is the
  publication (`sealComputed`; Acquire after the seal returns that slot): `AcquireCounters::Computed()` = filled at read + seal computed
  <= 1 per frame per product, in both orders (tests `SealAcquireComputeOnceTests`). A missing-input seal computes its own form and is not
  looked up (another result). Status lines add `seal computed <n>, seal reused <n>, copied off thread <n>`.
- **Lane ahead seam + declared-demand accessors** (QKP, R14-61 / R14-73): `LaneSlotSource::aheadNow` lets the memo ask the bound lane to
  make a frame AHEAD of the sealed one (default CPU form only, after the NotQueued / NotPlannedAhead / plan / stall / dropped admission,
  lock released for the ask): `Ran` serves the lane slot (`laneAheadMade`), `Claimed` = `LanePending`, `Declined` = `OwnerDeclined` with the
  lane's reason in the cause text, `NotNode` = the normal path (re-entered once, the lane is not asked twice). C5-SKREDS: the lane first
  makes a missing ahead CPU input of the frame by its own claim (P1 before P4, one copy each); a decline marked `ownerMayFill` (beyond the
  lane's slots, or an input still not made) re-enters the normal path too, so the owner fill makes the frame in the memo's own spot with
  its inputs got-or-computed through the same Acquire chain (the scene judge's render-thread P4 read peeks that spot: `CopyPublished`).
  A live switch to the Original pathway makes no memo while this module's own record (`NotePathway`) or the hub's says Original. `NoteSealComputedReduced` /
  `NoteWorkerReused` count lane frames per product (status line `lane frames: ...`). `DeclaredFillHistory()` (largest declared reader
  lag, frames) and `ActiveAheadDemands()` (fills declaring an ahead depth) are read-only. Counting bases never mix: lane frames, history
  frames, and the VRAM bytes of `AheadNeed(gpuOnly)`. `UnbindLane` / `BindLane` are render thread only.
- **Memo creation** (audit M3): made and published under the module's registration lock, so a concurrent `RegisterOwnerFill` never
  misses a memo and one host never gets two memos (`MemoHostConcurrencyTests`).
- **No-lane GPU grant**: `core/MemoGpuGrant.h` `PlanMemoGpuGrant` (the scratch-arena ledger user; the other VP-V users' current holdings
  fixed), planned at Begin by `PlanNoLaneGpu` when the need, the declared VRAM users or the binding changed (else every 240 frames);
  no grant = `no VRAM ledger grant`, visible.
- **P13 source-plane views** (`modules/input/capture/SourcePlanes.h`, owner `input/capture`): the planes on the render device in
  the current render frame (the Entrance image + `SourcePlanes::Offer` by other VP-V uploaders), `Acquire(kP13SourceRing, seq,
  Gpu, {plane})`; declines say why. Tests: `src/VP-V/tests/SkeletonCoreContextTests.cpp`.

## Design goal, philosophy and decisions

Goal: every shared computation exists ONCE per frame, owned by its unit as a skeleton product; modules get-or-compute-and-publish
through Acquire. The skeleton is the only place modules meet; it never computes a product itself, it routes to the owner.
Decisions (provenance: decision log = `D:/codex/vp-handover/refs/owner-decisions-2026-11-07.md:<line>`):
- GET-OR-COMPUTE-AND-PUBLISH per source frame; no private computation without publishing (OWNER 11-12 17:26, log:624).
- Bands and the GPU half picture stored once per frame in a per-frame memo spot; private "does not fit" variants forbidden, the
  owner makes and publishes the variant (OWNER 11-12 17:31, log:626).
- Recursive rule: prerequisites of a fill are Acquired and published on the way; per-key re-entrancy, no lock across a fill
  (OWNER 11-13 13:34, log:640).
- Compute-once proof by three detectors; the Acquire counters are one of them (OWNER 11-13 13:36-13:38, log:641-642).
- Skeleton economy: variants (size, sigma, plane, stage, precision) are AXES of one product, not new products (OWNER 11-14
  04:22, log:655).
- Cross-thread CPU-form Acquire allowed (pinned); GPU forms render thread (COORDINATOR 11-14 04:26 (a), log:657).
- The memo / owner fill must work without analysis_lane; TD crop requests served once a CROP axis exists (COORDINATOR 11-14 04:30,
  log:659); one core task "skeleton current-frame context" with no Bill line (option B; option A, a new Bill hook line, refused)
  (COORDINATOR 11-14 04:44, log:664).
- STAGE axis, stage 0 = source planes (COORDINATOR rulings on L-B3, lead7/iface-L-B3.md s5 b; log:651).
- The P1 GPU form must be 12-bit safe, never R16F in 8-bit-scale codes (COORDINATOR 11-14 05:11, log:668; advisor A6,
  refs/102 s0); hence the precision values and their 12-bit predicate.
- P13 first slice = render-device plane views; the queued-ahead ring stays with the D5 lane (LEAD 8 2026-11-14 05:2x ruling on
  the L-CORE rule-33 note, lead8/iface-L-CORE.md s6).
- GPU fills that allocate must work without the lane (default config): a no-lane VRAM ledger grant, same rule (LEAD 8 2026-11-14
  ~05:45, 102b P13-NO-LANE-GPU-ALLOC).
- The seal keeps the shared RunCpuLive law ONLY IF it reuses an Acquire publication and its own compute is the publication, computed
  <= 1 per frame (COORDINATOR ruling on G0 S6, lead9/lead9-state.md 07:05 entry; 102b B1-SEAL-VIA-ACQUIRE).
- QUEUE-KEYED products (QKP, owner 2026-11-14 08:33 EST; design `D:/codex/vp-handover/lead10/design-queue-keyed-products.md` s2, s3, s6): a spot
  belongs to ITS frame, kept while the frame is inside the queue window; the window is DERIVED at every Begin, never configured (rule 6):
  R render-ahead (QueueDepth), P presented lag (AfterPresent), H history, L lane lead (CollectAhead min-window), W look-ahead walk
  (SettingsApplied); back = H + max(R, P), ahead = L + W. Slice B wires it in SkeletonModule: the feeds run whenever a memo exists
  (lane or not), `DeriveMemoWindow` sets the memo window and publishes the `QueueWindowBoard` before the memo's seal, every OnQueue
  kind but BacklogFlush bumps the memo epoch AT the call and a Drop discards its seqs, and the no-lane VRAM grant asks for one level
  per ahead-ladder step (never 0 while a level fits) with the interim S-A / S-B ahead plan applied. The active ahead need is fed from
  the memo's ActiveAheadDemands() (L-CORE). H is wired as 0 until the lane graph's lag edges join it (102b QKP-B-LANE-GRAPH-H); that 0 means
  "lane lag edges not fed", not a measurement. An owner
  fill's declared reader lag (DeclaredFillHistory) is kept PER OWNER by the memo (Entry::keep, ReleasedForOwnerLocked), never memo-wide,
  so P16's 6-frame monitor lag does not hold a keep-0 product's frames (released at the next seal without the lane).
  Basis (R14-67): H and the ahead need count CPU and GPU fills including views; the VRAM need (GpuNeedLevels) counts GPU allocating fills only.
  A term nobody feeds is named by Ctrl+Alt+D ("not fed: ...") and the Fallbacks line `skeleton_queue_window`, never a silent 0.
- DEMAND-DRIVEN enabling (15c-c8): a registered consumer that needs the lane's results turns the lane and the store on, visibly, and
  only while it is registered; nothing turns on without a consumer; the configuration defaults are not changed (COORDINATOR
  2026-11-15 13:53 EST, log:831 "an ENABLED LED drive's demand turns them on (consumer-driven, visible)", applying OWNER 2026-11-15
  06:58 EST, log:788, the TD rule "filled only if another active consumer depends on them"). Same shape as the TD fill rule in
  `core/AdmissionTable.h` (`Admit`, `filledForConsumer`; removed, owner Q1 2026-12-05); no second pattern. The raise is opt-in per declaration
  (`SetRaisingExternalDemand`), so the camera's existing declaration is unchanged.
Times are EST (UTC = EST + 5 h); transcript session cf1d27fa-e9e0-4e7a-b3a8-9416d0edfd34 (D:/codex/vp-handover/TRANSCRIPT-INDEX.md).

## Scheduler budget feed and the IC-2 contract (S0)

Design goal: one core-first slot per SOURCE frame (render first, then core jobs, derived products, the TD share, extras; the gap scheduler only mops up
leftovers). Decision of record: owner 2026-11-12 15:13 (refs/owner-decisions-2026-11-07.md:612), design refs/122 (N1 the budget was never fed, N2 one
render budget). The frozen types and rules R1-R10 live in `core/SchedulerContract.h`; `OnDemand::RenderBudget` is now an alias of the ONE
`VpSkeleton::RenderBudget` there (bit-identical, one copy).

- `SlotBudgetFeed.h` (pure, source-agnostic) feeds `SpareHost::SetBudget` once per source frame: budget = period - render EWMA - period/10 (the measured
  source rate; the nominal one only while unmeasured), and writes the slot's use (EWMA) plus the declared TD slice to `Presenter::spareSlotMs` (R2).
  The Original pathway is never budgeted and never written.
- `SlotBudgetFeedHost.h` adapts the host: the render ms is the module clock (`timing.lastRenderOnlyMs`, biased high = conservative; labelled "render
  (module clock)"), the measured rate is cached from the Entrance fan-out, the nominal rate is the lane period. A real host `renderMs` seam is the later
  registered upgrade (only the adapter changes).
- Budget before the first render sample is 0 (not half a period): the slot reports NoBudget and the status line says "render (module clock) not
  measured"; no budget is invented. The host-renderMs departure from the brief is registered as S0-HOST-RENDERMS (refs/102b, trigger: S-P11B Phase 4 fold).
- `SkeletonGpuDispatcher::MeasuredMs` is the per-frame SUM of all timed passes (FIX-S0-COST); `LastPassMs` is the last single pass (diagnostics; its
  reader is the GrainSplitV3 cost bench). The lane job header's `costUs` uses the same frame sum.
- Provenance (rule 17): the ONE RenderBudget body moved verbatim from OnDemandEstimate.h into core/SchedulerContract.h (T1 asserts bit-identity with the
  frozen old body); the feed and adapter are new VP-V files; no Bill file is touched except SkeletonModule.cpp (VP-V's own host module, +5/-2).
- Status (rule 5): one line, "spare slot: budget X ms (render (module clock) Y ms, period Z ms), used U ms, outcome ..." or "no budget (render not
  measured / source rate unknown / no present seen yet)" or "off (Original pathway: not budgeted)". Never a silent NoBudget.
- FIX-S0-COST: `SkeletonGpuDispatcher::MeasuredMs` is the per-frame SUM of all passes (`GpuProductCost::MeanFrameMs`), no longer the last single pass; the
  gap planner and the slot predict the real job cost (`LastPassMs` keeps the old number for diagnostics).

## Status and fallbacks

Every downgrade is visible (Ctrl+I line, Ctrl+Alt+D, Config status); none is log-only. Strings (FallbackCatalog ids):

| Id | Text | When |
|---|---|---|
| `skeleton_lane` | `waiting: ...` / `no source frames: needs frame_analysis_store=on` | the lane cannot run yet |
| `skeleton_settings` | invalid key list | a `[vpv.skeleton]` value was not valid (default kept) |
| `skeleton_queue` | `record history: queue not yet wired (...); floors in use` | the render-ahead depth and/or lane lead have no feed yet (record histories at their floors) |
| `skeleton_queue_starve` | `queue starve: lane lead N (was M), K fall(s); look-ahead products reduced: ...` | the live lane lead is below the best it had since the lane was built (releases when the queue recovers) |
| `skeleton_lane_lead` | `lane lead capped at N frame(s) (queue holds M; ring slot budget)` (and the render-ahead form) | the fed lane lead / render-ahead depth exceeds the ring-slot budget shared by R + L |
| `skeleton_regulator` | `regulator input: observe only, slack derived from the Begin..AfterRender span (includes waits); render-only time not measured, shedding off` | no host-measured render-only span has been given (`NoteRenderOnlyMs`); the regulator is not fed |
| `skeleton_vram_known` | `VRAM not yet declared to the governor (known gaps): temporal detail, ...` | standing while the lane runs: users that hold video memory and declare none |
| `skeleton_vram_users` | `VRAM not declared to the governor: <modules> (its memory is not in the budget)` | a module that holds video memory called `VramUsers::MarkActive` but declared none of it (MV7 guard) |
| `skeleton_engine_feed` | `no vector engine for this renderer: the pair and field slots (P2m, P3) are not published; their readers fall back` | external consumers are declared (P2m / P3 are in the graph) but the renderer has no vector engine |
| `skeleton_scene_veto` | `vector cut veto off: <why>; vector pairs across a scene cut are not refused by the scene` | U7-accuracy Q5: the scene seam cannot reach this renderer's confirmed cuts (store off, more than one renderer, or the seam not bound); the "Skeleton scene:" status line shows the veto state, the delivery counters (late, more than one frame late) and the refusals of all renderers |
| `skeleton_scene_no_grid` | `scene cut law: <n> verdict(s) without the 32 x 18 cell grid (picture plane too small) used the v1 pair law` | U7 v2: a P4 record without the cell grid (plane under 32 x 18) is judged by the v1 pair law (ClassifyEvents); counted on "Skeleton scene:" with the vector pairs the veto passed before their frame's verdict (and how many of those went into a cut confirmed later) |
| `skeleton_history` | `quality pattern history capped at N frames (...)` | the rate or the queue asks for deeper record histories than the 255-slot rings allow |
| `skeleton_gpu_shadow` | `shadow: GPU products skipped (no GPU dispatcher, no GPU work)` | `analysis_lane = shadow` |
| `skeleton_gpu_device` | `GPU products: no render device (...)` | `analysis_lane = on` without a usable `pl_gpu` |
| `skeleton_gpu_live` | `live: waits for the Entrance phase (M2 P4)` | a dispatcher exists (live fills deferred) |
| `skeleton_gpu_gap` | `GPU lane work runs ahead of the present` | `skeleton_gpu_gap = after_render` |
| `skeleton_gpu_gap_off` | `GPU lane work off (skeleton_gpu_gap = off): the GPU products are not made ahead` | dispatcher exists, gap off |
| `skeleton_gpu_shed` | `VRAM shed: <products> lost the lane ring (not enough free video memory); made in the render only` | the tier plan refused a GPU product its ring (`GrantWhy::OverBudget`) |
| `skeleton_admission` | `competitive (latency 0): TD products N demanded by <TD / another consumer> not made (no slot work); the consumer runs without them` (games, TD off: `games (queue 1): TD products N demanded by another consumer not made (optional fill; games runs none); the consumer runs without them`) | `core/AdmissionTable.h` `Result::consumerDowngrade` is non-empty (S3A-COMP / S3A-GAMES, owner answers 2026-11-15 via lead 18; Admit has no production caller yet, 102b :489, so the wiring package syncs it) |
| `skeleton_gpu_memory` | `GPU products not made: private working memory N MiB exceeds the free video memory M MiB (WxH)` | the dispatcher's private working memory alone (below) is larger than the free video memory at a graph build |
| `skeleton_gpu_failed` | `dispatch failed N time(s): <LastError>` | the dispatcher's failure counter is non-zero |
| `skeleton_gpu_chroma` | `P10c declined: chroma needs the source ring (M2 P10)` | a dispatcher exists |
| `skeleton_gpu_light_pending` | `light level: pending (G6 not wired): the previous P12 frame was read as not made N time(s); the smoothing restarted` | P12's begin gate read a previous frame whose live fill is still pending for the Entrance phase as not made (`LightPrevStateOf`, counted); engaged from the first such read until G6 drives `RunDeferredLive` |
| `skeleton_gpu` (dispatcher) | `<refusal>: the product is unavailable (readers fall back)` | a product's textures could not be allocated |
| kernel entries | grain split storage (Compact -> Full / Full -> Compact), `region_stats_bands` ("P11 without bands"), `region_stats_display` / `light_level_display` ("display facts: defaults"), `light_level_frame` ("P12 frame-level"), `light_level_smoothing` | reported by `SkeletonGpuDispatcher::Fallbacks()` (includes every kernel's list) |

**Seal classes (B3 X1).** A product that declares a seal lag k adds one analysis status line (Ctrl+I, `AnalysisLane::StatusLines`): "Analysis seal <product> (seal lag k): a ahead, b live-filled, c late, d absent" with the resync rejections, the frames never finalised (a skipped render frame), the sealed-lead note ("late" = accepted at the final seal), the on-time-absent reads of its readers and the deterministic note when they apply; in competitive low latency or without a lane lead the lag runs at 0, one line says so and the Fallbacks entry `analysis_seal_lag_zero` names the products. No product of the catalog declares a lag today, so no line is shown (byte-identical status). See core/README.md "Seal lag".

**VRAM shed order (VramGovernor, one budget for all of VP's video memory):** over budget, users step down one level at a time. Rank: tier T2 first, then
T1, then T0; within a tier lossless steps before lossy ones; then the shed order; then the id. Skeleton products are lossless users (level 0 = ring + live
pool, level 1 = live pool only, "computed in the render"): within T0 the readers shed first (reverse topological), within T1/T2 the lowest ms saved per MB
first. So the GPU products shed P12 (T1) first, then P11, then P10 (T0, readers before the producer): each loses its lane ring and is made in the render only.
A tier plan that cannot fit even at every minimum says so (`Video memory: over budget even at minimum settings`).

**Private working memory (not in the declarations, so the governor does not plan it).** The dispatcher holds, outside the product textures: the tap ring
(3 x [tap + extended] R16 planes = 12 B/px) and the grain split's working textures, one set per Splitter (the lane form and the live form each own
one, because intermediates survive across gaps and a live fill must not clobber a lane job): Compact = rows + bands (32 B/px), Full = bands (16 B/px), plus the
block grid. `SkeletonGpuDispatcher::PrivateBytes` computes it analytically; each graph build adds it to the used video memory the governor sees, so the shed
order above acts on what is left. Figures at 3840x2160 (8.29 Mpx, B = 32), lane + live, tap ring included, product ring 2 + live 1:
Compact = 199 MB products + 532 MB working + 100 MB tap = about 0.83 GB; Full = 398 + 266 + 100 = about 0.76 GB (so, with two Splitters, Compact no
longer saves memory; its advantage returns only if the lane and live forms could share one working set). After the governor shed P10's lane ring
(live-only) the lane Splitter is never run, so only the live set stays: Compact about 0.37 GB, Full about 0.30 GB. If the private memory alone exceeds the
free video memory the GPU products are not wired at all (`skeleton_gpu_memory`; the lane's CPU products continue).

**Small frames (known limit).** The block-grid terms of P10 / P11 / P12 are declared at the 16 px upper bound (shift 4), but `RegionEvidence::BlockSizeFor`
is 8 px for frame heights of about 763 lines and below, so the kernels' layout (bw x bh at B = 8) is larger than the declaration and `ProductTextures` refuses it
(`layout does not match the declaration`, shown by the dispatcher's own entry). The lane jobs then decline (`Available(id)` gate) instead of failing every chunk,
and the readers keep their own computation. Lifting it needs a shift-3 declaration (a declaration and unit-version change owned by the product catalog).

## Tests

CPU only (no GPU): classes `SkeletonSettingsTests` (incl. `skeleton_gpu_gap` / `grain_split_storage` parsing and invalid-value problems),
`SkeletonModuleTests` (Off and Original construct no dispatcher and make no GPU call; shadow and "no render device" statuses), `SkeletonGpuStatusTexts`,
`SkeletonLaneTests`, `AnalysisLaneGpuHookTests` (lane deferral, `ReadOf`, `StepsFor`). Live queue feed and regulator input (`SkeletonModuleTests`):
`TheQueueFeedsEachMergeOnlyTheirOwnTerm` (three threads CAS-merging their terms), `TheLaneLeadIsTheQueueTheHostCollectedAheadAndIsShown` (0 and 255 cases),
`AQueueStarveIsShownAndRecovers`, `TheQueuePhaseIsInertWhenTheLaneIsOffOrOriginal`, `TheRegulatorGetsTheDerivedSlackEveryFrameAndSaysSo`,
`TheThreeFeedsTogetherWireTheWholeQueue`, `DeclaredVramUsersAreInThePlanTheLedgerAndTheGuard`, stage D: `ExternalCameraConsumersJoinTheLaneGraphAndStartTheEngine`,
`WithoutAnEngineTheFeedSaysSo`, `TheEngineFeedPublishesTheFieldSlotsWithTheFieldsOwnStamp`, `ASceneIsDerivedFromTwoP4Records`, `ASceneIsPublishedOnceAtTheSealAndServedFromTheStore`, `ASceneAlreadyInTheStoreIsNotComputedAgain`, `ASceneOfGivesTheSameAnswerWithTheStoreOffAndFillsALateRecord`, `ARealCutGivesTheSameAnswerFromTheStoreTheLiveFillAndWithTheStoreOff`, `ARegisteredButDisabledStoreCostsNothingAtTheSeal`, `ASealWithNoRecordToWriteIntoCountsItAndClassifiesNothing`.
GPU (libplacebo WARP unless `VP_TEST_GPU=hardware`): `SkeletonGpuDispatcherWarpTests` (1024 codes exact, extend == CPU, alloc == declaration, lane == live),
`LaneGpuGrainKernelWarpTests`, `LaneGpuRegionKernelWarpTests`, `LaneGpuLightKernelWarpTests`.

```
vstest.console.exe x64\Release\VideoProcessor-Test.dll /Logger:trx /TestCaseFilter:"ClassName~SkeletonModuleTestsNs"
vstest.console.exe x64\Release\VideoProcessor-Test.dll /Logger:trx /TestCaseFilter:"Name~Skeleton|Name~LaneGpu|Name~AnalysisLaneGpuHook"
```

Read the TRX summary line (vstest prints none for this DLL). A WARP test that needs a `pl_gpu` through `SkeletonModule` itself (dispatcher built from `GpuCreated`
with a real device, status lines of the engaged states) is not written yet: the fixture does not give a module a `pl_gpu`.

### Design goal, philosophy and decisions (Acquire)

Goal: every shared computation exists once per frame, owned by its unit, published into its skeleton spot; readers get it
instead of recomputing (no private copy, no private "does not fit" variant, no silent fallback). Provenance: transcript session
cf1d27fa-e9e0-4e7a-b3a8-9416d0edfd34 (see D:/codex/vp-handover/TRANSCRIPT-INDEX.md); times are given EST (UTC = EST + 5 h); decision log
refs/owner-decisions-2026-11-07.md (line numbers below).

- Get-or-compute-and-publish: reuse the shared predicate if already calculated for the frame, else the owner computes it and loads it
  into the skeleton spot. Source: owner, 2026-11-12 17:26 EST (22:26 UTC), decision log line 624 ("they reuse the shared skeleton
  predicates if they have already been calculated. if not the predicate that is generated is loaded into the skeleton spot as well").
  Implemented by `Acquire` + `RegisterOwnerFill` (order: lane slot -> memo spot -> the one owner fill).
- Recursive: prerequisites of a missing product are taken from the skeleton or published to their own spots on the way (an owner fill
  calls `Acquire`, not its upstream compute). Source: owner, 2026-11-13 13:34 EST (18:34 UTC), decision log line 640. Therefore the
  per-key re-entrancy guard, no lock across a fill, by-key cycle detection across threads (the closing request is `Reentrant`), and the
  tests NestedFillPublishesThePrerequisite, CycleOnOneThreadIsDetectedByKey, CycleAcrossThreadsIsDetectedNotDeadlocked,
  TwoWaitersOnOneInFlightKeyAreNotACycle, CycleWhereTheRefusedFillerDeclinesWakesTheOtherWaiter.
- Owner makes the variant: a variant a reader needs is declared by the owner and published under a canonical key; an undeclared axis is
  refused. Source: owner, 2026-11-12 17:31 EST, doc 124 A1/A1b / refs/126 s7 #2 (principles/skeleton-products.md rule 4).
- Visible fallbacks: an Unavailable Acquire engages the `skeleton acquire <product>` entry (Ctrl+I, Config status, Ctrl+Alt+D). Source:
  standing owner rule "no silent fallbacks" (memory vp-no-silent-fallbacks; 00-UNIVERSAL rule 5, doc 124 D1/D2).
- Compute-once is measured, not assumed: per-product counters (`AcquireCounters`: ownerFillCalls <= 1 per frame/variant). Source: owner,
  2026-11-13 13:36-13:38 EST, decision log lines 641-642.
- Pins: a result's pointers are valid while the reader holds `pin`; lane-slot pointers pin the buffers, not the ring-slot CONTENT
  (valid only while the pin is held; a reader must not keep the pointer past it). Design decision of B1 (lead 7 brief 130, rules 1-2).

## Why "skeleton first"

Every analysis product has one owner and one sealed form; this module gives the lane a place to run under the real hub, with the real seal and real source
frames, before any consumer depends on it. Consumers move onto the products one package at a time, each behind its own switch.

## Threading

Lifecycle and frame phases: render thread. The tap sink: the frame-analysis worker. Queue drops: the queue thread (a mutex-guarded list the render thread
drains). Status: a cache rebuilt on the render thread. Per-host state is found through `core/hub/HostSlots.h` (lock-free lookup); the seal hooks hold weak
references, so a released renderer's state can never be touched. All dispatcher calls are render thread.

* Look-ahead slot owner role (P11a-0, declaration only, no code; refs/110 s2.1; the S8 state anchor is `core/hub/HostState.h`): with TD on, P10 (+P11/P16) for frames in TD's window run in the S5 spare slot (lane == live bytes); with TD off today's AfterRender gap is unchanged; owner: P11a lane; trigger: TD on.

## Stale state and drops (audit notes)

* A renderer whose device creation throws never gets `GpuReleased`; a new renderer may then reuse its address. The tap keeps a generation per owner (bumped when
  the Host's store registration changes); module state records the generation it was built for and is rebuilt (lifecycle or the next frame) when it differs.
  The tap sink is registered again whenever it is missing.
* The seal hooks of a rebuilt state are appended to the seal again (a `FrameSeal` cannot drop them). The old hooks hold weak references to the discarded state
  and do nothing; the cost is a few idle closures per address reuse.
* Backlog-flush drops (`OnQueue(Drop)`): the call site passes the surviving sequence and the number of frames dropped before it, so the dropped sequences are
  taken as `[seq - n, seq)` (consecutive). That assumption is counted and shown (`dropped frame(s) were taken as consecutive sequences`); at most 16 per event
  are applied, the rest are counted as lost.
* A dispatcher is destroyed together with the lane bundle that points at it (the bundle is stopped first); a changed `pl_gpu`, `grain_split_storage` or
  `skeleton_gpu_gap` rebuilds the bundle at the next Begin.

**Downstream consumers (TEMPORAL DETAIL, docs 71 section Q5 and 72):** per-pair homography (P7/P9), the object layer (per-object motion), P8 per-block membership + confidence, and K4 guided residuals.

## GPU memory: scratch arena and product textures (folded in from `control/gpu_memory`, R2 M-e)

Former slot `control.gpu_memory` (order 935, draft manifest, not a pipeline slot; SA1: core + backend + TextureRestore adoption). Its two backend headers (`PlTexBackend.h`, `GpuProductTexBackend.h`) now live in this folder; the tests stay in `src/VP-V/tests/`.

### Purpose / why

One place that owns VP's shared GPU temporaries (doc 51 section 3). Per-render temporaries are requested per scope; scopes run one after another, so the arena keeps per texture shape only as many textures as the busiest scope needs (not the sum). Product textures (ring + live pool of a skeleton product) come from a declared layout whose bytes equal the product's `SizeRule`.

### Contract

- Core (pure C++14, no GPU): `src/VP-V/core/GpuAllocator.h` (TexFormat, TexShape, `PlanArena`, `ScratchArenaUser`, `ArenaGrantFor`, `ProductTextures`, `VramLedgerLines`) and `src/VP-V/core/ScratchArena.h` (`ScratchArena<Backend>`).
- Product-store backend: `GpuProductTexBackend.h` (this folder: the `ProductTextures` backend of the lane GPU products P10/P11/P12; creates product textures, host readback only where the format supports it, records why a create failed). The skeleton dispatcher also owns the small constant textures of those kernels (stand-ins, the light level LUT) through `IStaticTextures`: kernels never create textures.
- Owner-fill GPU device (R2, lead 12): `gpu/OwnerGpuDevice.h`, one per renderer with its memo (lane or no lane). It is the device side of THE sanctioned GPU context of non-view GPU owner fills (`core/SkeletonAcquire.h` `OwnerGpuContext`: `OwnerFillRequest::gpu`, set only for a non-view GPU fill, valid for the call): the render pl_gpu, its own pl_dispatch and texture creation through `GpuProductTexBackend.h`, every texture accounted against the fill's `reserveBytes` (refused above it, counted and worded). No fill captures a pl_gpu of its own (`PrivateTextureScanTests::OwnerFillsTakeNoPrivateGpu`). Textures handed back at the seal are destroyed at AfterRender; at GpuReleased the memo releases its GPU spots first, a dead device's are forgotten (counted).
- Backend: `PlTexBackend.h` (this folder, header-only, libplacebo: `pl_find_fmt` with fixed caps sampleable|storable, `pl_tex_create`/`pl_tex_destroy`).
- Governor: user `kUserScratchArena`, levels [plan(T2), plan(T1), plan(T0), 0] (equal levels dropped), tier T1, not lossless. `Residency::Transient` products are not ring products (no lane grant, no governor user); the arena user counts them.
- Determinism: the plan does not depend on request order; the k-th Acquire of a shape in a scope gets pool slot k; Acquire never allocates.
- Single render thread (another thread's Acquire returns null and is counted).

### Fallbacks (owner rule)

Acquire beyond capacity, for a tier the plan shed, outside a scope or off-thread returns a null handle. The consumer runs reduced/off for that frame; `ScratchArena::FrameDecision()` is the FallbackCatalog entry `scratch_arena` ("scratch memory short: <owner> reduced/off"), released by itself on the first frame without a shortage (recovery once a larger plan is reserved).

### Call sites for the hook layer (not wired here; zero Bill-file lines)

1. Renderer ownership: one `ScratchArena<PlTexBackend>` created with the libplacebo gpu next to the module objects in `VpvHostAccess::ImplState` (`src/VP-V/host/LvrHostAccess.inl`; reserve after each governor update: `ArenaGrantFor(requests, grant of kUserScratchArena)` then `PlanArena(requests, tier)` then `Reserve`). Requests come from `TextureRestore::ArenaRequests` (and later modules).
2. Per frame: `arena.BeginFrame()` at render start; after the frame `Sync(registry, arena.FrameDecision())` (FallbackCatalog) where `LvrHostAccess.inl` collects fallback entries.
3. Ctrl+Alt+D ledger: `VramLedgerLines(tierPlan, arena.Plan(), registry)` appended to the diagnostic history written in `LvrHostAccess.inl`.
4. `TextureRestore::Params::arena` receives the arena pointer where `EntrancePlanner.inl` builds the texture restore Params.

### How to build / test

Tests: `src/VP-V/tests/GpuAllocatorTests.cpp` (CPU: plan, order independence, determinism, exhaustion + recovery, tier shed, Transient residency, ProductTextures, layout bytes, per-tier VRAM report at 1080p/4K/8K, ledger) and `src/VP-V/tests/PrivateTextureScanTests.cpp` (static scan: no private `pl_tex_create` in repair/scaling modules outside the justified allow-list). WARP: TextureRestoreGpuTests arena tests.

### Audit-1 changes (SA1/SA2)

- Governor: two arena users. `kUserScratchArena` (tier T0, levels [plan(T0), 0]) and `kUserScratchArenaExtra` (tier T1, levels [plan(T2) - plan(T0), plan(T1) - plan(T0), 0]): pressure on the optional temporaries never takes the T0 ones. `AddScratchArenaUsers`, `ArenaGrantFor(requests, t0Grant, extraGrant)`.
- Scopes: a nested `BeginScope` is refused (returns false, counted, shown by `FrameDecision`; the outer scope is untouched); a caller closes only a scope it opened.
- Usage is counted per (owner, shape), up to that owner's admitted count, from that owner's slice of the pool: one owner cannot take another's textures.
- `ProductTextures::Allocate(node, decl, layout, dims, plan)` refuses (visibly, FallbackCatalog "product textures") when the layout's bytes do not equal the declaration's SizeRule, unless the declaration is a planning-only size (`ProductDecl::planningSize`, the chroma product P10c): then the governor uses the ACTUAL bytes (`TierInput::actual`) and the layout takes the real plane dims (`TexTerm::absW/absH`), never an assumed subsampling.
- The arena path destroys the private temporaries it replaces (TextureRestore half/tmp and the foreign trio, the grain Splitter's rows/bands/quiet).
