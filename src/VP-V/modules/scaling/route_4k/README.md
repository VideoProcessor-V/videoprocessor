# 4K route (entrance stage 2b) (`scaling.route_4k`)

Unit: **scaling** | side: input | order: 100 (after the coded-grid chroma slot, 95) | status: **built** | hook point: prepass

## Purpose / why

The ENTRANCE placement of the hybrid upscaler (refs/123 N1.5): upscale the coded-grid planes (after the re-base, the coded-grid repairs and the coded-grid chroma slot) to the PROCESSING RASTER before the render-time stages, using the single `ScalerPass` unit (`scaling/shared/ScalerPass.h`) and the single `HybridBlend` law (`scaling/shared/HybridBlend.h`) with the same live terms as the end placement.

- Target (audit 2026-11-28 H3; doc 91 F "rest at 4K", doc 115 A7): `upscale_route_target` = the processing raster (tier value, default `3840x2160`) fitted to the delivered raster (k = max(1, min(rasterW / deliveredW, rasterH / deliveredH)), target = delivered x k, dst = max(input, target) per axis): re-based HD in a 4K signal goes back to 4K, always_4k takes native 1080p / 720p / SD to 4K whatever the display, the output downscale follows. `display_fit` is the cheaper selectable variant (target = max(delivered, display-fit output)). Never a fixed x2 or a resolution in code; never downscales an axis.
- Blend (H7): w = HybridBlend::Weight(w_base, e, g, m, b) per pixel: e from kEdgeMap's default variant (Sobel of the source luma, 10-bit codes, scaled to the coded grid), g from kP10gGrainLevel, m from the shared P3 field (+ P3r) through the one motion law (`AdaptiveDownscale::DispatchMotionMap`, the owner's strength continuum `adaptive_motion`), b the bitrate term; PQ / HLG planes convert the codes to the thresholds' domain (H1). Products are Acquired once per source frame (`EntranceSegment.cpp` GatherRoute4kTerms) with the end placement's validity verdict. No edge map: the sharp branch alone; no grain level: grain_floor; no / invalid vectors with motion on: motion_floor - each visible (`TermNote()`, the "4K route" Fallbacks entry).
- Chroma (H2): Catmull-Rom (the N6 standard) on the subsampled grid, never the sharp branch. One axis (M6): the faithful 1-D sharp kernel with its anti-ringing. Bars (L2): the crop clamp feeds the samplers only; the output's bar area is the input's bars.

When `upscale_route` is `off` (default), the slot runs zero GPU passes and zero allocations, leaving the picture byte-identical straight to output scaling.

## Contract

- Input: planes at the encoded, rebased, or repaired size (`pl_frame`)
- Output: planes at the derived processing size in 32-bit float by default (16-bit float only when requested or when 32-bit float is unavailable, visibly recorded in `FormatNote()`). Unclamped float output preserves BTB (`< 0.0`) and WTW (`> 1.0`). Chroma subsampling is preserved, `shift_x`/`shift_y` are updated via `ChromaSiting::ShiftAfterResample`, and `crop` scales by `(dstW / srcW, dstH / srcH)`.
- Geometry: derived per-axis scale from `SourceGeometrySet` + delivered/output geometry; never downscales an axis; once upscaled to `dst >= output`, downstream `AdaptiveDownscale::UpscaleAxesOf` does not upscale again (no double upscale).
- Delay share: 0 frames
- Look-ahead: none

## Settings

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `upscale_route` | profile ([vprenderer.Default] and matching profiles) | enum | off, rebased_only, always_4k | off | VP-V > Scaling > Main > Grain-aware upscale | Original pathway sets `off` (ADR-0019) | Controls pre-render 4K route upscaling: `off` bypasses with zero GPU passes (byte-identical); `rebased_only` takes re-based frames back to the processing raster; `always_4k` takes every smaller source to the processing raster. On GPU failure engages `4K route: off (<reason>)`; term fallbacks engage `4K route: <term note>` | same on all (not tiered; off until measured: owner decision, refs/123 N6 says rebased_only) |
| `upscale_route_target` | profile ([vprenderer.Default] and matching profiles) | enum | 3840x2160, display_fit | 3840x2160 | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | Original pathway sets `3840x2160` (unused there: the route is off) | The 4K route's processing raster (audit 2026-11-28 H3), or `display_fit` (the cheaper variant: the chain runs at the display size) | same on all (not tiered) |

- Existing keys: `upscale_route`, `upscale_route_target` (and the end placement's `upscale_sharp`, `upscale_safe`, `upscale_sharp_antiring`, `adaptive_upscale_w_base`, `adaptive_edge_*`, `adaptive_grain_*`, `adaptive_motion*`: one set for both placements)
- Planned keys: (none)
- Tiers: off by default across tiers (`rebased_only` / `always_4k` opt-in)

## Fallbacks

- "Fallbacks engaged" entry: `4K route: off (<reason>)` (`Route4k::Module::Fallback()` -> `FallbackCatalog::Engaged("4K route", ...)`)
- Behaviour: Off or failed -> `out` untouched on failure, `Failures()` incremented, `LastError()` populated; libplacebo scales straight to output.

## Net fingerprint / upstream

- Fingerprint: `ScalerPass` kernel spec + `HybridBlend` law (single source of truth)
- Upstream modules: `scaling.rebase`, `repair.texture_restore`

## How to build / test

Build the solution via the shared build-slot runner (see AGENTS.md); tests single-threaded; GPU tests only on mains with `VP_TEST_ADAPTER=NVIDIA`.

- Bypass: byte-identical with `upscale_route = off` / slot off / Original pathway; zero GPU passes and zero allocations.
- Geometry: derived ratios via `SourceGeometrySet` + delivered/output dimensions; never downscales an axis; no double upscale downstream (`WillDownstreamUpscale == false`).
- Blend & precision: luma sharp/safe blend uses `HybridBlend::WeightGlsl()` (`HybridBlendLumaReference`) with the live terms (`LiveEdgeGrainBitrateTermsDriveTheRouteBlend`), preserves BTB `< 0.0` and WTW `> 1.0`, one-axis runs the faithful 1-D sharp kernel, chroma (Catmull-Rom) preserves subsampling and siting shifts (exact at any ratio: `ChromaSitingErrorBoundedAtOddRatio`), the target is the processing raster (`RouteTargetsTheProcessingRasterNotTheDisplay`), chroma runs before the route (`ChromaRunsBeforeTheRoute`).

## Where the code lives (live file list)

Code location: **migrated**. The authoritative list is `live_files` in [MANIFEST.json](MANIFEST.json).

- `src/VP-V/modules/scaling/route_4k/Route4k.h`
- `src/VP-V/modules/scaling/route_4k/Route4k.cpp`

Per-slot output texture `blendTex[slot]` is handed directly to the caller as the stage's output plane and kept across frames (not a per-call scratch temporary); migrates in SA6/SA7/SA8/SA12 alongside `ScalerPass`.

## Migration directive

Code moves into this folder only when this slot is touched (opportunistic until M1, a dedicated phase after M1, finished by M2). A move = `git mv` + project/include updates + this module's `live_files` + `docs/design/components-master.json` (regenerate with `python tools/check_module_manifests.py --write`) in the SAME commit, with the build, this module's tests and the chain-gate subset passing. Never leave a copy behind; one module per change; never during a release/deploy window. Update this README in the same commit as any slot change.

## Links

- Design: [VP-pipeline-final.md](../../../../../docs/design/VP-pipeline-final.md)
- Slot data: [slots.json](../../../../../docs/design/slots.json)
- Decisions: ADR-0007 in [docs/decisions](../../../../../docs/decisions/README.md)

<!-- vpv-settings-tests:begin (generated by tools/vpv_tests/seed_module_readmes.py) -->

## Settings

- Keys: `upscale_route`, `upscale_sharp`, `upscale_safe`, `upscale_sharp_antiring`.
- Tiers: off by default across tiers (rebased_only / always_4k opt-in until M4 sweep).
- VP-V page, Scaling tab: tiers Classic / Low / Mid; tier keys `adaptive_downscale`, `adaptive_w_base`, `source_resolution`.
- Listed under the tier: `upscale_route`, `upscale_sharp`, `upscale_safe`.
- Plain-language guide: [docs/settings/VP-settings-reference.md#5-scaling](../../../../../docs/settings/VP-settings-reference.md#5-scaling).
- Fallback entry ("Fallbacks engaged"): `4K route: off (<reason>)`.

## Tests

- Placeholder (byte-identity on/off, zero cost): byte-identical with the slot off; zero GPU passes when off.
- Isolation (fixed inputs, expected outputs, cost): 1-D x2 port vs kit within 1 LSB.
- Contract (formats, geometry, fallback entry): processing size rule recomputed on output-profile change (vectors invalidated); 8K placeholder unit tests.
- Chain (total delay at the 4/3/2-frame budgets): 4K60 load at the 1080p60 shadow leg.
- Combinations: pairwise / high-risk / random lines in `tests/vpv/` that set this slot's unit (`tools/run_combinations.ps1`); matrix: `docs/design/slot-test-matrix.md`.

<!-- vpv-settings-tests:end -->
