# `motion.dejudder_base_gpu` Adversarial Test Suite (Red Team)

Standalone C++ / D3D11 adversarial tests and Step 1 Python Quick-Set parity verifier for Design C (Step 2: Common-Base De-Judder on D3D11 Compute). Zero linkage into `VideoProcessor-Lib` or `VideoProcessor.sln`.

## Files
- `dejudder_base_gpu_tests.cpp` + `dejudder_base_gpu_tests.vcxproj`: Standalone D3D11 test executable covering:
  - **Suite A**: Station 1 arbitrary-rate clock proofs across all 12 required rate pairs (Added 10:25 + Added 10:55), 600-refresh constant advance (`<= 0.001` source frame), 1,200-refresh zero drift, exact untouched counts, single-decision-point `ResolveStation1Time`, `4 -> 3 -> 2` step-down, and dual in-test negative controls (legacy uncapped 4 ms tolerance AND `0 ms` vs `4 ms` passthrough change).
  - **Suite B**: `TestZeroPixelOffsetContract` (Design C Section 7) — 1-px crosshair (`940` on `64`) + step motion across Stations 2/5/6 and `s in {0, 0.2, 0.4, 0.6, 0.8, 1.0}`, `0.00 px` whole-px, `<= 0.02 px` part-px B-spline, bit-exact mirror symmetry (`s=0.8` on `(A,B)` == `s=0.2` on `(B,A)`), plus `soft.hlsl` `PROD` `id.xy * k` `4.0 px` offset & `int2` truncation negative controls.
  - **Suite C**: Station 6 B-spline prefilter range & 0-ULP whole-shift proof on max-contrast `[64, 940]` and `[0, 1023]` checkerboards, plus `g.hlsl` `0.5` (`+/-2.0`) scale clipping negative control (`> 100` 10-bit code error).
  - **Suite D**: Station 7 black-bar clamp/lock (`0 ULP` bar strips, zero chroma bleed, negative control with `opt2_black_bar=false`), exact `would_need_fallback_pct` bar exclusion from numerator & denominator, `CornerLabel` empty-label invariance, and `DjBaseConfig` governance (`opt6_v5c_check_a` & `fallback` hard-blocked).
  - **Suite E**: `.djpack` / `.djpair` binary contract (`static_assert` sizes), fail-closed loader negative controls (corrupt magic, bad CRC-32, hash mismatch, reserved `layer2_reserved`, overlapping intervals, unaligned offsets, sub-12-bit format, missing tensors), and end-to-end GPU partial-repair (`kHasRepairedA` only vs `kHasRepairedB` only) round-trip proving unrepaired side keeps `calm()`.
  - **Suite F**: `Access.hlsli` exchangeability static shader audit (with violating-HLSL negative controls) and passthrough frame GPU timestamp hygiene (`B0_PassthroughCopy` zeros `A1..A5` and `B1..B4` with zero prior-frame leakage; `disjoint_or_error` preserved).
- `test_adversarial_kernels.hlsl`: Test-only HLSL compute shaders for Suite B and Suite C negative controls and direct `Coord.hlsli` harness.
- `verify_step1_parity.py`: Step 1 Python Quick-Set (8 pictures x `L12_whole`, `L12_partpx`, `ALL_OFF`) parity verifier enforcing Design C Section 8 tolerances.

## Usage (once MSBuild & GPU are free)
```powershell
# Build standalone test exe (Release|x64)
msbuild src\VP-V\modules\motion\dejudder_base_gpu\tests\dejudder_base_gpu_tests.vcxproj /p:Configuration=Release /p:Platform=x64

# Run all suites on hardware D3D11 GPU
x64\Release\dejudder_base_gpu\dejudder_base_gpu_tests.exe --shader-dir src\VP-V\modules\motion\dejudder_base_gpu\shaders --test-shader-dir src\VP-V\modules\motion\dejudder_base_gpu\tests

# Run Step 1 Quick-Set parity verification
python -I -B src\VP-V\modules\motion\dejudder_base_gpu\tests\verify_step1_parity.py --dj-base-dir <path-to-dj-base>
```
