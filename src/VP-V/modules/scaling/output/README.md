# Output scaling (hybrid SSIM + D) (`scaling.output`)

Unit: **scaling** | side: processing | order: 160 | status: **partial** | hook point: libplacebo

## Purpose / why

Scale to the output active size inside libplacebo: hybrid SSIM downscale (adaptive_w_base 0.2) with the optional D refine add-on; Lanczos fallback; polar retired.

## Contract

- Input: processing-size picture; D runs in the VP NetRunner inside AdaptiveDownscale's POST_KERNEL hook (light domain locked in its fingerprint, barrier R8)
- Output: output-size picture (linear or gamma light per downscale_light)
- Geometry: output active area
- Delay share: 0 frames
- Look-ahead: none

## Settings

- Existing keys: `adaptive_downscale`, `adaptive_w_base`, `adaptive_edge_lo`, `adaptive_edge_hi`, `adaptive_grain_lo`, `adaptive_grain_hi`, `adaptive_grain_floor`, `adaptive_grain_smooth_ms`, `adaptive_grain_shadow_bias`, `adaptive_chroma_ssim`, `adaptive_grain_map`, `adaptive_grain_map_smooth_ms`, `adaptive_faithful`, `adaptive_upscale`, `adaptive_upscale_w_base`, `adaptive_upscale_superres_scale`, `adaptive_upscale_one_axis`, `downscale_light`, `upscale_light`, `ssim_bitrate_aware`, `ssim_bitrate_floor`, `cnn_residual_stabilise`, `ssim_residual_stabilise`, `residual_stabilise_grain_guard`, `fbo_float32`, `adaptive_motion`, `adaptive_motion_speed_lo`, `adaptive_motion_speed_hi`, `adaptive_motion_floor`, `adaptive_motion_smooth_ms`
- Planned keys: `hybrid_refine_d`
- Tiers: Classic Lanczos; Low..Upper hybrid; Upper + D

## Fallbacks

- "Fallbacks engaged" entry: output scaling: libplacebo downscaler (SSimDownscaler not in the shader list) | plain SSIM (adaptive downscale failed on the GPU)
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

- **Motion-adapted blend** (`adaptive_motion`, off by default: a candidate until the sweep in `tools/scaling_sweep/` decides). The sharper branch's weight (SSIM on a downscale, the CNN on an upscale) is multiplied per 16x16 block by a factor from the de-judder's field: 1 for a steady, trusted block, ramping by `smoothstep(adaptive_motion_speed_lo, adaptive_motion_speed_hi, speed)` to `adaptive_motion_floor` on fast motion (speed in picture heights per second: general over sizes and rates), the floor for untrusted blocks or frames; a one-pole over `adaptive_motion_smooth_ms` that follows each block's vector (no flicker at motion boundaries); bilinear between block centres in the blend. Lowering the weight only moves towards the faithful branch, so grain is kept. The camera model's per-block confidence multiplies the target when it lands (`MotionTarget`'s `confidence`, 1 today). No vectors (none running, NLS, a discontinuity): factor 1 (today's blend), shown as "Motion-adapted blend: no vectors on this frame (plain blend)". With it on, the de-judder estimate is requested like the grain map's. CPU mirror: `MotionTarget` / `MotionStep` / `MotionAlpha` / `MotionSpeed` in `AdaptiveDownscale.h`.
- **Stage 8b one-axis** (N9-P12): the upscale gate (`UpscaleAxesOf`) also opens for a width-only upscale with the height 1:1 (the height-only gate missed it); mixed frames (one axis up, one down) keep the old routing. A frame upscaled on one axis with the other 1:1 is **faithful only** (w = 0; SSimSuperRes gets a zero grain term, so it adds nothing) and any LUMA prescaler (a CNN doubler, recognised from its shader source by `CustomHookChain::IsLumaPrescaler`) is dropped from that frame's hooks, so the CNN invents no detail on the axis that is not upscaled. The faithful branch is already separable there (`adaptive_faithful` auto: the axes' ratios differ), which is identity on the 1:1 axis. Status: "Adaptive upscale: faithful only (one-axis upscale; CNN doubler skipped)" / "Adaptive upscale: CNN + faithful blend".
- **One-axis sharp branch** (`adaptive_upscale_one_axis`: faithful | sharp_kernel | edge_directed; faithful by default and in the Original pathway until the one-axis sweep in `tools/scaling_sweep/` decides; owner 2026-10-31, no CNN round trip). With a sharp choice a one-axis upscale runs two single-axis passes from the source-resolution picture (`OneAxisSharp.h`): a 1-D Lanczos 3 faithful branch (anti-ringing on the two central taps) and the sharp branch's luma - *sharp_kernel*: the line de-blurred by `KernelInverse::RegularisedInverse` of the cubic B-spline's sampled kernel (lambda 1/18), then a 1-D Lanczos 4 with the same anti-ringing; *edge_directed*: 1-D WENO (three cubic stencils over six samples, smoothness-weighted: a quintic on smooth content, the edge-free stencil next to an edge). The blend is the two-axis one with the sharp luma in place of the CNN's: w = w_base x grain term [x motion factor]; out = faithful + w (sharp - faithful) on luma, chroma the faithful branch's, SuperRes handed 0. Every output pixel reads only its own source line on the unchanged axis (nearest index), so that axis is never resampled. Status: "Adaptive upscale: one-axis sharp kernel (1-D de-blur + Lanczos 4) + faithful blend (...)" from the branch the last measured frame ran. The CNN residual hold (`cnn_residual_stabilise`) is skipped on these frames (it moves the residual along the vectors in 2-D, which would resample the unchanged axis). CPU reference + tests: `tests/AdaptiveScalingOneAxisSharpTests.cpp` (CPU and GpuWarp classes).
- **Optimal blend**: the non-net default stays VP's full blend (edge term, grain map, auto faithful, residual hold); `adaptive_w_base` / `adaptive_upscale_w_base` defaults are re-set from the downscale and upscale sweeps (`tools/scaling_sweep/`), re-run with the camera model on/off once it lands. The kit's locked set (w 0.2, ortho) stays a D/TrainKit concern only.
- Config UI controls for the `adaptive_motion*` keys: not added yet (expert/sweep keys; follow-up under this module or `control/`).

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

Per renderer profile (display-rule overrides): `adaptive_downscale`, `adaptive_w_base`, `adaptive_edge_lo`, `adaptive_edge_hi`, `adaptive_grain_lo`, `adaptive_grain_hi`, `adaptive_grain_floor`, `adaptive_grain_smooth_ms`, `adaptive_grain_shadow_bias`, `adaptive_chroma_ssim`, `adaptive_grain_map`, `adaptive_grain_map_smooth_ms`, `adaptive_faithful` (retired values migrated), `adaptive_upscale`, `adaptive_upscale_w_base`, `adaptive_upscale_superres_scale`, `adaptive_upscale_one_axis`, `downscale_light` and `upscale_light` (`linear` / `gamma`), `ssim_bitrate_aware`, `ssim_bitrate_floor`, `cnn_residual_stabilise`, `ssim_residual_stabilise`, `residual_stabilise_grain_guard`. `fbo_float32` (Beta builds: every libplacebo FBO in rgba32f; a scaling.output VP addition, off with the slot off and in the Original pathway). Read here but owned elsewhere: `low_bitrate_handling` (input.source_analysis). `hybrid_refine_d` is planned (not read).

### Fallbacks a user sees

- `output scaling` under "Fallbacks engaged" (`FallbackCatalog::OutputScaling`): adaptive downscale on but SSimDownscaler not in the shader list (libplacebo's downscaler), or the blend failed on the GPU on the last frame (plain SSIM). Engaged through `AdaptiveDownscaleStage::Stage::Fallback` (the fix after the WP-13 move; findings 2026-10-25).
- The custom-shader status line also says "Adaptive downscale: needs SSimDownscaler" / "idle" / "measuring".
- The grain map not used with an unknown NLS shader: per-frame grain (logged once). A designed path, not a downgrade.

### What it needs to be lifted

libplacebo (hooks, dispatch, filters), `pch.h`, `VP-V/modules/scaling/geometry/NlsMaskMapping.h`, `VP-V/modules/motion/consumers/OcclusionMaskHook.h`, `vprenderer/GrainPreserve.h`, `CustomHookChain` (output.dither) for SSimSuperRes's parameter, `DebugLog.h`, `GeneralRateLog.h`. The SSIM shaders stay in `shaders/`.

### Test it standalone

- CPU: `OutputGlueStagesTests` methods `Adaptive*` and `DownscaleLight*`; `PostMergeAudit20261017Tests`.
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

- Keys: `adaptive_downscale`, `adaptive_w_base`, `adaptive_edge_lo`, `adaptive_edge_hi`, `adaptive_grain_lo`, `adaptive_grain_hi`, `adaptive_grain_floor`, `adaptive_grain_smooth_ms`, `adaptive_grain_shadow_bias`, `adaptive_chroma_ssim`, `adaptive_grain_map`, `adaptive_grain_map_smooth_ms`, `adaptive_faithful`, `adaptive_upscale`, `adaptive_upscale_w_base`, `adaptive_upscale_superres_scale`, `adaptive_upscale_one_axis`, `downscale_light`, `upscale_light`, `ssim_bitrate_aware`, `ssim_bitrate_floor`, `cnn_residual_stabilise`, `ssim_residual_stabilise`, `residual_stabilise_grain_guard`, `fbo_float32`, `adaptive_motion`, `adaptive_motion_speed_lo`, `adaptive_motion_speed_hi`, `adaptive_motion_floor`, `adaptive_motion_smooth_ms`.
- Planned keys (not yet implemented): `hybrid_refine_d`.
- Tiers: Classic Lanczos; Low..Upper hybrid; Upper + D.
- VP-V page, Scaling tab: tiers Classic / Low / Mid; tier keys `adaptive_downscale`, `adaptive_w_base`, `source_resolution`.
- Listed under the tier: `adaptive_faithful`, `adaptive_grain_map`, `ssim_bitrate_aware`, `ssim_residual_stabilise`, `cnn_residual_stabilise`, `adaptive_upscale`.
- Plain-language guide: [docs/settings/VP-settings-reference.md#5-scaling](../../../../../docs/settings/VP-settings-reference.md#5-scaling).
- Fallback entry ("Fallbacks engaged"): `Output scaling: Lanczos (hybrid unavailable: <reason>)`.

## Tests

- Placeholder (byte-identity on/off, zero cost): MISSING.
- Isolation (fixed inputs, expected outputs, cost): AdaptiveDownscale tests; D cost measured in VP first.
- Contract (formats, geometry, fallback entry): D counts only without sharpness/detail/grain loss.
- Chain (total delay at the 4/3/2-frame budgets): pan shimmer test.
- Combinations: pairwise / high-risk / random lines in `tests/vpv/` that set this slot's unit (`tools/run_combinations.ps1`); matrix: `docs/design/slot-test-matrix.md`.

<!-- vpv-settings-tests:end -->
