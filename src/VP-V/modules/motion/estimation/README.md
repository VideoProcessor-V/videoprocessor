# Motion estimation + vector store (`motion.estimation`)

Unit: **motion** | side: input | order: 50 | status: **built** | hook point: prepass

## Purpose / why

Estimate motion on the ORIGINAL frame (source raster, before re-base/repair) with the NVIDIA optical-flow engine (NVOF) seeding VP's matcher, with a time-based look-ahead, and keep ONE vectors-valid state that every consumer obeys (invalidated at cuts, drops, repeats, drift, resyncs).

## How the code works

Checked against the code 2026-10-25 (M2 pass). The estimator itself (`Dejudder::MotionWarp::Estimate` and its searches) is compiled from `src/VP-V/modules/motion/consumers/DejudderWarp.cpp`, with its class in `src/VP-V/modules/motion/vector_delivery/DejudderWarp.h`; the renderer host (`src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp`) owns every instance and wires the settings, the producer and the validity state.

### Public API

- `NvOpticalFlow::Engine` (`NvOpticalFlow.h/.cpp`): wraps NVIDIA's D3D11 optical-flow interface. `Open(device, context, w, h, preset, costs)` loads `nvofapi64.dll` from System32 at run time (nothing shipped; MIT headers in `3rdparty/nvidia-optical-flow`), needs API 5.0, opens a 4 x 4 grid, both directions, optional costs. `Run(from, to, fwd, bwd, fwdCost, bwdCost, result, continuous)` takes R8_UNORM inputs and writes R16G16_SINT S10.5 vectors and R8_UINT costs; `continuous` enables the engine's temporal hints. `LastError()` gives the reason for any failure (driver missing, API too old, no engine on this GPU / busy, init or execute failed, texture not accepted).
- `MotionAhead` (`MotionAhead.h`): the look-ahead depth policy. `AheadMs(configured)` = configured frames at the 60 Hz reference (4 = 66.7 ms); `DepthAt(configured, sourceHz, general)` turns that time into whole frames at the measured rate (24/25/30p 2, 50/60p 4, 120p 8, 240p 16 = `kMaxGeneralDepth`; an unmeasured rate or `general_rate_fixes: off` keeps the configured count). `Decide(...)` gives the depth and a `Reason` (`Active`, `ShallowQueue`, `NoFramesAhead`, `Off`, `Disabled`, `LowLatency`, `NoEngine`, `NoConsumer`); `QueueFramesFor`, `PendingJobsFor`.
- `MotionAhead::Producer` (`MotionAheadProducer.h/.cpp`): `Start(renderDevice, preset)`, `Stop`, `Submit(sequence, generation, luma, breakBefore)`, `SetSlot` (the P2 slot it publishes into), `Take(from, to)` / `Prune` / `StoreStats` (reads of that slot, for a standalone producer; the engine's consumers use `P2View`), `SetTargetSize`, `SetDepth`, `SetGeneralRates`, `Running`, `EngineReady`, `Error`, `GetStats`, `StoreStats`. Helpers: `HalfLuma8` (half-size 8-bit luma from P010/P210, v210, UYVY/HDYC, R12B, R12L, r210/R10b/R10l, BGRA/ARGB, else the source's sampler), `FlowGlobal` (whole-frame motion and a second layer from one field, in the matcher's D1 format), `FlowExtras` (cost weights and forward/backward error per block).
- `VectorStore<Payload>` (`VectorStore.h`): pairs `(from, to)` keyed under a continuity generation; `SetGeneration` clears, `Put` refuses a stale generation, `Get` counts hits/misses, `Prune`, `Plan`; bounded, oldest first out. Its one instantiation for the P2 product is `VpMotion::P2Slot` (`VectorProducts.h`, capacity 16, owned by `VectorEngineState::p2Slot`); the readers hold a `P2View` (`VectorEngineState::P2()`).
- `OpticalFlowTrust` (`OpticalFlowTrust.h`): pure CPU maths. `CostStatistics`/`CostWeights` (cost against the field's median and MAD), `FbError`/`FbWeights` (the engine's own forward/backward consistency), `Combine`, `GlobalUsable` (ambiguity < 0.9).
- `MotionValidity::State` / `ConsumerGate` (`MotionValidity.h`): one epoch counter moved by `Invalidate(Cause)` (11 causes: resync, queue reset, gap, cadence repeat, drift drop, smooth-motion mix, re-base change, source format change, seek, motion source change, settings change); `PairValid`, `NoteKept` (the drop safety net), `KeptPairValid`, `StreamGeneration` (moves only on resync, queue reset, seek, format change), `Consume` (what changed since the consumer last looked, and whether GPU resources must be released). Consumers bind derived state with `ConsumerGate::Bind` and check it before each use.
- Resync-driven mode (Q2, inert until the renderer binds it): `MotionValidity::State::Bind/Unbind/Driven`, `PairValidAt(a, b)` (adjacent and the Indicator stamps agree on full, continuity and settings[motion]), `StreamGenerationAt(seq)` (= `Drive::FullKey`), `OnSealedChange(change, fullCause, continuityCause)`. Bound, request-time resync / queue reset / seek / format-change invalidations are only counted (`DeferredToSeal()`), settings-like causes write `settings[motion]` for the first unsealed frame (`SettingsAdvances()`), and the epoch moves when the `motion-history` reader fires at the seal of the carrying frame; Gap and the other hole causes stay immediate. `MotionResyncReaders.h` (`VpMotionResync::RegisterOn(indicator, state, readers)`) registers `motion-history` (moves the epoch; `TakeHistory()` gives forget-all, forget-re-based-holders-only and release flags) and `vector-producer` (re-keys the engage generation to the full key and records the in-flight generation to drop, with no restart: `RestartsAvoided`, `InFlightDrops`; a continuity change only notes "skip spanning pairs"). `VectorStoreKey(indicator, seq)` (`VectorStore.h`) packs era, continuity and full counts into one collision-free-within-limits word. No private frame history was added: every validity answer is derived from the Indicator's `StampOf`. Tests: `tests/MotionValidityResyncTests.cpp`.
- `MotionEngineIdle::Keeper` (`MotionEngineIdle.h`): keeps the motion engine loaded and idle while hiccup repair (`interpolation_fill_gaps`) could need it; releases it under video memory pressure (allocation failure, or DXGI usage >= 95 % of budget) and keeps it again after 30 s with room under 85 %.
- Estimator entry points on `Dejudder::MotionWarp`: `Estimate(a, b, occlusionSlot, grainError)`, `SetExternalFlow(flow)` (a pair computed ahead), `OpticalFlowUsed`, `ExternalFlowUsed`, `GlobalFromEngine`, `OpticalFlowError`, `EngineInputSize`, `SearchHalvings`, `ForgetHistory`, `SetPictureArea`; outputs `Forward()`, `Backward()`, `Field()`, `FrameTrust()`, `Camera()`.

### Data flow

1. Render loop (queue walk, the `motionAheadFrames` hand-off in the host): once the producer runs and at least the depth is queued ahead ("engaged"), each queued source frame is handed to `Producer::Submit` once, with its luma source (it keeps the frame buffer alive), `MotionValidity::StreamGeneration()` and `breakBefore` (`DejudderPolicy::MotionAheadBreakBefore`: a capture gap, a film update, non-adjacent times or an untrusted DV pair).
2. Producer worker: `HalfLuma8` -> optional further halving to the matcher's engine size (`SetTargetSize`; any other size is skipped and nothing stored) -> upload to its own D3D11 device on the render adapter -> `Engine::Run` (preset Slow, both directions, costs) for each adjacent pair in the same generation -> read back -> `FlowGlobal` both directions + `FlowExtras` -> `P2Slot::Publish(previous, sequence, generation)` (the producer owns no store).
3. Render thread (`RunDejudderEstimate`): when `MotionValidity::PairValid(a, b, ...)` holds, `P2View::Find(a, b)` (the engine's P2 slot) -> `MotionWarp::SetExternalFlow`. `Estimate` then builds the half-size planes and pyramids (reusing A from the last pair's B), the picture area and the fade test, and:
   - an ahead pair of the right size goes straight into the engine output textures (no engine run), with its global motion and optional trust weights;
   - otherwise (a miss, no producer running, or `optical_flow: off`) the block searches run (the P2m path). SK-MV: the matcher opens NO optical-flow engine of its own; the producer is the one NVOF session per GPU. `MotionWarp::NoPairAhead()` says a pair was wanted and missing; a sustained run (longer than max(8, look-ahead depth + 4) estimates at the measured rate) or a sustained partial miss ratio (`NoPairTracker`) is the visible `motion` fallback entry (`FallbackCatalog::Motion`, `NoPairCause`).
   By default (seed mode) the engine's vectors stand in for the first sweep and the refinement follows; the engine's whole-frame motion replaces the global search when it is clear (`optical_flow_global`, `optical_flow_global_fallback`). Then consistency, quarter-pel, smoothing, verification, block split, frame trust and hysteresis produce `field`. At tall inputs (`dejudder_low_res`) an inner instance searches at half again and its results are scaled back.
4. Out: forward/backward block searches, the trusted `field` (+ sub-field), frame trust, camera, occlusion and grain-error textures, at the matcher's half size of the source (8 px blocks); `motion.vector_delivery` maps them to the consumers' geometry. The engine's whole-frame motion also feeds `source_resolution` auto's fast-pan switch and the motion intent.
5. Validity: `NoteKept` on every presented frame, and the host's `RequestMotionInvalidate(cause)` at resyncs, queue resets, re-base changes, settings and motion-source changes; consumers check `ConsumerGate` before using any vector-derived state.

### Threading

- Render thread: `MotionWarp::Estimate` (all GPU passes through libplacebo, plus the render-time engine on the same D3D11 immediate context after `pl_gpu_flush`), `Take`/`Prune`, the producer start/stop decision, `NoteKept`, `Consume`.
- Render loop (queue walk): `Submit` (takes the producer mutex briefly; never waits: beyond `PendingJobsFor(depth)` pending jobs the oldest is dropped). The render loop and the render pass (`RenderLocked`, `PlanProducer`) are the same OS thread; the producer's only other writer is the retirement path, after the render thread is joined. As hardening the loop still reaches the producer through one `std::atomic_load` copy per use (`CollectQueueAhead`, the walk's per-frame copy) and the writers publish it with `std::atomic_store` (`PublishProducer`) (P5a-rest; test `ProducerRaceTests`).
- Any thread: the renderer's queue events (Reset, LiveQueueReset, Gap, Discontinuity, FormatChange) reach `VectorEngineExtension::OnQueue`, which requests the invalidation of that host's engine (`VectorEngine::RequestInvalidationFor`, under the engine directory's leaf lock). GPU release: `OnLifecycle(GpuReleased)` stops that host's producer (`ReleaseProducerFor`).
- Producer worker thread: creates its own D3D11 device (so a start never stalls the render thread), runs the engine and the CPU extras; `HalfLuma8` splits rows over up to 4 short-lived threads for frames 512 lines and taller. Three consecutive failures stop it for the session (`Running()` false); exceptions are caught and counted.
- Locks: the producer's mutex (jobs, error, stats); the store's own mutex; `MotionValidity::State` is lock-free except the small kept-run mutex. `Invalidate` may be called from any thread.

### Config keys actually read

All are renderer-profile keys, read per profile section (`[vprenderer.<name>]`, the display rule's section) by the host's profile parser and copied into `Dejudder::Settings` by `DejudderMatcherSettings`:

- Motion source: `optical_flow` (on/off, default on), `optical_flow_global` (on), `optical_flow_global_fallback` (on), `optical_flow_cost_trust` (off), `optical_flow_fb_check` (off), `optical_flow_on_demand` (auto/on/off, default auto = off on every profile; `on` = standard mode, and low latency only with a queue ahead; competitive stays motion-free).
- Look-ahead: `motion_ahead_frames` (0..4; any value above 0 means 4, i.e. 66.7 ms; 0 = off). The producer also needs the de-judder running and no low-latency queue (`low_latency_path`, `input.queue_timing`).
- Search structure: `dejudder_search_range` (1..16), `dejudder_low_res` (off/search/all), `dejudder_global_prior`, `dejudder_global_two`, `dejudder_est_candidates`, `dejudder_est_qpel`, `dejudder_est_gate`, `dejudder_est_split`, `dejudder_est_split_sad`, `dejudder_est_lambda`, `dejudder_vector_smooth`, `dejudder_match_tolerance`, `dejudder_consistency_px`, `dejudder_texture_tolerance`, `dejudder_regional_hold`, `dejudder_cut_histogram`, `dejudder_fade_match`, `dejudder_fade_floor`, `dejudder_verify`, `dejudder_verify_share`.
- History and rates: `motion_history_fixes` (matcher history restarts, settings/motion-source invalidation, ahead breaks), `general_rate_fixes` (time-based depth, vote range, camera window).
- Scheduling: `dejudder_estimate_ahead` (estimate (B, C) during A's spare refresh; the schedule lives in `consumers/DejudderAhead.h`, so the key is listed by both slots).
- `motion_engine` (`auto`/`vp`/`smooth_motion`, `MotionConfig.h`, Bill's file; also read from `[vprenderer.motion]`): VP motion or libplacebo's smooth motion; with smooth motion no estimate runs.
- Code defaults, not config: the engine presets (producer Slow, render-time Medium), seed/candidate mode, the trust constants.
- `dejudder_est` is not a key (only the change-log label of the `dejudder_est_*` group). `motion_ahead_ms` is planned and read nowhere.

### User-visible fallbacks / notices

None of this module's downgrades engages a "Fallbacks engaged" entry today; all are log-only (an ADR-0001 gap):

- NVOF unavailable or failed at render time -> block searches: logged once per motion-source change ("De-judder motion: block searches (no engine) - <reason>"). The failure is latched for that matcher instance.
- Producer did not start, or stopped after three failures in a row -> render-time estimation: logged once ("Motion ahead: the producer did not start / stopped (<reason>)"); retried only when the settings stop and start wanting it again.
- Short queue / no frames ahead / low latency: the "Motion ahead: configured, queued ahead, depth (reason)" log line.
- Low video memory: the idle engine is released and recreated later (logged).
- Estimate failed: "De-judder: motion estimate failed" (first, then every 2400); the de-judder holds that frame.
- Vectors invalid: consumers use their no-motion form until a fresh contiguous pair ("motion invalidated (cause)" in the log). By design, not a fallback.
- `FallbackCatalog::Motion` (`src/VP-V/core/FallbackCatalog.h`, tested in `FallbackCatalogTests`) produces `motion: matcher only (optical flow failed: <error>)` and `motion: no optical-flow look-ahead (producer stopped: <error>)`, but the host does not call it yet (its hunk is in `docs/design/silent-fallbacks-callsites.patch`, not applied in this tree). The listed entry `Motion: matcher only (NVOF unavailable: <reason>)` is produced by no code.

### Dependencies to lift it

- Pure, CPU-only (C++ standard library): `MotionAhead.h` (needs `GeneralRate.h`), `VectorStore.h`, `OpticalFlowTrust.h`, `MotionValidity.h`, `MotionEngineIdle.h`.
- `NvOpticalFlow.*`: Windows, D3D11, ATL, the `3rdparty/nvidia-optical-flow` headers, an NVIDIA driver at run time.
- `MotionAheadProducer.*`: the above plus `AnalysisLumaSource.h` (VideoProcessor-Lib) and DXGI.
- The estimator: libplacebo (`pl_gpu`, D3D11 interop), `DejudderPolicy.h`, `DejudderWarp.h`, `GeneralScale`; it is one class with the consumers' warp, so it lifts with `motion.consumers` unless split.
- The host wiring (producer start/stop, submit, validity causes, settings) stays in the renderer until the M2 adapter.

### Test it standalone

- CPU: `VectorStoreTests`, `MotionAheadTests`, `MotionAheadSwitchTests`, `MotionAheadLumaTests`, `MotionAheadRgbLumaTests`, `OpticalFlowTrustTests` (all in `VectorStoreTests.cpp`), `MotionAheadMatrix` (`GeneralRateMatrixTests.cpp`), `MotionAheadBreakTests`, `MotionValidityTests`, `Hunt2MotionHistoryTests`, `H3TimingTests` (the idle keeper); `FallbackCatalogTests` (VP-V tests).
- GPU (NVIDIA, `VP_TEST_GPU=hardware`; otherwise they report and pass; run only when GPU tests are allowed): `NvOpticalFlowTests` (self-check, producer, extras); estimator regressions in `LibplaceboLutParserTests` and `BetaGpuTests`.

Run single-threaded:

`vstest.console.exe x64\Release\VideoProcessor-Test.dll /Platform:x64 /TestCaseFilter:"FullyQualifiedName~VectorStoreTests|FullyQualifiedName~MotionAhead|FullyQualifiedName~OpticalFlowTrustTests|FullyQualifiedName~MotionValidityTests|FullyQualifiedName~Hunt2MotionHistoryTests|FullyQualifiedName~H3TimingTests" /Logger:"trx;LogFileName=motion-estimation.trx"`

## Vector engine on demand

`VectorDemand.h` (header-only, pure, CPU-tested) decides when the Vector engine runs and which consumers it serves.
Synthesis consumers (dejudder extras, interpolator, hiccup repair, occlusion mask) keep their own policies and are never counted as served or unserved.

`Decide` rules, in order:

1. Not enabled: nothing (no status line). Slots off: "off (slot off)", nothing served or unserved.
2. No consumer wants vectors, or only synthesis consumers do: mode Off, idle.
3. Interlaced: no vectors, every wanting consumer is unserved (visible fallback).
4. libplacebo smooth motion: see the exception below.
5. Low latency with no frame ahead (queue capacity 0, e.g. a competitive queue): Backward pairs. Source statistics consumers (source monitor, intent) are served; source-field consumers (grain map, deband hold, detail pulse, entrance segment) and output dither are unserved ("needs a frame ahead").
6. Otherwise Forward (ForwardShallow in low latency with capacity of at least 1, e.g. a games queue that keeps one frame queued: it uses the frames its own queue already holds). Every wanting consumer is served; the estimate and producer run when anything is served. `EngageAhead(configured, capacity)` is max(1, min(configured, capacity)). Owner rule (2026-11-01): in low latency the vectors never ADD queue depth; they use only frames the mode already queues (nothing raises the queue target for the look-ahead).

`MotionAhead::Decide(..., backwardPairs)` gives depth 0 with reason BackwardPairs for the backward mode in low latency (engine available, consumer present); without the flag nothing changes.

DELIBERATE exception: while libplacebo smooth motion runs, source-domain analysis consumers (source field and source statistics) keep the VP vectors, and output-domain consumers (output dither) fall back visibly ("libplacebo smooth motion owns output"). This is analysis only: no VP interpolation or de-judder synthesis runs alongside smooth motion. Revert with `VectorDemand::kAnalysisUnderSmoothMotion = false`, which makes smooth motion exclusive (every consumer falls back visibly).

Fallback entries (`FallbackCatalog`): `vector_engine` (unserved consumers and why), `vector_engine_producer` (look-ahead stores nothing for this size), `vector_engine_global` (fast-pan / intent without whole-frame motion), `vector_engine_hook` (the K4 pre-estimate hook threw: those pairs estimated without camera guidance; M2 P5a-5).

## Optical-flow pairs on demand (W2-C5b)

- What: when the estimate finds no pair computed ahead (a look-ahead miss, or a hiccup gap pair the walk never computes), the look-ahead producer's ONE NVOF session computes that pair at render time while it is idle. No second session is opened and the producer is never started for it except by `optical_flow_on_demand=on` (below).
- Hook: two `VPV-HOOK W2-C5b` lines. At the renderer's queue dequeue, `MotionAhead::IssueOnDemandAtDequeue` (`OnDemandIssue.h`) only STAGES the accepted pair (A = the frame dequeued, B = `next`) under the queue mutex: atomics and copies, no cache, P2 or producer lock (stall fix, re-check MUST 3). After the queue block, `MotionAhead::PostStagedOnDemand` takes the staged pair with no renderer lock held. It never decodes: it peeks both frames' cached queued-capture luma and skips the pair (counted `uncached`) when either has none. The checks run cheapest first: producer running (engine off = zero work), the setting, not covered by the walk or already in P2, a consumer read a pair recently (`idleSkips`), both frames cached. The request is queued (`VectorEngine::IssueOnDemand` -> `RequestPair`), never computed.
- Fill: the estimate (`VectorEngineEstimate.inl`) claims the request for exactly its pair with `VectorEngine::OnDemandFill` before the block searches would run. A pair it serves is published as `VpMotion::Source::EngineAtRender`, shown as "optical-flow engine (computed on demand)" and noted as "engine on demand" (never as computed ahead).
- Budget: `OnDemand::RenderBudget` = source period - EWMA(measured render time) - 10% of the period; half the period until measured; 0 when the rate is unknown. The render sample is the dequeue-to-dequeue interval minus the dequeue wait and this cycle's on-demand wait.
- Four miss causes (the no-pair cause, Ctrl+I / Config status, the matcher stands in): `OnDemandLate` (not answered within the budget; abandoned, so the worker skips it before any GPU work; logged first and every 10th), `OnDemandNoBudget` (budget 0: nothing asked of the engine), `OnDemandUnavailable` (no producer, stopping, refused or failed), `OnDemandUncached` (not asked: a frame's luma was not cached at the dequeue, the usual case at depth 0 in low latency; the fill of exactly that pair reports it, never plain `Missing`).
- Setting `optical_flow_on_demand`: `auto` (default) = OFF on every profile - today's behaviour - until the owner decides from the W2-C5b measurement table (the candidate is "auto = on in standard mode"); `on` = in standard mode, and in low latency only with a queue ahead (`queueAheadCapacity >= 1`; ProducerPlan starts the producer there, look-ahead depth stays 0) - competitive (no queue ahead) stays motion-free; `off` = never asked. The renderer's PlanProducer hook block parses it on the render thread each frame (`ProducerInputs::onDemand`) and the engine publishes it for the dequeue hook.
- Measurement caveat (re-check MUST 2): `RenderSample` rejects a render interval longer than two source periods, so a loop running slower than real time (the CPU+GPU bench on a contended host) never adapts and keeps the half-period budget; the bench prints `budget_adapted` (0 = fixed half-period budget) per mode, and a table built from a 0 row does not test "period minus measured render".
- Follow-on (not built here; part of the long-pair item, doc 99 s12 conflict 11): there is no priority between the core pair, on-demand and the long pair. The agreed order is core pair > on-demand > long pair, and no long pair while an on-demand request is pending; the long-pair service (`SubmitLongPair`) has no such gate yet.
- Counters (`VectorEngine::OnDemandReads`): requests, served, fromSlot, late, unavailable, noBudget, gated (the C1 state gate, stubbed On until lane C1), issued, unclaimed, aheadCovered, gapServed, idleSkips, uncached, budgetMs, renderMs. Ctrl+I shows "on demand: issued N, served N, late N, no budget N, uncached N" on the de-judder's stats line while anything was issued or skipped (`OnDemandStatusSegment`).

## Vector engine ownership (M2 P5a)

The estimation-side state and decisions behind the renderer live in `VectorEngine` (`VectorEngine.h/.cpp`,
`VectorEngineState.h`): the vector-demand decision and its statistics service, the optical-flow producer's lifecycle
and look-ahead depth (`ProducerPlan.h`, pure and identity-tested against the old inline logic), the one vectors-valid
state with its counters, and the S0 shadow check. The renderer holds one `vectorEngine` member and reaches it at the
sites the code used to sit at; what the engine needs from the renderer arrives as plain values or through
`IVectorEngineHost` (adapter: `VectorEngineHost.h`). What moved, what is left in the renderer, the thread of every
member and the alias table: [HOOKS.md](HOOKS.md).

- Reserved in `IVectorEngine` (interface and contracts only, default "absent"): the P3r refinement stage (`refined_field`,
  U15 FieldRefine) and the async long-pair NVOF service `SubmitLongPair` with external hints. Fallback when absent: the
  consumer reads the P3 field / the matcher's seeded search, and the fallback is raised visibly (ids in the header).
  No BDOF/PROF offsets are stored.
- P5a-5: the estimate itself moved out of the renderer: the idle engine keeper (`EngineKeeper.inl`: warm-up estimate,
  video-memory budget) and the estimate (`VectorEngineEstimate.inl`: plane uploads, the matcher run, the estimate ahead),
  verbatim, as out-of-line members of the renderer's Impl that the renderer includes once; their state is
  `EstimateState.h` (`vectorEstimate`). The renderer keeps one declaration line per function and the alias block.
- K4 insertion point: `VectorEngine::Estimate` wraps the matcher's Estimate. A registered `IPreEstimateHook` (the camera
  link) gets `BeforeEstimate(ctx, sink)` right before (the sink is the matcher's `SetCameraGuidance`) and
  `AfterEstimate(pairSeq, EstimateOutcome)` right after, for the in-render estimate and the estimate ahead (never
  the warm-up). No hook (today; always with camera guidance off) = the matcher's Estimate only: nothing bound, no extra
  GPU work.
- `IVectorEngine` (`vpv.vector_engine.v1`) is implemented by `VectorEngine` from today's state: the matcher's live block
  field as the verified field, the validity epoch as the field era, the producer's whole-frame motion; everything the
  renderer does not keep today answers "absent" (HOOKS.md section 7). The hub module `VectorEngineExtension` answers the
  query with a directory: `EngineFor(host)` gives that renderer's engine.
- P5a-rest: the invalidation requests at Reset / ResetLiveQueue (UI thread) and at the dequeue (gap, file discontinuity,
  format change) are queue events (`RendererExtension::NotifyQueue`, R9) that `VectorEngineExtension::OnQueue` maps to
  the old causes and hands to the host's own `RequestMotionInvalidate` through the engine's invalidation sink
  (`VectorEngineHost.h` `InvalidateHost<Impl>`). The optical-flow producer stops at the renderer's GPU release
  (`OnLifecycle(GpuReleased)`, doc 30 F4 "fix C") instead of living until the renderer object goes. The look-ahead copy
  under the queue lock (item h) moved verbatim into `MotionAhead::CollectQueueAhead` (`MotionAheadWalk.h`), called
  from the render loop with the queue lock held as before (HOOKS.md section 1).
- No settings were added or changed by P5a (P5a-5 and P5a-rest included); defaults are untouched. With VP motion off and in Original
  the engine does nothing (its decision returns before any work, the producer plan wants nothing, no hook is bound).

## Cost visibility (MV7, SK-W)

* **VRAM.** The producer (`MotionAheadProducer::EnsureSize`) and the long-pair service (`EnsureSize`) declare their ring textures to the governor with
  `NvOpticalFlow::RingBytes(w, h, readback, hint)` through `VpSkeleton::VramUsers` (core/VramUsers.h) as `kUserNvofProducer` (fixed: counted, never shed) and withdraw
  them when the engine is released. The driver's own session memory is not visible to the application and is not counted. DejudderWarp's own optical-flow
  textures and engine (MV2) are NOT declared: that second NVOF session goes away with SK-MV, and `tools/check_shared_units.py` U22 holds it at its one site.
* **Time.** The producer times 1 pair in 8 (`PassTimers::Sampler`: the GPU idle first, then the engine's completion, on the worker's own device) and posts it to
  `PassTimers::Inbox::Motion()` ("motion: NVOF producer engine (idle to completion)"). The skeleton status shows it; the pass-timer readout needs the host drain
  (a Z3 call site, handed over). The long-pair service posts nothing yet (its `HintedEngine::Run` has no timed form).

## Camera fit as a vector consumer (SK-W stage D)

`VectorDemand::Consumer::CameraFit` (index 14, source-field domain, reads P2 and P3) is the camera fit's demand. It is never set from the renderer's
settings: `IVectorEngine::SetCameraFitWanted(true)` (called by the skeleton module when an external consumer reads a camera product) makes `VectorEngine::UpdateVectorEngine`
add it to the decision, so declaring P7 starts the producer and the render-time estimate like any source-field consumer. The catalog row sits with
"camera measurement" (Motion unit, order 26). docs/design/product-graph.md's generated region must be regenerated after the first build
(`VP_WRITE_PRODUCT_GRAPH_DOC=1`, `ProductCatalogTests.GeneratedDocRegionMatchesTheCatalog`).

## Single NVOF source (SK-MV, doc 83 MV1-MV3; owner decision 2026-11-08)

* **One session.** `MotionAhead::Producer` is the only `NvOpticalFlow::Engine` per GPU. `Dejudder::MotionWarp::OpticalFlowSearch` takes the pair the host read from the P2 slot (`SetExternalFlow`) and nothing else; its own engine, its input/cost textures and the `opticalFlowPreset` / `opticalFlowGlobalReadback` paths are gone (the two settings fields remain for the tests and do nothing). No pair for an estimate = the block searches (P2m), counted (`NoPairAhead`) and shown when the miss is sustained: a run longer than max(8, look-ahead depth + 4) estimates at the measured rate, or at least half of a window of four such thresholds (`NoPairTracker`; the entry stays engaged while it holds) - `motion: matcher only (no optical-flow pair computed ahead: <reason>)`, with the cause (producer not running + its real error, size mismatch, missing); motion_ahead_frames 0 / the low-latency path is informational only. **One-time output change** (VP motion on, optical flow on, no producer pair): the render-time NVOF seed (preset medium, GPU luma) is replaced by the matcher; with a producer pair the output is unchanged. Original / VP-motion-off are untouched. Before/after: `tests/MotionUnificationBenchTests.cpp` + `tools/eval/motion_bench/mv_compare.py`.
* **Products.** P2 = `P2Slot` (the producer publishes, consumers read a `P2View`). P3 (and which of P2 / P2m fed it: `Source::EngineAhead` / `Matcher`) = the motion segment's `MotionShadowField`, published after each estimate with the matcher's field, frame-trust, sub-field and camera textures (valid until the next estimate Retracts them). The skeleton lane's slot headers for the same pairs come from `IVectorEngine` (SK-W `FeedEngine`).
* **Why the payload is not in a skeleton GPU product (checked against integ: `LaneGpuProducts.h` `IProductKernel` / `IStaticTextures`, `GpuProductTexBackend.h`, `ProductTexLayout::MatchesDecl`).** GPU textures can live in lane products, but only as ring / live textures filled by a kernel on the skeleton's own dispatcher, in a layout that must equal the declaration. P3 is declared rgba32f per 8x8 source cell (16 B) and P2 as 10 B per cell of CPU flow, while the matcher's field is rgba16f per 16x16 block and the pair is a shared CPU `Flow`; using the products would mean new copy kernels, a second VRAM copy of every field per ring slot and re-declared sizes (catalog and governor tests). The lane is also off by default, while the de-judder's consumers must work without it. So the payload stays here, keyed by the same pair and epoch as the lane slot header, and the lane slots carry the headers (SK-W `FeedEngine`). Revisit when a copy kernel for P3 is wanted.
* **No-pair cause and when it shows.** `FallbackCatalog::Motion` takes a `NoPairCause`: `Deliberate` (motion_ahead_frames 0, the low-latency path: informational, logged in the source line, never an engaged fallback), `ProducerNotRunning` (with the producer's real start / stop error, e.g. nvofapi missing), `SizeMismatch` (a pair arrived at another size: `MotionWarp::PairSizeMismatch`) and `Missing`. It engages only when `NoPairTracker` (VectorProducts.h) says the miss is sustained: a run longer than max(8, look-ahead depth + 4) estimates at the measured rate, or at least half of a window of four such thresholds (so 7 misses in 8 show too).
* **MV1 reader switch rides P5c.** M2 P5b publishes no field / trust / sub-field interface; the warp, the interpolator and the live-field bookkeeping belong to P5c. `EstimateState::LiveFields()` / `SnapshotFields()` are the VP-side view of today's `dejudder->Field/FrameTrust/SubField/Camera` and the `Snap*` copies; the LVR reads stay as they are (byte-identical) until P5c. The motion segment's `MotionShadowField` publishes the LIVE set only; the Snap* textures are not published.
* **Warm engine (owner MUST KEEP).** The de-judder reads the SHARED engine, so the engine stays warm whenever the de-judder is enabled: `ProducerPlan::DepthInput::dejudderStanding` (= the matcher exists and optical flow is on) makes it a standing consumer even while it is not estimating, so frames keep flowing to the producer and a transient finds the pair of its first estimate already made (no warm-up gap). Test: `ProducerPlanTests::AnEnabledIdleDejudderIsAStandingConsumerAndHasAPairOnTheFirstTransientFrame`. The engine's rings are a FIXED T0 governor user (`VramUsers::DeclareFixed`): lower tiers are shed first, this one never, and a shortfall is a status line (`NvofOneEngineGuardTests::TheStandingEngineDemandIsNeverShedBeforeLowerTiersAndShortfallIsVisible`). Cost: the producer works at idle (about depth pairs ahead); the steady-state ms / NVOF occupancy per mode come from `MotionUnificationBenchTests::SteadyStateCostPerMode`. The pulldown lock - the common source of an IneligibleCadence -> Active switch (the source rate changes from the signal's to the film's at the lock frame, and `DejudderPolicy::Decide` is stateless, so the first possible Active IS the lock frame) - is NOT cold: lock needs `Detector::FramesToLock` (max(3 cycles, 2 s) = 120 signal frames at 24p-in-60 and 30p-in-60) and the producer's first pair needs about one NVOF latency after the engine starts, so the host also keeps the engine standing while a film cadence is being ACQUIRED (`PulldownDetector::Acquiring`: not locked, the last three cycles periodic for the shortest period with a new and a repeated frame per cycle; `DejudderPolicy::CanEngageOrAcquiring`, only for IneligibleCadence). Isolated repeats, hiccups and a frozen picture never start it. Tests: `ACadenceBeingAcquiredHasValidPairsBeforeThePulldownLockFrame`, `SporadicRepeatsOnVideoAndAFrozenPictureNeverStartTheStandingEngine`. A direct switch with NO cadence being acquired (a settings change, a display-rate switch) is cold for a few frames, below the sustained threshold, by design (`ADirectIneligibleCadenceToActiveSwitchWithoutAnAcquiringCadenceIsColdForAFewFramesBelowTheSustainedThreshold`).
* **Long pair (MV4).** Catalogued as a SERVICE product (`ProductCatalog.h` `ServiceProductRows()`: token `long_pair_field`, tier T2, VRAM user `kUserNvofProducer` (declared by `LongPairService::EnsureSize`), pass-timer row `PassTimers::Rows::kLongPairNvof` / `kLongPairSeeded` (posted by `Process`), absence entry `vector_engine_long_pair`). It has no per-frame registry id on purpose (a GOP-distance, asynchronous pair: an id would move `kSkeletonProductEnd` and every per-frame product's live-fill rule). Still unwired.
* **Pass-through shim (TEMPORARY until P5c): one source for the renderer's motion reads.** With an optional `Dejudder::IFieldSource` bound (RunDejudderEstimate binds `EstimateState`), `Dejudder::MotionWarp::Field()`, `FrameTrust()`, `SubField()` and `GrainError()` all answer from ONE `IFieldSource::Set`: the motion segment's published live set of the last estimated pair (`MotionSegment::PeekFrom`, no use counted; `MotionShadowField` now carries the pair's grain map too), so the field and the grain map always come from the same pair id (from, to). While the epoch is current and the segment is not retracted; otherwise (unbound: every test, the Original pathway; retracted; stale; nothing published) the members, byte-identical. `SnapField()` / `SnapFrameTrust()` / `SnapSubField()` (and the inputs of `LookAheadTrust()`) answer from the shared view CAPTURED when `SnapshotForWarp` completed (`EstimateState::CaptureSnapshot`: the snapshot textures with the live pair's id), under a snapshot LEASE (SK-W LaneLease pattern): the matcher's `SnapshotGeneration()` is process-unique and non-zero for complete copies and 0 while they are replaced or failed; the view holds the generation it captured, so the snapshot stays that pair while the live view advances. A read after the lease was lost (the copies replaced or invalidated) returns the matcher's own copy as before AND is counted (`SnapshotLeaseLostReads`) and shown as the `motion snapshot` fallback entry (`FallbackCatalog::SnapshotLeaseNotes`, held 5 s, synced at each estimate); a read before any capture is the member without a loss. A fresh binding (a recreated matcher) resets the capture. SCOPE, stated plainly: the one-source rule covers exactly `Field` / `FrameTrust` / `SubField` / `GrainError` and `SnapField` / `SnapFrameTrust` / `SnapSubField` (plus `LookAheadTrust`'s input). `Camera` / `SnapCamera`, the occlusion and pixel masks (`Occlusion`, `PixelMask`) and `Forward` / `Backward` / `GlobalVector` stay the matcher's members until P5c; they come from the same pair, so this is not wrong, only not unified. Zero LVR lines changed. Tests: `FieldSourceShimTests` (pointer identity bound / unbound / view over a whole sequence, a retraction and a stale epoch; byte-identical field and warp output; Field/GrainError/FrameTrust/SubField from one pair id; the snapshot fixed while the live view advances; lost lease visible; unbound byte-identical) and `FallbackCatalogTests`.
* **TemporalDetail on the shared views (MV5).** `TemporalDetail::SharedMotionSource` (repair/temporal_detail/SharedMotionSource.h) implements TD's `IMotionSource` over the engine's `P2View`: Forward(seq) / Backward(seq) are the pair (seq-1, seq)'s forward / backward vectors in source pixels (cell = 4 producer pixels scaled to the source), trust = the de-judder's engine-trust weighting per cell (block cost weight `Flow::costWeight` - cost against the pair's own median and spread - times the forward/backward consistency weight from `Flow::fbError`, `OpticalFlowTrust::FallOff` from the matcher's consistency limit, `SetConsistencyPixels`, to twice it; backward = the same maths on the backward fields; in [0, 1]), validity through `MotionValidity::PairValid`. A missing, stale or unfit pair answers ABSENT, counted by kind, and a sustained run (the `NoPairTracker` rule: max(8, look-ahead depth + 4) answers in a row at the measured rate, `SetDepth`, or half of a window of four of them) is the visible `td motion` entry. P3 (GPU) has no CPU form, so only P2 is read. TD itself is unchanged; no live call site yet. Tests: `SharedMotionSourceTests`.
* **Hiccup gap seed.** A fill pair across a dropped-frame gap starts D1 from the last valid shared pair (`GapSeed::Make`, `MotionWarp::SetSearchSeed`): that pair's whole-frame motion scaled by the periods the gap spans, only when the pair ended at the gap's first frame and the vectors-valid state moved for the gap alone (cause Gap, one epoch step), the motion is unambiguous and the gap is at most 16 periods. A prior only (every block's own match decides); anything else gives no seed and the estimate runs exactly as before (counters `motionGapSeeded` / `motionGapUnseeded`). No standing cost. Tests: `GapSeedTests` (the rules; seeded error <= unseeded on a pan with one dropped frame; an invalid seed is byte-identical). The seed belongs to the instance that SEARCHES: at lowRes (a 4K-class input) `MotionWarp::LowResSearch` forwards it to the half-size inner like the pair computed ahead and reports the inner's use, and the host counts `seeded` from `SearchSeedUsed()` (what happened), not from what was handed over (an engine global or the camera model wins over the seed). Tests: `GapSeedTests` (lowRes seed reaches the inner; a wrong seed - the pan reversed during the hiccup - is bounded by unseeded + epsilon, else the seed must be rejected). SAD-vs-zero rejection (pre-approved): before D1 takes the seed, `MotionWarp::GapSeedHolds` sums the absolute difference of a sampled grid of interior half-size blocks (windows inside the picture) at the zero vector and at the seed, both directions, and `GapSeed::Beats` accepts it only when each direction leaves under `kMaxSadVsZero` (0.25) of the zero mismatch; otherwise the seed is dropped and the unseeded global search runs (output byte-identical to no seed; `SearchSeedUsed()` false). Cost: one single-group pass and a 1x1 readback, only on a pair that carries a seed. The 1x1 download is SYNCHRONOUS: it stalls the render thread on a hiccup fill pair that carries a seed (async readback later). A rejected seed is counted apart (`motionGapRejected`, not `motionGapUnseeded`) and logged ("gap seed rejected", the first and every 10th); `MotionWarp::SearchSeedRejected()` reports it.
* **Motion record publish.** The statistics service writes the shared engine's whole-frame motion of the pair into the frame-analysis record's motion group (`FrameAnalysis::Store::PublishMotion`, `MotionRecordPublish.h`): source px per frame, under the pair's later frame, `source = EngineAhead`. Absent (vectors-valid false, zeros) when the P5a vectors-valid state does not hold the pair, there is no engine pair, or the global is ambiguous (the threshold the other global consumers use); never a stale value. Additive: no consumer reads the motion group today, the Original pathway has no store, and no key is added. Tests: `MotionRecordPublishTests`.
* **FlowOf over P2.** `IVectorEngine::FlowOf(seq)` serves the NVOF pair (seq - 1, seq) from the P2 slot as a CPU view (forward vectors in source px, block = 4 engine px; scale = source width / engine width, never a constant). False, with the view cleared and the reason counted (`VectorEngine::FlowReads()`, one `Vector engine: flow reads ...` log line next to the pairs line), when there is no producer / low latency, no such pair (not computed, pruned, an older generation), the vectors-valid state does not hold the pair, or the source size is not known yet. The shared pair is copied out of the slot before any Prune and held as a lease until the next call, so a reader never sees freed or stale data. `FlowIsCpuResident()` stays false: the camera link only calls FlowOf when it is true, so flipping it is the consumer-visible step. The view also carries the producer pair at its NATIVE grid and full precision: `FlowView::rawForward / rawBackward / forwardCost / backwardCost` point at the original P2 payload (no copy, kept alive by the lease), with `gridW/gridH`, `engineW/engineH`, `cellEnginePx` (4), `rawUnitsPerEnginePx` (32, S10.5) and `enginePxToSource`; the float `x / y` planes are those values in source px. Tests: `FlowOfTests` (bit-for-bit against the slot payload).
* **Runtime guard.** `NvOpticalFlow::Sessions` counts open `Engine` / `HintedEngine` sessions per GPU (adapter LUID); a second Engine on a GPU is a counted violation, logged by `VectorEngine::PlanProducer`. `NvofOneEngineGuardTests` pins it. The long-pair `HintedEngine` is counted apart (a governor decision, unwired).

## Contract

- Input: original frame luma at the delivered source size (before re-base/repair); queued next frames for the look-ahead
- Output: forward/backward block vectors, trusted field and frame trust at the matcher's half size of the source (8 px blocks; a further half inside at tall inputs), the engine's whole-frame motion, and the validity state
- Geometry: source raster; consumers map through motion.vector_delivery
- Delay share: 0 extra frames: motion ahead uses frames already queued (66.7 ms of look-ahead as whole frames at the source rate)
- Look-ahead: `motion_ahead_frames` (time-based depth; a short queue gives fewer pairs ahead, the rest is estimated at render time)

## Settings

Every key the estimation side reads (the host parses them per profile and hands them over as plain values; P5a added or changed none). Defaults from the defaults golden; type, range, placement and Original from the generated table in [control/config/README.md](../../control/config/README.md). `general_rate_fixes` is read here too but is documented with its general owner (it is not motion-only); `motion_ahead_ms` is planned and read nowhere.

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `optical_flow` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced | Original pathway forces off | `vector_engine` (unserved consumers), `vector producer` (producer recovering / stopped), `motion look-ahead` (hand-off failures); status line "Vector engine" | Motion tier presets: Classic off, Low off, Mid on, Upper on |
| `optical_flow_global` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `optical_flow_global_fallback` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `optical_flow_cost_trust` | profile (`vprenderer.<profile>`, input group) | bool | on, off | off | VP-V > Proposed retirement | not forced; unused while the Original pathway runs no VP motion estimate | none of its own (retirement candidate B) | same on all |
| `optical_flow_fb_check` | profile (`vprenderer.<profile>`, input group) | bool | on, off | off | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `optical_flow_on_demand` | profile (`vprenderer.<profile>`, input group) | enum | auto, on, off | auto | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | `vector_engine` (render-time pairs on the producer's session) | same on all |
| `motion_ahead_frames` | profile (`vprenderer.<profile>`, input group) | int | 0, 1, 2, 3, 4 (above 0: the time-based depth at the content rate; 0 = none ahead) | 4 | VP-V > Advanced | Original pathway forces 0 | `vector_engine_producer` (look-ahead stores nothing for this size), `motion look-ahead`; "Motion ahead:" log | Motion tier presets: Classic 0, Low 0, Mid 4, Upper 4 |
| `vector_demand` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced; VP-V page > Motion (toggle) | Original pathway forces off | `vector_engine`, `vector_engine_producer`, `vector_engine_global`, `vector producer` (all released when off) | same on all |
| `motion_history_fixes` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Proposed retirement | Original pathway forces off | none of its own (retirement candidate A) | same on all |
| `dejudder_estimate_ahead` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced; VP-V page > Motion (toggle) | Original pathway forces off | none of its own (the estimate ahead falls back to the render-time estimate) | same on all |
| `motion_engine` | profile (`vprenderer.<profile>`, motion group) | enum | auto, vp, smooth_motion | auto | Motion > Profile details | not forced (either/or: VP motion or libplacebo smooth motion) | smooth motion owns output: output-domain vector consumers fall back visibly ("libplacebo smooth motion owns output") | same on all |
| `dejudder_search_range` | profile (`vprenderer.<profile>`, input group) | int | 1 .. 16 | 8 | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_low_res` | profile (`vprenderer.<profile>`, input group) | enum | off, search, all | all | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_global_prior` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_global_two` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_est_candidates` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_est_qpel` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | Motion tier presets: Classic off, Low on, Mid on, Upper on |
| `dejudder_est_gate` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_est_split` | profile (`vprenderer.<profile>`, input group) | bool | on, off | off | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | Motion tier presets: Low off, Mid off, Upper on |
| `dejudder_est_split_sad` | profile (`vprenderer.<profile>`, input group) | float | 0.0 .. 16.0 | 0 | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_est_lambda` | profile (`vprenderer.<profile>`, input group) | float | 0.0 .. 8.0 | 0.5 | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_vector_smooth` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_match_tolerance` | profile (`vprenderer.<profile>`, input group) | float | 0.5 .. 16.0 | 4.5 | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_consistency_px` | profile (`vprenderer.<profile>`, input group) | float | 0.5 .. 8.0 | 2 | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_texture_tolerance` | profile (`vprenderer.<profile>`, input group) | float | 0.0 .. 4.0 | 0.25 | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_regional_hold` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_cut_histogram` | profile (`vprenderer.<profile>`, input group) | float | 0.0 .. 2.0 | 0.3 | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_fade_match` | profile (`vprenderer.<profile>`, input group) | bool | on, off | on | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_fade_floor` | profile (`vprenderer.<profile>`, input group) | float | 0.0 .. 1.0 | 0.25 | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own | same on all |
| `dejudder_verify` | profile (`vprenderer.<profile>`, input group) | bool | on, off | off | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own (retirement candidate D) | same on all |
| `dejudder_verify_share` | profile (`vprenderer.<profile>`, input group) | float | 0.02 .. 1.0 | 0.2 | VP-V > Advanced | not forced; unused while the Original pathway runs no VP motion estimate | none of its own (retirement candidate D) | same on all |

- Existing keys: see "Config keys actually read" above (`optical_flow*`, `motion_ahead_frames`, `motion_history_fixes`, `motion_engine`, `general_rate_fixes`, `dejudder_estimate_ahead`, `dejudder_search_range`, `dejudder_low_res` and the `dejudder_est_*` / search keys). `dejudder_est` is not a key.
- Planned keys: `motion_ahead_ms`
- Tiers: Classic off .. Upper full (NVOF + matcher)

### Camera K3 keys ([vpv.camera])

Section `[vpv.camera]` of `VideoProcessor.cfg`, parsed by `global_model/link/CameraSettings.h` (read at `GpuCreated` and every `SettingsApplied`, on the render thread, with
`[vpv.skeleton] camera_link`). **Every key defaults to off and the Original pathway forces every key off** (no state, no line). The switches and the consumers act only while
`camera_model` is on, and `camera_model` needs `camera_link = report` to attach the camera link; each of these gaps is shown, never silent. Keys of the section this
version does not know are listed once under `camera_settings` and left in the file. `MeasurementSwitches::objects` has no key (it stays off). The validators are
`Vpv::Camera::Validate` (same shape as the profile validators in `control/config/VpvSchemaKeys.h`). Details: `global_model/link/README.md` ("K3").

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `camera_model` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | `camera_model` entry while it cannot run: camera_link off ("the camera link is not attached"), no vector engine yet ("waiting for the vector engine (P5a pending)" until the fit is attached); with camera_link on the camera live wiring adds: the engine of the renderer is absent (`camera_engine`: refused, nothing attaches), waiting for the first vector field (Ctrl+I line), the resync seal not driving (`camera_fit`), the camera graph refused (`camera_graph`), no render device (`camera_gpu`), pairs without a scene record (`camera_scene`); the Ctrl+I line `camera: <model> <confidence>, fit <ms> ms; users <list>; reason <text>` once a fit exists; Config status; Ctrl+Alt+D section (deadline misses, guidance, per-consumer weight); invalid value: `camera_settings` | none (switch, not tiered) |
| `camera_model_overlay` | [vpv.camera] | enum | off, labels, residual, vectors | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | not built yet: a request is shown (`camera_model_overlay` entry and `camera overlay:` line "cannot draw yet"), never silent; needs camera_model on, else inert; invalid value: `camera_settings` | none (switch, not tiered) |
| `camera_labels_gpu` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | Ctrl+Alt+D "camera labels:" line (computed on the GPU or uploaded from the fit); needs camera_model on, else inert; invalid value: `camera_settings` | none (switch, not tiered) |
| `camera_meas_model_global` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | measurement switch (the model as the D1 global candidate (D1 search skipped)), one member of `MeasurementSwitches`; Ctrl+Alt+D "camera guidance:" line; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_meas_guided_candidate` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | measurement switch (the model's per-block prediction as an extra candidate), one member of `MeasurementSwitches`; Ctrl+Alt+D "camera guidance:" line; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_meas_narrow_window` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | measurement switch (camera blocks searched in a narrow window around the prediction (escalates on a failed check)), one member of `MeasurementSwitches`; Ctrl+Alt+D "camera guidance:" line; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_meas_e1_skip` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | measurement switch (second E1 sweep skipped where the first agrees with the model), one member of `MeasurementSwitches`; Ctrl+Alt+D "camera guidance:" line; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_meas_static_gate` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | measurement switch (E4 also from the model (zero motion, high confidence)), one member of `MeasurementSwitches`; Ctrl+Alt+D "camera guidance:" line; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_meas_cut_skip` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | measurement switch (no matcher search across a cut), one member of `MeasurementSwitches`; Ctrl+Alt+D "camera guidance:" line; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_meas_fade_normalised` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | measurement switch (zero-mean (gain/offset) cost in a fade), one member of `MeasurementSwitches`; Ctrl+Alt+D "camera guidance:" line; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_meas_flash_bridge` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | measurement switch (a flash pair is not searched; the model is bridged), one member of `MeasurementSwitches`; Ctrl+Alt+D "camera guidance:" line; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_meas_temporal_seed` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | measurement switch (the previous vector as the seed when it agrees with the optical-flow engine), one member of `MeasurementSwitches`; Ctrl+Alt+D "camera guidance:" line; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_meas_tiny_mover_roi` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | measurement switch (tiny movers get a finer grid / ROI (never narrowed)), one member of `MeasurementSwitches`; Ctrl+Alt+D "camera guidance:" line; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_use_grain` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | the grain consumer reads the camera (weight shown per consumer in Ctrl+Alt+D, "weight n/a (no fit)" until a fit exists); the K5-K10 consumers act on it later; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_use_detail` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | the detail consumer reads the camera (weight shown per consumer in Ctrl+Alt+D, "weight n/a (no fit)" until a fit exists); the K5-K10 consumers act on it later; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_use_dither` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | the dither consumer reads the camera (weight shown per consumer in Ctrl+Alt+D, "weight n/a (no fit)" until a fit exists); the K5-K10 consumers act on it later; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_use_deband` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | the deband consumer reads the camera (weight shown per consumer in Ctrl+Alt+D, "weight n/a (no fit)" until a fit exists); the K5-K10 consumers act on it later; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_use_filler` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | the filler consumer reads the camera (weight shown per consumer in Ctrl+Alt+D, "weight n/a (no fit)" until a fit exists); the K5-K10 consumers act on it later; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_use_dejudder` | [vpv.camera] | bool | on, off | off | VP-V > Motion > Advanced > Camera model (VpvSection; an off box removes the key) | off (forced; no state, no line) | the dejudder consumer reads the camera (weight shown per consumer in Ctrl+Alt+D, "weight n/a (no fit)" until a fit exists); the K5-K10 consumers act on it later; camera_model off: shown as inert (`camera_model` entry: "camera_model is off, so ... have no effect"); invalid value: `camera_settings`, default kept | none (switch, not tiered) |
| `camera_ahead_fit` | [vpv.camera] | bool | on, off | off | none yet (a link key, not on the Camera model card: planned VP-V > Motion > Advanced > Camera model) | off (forced; no state, no line) | the fit reads the ahead NVOF pair (`IVectorEngine::FlowOf`) instead of the seed and publishes P7 on time when it can; Ctrl+I / Config status / Ctrl+Alt+D line `camera ahead fit: N on time, M bridged ...` with the on-time target (the skeleton lane through `IExternalDemand::LeaseFor`; `none` without a lane holding P7) and the informational `camera fit: N of M frames late (bridged)`; Fallbacks `camera.ahead.no_target` only while no lane holds P7; deterministic mode: `camera ahead fit: off in deterministic mode` (the bridge path); camera_model off: shown as inert; invalid value: `camera_settings`, default kept | none (switch, not tiered) |

## Fallbacks

- "Fallbacks engaged" entry: none produced today (log-only). Designed: `motion: matcher only (optical flow failed: <error>)` / `motion: no optical-flow look-ahead (producer stopped: <error>)` (`FallbackCatalog::Motion`, not wired). The listed `Motion: matcher only (NVOF unavailable: <reason>)` is produced by no code.
- Behaviour: NVOF absent/failed -> VP's block searches; producer stopped -> render-time estimation; vectors invalid -> every consumer falls back to its no-motion form.

## Net fingerprint / upstream

- Fingerprint: (none)
- Upstream modules: `input.queue_timing`, `input.source_analysis`

## How to build / test

Build the solution via the shared build-slot runner (see AGENTS.md); tests single-threaded; GPU tests only on mains with `VP_TEST_GPU=hardware` (`VP_TEST_ADAPTER=NVIDIA` picks the GeForce).

Placeholder tests:
- (none yet)

Isolation tests:
- `NvOpticalFlowTests` (GPU), `VectorStoreTests`, `MotionAhead*Tests`, `OpticalFlowTrustTests`, `MotionValidityTests`, `H3TimingTests` (idle keeper), `ProducerPlanTests`, `VectorEngineTests`, `VectorEngineHookTests` (K4 hook: null / all-off hook leave the matcher's call sequence unchanged; IVectorEngine answers; queue-event invalidation causes and order; producer stop at GPU release), `LookAheadWalkTests`, `LookAheadCopyTests` (item h), `ProducerRaceTests` (CPU, two threads: the producer publish / reset pattern vs the loop's hand-off, about 0.5 s); no class is named "DejudderWarp estimator tests" (the estimator is covered by the GPU regressions in `LibplaceboLutParserTests` / `BetaGpuTests`)

Contract tests:
- vectors estimated on the original (not repaired/re-based) frame at the matcher's half size (not yet a dedicated test)

Chain tests:
- vector validity across cuts/drops at 24/30/60p (`MotionAheadBreakTests`, `Hunt2MotionHistoryTests`; GPU chain not yet)

## Known issues / open items

- A_motion needs these vectors BEFORE it runs (forced order)
- No "Fallbacks engaged" entry for any downgrade (see "User-visible fallbacks"): wire `FallbackCatalog::Motion`.
- A render-time engine failure is latched per matcher instance for the session (cleared only when the instance is recreated).

## Where the code lives (live file list)

Code location: **partly migrated**. The authoritative list is `live_files` in [MANIFEST.json](MANIFEST.json).

- `src/VP-V/modules/motion/estimation/NvOpticalFlow.cpp`
- `src/VP-V/modules/motion/estimation/NvOpticalFlow.h`
- `src/VP-V/modules/motion/consumers/DejudderWarp.cpp`
- `src/VP-V/modules/motion/estimation/MotionAheadProducer.cpp`
- `src/VP-V/modules/motion/estimation/MotionAhead.h`
- `src/VP-V/modules/motion/estimation/VectorStore.h`
- `src/VP-V/modules/motion/estimation/MotionValidity.h`
- `src/VP-V/modules/motion/estimation/OpticalFlowTrust.h`
- `src/VideoProcessor-Lib/MotionConfig.h`
- `src/VP-V/modules/motion/estimation/MotionEngineIdle.h`
- `src/VP-V/modules/motion/estimation/MotionAheadProducer.h`
- `src/VP-V/modules/motion/estimation/VectorEngine.h` / `VectorEngine.cpp`, `VectorEngineState.h`, `ProducerPlan.h`, `VectorEngineHost.h`, `VectorEngineInterface.h`
- `src/VP-V/modules/motion/estimation/EstimateState.h`, `EngineKeeper.inl`, `VectorEngineEstimate.inl` (P5a-5; the two `.inl` are compiled only inside the renderer's translation unit)
- `src/VP-V/modules/motion/estimation/VectorEngineExtension.h` / `VectorEngineExtension.cpp` (hub module: `vpv.vector_engine.v1`)

Forwarding headers (old paths kept for Bill's files, the renderer host and RendererCaptureHarnessTests.cpp; removed at M2 step 0):

- `src/VideoProcessor-Lib/MotionAhead.h`
- `src/VideoProcessor-Lib/MotionValidity.h`
- `src/VideoProcessor-Lib/vprenderer/MotionEngineIdle.h`

## Migration directive

Code moves into this folder only when this slot is touched (opportunistic until M1, a dedicated phase after M1, finished by M2). A move = `git mv` + project/include updates + this module's `live_files` + `docs/design/components-master.json` (regenerate with `python tools/check_module_manifests.py --write`) in the SAME commit, with the build, this module's tests and the chain-gate subset passing. Never leave a copy behind; one module per change; never during a release/deploy window. Update this README in the same commit as any slot change.

## Links

- Design: [VP-pipeline-final.md](../../../../../docs/design/VP-pipeline-final.md)
- Slot data: [slots.json](../../../../../docs/design/slots.json)
- Decisions: ADR-0006 in [docs/decisions](../../../../../docs/decisions/README.md)

<!-- vpv-settings-tests:begin (generated by tools/vpv_tests/seed_module_readmes.py) -->

## Settings

- Keys: `dejudder_consistency_px`, `dejudder_cut_histogram`, `dejudder_est_candidates`, `dejudder_est_gate`, `dejudder_est_lambda`, `dejudder_est_qpel`, `dejudder_est_split`, `dejudder_est_split_sad`, `dejudder_estimate_ahead`, `dejudder_fade_floor`, `dejudder_fade_match`, `dejudder_global_prior`, `dejudder_global_two`, `dejudder_low_res`, `dejudder_match_tolerance`, `dejudder_regional_hold`, `dejudder_search_range`, `dejudder_texture_tolerance`, `dejudder_vector_smooth`, `dejudder_verify`, `dejudder_verify_share`, `general_rate_fixes`, `motion_ahead_frames`, `motion_engine`, `motion_history_fixes`, `optical_flow`, `optical_flow_cost_trust`, `optical_flow_fb_check`, `optical_flow_global`, `optical_flow_global_fallback`, `optical_flow_on_demand`, `vector_demand`.
- Planned keys (not yet implemented): `motion_ahead_ms`.
- Tiers: Classic off .. Upper full (NVOF + matcher).
- VP-V page, Motion tab: tiers Classic / Low / Mid / Upper; tier keys `dejudder_est_qpel`, `dejudder_est_split`, `motion_ahead_frames`, `optical_flow`.
- Listed under the tier: `dejudder_estimate_ahead`, `vector_demand`.
- Plain-language guide: [docs/settings/VP-settings-reference.md#3-motion](../../../../../docs/settings/VP-settings-reference.md#3-motion).
- Fallback entry ("Fallbacks engaged"): `motion: matcher only (optical flow failed: <error>) / no optical-flow look-ahead (producer stopped: <error>)`.

## Tests

- Placeholder (byte-identity on/off, zero cost): n/a.
- Isolation (fixed inputs, expected outputs, cost): NvOpticalFlow tests; DejudderWarp estimator tests; MotionValidity tests.
- Contract (formats, geometry, fallback entry): vectors estimated at source size, never on repaired/re-based pictures.
- Chain (total delay at the 4/3/2-frame budgets): vector validity across cuts/drops at 24/30/60p.
- Combinations: pairwise / high-risk / random lines in `tests/vpv/` that set this slot's unit (`tools/run_combinations.ps1`); matrix: `docs/design/slot-test-matrix.md`.

<!-- vpv-settings-tests:end -->

- Audit 1: `Readers::Rearm()` (called by `RegisterOn`) re-arms both readers for a NEW Indicator (FrameSeal re-registers on every era): the latch, the last seq of the cause lookup and the producer baseline start again, so the new era's first observe is only a latch. The cause lookup is `Indicator::LastCauseIn` (no allocation); an unknown or out-of-ring cause maps conservatively (FULL -> Resync + release, continuity -> Gap). `State::StatusText()` shows the bound mode (deferred requests, settings advances); the hot unbound path takes no `shared_ptr` atomic.
