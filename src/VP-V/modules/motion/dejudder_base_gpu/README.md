# Common-Base De-Judder on D3D11 Compute (`motion.dejudder_base_gpu`)

Standalone D3D11 Compute (`cs_5_0`) implementation of Design C (7-station Common Base) for judging full-resolution moving clips alongside the Step 1 Python reference (`dj-base`).

## Isolation & Precision Invariants

- **Zero player coupling:** Standalone project `dejudder_base_gpu.vcxproj` (not in `VideoProcessor.sln`, zero linkage into `VideoProcessor-Lib`, zero edits to upstream files; Original pathway untouched).
- **12-bit+ precision compliant:** Video planes use `R16_UNORM` / `R16G16_UNORM` (10-bit MSB-aligned), 2-copy B-spline prefilter uses `R16G16_SNORM` / `R16G16B16A16_SNORM` storing `(val - 0.5) / 10.0` and decoding `0.5 + 10.0 * s`, masks use `R8_UINT` / `R32_UINT`, and motion/math use `FP32`.
- **Single-source coordinate contract (`shaders/Coord.hlsli`):** Pixel center `(x + 0.5, y + 0.5)`, stride-`S` cell center `(xc + 0.5) * S`, `align_corners=False` UV `coord / dim`, discrete lookup strictly `clamp(int2(floor(coord)), 0, dim - 1)` (eliminating `int2` truncation and cross-grid `id.xy * k` offset bugs).
- **Exchangeable storage layer (`shaders/Access.hlsli`):** All compute passes read motion, prefilter, and rim buffers strictly through `Access.hlsli` helpers (and accept injected external output/scratch views via `BindExternalOutputTargets` / `BindExternalScratchPool`) so the big reference form used for initial clips can swap cleanly to the `<= 300 MiB` player-added layout without touching algorithmic shaders.
- **One module, two uses (`Station1Clock` -> `StationMoment`):** Station 1 accepts any measured `(source_hz, display_hz)` pair via continuous-time clock arithmetic with zero hardcoded cadence/rhythm tables, and passes only `StationMoment` (`s_eff`, `mirrored`, `passthrough`, `avail_mask`, `active_frame_count`) plus the frame ring to Stations 2–7 (never rates, cadence, or caller reason).
- **1:1 Switch Governance:** Matches `dj-base/settings.json`; rejects `opt6_v5c_check_a` (`state="out"`, zero code) and `fallback` (`state="planned"`, defaults `false`, hard-blocked from `BEST` and rule comparisons), while always reporting `would_need_fallback_pct` + breakdown.

## Skeleton Shared Products Read Upon Later Player Integration

When integrated into the player (only after rules enter `BEST`), standalone stand-ins are replaced directly by declared `src/VP-V/core/Products.h` products:

- Source Y/UV ring: `kP13SourceRing`
- Half-resolution luma: `kP1HalfLuma`
- Matcher & trust: `kP2VectorPair`, `kP2mMatcherPair`, `kP3AnalysisField`
- Camera fit & labels: `kP7CameraFit`, `kP8CameraLabels`, `kP9CameraSmoothed`, `kCameraFitField`
- Cuts/fades & active rect: `kP4SourceStats`
- Grain & noise scale: `kP10GrainSplit`, `kP10cGrainSplitChroma`, `kP10gGrainLevel`, `kBandMemo`

## Standalone Build Command

Once MSBuild is free:

```powershell
& "C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe" `
  src\VP-V\modules\motion\dejudder_base_gpu\dejudder_base_gpu.vcxproj `
  /p:Configuration=Release /p:Platform=x64 /m /nologo
```
