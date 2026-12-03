# Near-Duplicate D3 Multi-Frame Wiener Survey & D0 Bicubic Rule Note

Date: 2026-11-27
Status: Survey complete — **D4 is OUT (STOP per Rule 20 & R8)**
Scope: Rule-20 near-duplicate judgement (`coreplan-C8-11-neardup.md`) for N6 (`GrainLevel::NeighbourWiener` vs `TemporalDetail::Model::CleanSlot`) and D0 bicubic ownership note (`WarpSampler.h` vs `ChromaCfl.h` & `RenderedWarp.cpp`).

---

## 1. D0 Bicubic Ownership Note (`WarpSampler.h` = Single Owner)

Per Rule 20 ("same law -> one unit"), Catmull-Rom / Keys ($a = -0.5$) bicubic interpolation has ONE canonical owner:

- **Owner:** `src/VP-V/modules/motion/estimation/composed/WarpSampler.h` (`VpComposed::CubicWeights`, `VpComposed::SampleBicubic`, `VpComposed::SampleBicubicClamped`, `VpComposed::CubicGlslClamped`).
- **Previously folded (already closed):**
  - `N1`: `TemporalDetailModel.h` (`MakeTaps` calls `VpComposed::CubicWeights`).
  - `N2`: `PhotometricRefine.cpp` (delegates to `VpComposed::SampleBicubic`).
- **Folded in Wave 4 (`W4-3b` / D1–D2):**
  - `N3` (`ECV-BICUBIC-CHROMA`): `src/VP-V/modules/scaling/chroma_upscale/ChromaCfl.h` (`CatmullRomWeights` and `CatmullRomClamped` delegate to `VpComposed::CubicWeights` and `VpComposed::SampleBicubicClamped`; private bodies deleted).
  - `N4` (`RW-BICUBIC-GLSL`): `src/VP-V/modules/motion/consumers/RenderedWarp.cpp` consumes `VpComposed::CubicGlslClamped()` (bit-identical Horner-form GLSL text pin).
- **Separate / already registered:**
  - `N5`: `ScalerKernels::CatmullRomTapWeights` (`scaling/shared/KernelTable.h`, registered separately under `UPSC1-KERNEL-DUPLICATE`).

---

## 2. D3 Multi-Frame Wiener Survey (`N6`: `NeighbourWiener` vs `CleanSlot`)

### 2.1 Term-by-Term Comparison

| Dimension | `GrainLevel::NeighbourWiener` (`src/VP-V/modules/repair/grain_split/GrainLevel.h:675-962`) | `TemporalDetail::Model::CleanSlot` (`src/VP-V/modules/repair/temporal_detail/TemporalDetailModel.h:386-442, 683-775`) | Same Law? |
|---|---|---|---|
| **Purpose** | Estimate clean high-frequency band `cleanD` and isolate pure grain `grainD = dCur - cleanD` across an `8 back + 4 ahead` neighbour window (Method B of `P10g`). | Clean an admitted TD template slot's own `s1`, `s2` bands in-place using other template slots purely as cross-spectral evidence (**nothing warped is stored**). | **NO** |
| **Input Bands** | Single combined band `D = d1 + d2` (`BandD`, `:234-240`). | Separate structure bands `s1`, `s2` (already grain-split by unit-4 `f`), filtered with a shared gain `W` computed from `X0 = X1 + X2` (`:711-712, 744-751`). | **NO** |
| **DCT Size** | Fixed `8 x 8` (`Dct8x8` / `Idct8x8`, `:675-718`). | Scale-adaptive even `P x P` (`P = max(4, 2 * round(0.5 * kCleanPatchPx * m_scale))`, `:686`), `MakeCleanBasis(P, sigma)` (`:397-419`). | **NO** |
| **Window & Overlap** | **Rectangular (unwindowed)** `8 x 8` blocks on 2 (`(0,0),(4,4)`) or 4 (`(0,0),(4,0),(0,4),(4,4)`) half-shifted grids, uniform `1/nShift` average (`:902-940`). Edge pixels clamped into `[0, w-1] x [0, h-1]`. | **Separable sine window** `sin(pi*(x+0.5)/P)` on overlapping `P/2` stride (COLA analysis x synthesis windowing, `:408, 694-769`). Out-of-plane samples **zero-padded** (`:701-708`) explicitly so edge replication does not create false spectral structure. | **NO** |
| **Temporal Combination** | **Spatial averaging BEFORE DCT:** Warps `K` neighbours, applies a repeat-frame gate (`IsRepeat`, `:781-806`) and per-pixel **5x5 leave-one-out variance gate** `boxmean5x5(r_k^2) <= looGate * (N + V)` (`:853-884`), forms kept spatial mean `m` (with `L1+L2` fallback where `k_eff < minNeighbours`, `:895`), then runs DCT-Wiener on `m`. | **Cross-spectral estimation IN DCT DOMAIN (zero warped pixel storage):** Never averages warped pixels into the output. Warps each valid slot `ms.s` with lighting gain `bc / bwv` (`:733-735`), takes `DCT(win * xm)`, accumulates cross-power `cross[k] += (X1[k] + X2[k]) * Xm[k]`, and filters the current slot's own `X1, X2` (`:737-754`). | **NO** |
| **Grain PSD Shape** | **Empirical flat-tile PSD (`PsdShape`, `:722-745`):** Accumulates squared 8x8 DCT energy over non-overlapping tiles where `mean(d^2) <= psdFlatFactor * N`; falls back visibly to white (`1.0`, `out.psdWhite = true`) when fewer than `psdMinTiles` flat tiles exist. | **Analytic high-pass transfer shape (`MakeCleanBasis`, `:409-417`):** `hs[k] = |1 - exp(-0.5 * sigma^2 * (wx^2 + wy^2))|^2 / mean`, normalized on a `256 x 256` continuous frequency grid. | **NO** |
| **Wiener Shrinkage Formula** | Empirical mean-of-K noise floor: `V = shape[k] * nt / kt`, `g = clamp01(1 - neighbourKappa * V / co[k]^2)` (`:928-931`). | Cross-spectral signal power `Pw = max(0, (X0^2 - V0 + cross[k]) / (1 + M))`, `V0 = N * hs[k] * mean(w^2 * f^2)`, `W = Pw / (Pw + cleanKappa * V0)` (`:744-750`). | **NO** |
| **Outputs & Side Products** | `cleanD`, `grainD = dCur - cleanD`, per-pixel `keff`, `psdWhite`, repeat/fallback counts. | Cleaned bands `s.c1`, `s.c2` plus per-block residual grain budget ratio `s.rho2 = min(1, sum(W^2 * V0) / sum(N * hs * mean(w^2)))` (`:752-753, 771-774`) consumed by TD's template grain budget. | **NO** |

### 2.2 Decision: D4 Is OUT (STOP per Rule 20 & R8)

Rule 20 states: *"same law -> one unit, else record why distinct."*

Every load-bearing mathematical component of `GrainLevel::NeighbourWiener` and `TemporalDetail::Model::CleanSlot` is distinct by design:

1. **Different spatial/temporal estimator:** `NeighbourWiener` averages LOO-gated warped neighbours in space and runs 8x8 unwindowed shifted-grid shrinkage on the neighbour mean; `CleanSlot` never mixes warped pixels into its output bands (strictly zero-warp-storage cross-spectral evidence `X0 * Xm` on windowed `s1`/`s2`).
2. **Different transform and boundary physics:** `NeighbourWiener` uses unwindowed 8x8 DCT with border clamping; `CleanSlot` uses scale-dependent `P x P` COLA sine-windowed DCT with zero-padding to avoid boundary-replication spectral bias.
3. **Different noise PSD models and outputs:** `NeighbourWiener` measures an empirical flat-tile PSD on `D = d1 + d2` with white fallback; `CleanSlot` uses the analytic Gaussian high-pass response `hs` scaled by `mean(w^2 * f^2)` and outputs both split bands `(c1, c2)` and the residual grain budget `rho2`.

Forcing both into a single `DctWiener` kernel would either change TD's mathematical output (violating the zero-TD-drift / grain-faithful gate) or create a hollow wrapper carrying two completely separate implementations behind a mode switch.

**Disposition:** **D4 is OUT.** `GrainLevel::NeighbourWiener` and `TemporalDetail::Model::CleanSlot` remain independent, documented distinct laws with zero TD output drift.
