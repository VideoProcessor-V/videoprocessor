# Scaling shared: ScalerPass and the kernel table (`scaling.shared`, draft)

Unit: **scaling** | status: **draft** (new files only; nothing calls it yet, so it costs nothing and changes no output; the existing
users move onto it in B5 of the upscaler plan, refs/123 N4) | hook point: none (a function-only unit: no ProductId, no config key,
no host line).

## Purpose / why

Every resampling VP-V does today is a near-duplicate of one libplacebo sample pass with a filter, anti-ringing and a ratio: the
re-base chroma passes (`SourceRebase.cpp`), the faithful ortho branch of `AdaptiveDownscale`, `KernelInverse`'s private Lanczos and
bicubic tables, and the planned entrance/end upscale. This folder is the ONE scaler unit (refs/123 N1 item 1; rule 20) and the ONE
kernel table.

## Contents

- `KernelTable.h` (header-only, no libplacebo): the table. Entries are the seven `KernelInverse::Candidates()` (same names, same
  order, same expressions, so the phase taps are equal bit for bit) plus `hermite` and `ewa_lanczossharp`. `Spec` {kind, radius, B,
  C}; `Weight`, `Radius`, `Phase` (the 2x phase filters at -0.25 / +0.25).
- `ScalerGeometry.h`: `Span` (source span + destination size; the ratio is derived from them), `IntegerWindow`, `Unequal`.
- `ScalerReference.h`: the CPU reference sampler (exact taps in double, clamp-to-edge, support stretched by the ratio on a
  downscale, siting phase as a span shift). Anti-ringing and the polar filter are not modelled.
- `ScalerPassFixed.h` (header-only, no libplacebo): the Q14 fixed-point mode (CPU model + GLSL generator), see B5a-2 below.
- `ScalerPass.h/.cpp`: the GPU pass, `ScalerPass::Module::Apply(gpu, dispatch, Source, dstW, dstH, Settings, out, slot)`.

## ScalerPass axes

| Axis | Values |
|---|---|
| filter | lanczos r, catmull_rom, bicubic B/C, hermite, bilinear, ewa_lanczossharp (polar) |
| axis | x, y, both (separable: two 1-D passes, `Order` AcrossFirst or DownFirst; ewa: one polar pass) |
| ratio | per axis, DERIVED from the source span and the destination size (never stored; SD pictures with a non-square pixel aspect just have two ratios) |
| plane | luma, chroma (a tag; chroma differs only by the siting phase the caller passes, a source-texel shift of each scaled axis) |
| anti-ring | libplacebo's `antiring` strength, passed through |
| light | `Signal` only; `Linear` is declared and REFUSED visibly in B0 (`LastError`) |
| precision | `F32` (default), `F16` (announced by `Note()`), `Target` (the caller's format, the source format by default: what the migration identity tests use) |

A single-axis pass keeps the integer window of the unscaled axis (pass 0 for its size to derive it); a polar filter on a single axis is
refused. Nothing falls back silently: a failed pass returns false with `LastError()`; the caller keeps its own path.

## Textures and the scratch arena

`ScalerPass.cpp` creates its textures through `pl_tex_recreate`: per slot, the OUTPUT texture (`Apply` returns it to the caller and it is reused while the size and format are unchanged, so it outlives the call) and, for a both-axes pass, the intermediate of the two-pass ortho. The scratch arena (a scope per stage call, sampleable|storable shapes only, planned by the host) cannot own them today: arena textures are neither renderable nor blit sources, the output is kept across frames, and the unit has no caller or plan yet. It is therefore on the PrivateTextureScan allow-list, anchored to this one file, the same reason as `BasicChromaGpu` `m_out`; this migrates in SA6/SA7/SA8/SA12 together with the other private output textures: at B1, when the first caller lands, `Apply` takes caller-supplied out/temp textures from the arena or the product store (arena shapes gain a renderable flag) and the allow-list entry is removed (102b row SCALERPASS-ARENA).

## Settings

| Key | Default | Range | Notes |
|---|---|---|---|
| (no keys) | - | - | Function-only unit: every input is a field of `ScalerPass::Settings`, set by the caller. The settings of its users (`upscale_route`, the hybrid's branch parameters) arrive with B1+ and are listed in their own modules. |

`plane` (a tag) and `light` (Linear is refused) do not change behaviour yet; B1 wires or removes them (quality rule 2).

## Design goal, philosophy and decisions

Goal: one scaler, one table, one reference, so every resampling VP-V does is a call of the same unit and is checked by the same CPU
model. Each decision cites the owner lines of refs/123 N0.

- Build the hybrid as classical branches on ONE scaler unit, not a single pass (O1) and not neural (O2): ScalerPass is the unit both
  branches are made of; the CNN stays an evaluation arm elsewhere and has no entry here (O2).
- Both placements, entrance for re-based HD and end for native 1080p, call the same unit (O8); the placement is a caller decision, so
  ScalerPass has no route or tier knowledge (O3, O5).
- The kernel pair, anti-ring and precision are inputs of the call, fixed by the caller at Configure time; ScalerPass never changes them
  per frame or mid-film (O5, tier-fixed).
- The rebuild is core (O6): B0 ships the unit with its reference and migration identity tests before any user moves.
- Each extra stage must earn its milliseconds (O9): a pass is one libplacebo dispatch (two for a separable both-axes call), f32 by
  default; half float is allowed only visibly (no silent fallback).
- General, not fixed: ratios are derived from the geometry of each call; no resolution or factor appears in the unit.
- One scaler unit (rule 20): no private motion, grain or edge code here; nothing in this folder reads vectors. Kernel-table entries are
  taken from `KernelInverse`, so the re-base's identification and the upscaler share one list.
- Hermite takes the exact one-tap-per-texel ortho path. libplacebo samples an all-positive kernel (radius == radius_zero) with
  half-as-many hardware-bilinear fetches whose sub-texel fraction is only about 8-bit (about 1.13 codes at 10-bit in
  `ScalerGpuParityAtTheBriefsRatios`). `hermite` therefore uses the same weights with a -1e-12 tail on (1, 1.5): far below the LUT
  resolution, but it makes radius > radius_zero. Cost: about 4x the texture reads of the 2-fetch path. `Apply` checks this once on an
  equivalent generated filter and REFUSES visibly (`LastError`, "did not take the exact-tap ortho path") if the exact path would not run.
  This tail trick is temporary: it expires when the explicit fork flag lands (102b UPSC1-EXACT-TAPS-FLAG).
- Bilinear (triangle) takes the same exact-tap path by the same tail trick (`bilinear_exact`, 1 - |x| with a -1e-12 tail on (1, 1.5)),
  with the same once-only check and visible refusal. Reason: the C4 union WARP TRX measured 1.0084 codes at 10-bit for `other kernel 2.22x`
  on the hardware-bilinear path (upsc1 SHOULD 6). The same 102b expiry applies.

## Migration identity (proved by tests, B0 does not switch any user)

- `ScalerKernelTableMatchesKernelInverseTaps`: the table's phase taps equal `KernelInverse::Candidates()` bit for bit.
- `ScalerGpuMigrationIdentityRebaseChromaPasses`: ScalerPass(lanczos, ortho, antiring 0.5, chroma, across first) equals the chroma planes
  `SourceRebase::Module::Apply` makes today, bit for bit.
- `ScalerGpuMigrationIdentityFaithfulOrtho` (tests/ScalerPassTests.cpp, class `ScalerPassGpuTests`): ScalerPass(ortho, down first, integer window)
  equals the faithful ortho branch's libplacebo call sequence of `AdaptiveDownscale` (quoted in the test), rgba32f, bit for bit (`a == b`).
- `ScalerGpuMigrationIdentityFaithfulOrtho` (tests/ScalerPassAdaptiveIdentityTests.cpp, class `ScalerPassAdaptiveIdentityTests`), ADDITIONAL: ScalerPass(lanczos3,
  both, down first) equals what the REAL `AdaptiveDownscale::Module` (faithful_ortho, w_base 0) renders through libplacebo, within one 8-bit
  code (the pipeline writes an 8-bit target). AdaptiveDownscale is only driven, never edited. It does not replace the bit-exact test.

## Users migrated in B5a (CF-2)

- `AdaptiveDownscale`'s faithful branch (ortho and polar) now calls `ScalerPass::Module::Apply` (slot 0); `faithful` aliases the unit's texture. A failed Apply is the existing counted pass-through (no silent 32-to-16-bit fallback: `float32Picture` off asks for F16 explicitly).
- `KernelInverse::Candidates()` is built from `ScalerKernels::Table()` (`inKernelInverse` entries); `ChromaUpscale::CatmullRomWeights` calls `ScalerKernels::CatmullRomTapWeights`.
- B5a-2 step 2: `BasicChroma`'s integer Q14 model and its byte-identical GPU pass now run ScalerPass's Q14 fixed-point mode (`ScalerPassFixed.h`, `ScalerPass::FixedQ14`): the phase tables, phase location, per-column / per-row picture-or-bar tap clamps, unclamped int32 horizontal intermediate and 16-bit container clamp, CPU and generated GLSL (`GlslHeader` / `GlslBody`, prefix "BC"; the text equals the pre-step-2 GLSL). Separable kernels of integer radius <= 3 at factors 1 / 2 / 4; anything else is refused (false / empty header), the caller keeps its own path. CPU tests in `ScalerModelTests` (`FixedQ14*`); the BasicChroma CPU == GPU byte test is unchanged and is the W4 GPU proof.

## Open / not verified in B0

Nothing was built or run when this slice was written (code-only; the build + TRX are queued by the dispatcher after audit): the tests are unrun, the anti-ring and polar unequal-axis semantics of
libplacebo are not modelled by the reference (parity tests use antiring 0 and equal-axis polar checks), and the bench (1080 to 2160 luma)
has no number yet.

- Hermite exact-tap fix (6ea4251e1/c502b30ba): shown on the C4 union WARP TRX (`other kernel 2.22x` Hermite 0.0124 codes).
- Bilinear: it took libplacebo's hardware-bilinear path and FAILED parity on the C4 union WARP TRX (1.0084 codes at 2.22x). It now
  takes the exact-tap path (see above). `ScalerGpuParityAtTheBriefsRatios` must pass on the fixed tip (WARP and NVIDIA). Bilinear is
  tested at the one 2.22x case only; the other factors stay open under 102b UPSC1-EXACT-TAPS-FLAG. The tolerance stays 1 code.

## How to build / test

`tests/ScalerPassTests.cpp` is compiled into the VideoProcessor-Test project (`VideoProcessor-Test.vcxproj.items.props`). See
`tests/README.md`. GPU tests run on WARP unless `VP_TEST_GPU=hardware`.

<!-- vpv-settings-tests:begin (generated by tools/vpv_tests/seed_module_readmes.py) -->

## Settings

- Keys: none yet.
- Tiers: not tiered: a library unit, no user setting.
- VP-V page, Scaling tab: tiers Classic / Low / Mid; tier keys `adaptive_downscale`, `adaptive_w_base`, `source_resolution`.
- Plain-language guide: [docs/settings/VP-settings-reference.md#5-scaling](../../../../../docs/settings/VP-settings-reference.md#5-scaling).
- Fallback entry ("Fallbacks engaged"): `Scaler pass: caller's own path (<reason>)`.

## Tests

- Placeholder (byte-identity on/off, zero cost): byte-identical with no caller.
- Isolation (fixed inputs, expected outputs, cost): ScalerPass model tests; GPU vs CPU model; migration identity vs AdaptiveDownscale faithful-ortho.
- Contract (formats, geometry, fallback entry): MISSING.
- Chain (total delay at the 4/3/2-frame budgets): MISSING.
- Combinations: pairwise / high-risk / random lines in `tests/vpv/` that set this slot's unit (`tools/run_combinations.ps1`); matrix: `docs/design/slot-test-matrix.md`.

<!-- vpv-settings-tests:end -->
