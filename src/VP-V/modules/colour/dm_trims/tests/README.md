# Tests for `colour.dm_trims`

Built slot (`order: 205`, `PRE_OUTPUT`, `shaders/DV trims.glsl`). The CPU unit, slot-gate, host-stage, and WARP GPU shader-parity suites live alongside the shared display-mapping module:

- `src/VP-V/modules/colour/display_mapping/tests/DolbyVisionTrimsTests.cpp` — L2 decode, target interpolation/fade, luminance weights, transfer linearisation, and gamut-safe pixel trims.
- `src/VP-V/modules/colour/display_mapping/tests/DvTrimSelectionTests.cpp` — L8/L2 candidate selection, target coverage, symmetric $C^0$ L8-to-L2 crossover fade, mid-contrast/clip-trim curves, and six-vector hue/saturation evaluation.
- `src/VP-V/modules/colour/display_mapping/tests/DvTrimsAboveWhiteTests.cpp` — WTW above-white chroma excess preservation, WTW excess gamut cap (`wtwExcessGamutCap`), and in-range bit-identity.
- `src/VP-V/modules/colour/display_mapping/tests/DvDolbyStyleTests.cpp` — ICtCp trim evaluation (`ApplyPixelIctcp`), cone-space extended-gamut/BTB carry (`coneSpaceExtendedCarry`), gamut bisection, and reference viewing conditions.
- `src/VP-V/modules/colour/display_mapping/tests/DvDisplayMappingSlotTests.cpp` & `DvHostStageTests.cpp` — `colour.dm_trims` slot gating, `Original` pathway byte-identity, calibration-LUT / missing-shader fallbacks, and shader parameter emission.
- `src/VP-V/modules/colour/display_mapping/tests/DvFidelityTier1Tests.cpp`, `DvFidelityTier2Tests.cpp`, and `src/VP-V/modules/colour/sdr_tone_shape/tests/SdrToneShapeHookTests.cpp` — WARP GPU `shaders/DV trims.glsl` parity and ITU-R BT.2124 $\Delta E_{ITP}$ suites.
