# Tests for `colour.dm_curve`

Unit and D3D11 WARP GPU tests for `colour.dm_curve` live in `src/VP-V/modules/colour/display_mapping/tests/`:

- `DmCurveTests.cpp`: LUT candidate selection, 12-bit interpolation error bounds, and P14 contrast-recovery mapping (`DmCurve.h`).
- `DvDolbyStyleTests.cpp`: Dolby-style PQ tone-mapping curve construction, monotonicity, and identity invariants (`DvDolbyStyle.h`).
- `Hdr10PlusTests.cpp`: SMPTE ST 2094-40 ITU-T T.35 bitstream parser, linear-luminance Bezier OOTF evaluation and target-display adaptation, rate-independent fast-attack/slow-release DTM fallback tracker, and `DvHostStage` isolation (`Hdr10PlusParser.{h,cpp}`, `Hdr10PlusCurve.{h,cpp}`, `Hdr10PlusDtmFallback.h`).
- `Hdr10PlusWarpTests.cpp`: D3D11 WARP GPU end-to-end rendering and parity tests for `Hdr10PlusCurve::Function()` and `pl_tone_map_st2094_40`.
