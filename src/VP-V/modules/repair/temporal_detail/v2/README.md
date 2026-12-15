# Temporal Detail v2 (`src/VP-V/modules/repair/temporal_detail/v2/`)

> **Quick-Start Map for Developers & AI Leads:** Read this file first before modifying or adding any TD v2 feature. Almost every RealTime 4K60 optimization, norm16 format, chroma fast-path, blind peak detector, DPB detail bank, and region-tailoring control is **already implemented and tested** below — check the feature matrix before writing anything new.

---

## 1. File Map (Where Everything Lives)

| File | Role |
|---|---|
| `TdV2Config.h` | `Config`, `Preset` (`Reference`, `RealTime`), `MakePreset()`, **`MakeRealTime4k60Preset()`**, `ShortcutLedger()` (`SC-01..SC-15`), `ResolveAdaptiveKCap()` |
| `TdV2Settings.h` | INI / sidecar settings parser & defaults (`Mode::Off` by default; `ApplyOriginalPathwayOverride`) |
| `TdV2BlendMath.h` | Shared band gains, A1/A2/A3 estimators, Chan-Pebay moments, active-set K×K solver, Huber & Parseval bounds |
| `TdV2FrameRole.h/.cpp` | TD's own CPU pixel measures that can fill frame-role evidence (coding-grid stand-in, non-block step estimator, A2e prior, aligned sharpness, Pass 3B forensic signals `TD-GOP-PEAK-V2`) and using-declarations of the shared frame-role types. The frame-role DETECTOR moved (FP3) to `input/source_analysis/identity/quality_pattern/FrameRoleDetector.h` (`QualityPattern::FrameRoleDetector`, one copy) |
| `TdV2FrameRoleInput.h` | TD reads the shared frame-role product: `FrameRoleInputFromView` -> `{role, isConfirmedPeak, provisional}`, engaging `StandInKind::P15FramePattern` only when the record is not produced or provisional |
| `TdV2SharedProducts.h` | FP4 readers of the shared P16 summary / focus map / face mask: `SharedCodingGridSource` (ICodingGridSource over `SummaryRegistry`), `FocusCellsFrom`, `FaceMaskCellsFrom`; each engages its stand-in only when the product is absent (`../host/TdHostConnection.h` is the caller) |
| `TdV2Scheduler.h` | Reference selection, GOP cadence & budget scheduling |
| `TdV2ReferenceEngine.h/.cpp` | Canonical CPU reference engine (1:1 ground-truth oracle for GPU parity `<= 1e-3` 10-bit codes) |
| `TdV2Gpu.h/.cpp` | Luma GPU engine (`TdV2GpuEngine`), `ArenaRequestsForConfig()`, `ExecuteGpuCore()`, Pass 1–5 orchestration, `BandRingSlot`, `FeatureTextureIdle::Releaser` |
| `TdV2Shaders.h/.cpp` | All Luma D3D11/GLSL compute shaders (`Pass 0` .. `Pass 5` + DPB Kalman + `BandMemo` + `BandRing`) |
| `TdV2Chroma.h/.cpp` | Canonical CPU Chroma engine (`TdV2ChromaEngine`, 4:2:0 / 4:2:2 / 4:4:4 sited coded-grid recovery) |
| `TdV2ChromaGpu.h/.cpp` | Chroma GPU engine (`TdV2ChromaGpuEngine`) + all Chroma compute shaders (`Pass C0` .. `Pass C5`), `ArenaRequestsForConfig()` |
| `TdV2GpuLateCarry.h` | Owner D5 GPU LateCarry controller (`FeatureTextureIdle::Releaser`, persistent VRAM budget) |
| `TdV2GrainQ5.h`, `TdV2CameraStep.h`, `TdV2Metrics.h`, `TdV2StandIns.h` | Grain-floor Q5 coupling, camera step helpers, metrics, visible stand-in registry |
| `shaders/TdV2Shaders{MotionDecompose,TemporalSolve,MergeAndAnchor,BlendAndGuard}.cpp` | Split Luma GLSL compute shader TUs for `TdV2Shaders.h` (Pass 1A–5, EB, DPB, Anchor, Chroma apply, Quality evidence) |
| `gpu/TdV2Gpu{Internal.h,Resources.cpp,StagingAndAux.cpp,PassRunner.cpp}` | Split Luma GPU TUs for `TdV2Gpu.h` (Detail/VRAM/arena resources, CPU staging/BandRing/aux, `ExecuteGpuCore()` Pass 1–5 runner) |
| `chroma/TdV2Chroma{SitingAndWarp,AnchorCanvas,GpuInternal.h,GpuResources,ShadersFront,ShadersBack}.*` | Split CPU & GPU Chroma TUs for `TdV2Chroma.h` and `TdV2ChromaGpu.h` (siting/warp, anchor canvas, VRAM/arena/staging, front & back shaders) |
| `cpu/TdV2RefWarpAndFilters.cpp` | Split CPU Reference helper TU for `TdV2ReferenceEngine.h` (warp, band split, motion gate, spatial Huber/edge weights) |
| `../host/TdHost{Internal.h,ProductReaders.cpp,Lifecycle.cpp}` | Split Stage-4 live host bridge TUs for `TdHostConnection.h` (`LiveGpuRuntime`, product/mask/shader readers, status/demand/lifecycle) |

---

## 2. Already-Implemented Feature & Shortcut Matrix (DO NOT REWRITE!)

| ID / Wave | Config Toggle(s) | What Is Already Built & Verified | Default in `MakePreset(RealTime)` | Default in `MakeRealTime4k60Preset()` |
|---|---|---|---|---|
| **SC-01** | `momentPoolRadiusCells` | H-band pooling radius `3×3` (Ref) vs `1×1` (RT); L stays `5×5`, M stays `3×3` | **ON** (`0`) | **ON** (`0`) |
| **SC-02** | `enableLongAnchor` | Long-reach I-anchor `y_4` (Ref) vs local peaks+carry only (RT) | **ON** (`false`) | **ON** (`false`) |
| **SC-03** | `cellProjIterations` | Cell POCS iterations `2` (Ref) vs `1` (RT) | **ON** (`1`) | **ON** (`1`) |
| **SC-04** | `enableEdgeAwareWeightUpsample` | Clean-luma-guided edge-aware weight upsampling in Pass 3A | OFF | OFF |
| **SC-05** | `enableHalfResLowBandSplit` | Half-res `(L, D3)` via U2 `HalfSigma` + full-res `(M, H)` (CPU + GPU 1:1) | **ON** | **ON** |
| **SC-06** | `enableNorm16RealTimeBands` | 16-bit UNORM bands (**never FP16!**): Luma `RG16` bands + `R16` `warpedVal`; Chroma `RG16` L + **`RGBA16` MH** on `ScratchArena` (`sourceBits <= 12`, BTB/WTW `[-0.25, +1.25]` affine map) | OFF | **ON** |
| **SC-07** | `enableHalfResChromaL` | Half-res Chroma `L` band (Chroma `M` & `H` stay 100% full coded res) | OFF | **ON** |
| **SC-08** | `enableCheckerboardCellStats` | 50% checkerboard cell stats (**measured -4.7% slower on HW — leave OFF**) | OFF | OFF |
| **SC-09** | `enableBilinearHardwareWarp` | Tight-LDS 2×2 bilinear warp (both Luma `p1_warp` & Chroma `c1_warp`) vs 4×4 Catmull-Rom | OFF | **ON** |
| **SC-10** | `enableRoleAdaptiveK`, `enableAuto4k60SingleRef`, `enableAuto4k60LmOnly`, `enableCoverageAdaptiveK` | Role-adaptive K (`K=0` clean peak, `K=1` shallow dip, `K=2` deep valley), 4K60 K=1 cap & auto 4K60 L+M-only, coverage hysteresis | OFF | `enableRoleAdaptiveK`, `enableAuto4k60SingleRef`, `enableAuto4k60LmOnly` **ON** (`enableCoverageAdaptiveK` OFF) |
| **SC-11** | `realTimeLmOnly` | L+M only tier (leaves H bit-exact untouched, skips Layer-4 guard completely) | OFF | OFF |
| **SC-12** | `chromaReuseLumaWeights`, `enableLeanChromaLumaReuse` | Chroma reuses Luma `motionGate`, `cellWeights`, `cellDiagC` (skips C2A/C2EB/C2B + `0.00 MiB` persist VRAM) | OFF | `enableLeanChromaLumaReuse` **ON** |
| **SC-13** | `enablePhaseATileEarlyOut` | Zero-loss bar/face/zero-weight tile skips + skip unused `outClean`/`carryClean` writes | OFF | **ON** |
| **SC-14** | `enableBandRingCache`, `disableBandRingAt4k` | 6-slot (`kBandRingSlots = 6`) decoded-frame band ring cache (identity-exact reuse + automatic warp→decompose fallback); `disableBandRingAt4k = true` saves `-237.30 MiB` persistent VRAM at `>= 3840x2160` | OFF | **ON** (`disableBandRingAt4k = true`) |
| **SC-15** | `enableActiveCornerHuberRenorm` | Active-corner surviving Huber weight renormalization | OFF | **ON** |
| **Pass 3B** | `enableForensicGopPeakV2` | Forensic blind keyframe/peak detector (skip-grain-freeze, 8×8 AC sparsity, bidir innovation, cadence lock) | OFF | OFF |
| **Pass 3C** | `enableDpbDetailBankV2` | Shot-scoped persistent Keyframe Detail Bank (homography, Kalman 1/σ², 2-vs-1 L voter, Salvi 3×3 clamp; wired to `td_anchored_carry = on`, OFF by default) | OFF | OFF |
| **Stage A4-1** | `enableRegionTailoring`, `bokehMatchDelta`, `enableRegionDeband` | Per-region C¹ Hermite modulation (focus, texture, edge, grain) + matched-bokeh L-band deband | OFF | OFF |
| **Idle Reclaim** | `FeatureTextureIdle::Releaser` | Idle VRAM teardown (`TickIdle` / `HasReleasableGpuResources`) on Luma, Chroma, and LateCarry | Always wired | Always wired |

---

## 3. How to Call TD v2 (Minimal Zero-Copy GPU Recipe)

```cpp
// 1. Build config (NEVER mutate Mode::Off default unless user enabled TD):
TdV2::Config cfg = TdV2::MakeRealTime4k60Preset(TdV2::Mode::On);
cfg.chromaReuseLumaWeights = true;
// Optional for fastest 4K Luma ALU on throttled GPUs: keep Luma FP32 bands while keeping Chroma norm16+halfL+lean!

// 2. Reserve ScratchArena using the CONFIG-AWARE request builders (NOT the legacy unconfigured overloads!):
auto lumaReqs   = TdV2::Gpu::TdV2GpuEngine::ArenaRequestsForConfig(gpu, w, h, cfg);
auto chromaReqs = TdV2::Gpu::TdV2ChromaGpuEngine::ArenaRequestsForConfig(gpu, w, h, codedSub, delivFmt, cfg);

// 3. Process Luma -> export lumaCellWeightsTex / lumaCellDiagCTex / lumaMotionGateTex to Chroma:
TdV2::Gpu::TdV2GpuEngine lumaEng(cfg);
lumaEng.ProcessFrameGpu(gpu, dispatch, lumaIn, lumaOut, &arena);

// 4. Process Chroma reusing Luma weights/diagC/motionGate:
TdV2::Gpu::TdV2ChromaGpuEngine chromaEng(cfg);
chromaIn.lumaCellWeightsTex = lumaOut.lumaCellWeightsTex;
chromaIn.lumaCellDiagCTex   = lumaOut.lumaCellDiagCTex;
chromaIn.lumaMotionGateTex  = lumaOut.lumaMotionGateTex;
chromaEng.ProcessChromaGpu(gpu, dispatch, chromaIn, chromaOut, &chromaArena);
```

---

## 4. Measured RTX 3050 Ti Hardware Breakdown & Bottleneck Diagnosis (2026-12-04)

Measured on **NVIDIA GeForce RTX 3050 Ti Laptop GPU** (`915 MHz` steady thermal clock, `128-bit` `5501 MHz` GDDR6, `100%` active full-screen NonReference frames):

### Summary Timings & Arena VRAM
| Path | Pre-P3 | Baseline `RealTime` (FP32) | **`RealTime4k60` (`RG16`/`RGBA16` + Half-L + LDS Bilinear + 2-Blur P4 + Hoisted P3)** |
|---|---:|---:|---:|
| **1080p Luma `K=1` / `K=2`** | `4.31 / 7.13 ms` | `4.83 / 6.49 ms` (`117 MiB`) | **`3.66 / 6.48 ms`** (`87.4 MiB`, **-25% VRAM**) |
| **1080p Chroma 4:2:0 / 4:2:2** | `5.68 / 9.71 ms` | `3.06 / 5.44 ms` (`78 / 151 MiB`) | **`2.12 / 4.65 ms`** (`36.7 / 68.8 MiB`, **-53% VRAM**) |
| **4K Luma `K=1` / `K=2` (cold refs)** | `21.05 / 27.15 ms` | `18.49 / 24.60 ms` (`468 MiB`) | **`18.22 / 24.62 ms`** (`349.5 MiB`, **-25% VRAM**) |
| **4K Chroma 4:2:0 / 4:2:2** | `21.88 / 38.57 ms` | `12.03 / 22.02 ms` (`311 / 603 MiB`) | **`10.01 / 18.04 ms`** (`146.6 / 275.1 MiB`, **-53% VRAM**) |

### Critical Hardware Findings (ALU-Bound Luma vs Bandwidth-Bound Chroma)
- **Chroma was bandwidth-bound:** Wiring `TexFormat::RGBA16` into `ScratchArena` + Half-L + tight LDS bilinear cut 4K 4:2:0 Chroma from **`21.88 → 10.01 ms`** (`-54%`) and VRAM from **`311 → 147 MiB`** (`-53%`).
- **Pass 3 (`p3_blend_bound`) ALU hoisting paid off hugely (`5.046 → 3.923 ms`, `-1.123 ms` / `-22.3%`):** Precomputing per-cell Huber knees in `td_p3_cd`, edge-aware upsample divisors (`td_p3_inv2s2[9]`), and band/joint bounds (`td_p3_bound[4]`) once per 16×16 tile in LDS (zero extra barriers) plus hoisting half-res `L` bilinear coordinates beat even the pre-`RG16` FP32 `p3` baseline (`4.351 → 3.923 ms`), bringing 4K `K=1` Luma to **`18.222 ms`** and 4K `K=2` Luma (cold refs) to **`24.617 ms`** at `915 MHz`.
- **Pass 2A (`p2a_cell_stats`, `4.965 ms`) Ampere register-file cliff warning:** Adding per-thread shifted-sum base registers (`+18` FP32 regs/thread) pushed `p2a_cell_stats` across Ampere's register-occupancy cliff (`4.61 → 5.09 ms`) and was reverted. Keep `p2a` register count strictly tight; any future `p2a` optimization must either reduce live registers or test FP32 vs `RG16` unpack cost.
- **Steady-state playback (`SC-14` `bandRing_`):** The cold-ref benchmark above runs `p1_cur_fine_down` (`1.096 ms`) + `p1_half_2d` (`0.518 ms`) on both references every frame (`3.23 ms` total). During sub-4K steady playback (or at 4K when `disableBandRingAt4k = false`) where `prevPeak`/`nextPeak` hit `bandRing_`, those 4 passes are skipped (`~21.4 ms` steady-state 4K `K=2` Luma on throttled 915 MHz RTX 3050 Ti; ~`4–6 ms` combined Luma+Chroma on desktop RTX 4080/4090/5080).
