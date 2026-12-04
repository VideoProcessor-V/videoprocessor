<!-- Copyright(C) 2026 VP-V contributors; SPDX-License-Identifier: GPL-3.0-only -->
# VP-V segments

Segment runners (`EntranceSegment`, `OutputSegments`, `OutputSegmentsMerge`), their steady-state host caches (`CoreSegmentCaches`), and the `.inl` files holding `VpvHostAccess::ImplState` member bodies compiled in `src/VP-V/host/VpvHostImpl.cpp` (outside Bill's `LibplaceboVideoRenderer.cpp` translation unit).

## Segment classes and caches

| File | Role |
|---|---|
| `EntranceSegment.h/.cpp` | S1 entrance segment runner (`re-base -> [repair A] -> deband -> texture restore (+ detail pulse) -> 4K route -> [refine] -> [chroma]`), per-source-frame cache, B3 `pipeline_entrance_once` ring (`OwnedEntrance`), and P0/B-plane bridges (`OfferBPlanes`, `PublishP0Decision`) |
| `OutputSegments.h/.cpp` | S2 `OutputColourSegment` (`PRE_OUTPUT`: tone shape, DV trims, appearance, LED measure/compensation, user hooks, calibration LUT) and S3 `OutputFinishSegment` (`OUTPUT`: encoding repair, occlusion mask, `dither_need` GPU stage, sigma-delta dither last), plus `BuildPipelineSlotsPlan`, `OrderSlotHooksInPlace`, and `TraceFrameHookListIfEnabled` |
| `OutputSegmentsMerge.h/.cpp` | `OutputSegments::Merger` and `Merger::Scope` behind `output_segments_merged` (default off) |
| `CoreSegmentCaches.h` | Per-host steady-state cache (`Float32FboProbeFn`, `VP_HOOK_LIST_TRACE` env cache, hook-list log deduplication; bodies in `core/hub/ExtensionHub.cpp`, cleared on `OnGpuReleased`) |
| `tests/` | Unit tests including `CoreSegmentCachesTests.cpp` |

## `.inl` files (out-of-line members of `VpvHostAccess::ImplState`)

Included ONCE by `src/VP-V/host/LvrHostAccess.inl` (compiled in `VpvHostImpl.cpp`, render thread, `renderMutex` held), never stand-alone and never inside Bill's translation unit.

| File | Members |
|---|---|
| `CoreSegments.inl` | `UpdatePipelineSlots`, `OrderFrameSlotHooks`, `ReportRenderErrors` (after-render reports), `CollectFrameHooks` (+ `VP_HOOK_LIST_TRACE` via `CoreSegmentCaches`) |
| `EntranceHostMembers.inl` | `DrainEntranceBeforeRender`, `EntranceOnceFieldAhead`, `EntranceOncePhasePicture`, `EntranceOnceExtra`, `RenderCrossfadeMix` (calls `crossfadeMixer.TickIdle` on Wave P3), `DrawFrame` (ticks `crossfadeMixer.TickIdle` when `efficiencyFixes` is on), `EntranceHost::FieldOf`, `EntranceOnceSnapshotFor`, `DejudderLiveFieldFor` |
| `EntrancePlanner.inl` | `PlanEntrance` (Original pathway early-outs via `FrameQuiet::OriginalFrame` + `ResetEntrancePlan()` per Owner Ruling G2; VP pathway runs `FrameQuiet`, source-resolution monitor / re-base factor, VP deband params, detail pulse / texture restore params), `ResetEntrancePlan` |

## Entrance stage order and the TD slot

`PlanEntrance` decides the per-frame entrance parameters in a fixed order: re-base, then the repair stack (VP deband, detail pulse stabilise, texture restore), then the reserved `TdApply` position. Every temporal-detail (TD) method writes `td.delta` (catalog rows `td.delta` / `td.maps`, `core/Products.h` `kTdDelta` / `kTdMaps`); the `TdApply` slot applies it, and the slot never moves. It is a declared position only while Temporal Detail v2 remains unwired from the live renderer (`TdProducts::kEngineRequestedToday` is `false`). The detail pulse / texture restore parameter blocks are filled only here (`DetailRestoreParamsFilledOnlyByThePlanner` pins it; `ProcessBAsA` saves, overrides and restores them for a B picture).

