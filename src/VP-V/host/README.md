# VP-V Renderer Host Adapter Wall (`src/VP-V/host/`)

## 1. High-Level Architecture & Why `LvrHostAccess.inl` Is Being Split

`src/VP-V/host/` isolates all VP-V renderer plumbing from Bill's upstream `src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp` (`~28,000` lines). Bill's translation unit includes only two thin VP-V files (`VpvLvrSeam.h` and `LvrHostThunk.inl`), keeping Bill's renderer at **50 executable VP-V statements** (`70` across all `14` Bill files), zero VP-V members inside `LibplaceboVideoRenderer` or `Impl`, and zero out-of-line Bill methods.

Previously, all VP-V host code lived in one monolithic translation unit (`VpvHostImpl.cpp` -> `VpvHostState.h` + `LvrHostAccess.inl` + 12 included `.inl` files, `~15,477` lines total). That created three scaling bottlenecks:
1. **Merge-conflict hotspot:** Every Wave B/C feature touched the same sections of `VpvHostState.h` and `LvrHostAccess.inl`.
2. **Header-inline singleton hazard:** `VpvHostStore` maps, mutex, and `thread_local` staging were header-inline `static` functions in `VpvHostState.h`, preventing safe multi-TU splitting.
3. **Teardown split-brain (`SCO-S-3`):** GPU and worker teardown was split across four disconnected sites (including 16 non-capture GPU releases hidden inside `CaptureHost.h:86-102`).

The phased split is **complete (Phases 1a–5)**: host storage (`VpvHostStore.cpp`), centralized 7-stage teardown (`LvrHostTeardown.cpp`), and all 5 domain slices (`LvrHostSubsystemBridges.cpp`, `LvrHostSettingsAndPathway.cpp`, `LvrHostIngressAndQueue.cpp`, `LvrHostRenderEntrance.cpp`, `LvrHostStatusAndDiagnostics.cpp`) compile in parallel as dedicated renderer-DLL `.cpp` translation units with **zero edits to Bill-owned files**, shrinking `LvrHostAccess.inl` from `5,980` lines to a `25`-line architectural index.

---

## 2. File Map & Phased Extraction Status

### Active Seam, Bridge & Multi-TU Host Files (Phases 1a–5 Complete)

| File (`src/VP-V/host/`) | Status | Compiled By | Role & Owned Symbols |
|---|---|---|---|
| `VpvLvrSeam.h` / `LvrHostThunk.inl` | Active (frozen seam) | `LibplaceboVideoRenderer.cpp` (1 `// VPV-HOOK` include each) | Minimal forward declarations, RAII guards, and inline forwarding thunks (`~1,068` TU lines in Bill's TU) |
| `VpvHostBridge.h` | Active | Shared (Bill TU + VP-V host TUs) | Plain-C++14 typed pointers (`HostBridge`, `LvrStaticHooks`) exposing Bill `Impl` members without VP-V headers |
| `RendererExtension.h` / `RendererSettingsExtension.h` | Active | Shared across VP-V | Generic renderer lifecycle/extension callback contract and VP-V settings extension struct |
| `VpvHostState.h` | Active (slimmed) | Renderer DLL host TUs only | Struct declarations (`ImplState`, `RendererState`, `ImplFn`) and out-of-line `VpvHostStore` / `VpvHostBridgeStore` declarations (zero header-inline static maps/TLS) |
| `LvrHostInternal.h` | Active | Renderer DLL host TUs only | Shared Bill/DXGI/libplacebo/VP-V preamble, `VpvHostInternal` helpers (clock, pathway predicates, `ClearSceneSeamDemand`, `ReadUserShader`, `AlphaSourceFormatKey`, test shader cache, `Save/Restore/EraseS3RenderParams`), and `VpvLvrHelpers` |
| `VpvHostStore.cpp` | Active (TU 1) | Renderer DLLs only (`VpvRendererCommon.items.props`) | Single authoritative TU for `VpvHostStore` maps/mutex/TLS, `VpvHostBridgeStore::LvrHooks()`, `VpvSavedS3RenderParamsTable`, `VpvHostInternal` shader/cache/pathway helpers, static hook registration, test settings dumps, and `SceneTestHost` seams |
| `LvrHostTeardown.h` / `LvrHostTeardown.cpp` | Active (TU 2, Phase 1a + 1b) | Header lightweight; `.cpp` in Renderer DLLs only | `SCO-S-3` centralized 7-stage `kHostTeardownTable[]`, `TeardownAll()`, `ReleasePostWorkerHostGpu()` (Stage 3), unified live `VP-V -> Original` teardown (`PathwaySwitchOriginal` / `PathwaySwitchOriginalPostWorker`), `OnGpuReleased`, `BeforeStop`, `AfterRetire`, `BeforeRendererDestroying`, `~ImplState()`, `~RendererState()` |
| `LvrHostSubsystemBridges.cpp` | Active (TU 3, Phase 2/5) | Renderer DLLs only (`VpvRendererCommon.items.props`) | `ImplState` subsystem bridges (LED, repair-idle, Wave B FastObject & TD hosts, Render-Ahead, Motion/Dejudder/Sigma-Delta forwarders, `PublishCustomShaderStatus`, `PresentDejudderExtrasImpl`) + `VectorEngineEstimate` / `DejudderPolicyRunner` / `CaptureImpl` `.inl`s |
| `LvrHostSettingsAndPathway.cpp` | Active (TU 4, Phase 3/5) | Renderer DLLs only (`VpvRendererCommon.items.props`) | `ApplyVpvSettingsToImpl`, `ConsumePendingVpvSettingsLocked`, `OnProfileRuleApplied`, `OnSettingsLoaded`, `PrepareGpuDevice`, `OnGpuCreated`, `OnRefreshSwitchDone`, `OnSubtitleWorkerWindow`, `TakeDisplayLut`, `OnShaderSelection`, `BeforeBuild`/`AfterBuild`, `BeforeDisplayChange`, `OnVideoStateCheckRebuild`, `OnApplyApplicationState` |
| `LvrHostIngressAndQueue.cpp` | Active (TU 5, Phase 4/5) | Renderer DLLs only (`VpvRendererCommon.items.props`) | S1 ingress & conversion, queue lifecycle/reset (`OnQueueFlush`, `OnBacklogDrop`, `OnStateAccepted`, `BeforeVideoFrame`, `BeforeReset*`), S2 RenderLoop lookahead/dequeue/plan + `IngressPolicy` / `TimedFileFrames` / `QueueDelayHold` / `QueueTarget` `.inl`s |
| `LvrHostRenderEntrance.cpp` | Active (TU 6, Phase 4/5) | Renderer DLLs only (`VpvRendererCommon.items.props`) | S3/S4/S5 upload, scene analysis, entrance, draw & present + `PhaseTimeline` / `CoreSegments` / `EntranceHostMembers` / `EntrancePlanner` `.inl`s *(keeps `DrawVpPhasePicture` template & caller in one TU)* |
| `LvrHostStatusAndDiagnostics.cpp` | Active (TU 7, Phase 3/5) | Renderer DLLs only (`VpvRendererCommon.items.props`) | `AppendProfileDeltaText`, `AppendActiveCustomShaders`, `AppendPresentationTimingStatus`, `IsRebaseWarmupPending`, `ActivityToast*`, `HdrVeto*` + `StatusMethods.inl` |
| `VpvHostImpl.cpp` + `LvrHostAccess.inl` | Architectural index (25 lines) | Renderer DLLs only (`VpvRendererCommon.items.props`) | Concise umbrella index pointing to the 7 compiled host TUs above |

---

## 3. `VpvHostStore` Singleton/TLS Ownership & Strict Renderer-DLL Boundary

All process-wide and thread-local host tables live **exclusively** inside `VpvHostStore.cpp`:
- `VpvHostBridgeStore::LvrHooks()` — one-time Bill static hook table registered at renderer DLL load.
- `VpvHostStore::ImplMap()` — `const void* (Bill Impl*) -> std::shared_ptr<VpvHostAccess::ImplState>`.
- `VpvHostStore::RendererMap()` — `const LibplaceboVideoRenderer* -> std::unique_ptr<VpvHostAccess::RendererState>`.
- `VpvHostStore::StoreMutex()` — cross-thread leaf mutex guarding the maps, `UnattachedBuildConfigSet()`, `LatestRuleLookupStorage()`, and `SceneTestHosts()`.
- `VpvHostStore::ThreadSettings()` — `static thread_local ThreadSettingsStaging` for settings/rule staging on the calling thread.

**Why renderer DLLs ONLY (`VpvRendererCommon.items.props`, NEVER `VideoProcessor-Lib.lib`):**
Both `VideoProcessor-VPRenderer.vcxproj` (`VPRenderer.dll`) and `VideoProcessor-VPRendererBeta.vcxproj` (`VPRendererBeta.dll`) import `src/VP-V/build/VpvRendererCommon.items.props`. Compiling `VpvHostStore.cpp`, `LvrHostTeardown.cpp`, or `VpvHostImpl.cpp` into static library `VideoProcessor-Lib.lib` would duplicate every singleton map, mutex, and TLS slot across the host `.exe` and each renderer `.dll` (EXE <-> DLL split-brain). Keeping all host `.cpp` TUs strictly in `VpvRendererCommon.items.props` guarantees exactly one authoritative instance per loaded renderer DLL.

Every host `.cpp` TU includes `#include <pch.h>` as its first include (MSVC PCH contract), followed by `#include <VP-V/host/LvrHostInternal.h>`.

---

## 4. Centralized 7-Stage Teardown Pipeline (`kHostTeardownTable[]`)

`LvrHostTeardown.{h,cpp}` replaces ad-hoc teardown with a compile-time `constexpr` table (`kHostTeardownTable[7]`) executed strictly in ascending stage order `[0..6]` by `VpvHostTeardown::TeardownAll(TeardownContext&)`, with zero virtual dispatch and zero heap allocation:

| Stage | Name | Active Reasons (Phase 1a + 1b) | Responsibility & Ordering Invariant |
|---|---|---|---|
| **0** | `StopAsyncDemands` | `BeforeStop`, `RendererDestroying`, `GpuReleased`, `PathwaySwitchOriginal` | Cancels warm-up workers (`rebaseWarmup`, `motionWarmup`, `contrastRecoveryWarmup`), file slot gate, `HdrInference` & scene-seam demands (`BeforeStop`, `GpuReleased`, `PathwaySwitchOriginal`); joins `m_stopWorker`/`m_renderThread`/`m_conversionThread` and parks Dynamic Drive (`RendererDestroying`); releases timeline, `tdHost`, `fastObjectsHost`, `ActivityToastGpu`, and compile counters. |
| **1** | `PreHubHostResources` | `GpuReleased`, `PathwaySwitchOriginal` | Releases host-owned hooks, staging, side-data, and GPU timers (`vpUploadedRepr`, `customHooks`, `appliedTemporalDither`, `dynamicDrive`, `outputColour`, `sdrToneShape`, `dvStage` + HDR10+, `extendedRange`, `vpNlsHook`, low-latency state, `grainSeparationHost`, output depth + `linkDepthBackend`, `rs->ClearPendingHdr10Plus()`, `outputMerger`, `dejudderExtras.dejudderOutput`, `renderAhead*Timer`). |
| **2** | `HubFanOut` | `GpuReleased` | Fires `RendererExtension::NotifyLifecycle(GpuReleased, s)`. `ExtensionHub` enforces strict reverse-dependency order: dependent modules -> `skeleton` (joins lane workers) -> `input.capture` (`CaptureReleaseGpu()` **ONLY** via `MakeCaptureOnlyHost`) -> `compute_once` -> `ForgetHost(s)`. |
| **3** | `PostWorkerHostGpu` | `GpuReleased`, `PathwaySwitchOriginalPostWorker` | Runs `ReleasePostWorkerHostGpu(*s)` — the 16 non-capture GPU releases moved out of `CaptureHost.h:86-102` (`SourceUnpack::ReleaseRangeTableCache`, `ReleaseDejudder`, `motionEngineBudgetAdapter`, `adaptiveDownscale`, `sourceRebase`, `sourceMonitor`, `debander`, `detailPulse`, `textureRestore`, `entrance.ReleaseDevice`, `crossfadeMixer`, `entranceSpans`, `rebaseDispatch`, `extendedRangeHooks`, `calibrationHost`, `outputFinish`) plus `CaptureReleaseGpu()` + `VectorEngine::ReleaseProducerFor(s)` on `PathwaySwitchOriginalPostWorker`, strictly **after** workers step down and **before** `d3d11->gpu` is destroyed. |
| **4** | `FallbackAndStatus` | `PathwaySwitchOriginal` | Clears `motionAheadFailures`, `dejudderPairFailures`, `dejudderStatus`, `ledIntent`, `activeCustomShaders`, and all latched VP-V fallbacks (preserving `"pipeline settings"` only on fail-closed corrupt `vpv.cfg`). |
| **5** | `ShaderCacheAndHubForget` | `GpuReleased`, `AfterRetire`, `RendererDestroying` | Saves `VP_TEST_SHADER_CACHE_DIR` override and clears `s.cache` before Bill's `SaveShaderCache()`, flushes de-judder holds, and runs `VpvHostStore::DestroyImpl` / `DestroyRenderer` (destroying outside `StoreMutex` and forgetting both `implHost` and `billImpl` in `ExtensionHub`). |
| **6** | `DestructorSafetyNet` | `ImplDestroying` | Invoked by `ImplState::~ImplState()` (`LvrHostTeardown.cpp`) as a last-resort guard (`FlushDejudderHolds()` + `VpvHostInternal::EraseS3RenderParams`). |

### Path Comparison: Device Recreate vs. Destructor vs. Pathway Flip
- **GPU Device Recreate / `RetireOutput()` (`OnGpuReleased`):** Runs on Render thread (`renderMutex` held) while `d3d11->gpu` is still live: Stages `0 -> 1 -> 2 -> 3 -> 5`, then `sHold` drops triggering Stage `6` (`~ImplState()`).
- **Destructor (`~Vpv::Renderer()` -> `BeforeRendererDestroying`):** Runs **before** base `~LibplaceboVideoRenderer::RetireOutput()`. Stage `0` runs `BeforeStop` and joins `m_stopWorker` / `m_renderThread` / `m_conversionThread`; Stage `5` invokes `OnGpuReleased` while `m_impl` and `d3d11->gpu` are still live, then `DestroyRenderer`. Base `~LibplaceboVideoRenderer::RetireOutput() -> OnGpuReleased` subsequently sees `FindImplShared == nullptr` (idempotent no-op).
- **Live `VP-V -> Original` Pathway Flip:** `CoreSegments.inl::UpdatePipelineSlots()` invokes `TeardownReason::PathwaySwitchOriginal` (Stages `0 -> 1 -> 4`), fires `NotifyLifecycle(SettingsApplied, original=1)` to step down `SkeletonModule` and `MotionAheadProducer` workers, and then invokes `TeardownReason::PathwaySwitchOriginalPostWorker` (Stage `3`: `CaptureReleaseGpu` + `VectorEngine::ReleaseProducerFor` + all 16 `ReleasePostWorkerHostGpu` releases).

---

## 5. Threading, Locking & Maintenance Invariants

- **Leaf-lock rule on `VpvHostStore::StoreMutex()`:** NEVER hold `StoreMutex()` across `ImplState` or `RendererState` destruction, or across blocking work. `EraseImplSlot()` and `DestroyRenderer()` extract the smart pointer under `StoreMutex()`, release the lock, and destroy outside. Cross-thread readers use `FindImplShared()` to pin `ImplState` alive across concurrent teardown, or `WithImplLocked()` for brief non-blocking mutations.
- **Member destruction order in `VpvHostState.h`:** `ImplState` and `RendererState` carry strict reverse-order destructor invariants (`dynamicDrive` before `outputColour`; `entranceHost` before `entrance`; `captureBinding` before `vpv` as the last `ImplState` member; `m_ingressBinding` as the last `RendererState` member). Never reorder struct members without auditing every destructor dependency.
- **Original pathway invariance:** Every active runtime hook checks `OriginalPathwayOf(...)` (`// VPV-GATED`) and returns immediately with zero GPU dispatches and zero pixel mutation (`14 / 14` SHA-256 bit-identical to unmodified Bill `246353416`).
- **Bill rebase ergonomics:** Routine Bill updates rarely touch `src/VP-V/host/`. If Bill renames fields inside `LibplaceboVideoRenderer::Impl`, only `VpvHostBridge.h` / `LvrHostAccess.inl` need targeted field updates; none of the 39 modules under `src/VP-V/modules/` change.

### Source-Scanning Test & Compliance Notes
- **`DestroyImpl` inline wrapper in `VpvHostState.h`:** `VpvHostStore::DestroyImpl(const void* billImpl)` intentionally remains an `inline` wrapper in `VpvHostState.h` delegating map extraction to out-of-line `EraseImplSlot(billImpl)` in `VpvHostStore.cpp`. Both `HubForgetHostTests.cpp` and `CarbonFixHostCoreRedTests.cpp` source-scan `VpvHostState.h` to verify that `DestroyImpl` captures `doomed.get()` before `doomed.reset()` and calls `ForgetHost` on both `implHost` and `billImpl`.
- **`CaptureHost.h` Stage 2 / Stage 3 split:** Production `ImplState` uses `MakeCaptureOnlyHost(*this)` so `CaptureImplHost::ReleaseGpu()` executes ONLY `CaptureReleaseGpu()` during Stage 2 while Stage 3 (`LvrHostTeardown.cpp`) runs `ReleasePostWorkerHostGpu(*s)`. Legacy single-argument `MakeCaptureHost(fakeImpl)` remains compatible with `CaptureExtensionTests.cpp` via the shared `VpvHostTeardown::ReleasePostWorkerHostGpu` template helper (zero duplication, zero test edits in Phase 1a).
- **Phase 3–4 path updates:** Moving `OnQueueFlush`/`OnStateAccepted`/`BeforeReset*`, `OnEntrance`, `CollectPreviewAhead`, `AppendProfileDeltaText`, or `PublishCustomShaderStatus` out of `LvrHostAccess.inl` in Phases 3–4 requires coordinated Owner-approved path updates to the source-scanning tests and Python gate tests listed in `docs/designs` / `2026-12-06_lvr-host-access-split-plan.md`.
