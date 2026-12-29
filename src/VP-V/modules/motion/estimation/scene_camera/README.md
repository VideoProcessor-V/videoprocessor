# Scene Camera (`scene_camera`)

Step 1 standalone D3D11_1 port of the `CAMERA-TEST-11` GPU camera program (`card.hlsl` + `card.cpp`) per `CAMERA-BUILD-SPEC-2.md` and `2026-12-28_claude-order-camera.md`.

## Step 1 Scope

- **`card.hlsl`**: 100% verbatim byte-for-byte copy of `D:\codex\reviews-scratch\camera-test-11\gpu\card.hlsl` (27,136 bytes; SHA-1 `ec82847cf614595c4b1c1bf0576e25620493c765`; SHA-256 `3eb6b7442db81d59bbc44a513f5325b3f1ce3bc4f1105016358607f83ba09b78`).
- **`CardCameraShaderSource.h`**: Verbatim embedded `constexpr unsigned char[]` representation of `card.hlsl` with zero MSVC C2026 literal-length or CRLF-mangling fragility.
- **`CardCameraRunner.h` / `CardCameraRunner.cpp`**: D3D11_1 compute runner (`cs_5_0`, `D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS`) preserving exact buffer layouts, texture formats, constant-buffer layout, sampler state, and dispatch order for Section 9 Test 1 byte-equality verification on `reference\S20` (`lagMax = 3`, 24p) and `reference\skil0` (`lagMax = 4`, 30p).

## Fit vs Correction Split (Prepared for Future Joint Correction)

Without altering any tested arithmetic or pass order:

1. **Step 0 (`UploadHalfPictureAndPreprocess`)**: Uploads half picture `pic[frameIndex % 5]` (`960x540 R8_UNORM`) and dispatches `BlurX`, `BlurY`, `Slope`.
2. **FIT (`RunFit`, steps 1–5)**: Uploads NVOF vectors (`240x135x4`) into `B[0]` slot `pairIndex % 5` and dispatches `Means`, `Local`, and (when `lag >= min(lagMax, 3)`) `Hold`, `(Clear, Carry) x (lag - 1)`, `Neigh`, `Dense x2`, `Rows`, `List`, `Tries`, `Best`, `8 x (FitSum + Red + FitSolve)`, `Use`, `4 x (ShSum + Red + ShSolve)`. Never reads matcher output.
3. **CORRECTION (`RunCorrection`, steps 6–9)**: Sits behind a single internal `CorrectionMode` enum (`None`, `CameraRule` — not in Config).
   - `CameraRule`: Uploads matcher vectors into `B[9]` and runs `Struct`, `Costs`, `Meas`, 2 rounds of rings + self-check, `Final`, `EndPair`, `Past` (or `Through` when `!ok`).
   - `None`: Leaves output field `B[14]` untouched, while still dispatching `EndPair` when `ok` so the camera record (`Hs[0..8]`, `Hs[40..49]`, `Hs[50..58]`, `Hs[126]`) remains populated and valid.
   - Note on `EndPair` placement: in `card.hlsl`, `Meas` reads the *previous* pair's `Hs[49]` before `EndPair` overwrites `Hs[49]` with the *current* pair's validity flag. Keeping `EndPair` after `Final` in `CameraRule` mode preserves the exact tested pass order and guarantees byte-equality, while running `EndPair` inside `CorrectionMode::None` serves the identical camera record when correction is off.
4. **Forward-compatible snapshots**: `SceneCameraRecord` and `SceneCameraFieldAux` reserve unused/default fields (`cellSizePx`, `thingId`, `repairedMask`) for the future joint-correction pass.

## Intentionally Untouched Until Steps 2–5

Not wired in Step 1:
- `DejudderWarp.cpp`, `VectorEngineEstimateHost.cpp`, `MotionWarmupJob.h` (Steps 2 & 4)
- `VpvSection.cpp`, `CameraSettings.h`, `CameraExtension.cpp`, `LedDriveConfig.cpp`, `DynamicDriveHost.cpp` (Step 3)
- `Products.h`, `ProductCatalog.h`, `LaneAheadSpareWork.h`, `StatusText.h` (Step 4)
- Legacy `global_model/` files and all Bill-owned files (never modified)
