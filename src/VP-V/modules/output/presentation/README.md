# Presentation (`output.presentation`)

Unit: **output** | side: output | order: 270 | status: **built** | hook point: present

## Purpose / why

Swapchain, refresh, render-ahead (inside the delay budget), subtitle placement, transient confirmations (no always-on OSD).

## How the code works

Checked against the code at M2 step 18b (2026-10-25).

This module's VP code covers two things today:

- render-ahead: the de-judder's in-between pictures are queued straight after their frame;
- the display rate that render-ahead plans with when DXGI gives no frame statistics.

The renderer host and Bill's files do the rest: they create the swapchain, present, collect the statistics, switch the refresh rate, place subtitles and show the transient confirmations. Those parts are listed here only where this module calls them or is called from them.

### Public API

- `RenderAhead` (RenderAheadPolicy.h; pure, no clock):
  - chain shape: `SwapchainBuffers`, `MaxExtras` and `ChainDepthFor`. Without extras, or in low latency, the chain keeps 3 buffers and latency 2. Otherwise it has ceil(ratio) + 2 buffers (at most 6) and latency `kQueuedFrameLatency` 3.
  - lead and credit: `PlannedLead`, `CreditFrames`, `QueueCredit` and `CreditLatch`.
  - the delay-budget fit: `FitDelayBudget` -> `BudgetDecision`. The 6-argument form (P6 rest S1) takes the analysis floor (`floorFrames`) and a `FloorPolicy` (default `CreditWins` = today; `FloorWins`; `RaiseQueue`, the TD-on choice where the floor may lift the queue above the desired frames). `BudgetDecision` adds `floorFrames`, `floorCompetes`, `realTotalMs`, `queueFrames` and `raisedQueueFrames`; the 4-argument form is the floor-0 / `CreditWins` call.
  - the frame planner: `FrameInput` and `PlanFrame` -> `FramePlan` (slots, intervals, drops).
  - the present chain: `Schedule` (anchor L, closed or open loop, `NoteLate`, `Break`).
  - the gate (`dejudder_gate`): `ResolveGate`, `RefreshGateHolds`, `CostWindow`, `KnownCost`, `Gate` (the step-down / step-up ladder), `SustainedLateness`, `GateEpoch` and `LevelName`.
  - the Presenter API (M2 P6-4, interface first): `Presenter` owns the render-ahead state (chain, gate and its cost windows, epoch, drift lateness, credit latch, chain depth) with `Break`, `ResetGate`, `UpdateGate(now, PresenterGateFrame)` -> `PresenterGateResult` and `TakeMainInterval`. Since Phase 3 the renderer reaches the Presenter through the hub at R11 / R12 / R14 (section "Host seams" below); the present clusters themselves (the extras path and the gate log, which read `renderAheadPresenter.<field>` directly) still sit in the renderer and move onto the Presenter as one unit in Phase 4 / the re-graft, because the chain restarts and commits sit between the planner's own reads; the queue floor inputs are already fed through the S2 seam (below). P6 rest adds (S1) the analysis-floor inputs `analysisFloor` (atomic, frames; 0 = none), `floorPolicy` (default `CreditWins`) and `spareSlotMs` (atomic; the declared spare-slot GPU ms per source frame, `GateCosts::spareSlotMs`, added to the gate's average check only), `FitBudget` (FitDelayBudget with those inputs) and `FloorReport` (the visible line when floor and credit compete, shown as the `queue analysis floor` fallback; empty otherwise), `Active`, `Now`, `ClearBudget` / `UpdateBudget` -> `PresenterBudgetChange` / `ApplyBudgetVeto` and `ResolveTimers` (the GPU timers stay renderer objects passed in) with `TakeExtraTimerMode` / `NoteExtraTimerMode`; (S2) `BeginFrame`, `Commit(PresenterCommit, plannedIds)` for both commit sites and `PublishEstimatedLead`; (S4) `RestartChain` (the schedule's break only, not `Break(now)`); (S3) the present bookkeeping the de-judder extension reads (extra ids, main refreshes, ids swapchain, display rate, expected present, lead, counters, interval / shown-error diagnostics, open-loop counts) with `NoteIdsSwapchain`, `ClearPresentIds`, `NoteExtraPresent`, `NoteMainRefresh`, `NoteStatisticsPresent`, `NotePresentInterval`, `NoteObservation`. P6 rest seam rework (R2-8): `PresenterAfterPresent(Presenter&, AfterPresentFacts, IDXGISwapChain*)` -> `AfterPresentResult` (PresenterAfterPresent.h) is the module-side body of the AfterPresent seam (R12): the present block's render-ahead step (extras path: not queued ends the chain, queued raises the host's target lead - raise-only - and publishes the open-loop estimate; plain path: rendered and submitted ends the chain), then its own DXGI statistics read (`ReadPresentStatistics`, ObservePresent's mapping; refs/108 addendum: PresentSample R13 stays unwired) for the present bookkeeping (idempotent with the extras path's note). It does nothing in the Original pathway, whether the host's facts (`AfterPresentFacts::originalPathway`) or the Presenter's own fact (`Presenter::originalPathway`, PHASE1 `SetOriginalPathway`) says so. Wired by Phase 3 (section "Host seams" below): `PresenterExtension::OnAfterPresent` calls it from the one R12 dispatch. Retro gate F1 (the matched-rate plan) and F3 (the present-cluster move; two alias runs already went with Phase 3) stay deferred with the cluster move (refs/108 Q1=A).
- `OpenLoopDisplayRate` (OpenLoopDisplayRate.h):
  - `Select(Candidates, renderAhead, wholeHzLast)` -> `Choice`. The statistics' rate always wins. Without it, and only when render-ahead is on, the order is: the monitor's exact mode, then DWM (only if within 2 % of the mode), then the application's rate, then the vblank cadence, then the whole-hertz mode.
  - `VBlankCadence`: the median of `WaitForVBlank` intervals.
  - `VBlankGridRate`: a weighted fit of DWM vblank times that refines the planned rate.
  - `LateRefreshes` (QPC lateness in open loop) and `Changed`.
- Bill's files (read-only):
  - `AlphaPresentationTelemetry`: DXGI frame statistics -> `measuredDisplayHz`.
  - `DisplayRefreshRatePolicy`: mode selection and the switch decision. It reads no configuration itself.
  - `NativeStatsOverlayBitmap.h`: the Ctrl+I bitmap.

### Data flow

1. Settings apply: `render_ahead`, `render_ahead_queue_credit`, `render_ahead_utilisation` and `dejudder_gate` go into `RendererSettings`.
2. Per frame on the de-judder path (`LibplaceboVideoRenderer.cpp`):
   - `UpdateRenderAheadBudget(captureRateHz)` calls `FitDelayBudget(P_s, P_d, earlyUploadQueueTarget, credit on)`. If the lead does not fit, render-ahead is vetoed for this source, the frame takes the plain per-refresh path, and the `render-ahead` fallback is engaged.
   - `SelectDejudderDisplayRate` collects the `Candidates` and calls `Select`. The candidates are the statistics, `QueryDisplayConfig`, DWM, `SetRenderLoadDisplayRefreshRate`, `EnumDisplaySettings`, and a vblank sample (taken only when nothing else is known). With `queue_timing_fixes` on, an open-loop rate is refined by `VBlankGridRate`.
   - The gate picks a level from the measured costs.
   - `PlanFrame` lays A's extras on the vsync grid. The plan is committed to the `Schedule`, and `renderAheadCreditFrames` is published from `CreditLatch::CommitFrames`.
3. Back to the queue (`input.queue_timing`):
   - `PrefillTargetLocked` subtracts `renderAheadCreditFrames` (`CombineQueueTarget`).
   - `UpdateQueueDelayHold` counts the residual lead (`PlannedLead - credit x P_s`) as a fixed cost of the delay budget.
4. Swapchain: once a change of `ChainDepthFor` has settled, the VP-owned chain is re-created with the new buffer count and `SetMaximumFrameLatency` is called.

### Threading

- Everything above runs on the renderer's render loop thread (`m_renderThread`, `RenderLoop`). The planner, gate, schedule and telemetry state belong to that thread and take no locks.
- Atomics read from other threads:
  - `renderAheadCreditFrames`: read for the queue target, under `m_queueMutex`.
  - `renderLoadDisplayRefreshHz`: set by the host application.
  - `earlyUploadQueueTarget`.
- The vblank-cadence sample blocks the render thread for about 9 refreshes, at most once every 10 s. It runs only when no other rate source exists.

### Config keys the code reads

- VP Renderer profile sections (`ApplyDisplayRuleOverrides`):
  - `render_ahead` (on/off);
  - `render_ahead_queue_credit` (on/off);
  - `render_ahead_utilisation` (0.5-1.0, default 0.85);
  - `dejudder_gate` (auto | period | refresh; `RenderAhead::ResolveGate`).
- `queue_timing_fixes` is read here but owned by `input.queue_timing`. It selects the whole-Hz-last order and turns on the DWM grid refinement.
- The refresh switch keys (`[general] switch_refresh_rate` and the `[display_refresh_rate_override]` section) are read by the GUI (VideoProcessorDlg.cpp), not by this module's files.
- Analysis-floor controls (P6 rest S1; audit S2): no settings key; set by the TD/owner wiring, which has no production caller yet:
  - `Presenter::floorPolicy` - no settings key; default `CreditWins`; set by the TD/owner wiring `CreditWins` stays the default: it is a policy value and owner decision 1 (refs/101 row 14, contradiction 3) is still open; this package does not change it. `RaiseQueue` must be set together with
    `VpQueueTiming::VpFixedBudgetPolicy::SetRaiseQueueForAnalysis(true)` (and `Presenter::queueCapacity`); the test
    `TheTwoRaiseQueueSwitchesAgreeOnTheRaisedQueue` pins that both give the same raised queue, capped at the capacity.
  - `Presenter::queueCapacity` - no settings key; published with the floor by the VP queue target (`QueueTargetVp`, QueueTarget.inl) from the queue's capacity; 0 = not known: no cap.
  - `Presenter::spareSlotMs` - no settings key; default 0.0 (no spare-slot GPU work); set by the TD/owner wiring.
  - `Presenter::analysisFloor` - fed from `VpQueueRules::AnalysisFloorFrames` through the S2 `ResolveQueueTarget` seam (R19): the VP
    queue target's body (`QueueTargetVp`, QueueTarget.inl) publishes it, 0 renderer lines. No product declares a lead yet, so it is the
    look-ahead floor; the renderer's budget still calls `FitDelayBudget` without it until the present clusters move (above).

### Original pathway (PHASE 1 of the host seams plan, refs/107 s2.4 item 1; owner E3 2026-11-11)

- `RenderAhead::Presenter` carries the pathway fact (`originalPathway`, set by the host's settings seam `UpdatePipelineSlots` through `SetOriginalPathway(on, now)`): in the Original pathway `Break`, `ResetGate`, `UpdateGate` and `TakeMainInterval` return at once (`// VPV-GATED`; Bill's present path has no render-ahead: SyncInterval 1, no gate, no credit). Entering Original hands over ONCE (chain broken, credit returned, gate epoch reset), so no VP-V plan outlives the switch. Tests: `OriginalPathwayGateTests`, `PresenterApiTests`.

### Host seams (PHASE 3 of the host seams plan, refs/107 S4 / S5, refs/108; 2026-11-12)

The renderer reaches the Presenter through the hub only, at three approved seams, each ONE call in `LibplaceboVideoRenderer.cpp`, each skipped in the Original pathway by the host (`!pipelineSlots.OriginalPathway()`) and gated again by `Presenter::originalPathway` inside the module (`PresenterExtension`, registered in `HubBootstrap.cpp` before the skeleton module so that at R12 the Presenter's step runs before the skeleton's post-present spare, the host's own order):

- R11 `PlanPresent` (HA-R11-PlanPresent), at the entry of the host's render: `OnPlanPresent` starts the Presenter's frame (`BeginFrame`), consumes `mainInterval` (the holds the last plan left after its last extra, `std::exchange(..., 1)` so that a failed render consumes it too, bug hunt 05 L2) and answers `plan.interval = TakeMainInterval(pending)`; the host presents at that interval (both the VP-owned and the libplacebo swap chain) and reports it in its frame diagnostics. The host's `TakeRenderAheadMainInterval` helper and `renderAheadPendingMainInterval` are gone.
- R12 `AfterPresent` (HA-R12-AfterPresent; the B3-Z call at the end of the present block, now ONE tagged block): `OnAfterPresent` runs `PresenterAfterPresent` with the facts the host hands in `PresentContext` (the extras branch ran = `AfterLastExtra`, with `extrasSpentTime` telling whether an extra was presented; `NoExtras` is the B3-Z spare's name for the host's plain branch after a present and is `Plain` for the Presenter; `rendered` / `submitted`, `targetTimingKnown` + `hostTargetLeadMs`, `openLoop`, `now`) and reports `outcome.committed`, `outcome.estimatedLeadMs` and the raise-only lead (`outcome.raiseTargetLead` + `targetLeadMs`; the host applies it in one statement of the same block). It also records the frame's present end (`swapEndQpc`, `extrasSpentTime`) per host (`HostSlots`) for R14. The host's plain branch keeps `dejudderPredictedVsync = 0.0` and `BuildSigmaDeltaVectorsWithoutExtras` (P6 gate L1: not the Presenter's). `native` is not handed in yet, so `ReadPresentStatistics` / the bookkeeping do not run (behaviour-identical to the host's block); the P6 reporting follow-up fills `native` in that same block.
- R14 `ResolveTime(FramePresentEnd)` (HA-R14-ResolveTime), in the render loop's queue-timing read: after an extras frame the present end is the moment the MAIN present was done. Coordinator ruling D1 (2026-11-12): the host keeps Bill's `dejudderExtrasSpentTime ? dejudderMainDoneQpc : now` read (stamped in its main-presented callback) and hands it in as billQpc; the module keeps that value (not the earlier R12 swap end), so the timing is byte-identical to the base. Otherwise the host's clock stands. Cleared at R11 (a new frame) and at GpuReleased / Shutdown.
- R13 `PresentSample` stays UNWIRED (refs/108 addendum 2026-11-11 23:08; HA-R13 approved, no site).

Rule 25 (doc 91 A, a new module needs a justification): `PresenterExtension` is not a new module folder or a new owner of state. It is the hub adapter (`ISkeletonModule` "presenter") of this existing output/presentation module: it calls the existing `Presenter` / `PresenterAfterPresent` and its only state of its own is the per-host present-end fact for R14. It is kept apart from the skeleton module because the R12 order (the Presenter's step before the skeleton's spare) and the ownership of the render-ahead state belong to presentation, not to the skeleton; folding it into the skeleton would move presentation logic into control. Hub-level tests of the R12 merge (raise OR, the negative host lead, the presenter-before-skeleton order): `HookAmendmentTests`.

The Presenter itself still lives in the renderer (`Impl::renderAheadPresenter`) and travels in the R11 / R12 payloads (`PresentPlan::presenter`, `PresentContext::presenter`: an S8 transitional anchor); Phase 4 keys it by host. Site count: LVR.cpp 157 -> 156 (R11 + R14 added under their approval ids; the interval helper body and the two alias runs the present block read - committed / l1 / mainInterval, targetLeadMs / estimatedLeadMs / creditFrames - removed; the extras path and the gate log read `renderAheadPresenter.<field>` directly). Tests: `PresenterExtensionTests` (the three handlers as the hub calls them, Original / no-Presenter inertness, the present-end fact's life), `PresenterAfterPresentTests` (the step body against the frozen host block).

### What the user sees (fallbacks)

- Visible under "Fallbacks engaged", with a one-time notice: `render-ahead (off: its <lead> ms lead does not fit the <budget> ms delay budget; <reason>)`. It is released when the lead fits again or `render_ahead` is turned off.
- Log-only today (an ADR-0001 gap):
  - **open loop**: "Render-ahead: open loop, display rate ... from <source>", plus a DiagnosticHistory record;
  - the de-judder hold "timing not known: display rate";
  - render-ahead gate step-downs (fewer extras, then hold);
  - a refresh switch that kept another rate.
- `FallbackCatalog::Presentation` (id `presentation`) and `FallbackCatalog::RefreshRate` (src/VP-V/core/FallbackCatalog.h) already have the wording, but no host call site uses them. Their test file is not registered in the test project either. So the manifest's entry "Presentation: open loop (no display statistics)" is never produced yet.

### What is needed to lift the module

- `RenderAheadPolicy.h` needs only the C++ standard library.
- `OpenLoopDisplayRate.h` needs `DisplayRefreshRatePolicy.h` (`DisplayRefreshBounds`).
- The candidate reads (`QueryDisplayConfig`, DWM, `WaitForVBlank`), the present calls and the chain re-creation stay in the host.

### Test it standalone

Build x64 Release (the AGENTS.md command). Run tests single-threaded and read the TRX:

`vstest.console.exe x64\Release\VideoProcessor-Test.dll /Platform:x64 /Tests:<Class> /Logger:"trx;LogFileName=x.trx"`

- Render-ahead (src/VP-V/tests/suite/RenderAheadPolicyTests.cpp): `RenderAheadPlannerTests`, `RenderAheadJitterSimulationTests`, `RenderAheadScheduleTests`, `RenderAheadGateTests`, `RenderAheadSchedulerSimulationTests`, `RenderAheadLookaheadWalkTests`, `RenderAheadGapFillTests`, `RenderAheadLedTests`, `RenderAheadOpenLoopRateTests`, `RenderAheadGateFixTests`, `PresenterApiTests` (the Presenter against the pre-P6-4 renderer bodies), `PresenterRestApiTests` (the P6 rest methods against the r2/p6-4 renderer bodies), `PresenterFloorTests` (the analysis floor: the three policies, the cap at the desired queue, `FloorReport`, `spareSlotMs`), `PresenterAfterPresentTests` (the AfterPresent handler body against a frozen copy of the renderer's present block, its statistics read against a frozen copy of ObservePresent's mapping, the vsync-between-reads limit, the idempotent bookkeeping, the Original pathway, and the D2 check `ThePresenterServesTemporalDetailNeedsDoc91C67`).
- Budget: `RenderAheadDelayBudgetTests` (R6BaselineTests.cpp) and `DelayGate`.
- Bill's side: `AlphaPresentationTelemetryTests`, `DisplayRefreshRatePolicyTests`, `DisplayRefreshRateEstimatorTests`, `DisplayRefreshRateWindowTests` and `DisplayRateHoldTests`.
- `FallbackCatalogTests` (src/VP-V/tests/FallbackCatalogTests.cpp) checks the entry wording, but it is not in VideoProcessor-Test.vcxproj yet.

## Contract

- Input: final frame
- Output: display
- Geometry: display mode
- Delay share: render-ahead counted inside the fixed delay (FitDelayBudget veto + queue credit; the residual lead is a fixed cost in DelayBudget; constant total across rates not verified yet, PENDING-RA)
- Look-ahead: render-ahead

## Settings

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `dejudder_gate` | profile ([vprenderer.Default] and matching profiles) | enum | auto, period, refresh | auto | VP-V > Motion > Advanced > Render ahead: tuning | n/a (VP-only): unchanged by the Original pathway | Which time the de-judder's GPU budget gate counts per frame: auto = per source period with render_ahead, else per display refresh | same on all (not tiered) |
| `render_ahead` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Motion > Main > Render ahead (under test) | Original pathway sets `off` (ADR-0019) | Render-ahead (under test): the de-judder's extras are queued straight after their frame (no vblank waits) so the next frame starts rendering while they are shown; runs only inside the delay budget; owns presentation, either/or with Bill's present-every-vsync. status line: presentation: open loop: no display statistics, estimated rate | same on all (not tiered) |
| `render_ahead_queue_credit` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Motion > Advanced > Render ahead: tuning | n/a (VP-only): unchanged by the Original pathway | The queue target gives back the planned render-ahead lead so the total delay stays the same (lip sync) | same on all (not tiered) |
| `render_ahead_utilisation` | profile ([vprenderer.Default] and matching profiles) | float | 0.5 - 1.0 | 0.85 | VP-V > Motion > Advanced > Render ahead: tuning | n/a (VP-only): unchanged by the Original pathway | The GPU share of a source period the render-ahead gate budgets | same on all (not tiered) |
| `repeat_render_reuse` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Developer > Output reuse (developer) | Original pathway sets `off` (ADR-0019) | WP-24: a captured repeat (24p in 30, 30p in 60) is drawn from the rendered-picture cache with only the output stage; anything that changes the picture refuses it | same on all (not tiered) |


- Existing keys (checked 2026-10-25): `render_ahead`, `render_ahead_queue_credit`, `render_ahead_utilisation`, `dejudder_gate` (the render-ahead gate; was owned by no slot)
- Planned keys: (none)
- Tiers: not tiered

## Fallbacks

- "Fallbacks engaged" entry: Presentation: open loop (no display statistics) - NOT produced yet: open loop is log-only (FallbackCatalog::Presentation is unwired). Produced today: `render-ahead (off: ... does not fit the ... delay budget; ...)`.
- Behaviour: Window / iGPU panel (no DXGI frame statistics) -> render-ahead plans open loop on the best other rate source; render_ahead off -> the de-judder holds until a display rate is known.

## Net fingerprint / upstream

- Fingerprint: (none)
- Upstream modules: `output.dither`

## How to build / test

Build the solution via the shared build-slot runner (see AGENTS.md); tests single-threaded; GPU tests only on mains with `VP_TEST_ADAPTER=NVIDIA`.

Placeholder tests:
- (none yet)

Isolation tests (classes; see "Test it standalone"):
- PresentVsyncHistogramTests (CG-PVH), RenderAheadPlannerTests, RenderAheadScheduleTests, RenderAheadGateTests, RenderAheadOpenLoopRateTests, RenderAheadGateFixTests and the other RenderAhead* classes
- AlphaPresentationTelemetryTests

Contract tests:
- render-ahead fits the delay budget (RenderAheadDelayBudgetTests)

Chain tests:
- delay gate (`DelayGate`)

### What the Presenter serves for temporal detail (doc 91 C line 67; 67v2 s5.6, s10)

Checked in one place by `PresenterAfterPresentTests::ThePresenterServesTemporalDetailNeedsDoc91C67` (D2; 102 tab V5(b)).

Checked before the API is frozen; the API stays unfrozen until the TD design lead's milestones.

- Planner floor = the analysis frames needed: `Presenter::analysisFloor` (frames; from `VpQueueRules::AnalysisFloorFrames`, the declared lead + 2) goes into `FitBudget`, so the delay budget keeps the frames the precompute lane needs (67v2 s5.6: lane lead 3; s10: the anchor pass needs 3-4 frames).
- Who gives way when the floor and the render-ahead credit compete: `floorPolicy` is selectable (`CreditWins` default, `FloorWins`, `RaiseQueue` = the TD-on choice that lifts the queue above the desired frames, capped by `queueCapacity`); the competition is always visible (`FloorReport`, "queue analysis floor" fallback). The default is owner decision 1.
- 4-ahead design point: `RaiseQueue` with `queueCapacity` lets the queue hold the declared lead + 2 when the capacity allows; nothing in the Presenter caps the floor at 3.
- Spare GPU work for TD (the precompute / anchor-pass slot): `spareSlotMs` adds the declared spare-slot ms per source frame to the gate's average check only (extras are not shed first for it); no correction slot in v1.
- TD epoch key: `TdEpochState` (mode off/shadow/on + look-ahead depth, `TdEpochStateFor(temporal_detail)`) feeds `GateEpoch::SetTdKey` through `Presenter::SetTemporalDetail`, called from `ApplyVpvSettingsToImpl`; any change starts the gate again, off is key 0 (bit-identical).
- TD without render_ahead: `On` / `Active` / `ActivatesOn` / `SetTemporalDetailOn` run the Presenter and restart its epoch when render_ahead OR TD switches on (retro gate F2); TD off is today's rule.
- Verify-and-correct rounds and held-out next-frame checks: they run in the lane and the render, not in the Presenter. The Presenter neither renders nor presents (it decides and supplies the SyncInterval), so render and submit stay separable and a check of frame N+1 before its present is not foreclosed.
- Present-vs-vsync histogram (CG-PVH, built, 20 tests; the instrument that comes before release timing): `PresentVsyncHistogram.h`, fed from `PresenterExtension::OnAfterPresent` with the statistics `PresenterAfterPresent` already read (no second GetFrameStatistics; the one extra DXGI call is `GetLastPresentCount`, the id of the present just made). It logs `Presenter present-vs-vsync: ...` once per 10 s: hold bins k0/k1/k2/k3+ with k = the PresentRefreshCount delta between consecutive presents (exact, no T; a PresentCount jump books max(0, dP-dR) never shown in k0 and the rest as unresolved), the lead of the display time over the swap end in display periods (bins [0,1) [1,2) [2,3) [3,4) 4+, p1/p50/p99; a negative lead is counted and printed, in no bin) and the measured T (fd). T is derived from SyncQPCTime / SyncRefreshCount, never fixed. The feed needs `PresentContext::native`, filled by one tagged line in the existing R12 block (CG-PVH M1, droppable); without it the line says `no stats (... N without a swapchain ...)` and `not a pass`. With no statistics for another reason it says `no stats (hr=0x........)` and `not a pass`; on an Optimus laptop with VP on the discrete adapter this is expected. Log-only: nothing reaches a present. No setting. Tests: `PresentVsyncHistogramTests`.
- Release timing (matched rates, retro gate F1 / P6 rest S4, `P6-S4-MATCHED`): `MatchedRateReleaseMargin`, `MatchedRateInput`, `MatchedRatePlan`, `PlanMatchedRate`, `CommitMatchedRate`, and `AfterPresentFacts::matchedRatePlan` in `PresenterAfterPresent.h` (zero `LibplaceboVideoRenderer.cpp` TU growth; `render_ahead` off / Original pathway byte-identical). At matched rates (`maxExtras == 0`, e.g., 24/24, 50/50, 60/60) when the Presenter is active and not in the Original pathway, `PlanMatchedRate` anchors frame N on `Schedule` and plans frame N+1 at `plannedFirstVsync = currentFirstVsync + displayPeriod` (`SyncInterval = 1`, `extras = 0`), computes `releaseAt = plannedFirstVsync - displayPeriod + margin` (`margin = RenderAhead::kTolerance * displayPeriod`, derived from `kTolerance = 0.05` refreshes), and defines the B3-Z post-present spare-work slot size `postPresentSlotSeconds = max(0.0, releaseAt - now)`. `CommitMatchedRate` commits the plan to `Schedule`, and `PresenterAfterPresent` with `AfterPresentKind::Plain` and `f.matchedRatePlan == true` keeps the chain alive, raises `targetLeadMs`, and publishes open-loop `estimatedLeadMs` while still calling `Break` whenever uncommitted (`render_ahead` off) or `!rendered || !submitted`.

## Known issues / open items
- WP-24 captured-repeat render reuse (`repeat_render_reuse`, draft default off; Original pathway off): RepeatReuseGlue.h / RepeatReusePolicy.h / RepeatReuseAdapter.h / TemporalShaders.h / RepeatReuseRegistryKey.h here. It depends on motion.consumers' rendered-picture cache (DejudderRendered::Cache, RenderedWarp.h). Host call sites: docs/design/repeat-reuse-callsites.patch.

- Open loop, the display-rate hold, gate step-downs and a kept refresh rate are log-only (wire FallbackCatalog::Presentation / RefreshRate).
- The delay budget counts 2 swapchain frames while render-ahead's chain runs at latency 3 (PENDING-RA).
- FitDelayBudget judges against the frame-count target, not the delay budget's hold.

## Where the code lives (live file list)

Code location: **partly migrated**. The authoritative list is `live_files` in [MANIFEST.json](MANIFEST.json).

- `src/VP-V/modules/output/presentation/RenderAheadPolicy.h`
- `src/VP-V/modules/output/presentation/PresenterAfterPresent.h` (the R12 step body)
- `src/VP-V/modules/output/presentation/PresentVsyncHistogram.h` (the present-vs-vsync histogram: hold bins and lead from the R12 statistics; log-only)
- `src/VP-V/modules/output/presentation/PresenterExtension.h` / `.cpp` (the hub module: R11 / R12 / R14 handlers, Phase 3)
- `src/VideoProcessor-Lib/vprenderer/AlphaPresentationTelemetry.cpp`
- `src/VP-V/modules/output/presentation/OpenLoopDisplayRate.h`
- `src/VideoProcessor-Lib/DisplayRefreshRatePolicy.cpp`
- `src/VideoProcessor-Lib/vprenderer/NativeStatsOverlayBitmap.h`

Forwarding headers (old paths kept for Bill's files, the renderer host and RendererCaptureHarnessTests.cpp; removed at M2 step 0):

- `src/VideoProcessor-Lib/vprenderer/OpenLoopDisplayRate.h`
- `src/VideoProcessor-Lib/vprenderer/RenderAheadPolicy.h`

## Migration directive

Code moves into this folder only when this slot is touched (opportunistic until M1, a dedicated phase after M1, finished by M2). A move = `git mv` + project/include updates + this module's `live_files` + `docs/design/components-master.json` (regenerate with `python tools/check_module_manifests.py --write`) in the SAME commit, with the build, this module's tests and the chain-gate subset passing. Never leave a copy behind; one module per change; never during a release/deploy window. Update this README in the same commit as any slot change.

## Links

- Design: [VP-pipeline-final.md](../../../../../docs/design/VP-pipeline-final.md)
- Slot data: [slots.json](../../../../../docs/design/slots.json)
- Decisions: ADR-0003 in [docs/decisions](../../../../../docs/decisions/README.md)

<!-- vpv-settings-tests:begin (generated by tools/vpv_tests/seed_module_readmes.py) -->

## Settings

- Keys: `dejudder_gate`, `render_ahead`, `render_ahead_queue_credit`, `render_ahead_utilisation`, `repeat_render_reuse`.
- Tiers: not tiered.
- VP-V page, Output tab: individual settings with GPU cost marks (+/++/+++; no tier slider).
- Plain-language guide: [docs/settings/VP-settings-reference.md#8-output](../../../../../docs/settings/VP-settings-reference.md#8-output).
- Fallback entry ("Fallbacks engaged"): `presentation: open loop: no display statistics, estimated rate / de-judder held: display rate not known`.

## Tests

- Placeholder (byte-identity on/off, zero cost): n/a.
- Isolation (fixed inputs, expected outputs, cost): RenderAheadPolicy tests; AlphaPresentationTelemetry tests; PresenterExtensionTests (src/VP-V/modules/output/presentation/tests/, the seam handlers).
- Contract (formats, geometry, fallback entry): render-ahead at 24p fits 200 ms.
- Chain (total delay at the 4/3/2-frame budgets): delay gate.
- Combinations: pairwise / high-risk / random lines in `tests/vpv/` that set this slot's unit (`tools/run_combinations.ps1`); matrix: `docs/design/slot-test-matrix.md`.

<!-- vpv-settings-tests:end -->
