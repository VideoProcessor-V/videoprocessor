# Output scaling (hybrid SSIM + D) (`scaling.output`)

Unit: **scaling** | side: processing | order: 160 | status: **partial** | hook point: libplacebo

## Purpose / why

Scale to the output active size inside libplacebo: hybrid SSIM downscale (adaptive_w_base default 1.0; the Scaling tier Mid writes 0.2) with the optional D refine add-on, and the hybrid upscale (CF-2 B1, below); Lanczos fallback. The faithful branch keeps polar ewa_lanczossharp under `adaptive_faithful` auto (only the `polar` value is retired: it runs as auto).

## Contract

- Input: processing-size picture; D runs in the VP NetRunner inside AdaptiveDownscale's POST_KERNEL hook (light domain locked in its fingerprint, barrier R8)
- Output: output-size picture (linear or gamma light per downscale_light)
- Geometry: output active area
- Delay share: 0 frames
- Look-ahead: none

## Settings

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `adaptive_chroma_ssim` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | n/a (VP-only): unchanged by the Original pathway | Apply the SSIM branch to R, G and B fully (chroma too) instead of luma only; can fringe colour | same on all (not tiered) |
| `adaptive_downscale` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Scaling > Advanced > Set by the Scaling tier | Original pathway sets `off` (ADR-0019) | Adaptive downscale: per pixel, blends a faithful downscale with the SSIM downscaler (luma only): w = w_base x (1 - edge) x grain_scale. Hard edges and grain lean faithful, texture keeps SSIM. Runs only when the frame downscales vertically and the SSimDownscaler shader is in the chain | Scaling Classic=off; Scaling Low=off; Scaling Mid=on |
| `adaptive_edge_hi` | profile ([vprenderer.Default] and matching profiles) | float | 0 - 255 | 40 | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | n/a (VP-only): unchanged by the Original pathway | Upper end (8-bit gradient codes) of the edge ramp: at and above it the blend is fully faithful. Measured threshold, leave alone | same on all (not tiered) |
| `adaptive_edge_lo` | profile ([vprenderer.Default] and matching profiles) | float | 0 - 255 | 8 | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | n/a (VP-only): unchanged by the Original pathway | Lower end (8-bit gradient codes, Sobel on luma) of the soft edge ramp: below it an area is not an edge and keeps the SSIM weight. Measured threshold, leave alone | same on all (not tiered) |
| `adaptive_faithful` | profile ([vprenderer.Default] and matching profiles) | enum | auto, ortho, polar (polar is retired and runs as auto) | auto | VP-V > Scaling > Main > Grain-aware downscale; also VP Renderer > Rendering > Adaptive downscale (upstream copy greyed while VP-V is on) | n/a (VP-only): unchanged by the Original pathway | The faithful branch of the adaptive downscale: auto = polar ewa_lanczossharp where both axes shrink alike, the separable (1D) filter when they differ by more than 10 %; ortho = two separable Lanczos passes always (about a quarter of polar's cost, keeps the character of grain). status line: output scaling: libplacebo downscaler (SSimDownscaler not in the shader list) | same on all (not tiered) |
| `adaptive_grain_floor` | profile ([vprenderer.Default] and matching profiles) | float | 0.0 - 1.0 | 0.4 | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | n/a (VP-only): unchanged by the Original pathway | Lowest grain scale: the grain term ramps from this (at adaptive_grain_lo) to 1 (at adaptive_grain_hi) and lowers the SSIM weight on grainy pictures. Measured, leave alone | same on all (not tiered) |
| `adaptive_grain_hi` | profile ([vprenderer.Default] and matching profiles) | float | 0 - 64 | 8 | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | n/a (VP-only): unchanged by the Original pathway | Laplacian-energy code (8-bit units) at which the grain term reaches its full effect. Measured, leave alone | same on all (not tiered) |
| `adaptive_grain_lo` | profile ([vprenderer.Default] and matching profiles) | float | 0 - 64 | 2 | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | n/a (VP-only): unchanged by the Original pathway | Laplacian-energy code (8-bit units) at which the grain term starts to lower the SSIM weight. Measured, leave alone | same on all (not tiered) |
| `adaptive_grain_map` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | on | VP-V > Scaling > Main > Grain-aware downscale; also VP Renderer > Rendering > Adaptive downscale (upstream copy greyed while VP-V is on) | n/a (VP-only): unchanged by the Original pathway | Measures grain per 16x16 source block from the de-judder's vectors instead of one number per frame; untrusted blocks and frames without a vector field take the per-frame term. Grainy areas lean faithful. status line: output scaling: libplacebo downscaler (SSimDownscaler not in the shader list) | same on all (not tiered) |
| `adaptive_grain_map_smooth_ms` | profile ([vprenderer.Default] and matching profiles) | float | 0 - 10000 | 500 | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | n/a (VP-only): unchanged by the Original pathway | Per-block smoothing time (ms) of the grain map, following the content along the block's vector; a cut resets it | same on all (not tiered) |
| `adaptive_grain_shadow_bias` | profile ([vprenderer.Default] and matching profiles) | float | 0.0 - 1.0 | 0.5 | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | n/a (VP-only): unchanged by the Original pathway | How strongly shadows are weighted in the grain measurement of the adaptive blend. Measured, leave alone | same on all (not tiered) |
| `adaptive_grain_smooth_ms` | profile ([vprenderer.Default] and matching profiles) | float | 0 - 10000 | 1000 | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | n/a (VP-only): unchanged by the Original pathway | One-pole smoothing time (ms) of the per-frame grain term; it snaps on a cut (the shared cut event: the delivered confirmed cut of the skeleton's scene product, U7 v2/v3, asked from the skeleton's get-or-compute reader SceneOf: the frame-analysis store's group, or classified live with frame_analysis_store off; normally one source frame after the cut; never on a fade, which keeps the smoothing; FIX-X5-CUT-P4, C5; a frame the skeleton cannot answer, e.g. analysis lane off, gives no cut verdict that frame, shown on the status line and the fallback entry) | same on all (not tiered) |
| `adaptive_motion` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Scaling > Advanced > Motion-adapted scaling | Original pathway sets `off` (ADR-0019) | Motion-adapted blend (candidate): per 16x16 block of the de-judder's field the sharper branch's weight (SSIM on a downscale, CNN on an upscale) is kept on steady, confidently tracked areas and lowered towards the faithful branch on fast or untrusted motion; no vectors (or NLS): factor 1, shown in status | same on all (not tiered) |
| `adaptive_motion_floor` | profile ([vprenderer.Default] and matching profiles) | float | 0.0 - 1.0 | 0 | VP-V > Scaling > Advanced > Motion-adapted scaling | n/a (VP-only): unchanged by the Original pathway | Factor applied on fast or untrusted motion; 0 = the faithful branch only (adaptive_motion) | same on all (not tiered) |
| `adaptive_motion_smooth_ms` | profile ([vprenderer.Default] and matching profiles) | float | 0 - 10000 | 250 | VP-V > Scaling > Advanced > Motion-adapted scaling | n/a (VP-only): unchanged by the Original pathway | One-pole smoothing time (ms) that follows each block's vector so the motion factor does not flicker at motion boundaries | same on all (not tiered) |
| `adaptive_motion_speed_hi` | profile ([vprenderer.Default] and matching profiles) | float | 0.0 - 10.0 | 0.4 | VP-V > Scaling > Advanced > Motion-adapted scaling | n/a (VP-only): unchanged by the Original pathway | Motion speed (picture heights per second) above which the weight falls to adaptive_motion_floor | same on all (not tiered) |
| `adaptive_motion_speed_lo` | profile ([vprenderer.Default] and matching profiles) | float | 0.0 - 10.0 | 0.1 | VP-V > Scaling > Advanced > Motion-adapted scaling | n/a (VP-only): unchanged by the Original pathway | Motion speed (picture heights per second) below which the sharper branch keeps its full weight (adaptive_motion) | same on all (not tiered) |
| `adaptive_upscale` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Scaling > Main > Grain-aware upscale; also VP Renderer > Rendering > Adaptive upscale (upstream copy greyed while VP-V is on) | Original pathway sets `off` (ADR-0019) | Adaptive upscale for sources smaller than the output: blends the CNN upscale with a faithful upscale by the grain term (CNN upscalers sharpen grain). status line: output scaling: libplacebo downscaler (SSimDownscaler not in the shader list) | same on all (not tiered) |
| `adaptive_upscale_superres_scale` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | on | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | n/a (VP-only): unchanged by the Original pathway | Scales SSimSuperRes's strength by the grain term in the adaptive upscale | same on all (not tiered) |
| `adaptive_upscale_w_base` | profile ([vprenderer.Default] and matching profiles) | float | 0.0 - 1.0 | 1.0 | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | n/a (VP-only): unchanged by the Original pathway | Base weight of the sharp branch in the hybrid upscale (both placements): w_base in the law w = clamp(w_base x b x (1 - (1 - e)(1 - g))) x m (b the bitrate term, e the edge ramp, g the grain term, m the motion term); a clean edge (e = 1) leans SHARP (audit 2026-11-28 H4) | same on all (not tiered) |
| `adaptive_w_base` | profile ([vprenderer.Default] and matching profiles) | float | 0.0 - 1.0 | 1.0 | VP-V > Scaling > Advanced > Set by the Scaling tier | n/a (VP-only): unchanged by the Original pathway | Base weight of the SSIM branch in the adaptive downscale where nothing argues against it (design value 0.2; the Scaling tier Mid writes it) | Scaling Mid=0.2 |
| `cnn_residual_stabilise` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | on | Legacy alias (migrated on load to `sharp_residual_stabilise`; VP-V > Scaling > Advanced > Scaler steadiness (expert)) | Original pathway sets `off` (ADR-0019) | Backward-compatible alias for `sharp_residual_stabilise` (`sharp_residual_stabilise` takes precedence when both are present). Migrated on load by Config | same on all (not tiered) |
| `downscale_light` | profile ([vprenderer.Default] and matching profiles) | enum | linear, gamma | linear | VP Renderer > Scaling page (downscale light) | Original pathway sets `linear` (ADR-0019); VP-V pathway Auto downscaler defaults to `lanczos` (G12; Original stays `hermite`) | Light domain of downscaling frames (Stage 8-1); gamma matches madVR's SSIM | same on all (not tiered) |
| `fbo_float32` | profile ([vprenderer.Default] and matching profiles) | enum | auto, on, off | auto (on, everywhere) | VP-V > Colour > Main > Range and precision (named there); the control is on VP Renderer > Rendering > Processing (Bill's page) | Original pathway sets `off` (ADR-0019); no longer tied to the scaling.output slot (S-12BIT) | Every libplacebo intermediate texture in 32-bit float (exact highlights, more bandwidth; half-float rounds values above white). auto = on; the output pass is rgba32f regardless. status line: Tone map: libplacebo (combined LUT missing) | same on all (not tiered) |
| `residual_stabilise_grain_guard` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | on | VP-V > Proposed retirement > Proven fixes (all on by default) | Original pathway sets `off` (ADR-0019) | Limits the residual hold to the coding-artefact band: blocks the grain term marks as grain pass this frame's residual, the held change is clamped to the expected coding-noise RMS; off = the 2026-10-15 one-pole, byte for byte. proposed for retirement (group A) | same on all (not tiered) |
| `sharp_residual_stabilise` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | on | VP-V > Scaling > Advanced > Scaler steadiness (expert); also VP Renderer > Rendering > Fixes under test (upstream copy greyed while VP-V is on) | Original pathway sets `off` (ADR-0019) | Holds the sharp upscaler branch's added detail along trusted motion vectors (migrated from `cnn_residual_stabilise`; `sharp_residual_stabilise` takes precedence if both exist). status line: output scaling: libplacebo downscaler (SSimDownscaler not in the shader list) | same on all (not tiered) |
| `ssim_bitrate_aware` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | on | VP-V > Scaling > Main > Grain-aware downscale; also VP Renderer > Rendering > Fixes under test (upstream copy greyed while VP-V is on) | Original pathway sets `off` (ADR-0019) | Lowers the SSIM weight (and the CNN's) at a low bitrate-quality reading, down to ssim_bitrate_floor: gentler sharpening on poor streams (SSIM would sharpen blocking). status line: output scaling: libplacebo downscaler (SSimDownscaler not in the shader list) | same on all (not tiered) |
| `ssim_bitrate_floor` | profile ([vprenderer.Default] and matching profiles) | float | 0.0 - 1.0 | 0.4 | VP-V > Scaling > Advanced > Scaler steadiness (expert) | n/a (VP-only): unchanged by the Original pathway | The lowest factor ssim_bitrate_aware lowers the SSIM weight to | same on all (not tiered) |
| `ssim_residual_stabilise` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | on | VP-V > Scaling > Advanced > Scaler steadiness (expert); also VP Renderer > Rendering > Fixes under test (upstream copy greyed while VP-V is on) | Original pathway sets `off` (ADR-0019) | Holds the SSIM downscaler's added detail along the de-judder's trusted vectors (a one-pole over about 3 frames) so it does not shimmer; untrusted blocks, no vectors or NLS: this frame's residual. status line: output scaling: libplacebo downscaler (SSimDownscaler not in the shader list) | same on all (not tiered) |
| `upscale_light` | profile ([vprenderer.Default] and matching profiles) | enum | linear, gamma | linear | VP-V > Developer > Grain-aware scaler thresholds (measured, leave alone) | Original pathway sets `linear` (ADR-0019) | Light domain of upscaling frames (Stage 8b) | same on all (not tiered) |
| `upscale_safe` | profile ([vprenderer.Default] and matching profiles) | enum | hermite, catmull_rom, mitchell | catmull_rom | VP-V > Scaling > Advanced > Hybrid upscaler branches | Original pathway sets `catmull_rom` (ADR-0019; unused there: the hybrid is off) | The soft, non-ringing ALIAS-SAFE branch of the hybrid upscaler at both placements (a ScalerPass from `ScalerKernels::Table()`; refs/123 N1.2); a sharp token is replaced by the default (catmull_rom; owner OD 11-29 ~09:00: 30/30 coded rows grain-safe, less aliasing than hermite, same cost), visibly | same on all (not tiered) |
| `upscale_sharp` | profile ([vprenderer.Default] and matching profiles) | enum | lanczos3, lanczos2, lanczos4, ewa_lanczossharp | lanczos3 | VP-V > Scaling > Advanced > Hybrid upscaler branches | Original pathway sets `lanczos3` (ADR-0019) | The SHARP branch: at the end placement libplacebo's main scaler through the VP-V override of Bill's `upscaler` (greyed with a pointer while the hybrid is on), at the 4K route a ScalerPass; an alias-safe token is replaced by lanczos3, visibly | same on all (not tiered) |
| `upscale_sharp_antiring` | profile ([vprenderer.Default] and matching profiles) | float | 0.0 - 1.0 | 0.5 | VP-V > Scaling > Advanced > Hybrid upscaler branches | Original pathway sets `0.5` (ADR-0019) | Anti-ringing clamp strength for the sharp upscaler branch (`0.0` = off, `1.0` = full clamp) | same on all (not tiered) |


- Existing keys: `adaptive_downscale`, `adaptive_w_base`, `adaptive_edge_lo`, `adaptive_edge_hi`, `adaptive_grain_lo`, `adaptive_grain_hi`, `adaptive_grain_floor`, `adaptive_grain_smooth_ms`, `adaptive_grain_shadow_bias`, `adaptive_chroma_ssim`, `adaptive_grain_map`, `adaptive_grain_map_smooth_ms`, `adaptive_faithful`, `adaptive_upscale`, `adaptive_upscale_w_base`, `adaptive_upscale_superres_scale`, `downscale_light`, `upscale_light`, `ssim_bitrate_aware`, `ssim_bitrate_floor`, `cnn_residual_stabilise`, `sharp_residual_stabilise`, `ssim_residual_stabilise`, `residual_stabilise_grain_guard`, `fbo_float32`, `adaptive_motion`, `adaptive_motion_speed_lo`, `adaptive_motion_speed_hi`, `adaptive_motion_floor`, `adaptive_motion_smooth_ms`
- Planned keys: `hybrid_refine_d`
- Tiers: Classic Lanczos; Low..Upper hybrid; Upper + D

## Design goal, philosophy and decisions

- The measure domain (GuardTransfer, GuardLinear, MeasureDomain, MeasureDomainFor, LumaWeightsGlsl, MeasureLumaCode and the ad_lin / ad_luma shader text) moved to input/source_analysis/regions/MeasureDomain.h / MeasureDomainGlsl.h (CB slice 18 S2a, pure move, unchanged behaviour), next to the kEdgeMap owner that computes its stage variant in the same domain. AdaptiveDownscale keeps the names through using-declarations; GuardCode / GuardSlope stay here (the residual guard).
- The measure pass reads the shared kEdgeMap product, not a private Sobel (CB slice 18 S3; design-EDGEMAP-DOMAIN-AXIS rev 2). X5 offers the picture it measures to P13 (`SourcePlanes::OfferStage`, stage = StageAfter(scaling.geometry)) and Acquires kEdgeMap (GPU form) under `EdgeMapStageKey(stage, base size, ordinal)`: R = Sobel |G| (grad = R x 0.25, exactly the former private value), G = the measure luma, from which the Laplacian and energy are taken as before. The map covers the WHOLE picture with taps clamped to the texture, as the private Sobel's were; X5's crop (src_rect) is applied where the map is read (the measure reads only texels inside the crop and their 3 x 3 neighbours), so the values inside the crop are unchanged.
- The ordinal (`EdgeMapStageOrdinal.h`) counts the measures of one seq: 0 for the main render, 1, 2, ... for de-judder extras re-renders and cadence repeats; a new seq starts at 0. Two pictures of one seq therefore never share a key (test: `tests/EdgeMapStageOrdinalTests.cpp`). This is the offerer's half of P13's stage-key invariant (input/capture README, CB-18 SHOULD-3): a key names one picture, because a later measure of the same seq re-renders into the texture the earlier map was computed from.
- Visible, never silent: if the memo cannot serve the map, that frame's measure is skipped like any other measure failure (the failure counter rises) and the status line says "Adaptive downscale: edge map unavailable (<cause>)". A host without a skeleton memo (the hook tests, a lifted module) computes the map in the module with the owner's own dispatch (`Vpv::Regions::DispatchEdgeMapStage`) and says "Adaptive downscale: edge map computed in the module (no skeleton memo)". The decision (memo Acquire, visible Unavailable, no-memo dispatch) is one function, `AcquireMeasureEdgeMap` in `MeasureEdgeMap.h` (CB-18 SHOULD-1 seam: pure extraction, the no-memo dispatch passed in), so it is tested on the CPU (`tests/MeasureEdgeMapTests.cpp`: the key X5 asks, the unavailable wording, one compute per (seq, picture), the no-memo dispatch and its status).

- Intermediate pictures are float32 for every profile: `fbo_float32` is decided by the setting alone (auto = on), never by whether this slot runs (`PicturePrecision.h`). A profile with the slot off used to fall silently to float16, up to one 12-bit code of error near white. (S-12BIT, refs/119 #29/#30/#48/#49/#51; owner decision 2026-11-12 15:07 EST = 20:07 UTC, via lead 8 brief 2026-11-14 05:18 EST = 10:18 UTC; written 2026-11-14 10:40 UTC)
- float16 is never silent: the `picture precision` entry (Ctrl+I, Config live status, Ctrl+Alt+D, one-time notice) shows when the intermediates are float16 in a VP pathway, with the reason (Stable 7.360 lane, or the setting off by hand). Original pathway: Bill's own table, not labelled. (S-12BIT, refs/119 #29/#30/#48/#49/#51; owner decision 2026-11-12 15:07 EST = 20:07 UTC, via lead 8 brief 2026-11-14 05:18 EST = 10:18 UTC; written 2026-11-14 10:40 UTC)

## Fallbacks

- "Fallbacks engaged" entry: `picture precision` (PicturePrecision::Precision) | output scaling: libplacebo downscaler (SSimDownscaler not in the shader list) | plain SSIM (adaptive downscale failed on the GPU)
- Behaviour: SSimDownscaler missing while adaptive_downscale is on, or a GPU failure of the blend (FallbackCatalog::OutputScaling).

## Net fingerprint / upstream

- Fingerprint: D: hybrid shader identity + VP commit
- Upstream modules: `scaling.chroma_upscale`, `motion.consumers`, `scaling.geometry`

## How to build / test

Build the solution via the shared build-slot runner (see AGENTS.md); tests single-threaded; GPU tests only on mains with `VP_TEST_ADAPTER=NVIDIA`.

Placeholder tests:
- (none yet)

Isolation tests:
- AdaptiveDownscale tests
- D cost measured in VP first

Contract tests:
- D counts only without sharpness/detail/grain loss

Chain tests:
- pan shimmer test

## Motion-adapted blend and Stage 8b one-axis (2026-10-31)

- **Motion-adapted blend** (`adaptive_motion`, off by default: a candidate until the sweep in `tools/scaling_sweep/` decides). The sharper branch's weight (SSIM on a downscale, the CNN on an upscale) is multiplied per 16x16 block by a factor from the de-judder's field: 1 for a steady, trusted block, ramping by `smoothstep(adaptive_motion_speed_lo, adaptive_motion_speed_hi, speed)` to `adaptive_motion_floor` on fast motion (speed in picture heights per second: general over sizes and rates), the floor for untrusted blocks or frames; a one-pole over `adaptive_motion_smooth_ms` that follows each block's vector (no flicker at motion boundaries); bilinear between block centres in the blend. Lowering the weight only moves towards the faithful branch, so grain is kept. The camera model's per-block confidence multiplies the target when it lands (`MotionTarget`'s `confidence`, 1 today). No vectors (none running, NLS, a discontinuity): factor 1 (today's blend), shown as "Motion-adapted blend: no vectors on this frame (plain blend)". With it on, the de-judder estimate is requested like the grain map's. CPU mirror: `MotionTarget` / `MotionStep` / `MotionSpeed` in `AdaptiveDownscale.h`; the smoothing coefficient is the core unit `OnePole::AlphaForMs` (no private copy).
- **Stage 8b one-axis** (N9-P12): the upscale gate (`UpscaleAxesOf`) also opens for a width-only upscale with the height 1:1 (the height-only gate missed it); mixed frames (one axis up, one down) keep the old routing. A frame upscaled on one axis with the other 1:1 is **faithful only** (w = 0; SSimSuperRes gets a zero grain term, so it adds nothing) and any LUMA prescaler (a CNN doubler, recognised from its shader source by `CustomHookChain::IsLumaPrescaler`) is dropped from that frame's hooks, so the CNN invents no detail on the axis that is not upscaled. The faithful branch is already separable there (`adaptive_faithful` auto: the axes' ratios differ), which is identity on the 1:1 axis. Status: "Adaptive upscale: faithful only (one-axis upscale; CNN doubler skipped)" / "Adaptive upscale: CNN + faithful blend".
- **Optimal blend**: the non-net default stays VP's full blend (edge term, grain map, auto faithful, residual hold); `adaptive_w_base` / `adaptive_upscale_w_base` defaults are re-set from the downscale and upscale sweeps (`tools/scaling_sweep/`), re-run with the camera model on/off once it lands. The kit's locked set (w 0.2, ortho) stays a D/TrainKit concern only.
- Config UI controls for the `adaptive_motion*` keys: present since 81c38abe0 (the choice `adaptive_motion` and the four number fields, built by the adaptive scaler sections on the Scaling > Advanced card "Grain-aware scaler thresholds"); the earlier "not added yet" note was stale (P8-5, 2026-11-11). Their rows are in the Settings table above.

## Hybrid upscale (CF-2 B1, refs/123 v2 N1.2 / N1.4)

- The upscale form is the hybrid law, written once in `../shared/HybridBlend.h` (CPU + GLSL `hb_weight`): out = sharp + (1 - w)(alias_safe - sharp) on luma, w = clamp(w_base x b x (1 - (1 - e)(1 - g))) x m (the motion term after the clamp). Audit 2026-11-28 B1: TWO classical branches. sharp = libplacebo's main scaler with Bill's `upscaler` overridden from `upscale_sharp` + `upscale_sharp_antiring` (`AdaptiveDownscaleStage::ApplyLight`; Bill's key greyed with a pointer by `VpvUpscalerBillGrey.h`; a 2x LUMA prescaler there is kept as the CNN evaluation arm, status says so); alias_safe = the soft ScalerPass of `upscale_safe` (Catmull-Rom, Mitchell or hermite; never the downscale's polar / Lanczos faithful branch) from the PRE_KERNEL source. The one-axis form keeps the faithful 1-D Lanczos (doc 115 C32). Edge polarity (H4): a clean edge lifts the grain lean (sharp); the motion and bitrate leans are never lifted. Grain domain (H1): kP10gGrainLevel's N_b (source codes) is converted per pixel to the thresholds' 2.2 reference domain (`HybridBlend::GrainDomainSlope` / `hb_grain_slope`) on linear-light and PQ / HLG pictures, never refused (FIX-UPS-grain-G9). Any output ratio and unequal axes (`UpscaleBaseRatioOf`: PRE_KERNEL against the native source, 1 or 2).
- Edge term: the module's own measure acquires P1's kEdgeMap stage variant (CB-18 S18, `regions/MeasureDomain.h`; its status is `EdgeMapStatus()`). Grain term (switch-over): one seam (`AdaptiveDownscaleStage.cpp` ReadGrain), `Acquire(kP10gGrainLevel)` once per upscale frame; published = the blend reads the block's N_b (AD_GRAIN_PUBLISHED, RGBA32F per 16x16 source-luma block, bilinear between block centres, through the grain ramp with `GrainLevelEnergyScale()` 1.0, FIX-UPS-grain: measured at W4). Not published: g = `grain_floor` (the alias-safe lean; no private grain term on this form), shown as "Adaptive upscale grain: no grain level (alias-safe weight; <cause>)" and on the Fallbacks entry "adaptive upscale: no grain level, alias-safe grain weight (<cause>)". The private edge/grain interims are deleted.
- Motion term: `Acquire(kP3AnalysisField, AcquireForm::Gpu)` once per 2-axis upscale frame when `vectorsRun && !nlsUnknown` (`ReadUpscaleMotion`, holding `r.pin` in `AdaptiveDownscale::Motion::pin`, resolving `frameTrust` from `P3FieldFactsOf(r)->trust` or auxiliary `Host::motion` without ever falling back to `Host::motion().field`; the matcher is never started). Unavailable P3 (`no skeleton memo`, declined, no GPU texture, or no frame trust), NLS, vectors off, a drop or a resync: the motion floor (`adaptive_motion_floor`, the alias-safe lean), shown as "Adaptive upscale motion: no vectors (alias-safe weight) (<cause>)" and on the Fallbacks entry "adaptive upscale: no vectors, alias-safe weight (<cause>)"; a repeated frame keeps its verdict. One-axis / vectors off / unknown NLS do not call `Acquire(kP3AnalysisField)` and clear the motion pin. Audit 2026-11-28 M2: the downscale form takes its motion through the same Acquire seam and the same validity verdict (`MotionDiscontinuity`); no valid vectors = its plain blend (factor 1), shown as "Adaptive downscale motion: no vectors (plain blend) (<cause>)". M1: P3r (`kRefinedField`) is Acquired once per frame for both forms and its confidence multiplies into the motion target (`AD_REFINED`, the shared dispatch `AdaptiveDownscale::DispatchMotionMap`, also used by scaling/route_4k); absent (the producer is a placeholder today): "Motion-adapted blend: P3 confidence only (refined field not published: <cause>)".
- ScalerPass failure: the main scaler alone, Fallbacks entry "libplacebo main scaler alone (adaptive upscale failed on the GPU: alias-safe ScalerPass: <error>)" (`FallbackCatalog::OutputScalingUpscale`).

## Known issues / open items

- D cost unknown in VP (PyTorch bound 35.8 ms at 4K)
- D grain gate FAIL (0.75)

## How the code works

Checked against the code 2026-10-25 (M2 step 8 + WP-13).

### Public API

- `AdaptiveDownscale.h` (namespace `AdaptiveDownscale`): `Module` with two hooks, `Measure()` (PRE_KERNEL: edge and grain statistics, the grain map) and `Blend()` (POST_KERNEL: blends the SSIM / CNN picture with the faithful branch by a per-pixel weight). Per frame: `SetFrame(settings, sequence, frameSeconds)`, `SetUpscale(Upscale)` (the Stage 8b form), `SetSourceDownscales`, `SetMotion` / `ClearMotion` (residual stabilisation), `SetGrainField` / `ClearGrainField` (the 8-3 grain map). Readouts: `Active()`, `LastStats()`, `LastMapState()`, `GrainMap()`, `LastUpscaleRatio()`, `Failures()`. Helpers: `BitrateScale`, `BitrateAntiring`.
- `DownscaleLight.h`: `Downscales(source, target)`, `UseGammaLight(setting, source, target)`.
- `AdaptiveDownscaleStage.h` (WP-13): the host glue. `Register(Frame, Host, SharedState, hooks)`: upscale or downscale form, measure first, blend before SSimSuperRes or last, bitrate weighting, residual motion, grain field, the SSIM-missing log and the status tick. `ApplyLight(params, Light)`: the Stage 8-1 / 8b light domain. `UpscaleThisFrame()`.

### Data flow

The renderer (render thread, `RenderLocked`) calls `Register` after the user hooks and the VP calibration LUT are collected and before the sigma-delta's code-domain step. The stage asks the host (the `Host` callbacks) for the source monitor's bitrate reading, the NLS map, whether SSimDownscaler is submitted and the de-judder's field for this source frame, only where the code needs them. `SharedState` writes back the host members other host code reads: `bitrateWeightScale` (status line), `adaptiveGrainMapWanted` (the de-judder estimate runs for the map) and `adaptiveNoSsimLogged` (status line). `ApplyLight` runs on the frame's `pl_render_params` (the de-judder extras reuse them). The grain map also feeds the sigma-delta's grain tolerance and the LED highlight-grain suppression (host code).

### Threading

Render thread only. No locks.

### Config keys actually read

Per renderer profile (display-rule overrides): `adaptive_downscale`, `adaptive_w_base`, `adaptive_edge_lo`, `adaptive_edge_hi`, `adaptive_grain_lo`, `adaptive_grain_hi`, `adaptive_grain_floor`, `adaptive_grain_smooth_ms`, `adaptive_grain_shadow_bias`, `adaptive_chroma_ssim`, `adaptive_grain_map`, `adaptive_grain_map_smooth_ms`, `adaptive_faithful` (retired values migrated), `adaptive_upscale`, `adaptive_upscale_w_base`, `adaptive_upscale_superres_scale`, `downscale_light` and `upscale_light` (`linear` / `gamma`), `ssim_bitrate_aware`, `ssim_bitrate_floor`, `cnn_residual_stabilise`, `ssim_residual_stabilise`, `residual_stabilise_grain_guard`. `fbo_float32` (Beta builds: every libplacebo FBO in rgba32f; decided by the setting alone, also with the scaling.output slot off; off in the Original pathway; the Stable 7.360 lane has no such switch and is shown as `picture precision`, below 12-bit). Read here but owned elsewhere: `low_bitrate_handling` (input.source_analysis). `hybrid_refine_d` is planned (not read).

### Fallbacks a user sees

- `picture precision` under "Fallbacks engaged": the libplacebo intermediates are float16 (Stable 7.360 lane, or `fbo_float32` off). Synced every frame from `CollectFrameHooks` (VP-V/segments/CoreSegments.inl; ReportRenderErrors stays a pure move), and released in the Original pathway. The Config process cannot know which libplacebo lane the renderer loaded, so the Stable-lane label is shown only through the live fallbacks line (`config.live.fallbacks`), never as a static Config note.
- `output scaling` under "Fallbacks engaged" (`FallbackCatalog::OutputScaling`): adaptive downscale on but SSimDownscaler not in the shader list (libplacebo's downscaler), or the blend failed on the GPU on the last frame (plain SSIM). Engaged through `AdaptiveDownscaleStage::Stage::Fallback` (the fix after the WP-13 move; findings 2026-10-25).
- The custom-shader status line also says "Adaptive downscale: needs SSimDownscaler" / "idle" / "measuring".
- "Adaptive downscale: edge map unavailable (<cause>)": the shared kEdgeMap product was not served for the measured picture (that frame's measure skipped); "Adaptive downscale: edge map computed in the module (no skeleton memo)": no memo in this host.
- The grain map not used with an unknown NLS shader: per-frame grain (logged once). A designed path, not a downgrade.

### What it needs to be lifted

libplacebo (hooks, dispatch, filters), `pch.h`, `VP-V/modules/scaling/output/NlsMaskMapping.h` (this folder), `VP-V/modules/motion/consumers/OcclusionMaskHook.h`, `vprenderer/GrainPreserve.h`, `CustomHookChain` (output.dither) for SSimSuperRes's parameter, `DebugLog.h`, `GeneralRateLog.h`. The SSIM shaders stay in `shaders/`.

### Test it standalone

- CPU: `OutputGlueStagesTests` methods `Adaptive*` and `DownscaleLight*`; `PostMergeAudit20261017Tests`; `EdgeMapStageOrdinalTests` (tests/EdgeMapStageOrdinalTests.cpp); `MeasureEdgeMapTests` (tests/MeasureEdgeMapTests.cpp: the X5 key through the owner's Acquire, the visible Unavailable, one compute per (seq, picture) and the ahead cost per fill held at once, a cadence-repeat seal not multiplying it, the no-memo dispatch).
- GPU (WARP unless `VP_TEST_GPU=hardware`; only when allowed): `LibplaceboLutParserTests` Stage 8 methods, `OutputGlueStagesGpuTests.AdaptiveUpscaleStageRendersTodaysCodes` (Category GpuHardware).

`vstest.console.exe x64\Release\VideoProcessor-Test.dll /Platform:x64 /TestCaseFilter:"FullyQualifiedName~OutputGlueStagesTests|FullyQualifiedName~PostMergeAudit20261017Tests" /Logger:"trx;LogFileName=scaling_output.trx"`

## Where the code lives (live file list)

Code location: **migrated**. The authoritative list is `live_files` in [MANIFEST.json](MANIFEST.json).

- `src/VP-V/modules/scaling/output/AdaptiveDownscale.cpp`
- `src/VP-V/modules/scaling/output/AdaptiveDownscale.h`
- `src/VP-V/modules/scaling/output/DownscaleLight.h`
- `shaders/SSimDownscaler.glsl`
- `shaders/SSimSuperRes.glsl`
- `src/VP-V/modules/scaling/output/AdaptiveDownscaleStage.h`
- `src/VP-V/modules/scaling/output/AdaptiveDownscaleStage.cpp`
- `src/VP-V/modules/scaling/output/EdgeMapStageOrdinal.h` (the kEdgeMap stage key's picture ordinal, CB slice 18 S3)
- `src/VP-V/modules/scaling/output/MeasureEdgeMap.h` (the measure's edge-map source: memo Acquire or no-memo dispatch, CB-18 SHOULD-1 seam)

Forwarding headers (legacy path; removed in M2 step 0): `src/VideoProcessor-Lib/vprenderer/AdaptiveDownscale.h`, `src/VideoProcessor-Lib/vprenderer/DownscaleLight.h`.

The forwarders stay for LibplaceboVideoRenderer.cpp (Bill's host) and the upstream LibplaceboLutParserTests.cpp / ConfigFileTests.cpp, which this move does not edit. The SSIM shaders stay in shaders/ (runtime layout). AdaptiveDownscaleStage.* is the host glue (WP-13): the host's call sites are in docs/design/m2-output-callsites.patch.

## Migration directive

Code moves into this folder only when this slot is touched (opportunistic until M1, a dedicated phase after M1, finished by M2). A move = `git mv` + project/include updates + this module's `live_files` + `docs/design/components-master.json` (regenerate with `python tools/check_module_manifests.py --write`) in the SAME commit, with the build, this module's tests and the chain-gate subset passing. Never leave a copy behind; one module per change; never during a release/deploy window. Update this README in the same commit as any slot change.

## Links

- Design: [VP-pipeline-final.md](../../../../../docs/design/VP-pipeline-final.md)
- Slot data: [slots.json](../../../../../docs/design/slots.json)
- Decisions: ADR-0012 in [docs/decisions](../../../../../docs/decisions/README.md)

<!-- vpv-settings-tests:begin (generated by tools/vpv_tests/seed_module_readmes.py) -->

## Settings

- Keys: `adaptive_downscale`, `adaptive_w_base`, `adaptive_edge_lo`, `adaptive_edge_hi`, `adaptive_grain_lo`, `adaptive_grain_hi`, `adaptive_grain_floor`, `adaptive_grain_smooth_ms`, `adaptive_grain_shadow_bias`, `adaptive_chroma_ssim`, `adaptive_grain_map`, `adaptive_grain_map_smooth_ms`, `adaptive_faithful`, `adaptive_upscale`, `adaptive_upscale_w_base`, `adaptive_upscale_superres_scale`, `upscale_sharp`, `upscale_safe`, `upscale_sharp_antiring`, `downscale_light`, `upscale_light`, `ssim_bitrate_aware`, `ssim_bitrate_floor`, `cnn_residual_stabilise`, `sharp_residual_stabilise`, `ssim_residual_stabilise`, `residual_stabilise_grain_guard`, `fbo_float32`, `adaptive_motion`, `adaptive_motion_speed_lo`, `adaptive_motion_speed_hi`, `adaptive_motion_floor`, `adaptive_motion_smooth_ms`.
- Planned keys (not yet implemented): `hybrid_refine_d`.
- Tiers: Classic Lanczos; Low..Upper hybrid; Upper + D.
- VP-V page, Scaling tab: tiers Classic / Low / Mid; tier keys `adaptive_downscale`, `adaptive_w_base`, `source_resolution`.
- Listed under the tier: `adaptive_faithful`, `adaptive_grain_map`, `ssim_bitrate_aware`, `ssim_residual_stabilise`, `sharp_residual_stabilise`, `adaptive_upscale`, `upscale_sharp`, `upscale_safe`.
- Plain-language guide: [docs/settings/VP-settings-reference.md#5-scaling](../../../../../docs/settings/VP-settings-reference.md#5-scaling).
- Fallback entry ("Fallbacks engaged"): `Output scaling: Lanczos (hybrid unavailable: <reason>)`.

## Tests

- Placeholder (byte-identity on/off, zero cost): MISSING.
- Isolation (fixed inputs, expected outputs, cost): AdaptiveDownscale tests; D cost measured in VP first.
- Contract (formats, geometry, fallback entry): D counts only without sharpness/detail/grain loss.
- Chain (total delay at the 4/3/2-frame budgets): pan shimmer test.
- Combinations: pairwise / high-risk / random lines in `tests/vpv/` that set this slot's unit (`tools/run_combinations.ps1`); matrix: `docs/design/slot-test-matrix.md`.

<!-- vpv-settings-tests:end -->

## Private GPU textures (skeleton rule)

This module still creates its own GPU textures (see the static test src/VP-V/tests/PrivateTextureScanTests.cpp). It migrates in SA6/SA7/SA8/SA12 (doc D:\codex\vp-handover\51-skeleton-adoption-audit.md section 6): per-render temporaries move to the shared scratch arena (src/VP-V/core/ScratchArena.h) and kept state to skeleton product nodes.

## FIX-12BIT-1 before/after (S-12BIT, refs/119 #29)

`fbo_float32` is decided by the setting alone, no longer by the `scaling.output` slot. Measured values are filled in at TRAIN-1.

| Case | Before | After | Expected | Measured |
|---|---|---|---|---|
| 10-bit picture, Beta lane, `fbo_float32` auto, slot on | f32 intermediates | f32 intermediates | 0 code difference | pending TRAIN-1 |
| 10-bit picture, Beta lane, slot off (profile with `scaling.output` off) | f16 intermediates (up to about 1 code of 12-bit error near white) | f32 intermediates | 0 codes at 10-bit output; 12-bit path gains the precision | pending TRAIN-1 |
| Slot-off bandwidth (FBO read/write) | f16 | f32, about 2x intermediate bandwidth for those profiles | GPU frame-time rise only for slot-off profiles, to be timed on the laptop RTX 3050 Ti | pending TRAIN-1 |
| Stable 7.360 lane | f16 (no flag) | f16, now labelled "picture precision ... below 12-bit" | label shown, no pixel change | pending TRAIN-1 |
| `SyncFallback` cost per frame | none | two compares plus a registry sync, no string work when unchanged | below measurement noise | pending TRAIN-1 |

## Grain energy from the shared products (X5-GRAIN-P10)

The scalar grain term (`grain_scale`, the ramp over `grain_lo` / `grain_hi`) derives its energy from the one shared grain
estimate instead of a private Laplacian: P10's per-block grain level N (a variance), mapped to the Laplacian-per-sigma units the
ramp is defined in (`kEdgeEnergyPerSigma` = sqrt(20) * sqrt(2/pi) = 3.568, the mean |discrete Laplacian| of unit white noise; a
derivation, not a fitted figure), weighted per block by the shadow law (`shadow_bias`, unchanged) of P11's block mean luma, over
P11's flat coverage (picture share x off-edge share). `grain_lo` / `grain_hi` keep their meaning. The per-block `GrainError`
map (`MAP_BODY`) is the motion product's and is unchanged.

The host supplies `AdaptiveDownscale::GrainSource` (P10 blocks, P11 S0 and S4, the block size, the code-unit scale to 8-bit codes and
the source crop) through `AdaptiveDownscaleStage::Host::grainSource`. The private Laplacian partial sums (`MEASURE_BODY`,
`FINAL_BODY_A`) give the energy instead, nothing latched, in four cases. `LastGrainSourceUse()` and the status line name the
reason (gate cb-u1 r1, 2026-11-21):
- not supplied: the callback is null, a texture is missing, or the three grids differ (`GrainSource::SameGrid`, SHOULD 5);
- measure domain: the measure domain is linear or HDR (`domain.mode` > 0). P10 N is in source codes there, not the ramp's gamma
  units, so the shared products are not bound (MUST 6);
- no usable block: the products were bound, but the read-back frame had no usable block. The final pass writes a stats tag
  (w = 2: energy from P10 / P11, w = 1: own estimate), so the status is never "shared" on such a frame (MUST 5);
- shared: the read-back frame's energy came from P10 / P11;
- pending (gate cb-u1 r2): the products are bound, but the statistics read back so far are of frames that did not bind them (the
  read-back lags a few frames). Each stats slot remembers whether its pass bound the products, so the first frames after binding
  are never a transient "no usable block".

When the host offers the products but they are not used, `Stage::GrainSourceFallback()` engages FallbackCatalog
"product.adaptive_downscale" with the reason (SHOULD 6); pending engages nothing. The grain decision is a classical cause and owns the bare
id: the host syncs it with `FallbackCatalog::Sync(registry, GrainSourceFallback())`. The temporal-detail read path is keyed by cause
("product.adaptive_downscale [td: ...]", `TdProducts::FallbackKey`) and the host syncs it with `TdProducts::SyncRead`. They are two
entries by design (gate cb-u1 r3 MUST 1). The per-block non-finite test uses the IEEE bit pattern (SHOULD 2).
`kEdgeEnergyPerSigma` is 3.5682482 (SHOULD 1). The white-noise mapping still needs the registered GPU calibration
(FIX-X5-GRAIN-P10) before a host wires the source. Once the host
supplies the source on every frame the private partial terms (`MEASURE_BODY` lap / flat_px, the `AD_P10`-less branch) are deleted.
The catalog row 3 path is `VP-V/modules/scaling/output/AdaptiveDownscale`. Row 3 declares only what this module reads today
(check_private_copies X8, 2026-11-21 A20-CB fix): it has no skeleton `Acquire` of P4, P10 or P11, P4 is not read at all, and P10 /
P11 arrive only through `Host::grainSource`, which no host supplies yet. So the row declares none of the three. Its lag-1 reads
(P14 source identity, P14g source geometry) are unchanged. P10 and P11 are declared again when the module acquires them itself
(REBASE-ON-CA, with C5+A). The design decision is that a declaration follows the code, so the product graph never orders or
keeps a product for a read that does not happen. Registered change: FIX-X5-GRAIN-P10 (before / after
grain_scale trace and X5AbCapture CSV on the D8 clip set and two grainy clips; the calibration check is a GPU measurement).
