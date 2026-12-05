# Re-base (entrance stage 2a) (`scaling.rebase`)

Unit: **scaling** | side: input | order: 60 | status: **built** | hook point: prepass

## Purpose / why

Undo the player's upscale per axis, back to the ENCODED grid, so later stages work on the real picture, not on scaler artifacts. When the player's kernel is identified and the axis is exactly 2:1, luma uses that kernel's 1-D least-squares inverse (across, then down). Otherwise luma uses polar EWA Lanczos sharp with anti-ringing, chroma two 1-D Lanczos passes (one-axis re-bases use 1-D Lanczos for every plane). Proposed FIRST, on the untouched delivered frame (the kernel inverse needs an exact kernel upscale as its input).

## Contract

- Input: delivered planes (P210/P010/RGB) at delivered size, untouched
- Output: planes at the encoded size per axis (x and y factors may differ); 16-bit UNORM intermediate per plane (32-bit float, else half float, when 16-bit is not renderable); kernel-inverse pass order H then V
- Geometry: per-axis factor sx, sy <= 1; the crop is scaled by the same factors; geometry decisions (active picture, NLS, subtitles, LED measurement) stay in native pixels
- Delay share: 0 frames; GPU time only
- Look-ahead: none

## How the code works

All four files are in this folder: `KernelInverse.h/.cpp` (moved earlier) and `SourceRebase.h/.cpp` (M2 step 13). The entrance glue that calls the re-base (the host's former `EntranceRebase` / `RunEntrance` code) now lives in the entrance segment, src/VP-V/segments/EntranceSegment.{h,cpp}, moved verbatim (S1 commit 1). The renderer host (LibplaceboVideoRenderer.cpp) still owns the `sourceRebase` and `sourceMonitor` objects and sets `rebaseFactor`, `rebaseFactorX`, `rebaseFade` and `rebaseFromFactor(X)` every frame.

### Kernel inverse (`KernelInverse.h/.cpp`)

Pure CPU maths, no GPU and no Windows. Namespace `KernelInverse`:

- `Candidates()`: seven interpolating kernels, built once (thread-safe static): bicubic B=0 with C = 0.5 (Catmull-Rom) / 0.6 / 0.75, Lanczos 2 / 3 / 4, bilinear. Each `Candidate` holds the two upscale phase filters (positions -0.25 / +0.25 on the low grid) and the least-squares inverse filter `(U'U)^-1 U'`, computed through a 512-point DFT and truncated to 50 taps (80 for Lanczos 4), normalised so DC stays exact.
- `Find(name)`: index or -1.
- `InverseLine(c, in, n4, out)`: one axis, exactly 2:1 down (edges clamped). `UpscaleLine(c, in, n1, out)`: one axis, 2:1 up.
- `FitTile(tile, n, stride, codeMaximum)`: for an n x n tile (values 0..1) runs each candidate's inverse in both axes, upscales again, and returns the RMS residual in codes per candidate (a 32-pixel border is ignored), the best and the runner-up.
- `Accept(fit, floorCodes, margin = 1.1)`: true when the best residual is at the quantisation floor and the next is at least `margin` times larger.
- `FloorCodes(effectiveBits, signalBits = 10)`: the floor, `1.2 * step / sqrt(12) + 0.05` codes.

### Re-base (`SourceRebase.h/.cpp`)

Public API, namespace `SourceRebase`:

- `ClassHeight(setting)` (a height 144..8640, or the height of `WIDTHxHEIGHT`; 0 for `native`, `auto` or anything else), `ClassWidth(setting)` (the width of `WIDTHxHEIGHT`, 144..17280), `Factor(setting, nativeHeight)`, `FactorX(setting, nativeWidth, nativeHeight)` (a height-only setting gives both axes the height's factor), `Scaled(size, factor)`.
- Class `Module`: `Apply(gpu, dispatch, source, factorX, factorY, out, slot)` (and a one-factor overload) returns the frame with every plane downscaled into the module's textures and the crop and chroma shifts scaled to match; false (and `out` untouched) on any failure. `SetKernel` / `Kernel` / `KernelUsed`, `LastError`, `FormatNote`, `Failures`, `Release`. Public members `antiring` (0.5) and `separable` (true). Three texture slots: 0 = the main picture, 1 = a de-judder extra or A processed alongside, `kSlotCrossfade` = 2 = the crossfade's path being left.

What `Apply` does per plane:

- The output texture is the plane's format widened to 16-bit UNORM when it has fewer bits. When that is not renderable it uses 32-bit float, else half float, and records `FormatNote`.
- Plane 0 with a kernel set, each re-based axis exactly 2:1 and a storable format: `InversePlane` runs the candidate's weights (up to 80) in a compute shader, across into `inverseTemp`, then down. Plane 0 is luma, or all components of a packed RGB plane.
- Both axes, chroma planes (`separable` on): two 1-D Lanczos passes (across, then down) with anti-ringing.
- Otherwise: polar EWA Lanczos sharp (both axes) or a 1-D Lanczos (one axis only), anti-ringing 0.5. Luma stays polar on purpose: a 1-D Lanczos rings into black bars.

### Data flow

1. Kernel: `SourceResolutionMonitor` (input.source_analysis, its own worker thread) fits two informative tiles per analysed frame through `FitTile` while the reading is 2:1 (declared, or the candidate being gathered). Accepted fits vote. A kernel stands with at least 6 votes over at least 2 shots and 80% agreement, within a 120 s window. It is published in the snapshot (`kernel`, `kernelVotes`, `kernelAgree`).
2. Host, render thread, per frame (LibplaceboVideoRenderer.cpp):
   - Kernel: with `rebase_kernel_match` on it reads the snapshot's kernel and calls `sourceRebase.SetKernel` on a change (logged "Re-base kernel: ...").
   - Factors: `auto` takes them from `sourceMonitor.AutoFactors`; anything else from `SourceRebase::Factor` / `FactorX`. They become `rebaseFactor` / `rebaseFactorX`, forced to 1 while the temporal renderer (smooth motion / deinterlacing) runs or a failure pause is active.
   - Crossfade: in `auto` with the latch fixes on, `AutoTransition` sets `rebaseFade` and `rebaseFromFactor(X)`.
   - A factor change makes VP deband, detail pulse and texture restore forget their history.
3. Entrance segment (`EntranceSegment::Segment::Rebase`, first stage of S1): the main picture re-bases into slot 0, A alongside into slot 1, a de-judder extra into slot 1, and the crossfade's path being left into slot 2 at `rebaseFromFactor(X)`. A failed main re-base renders the native frame. A failed crossfade-from re-base cancels the fade for that picture. The output goes on to repair, deband and detail restore at the re-based size.

### Threading

- No threads or locks of its own. `Module` is not thread-safe; everything in `SourceRebase` and the entrance glue runs on the render thread.
- `KernelInverse::Candidates()` is a thread-safe static: the monitor's worker and the render thread both use it.
- `FitTile` runs on the monitor's worker under the monitor's mutex (see input.source_analysis, "Threading"; fix pending on perf/byte-identical, queue item 165).

### Config keys actually read

Validated as `input`-group keys (RendererProfileConfig.h; sections `[vprenderer.input.<Name>]`, flattened into the renderer profile) and read per active profile in `ApplyDisplayRuleOverrides` (LibplaceboVideoRenderer.cpp):

- `source_resolution`: `native` / `auto` / a height / `WIDTHxHEIGHT`; default `auto`. An unrecognised value is ignored without a log line.
- `rebase_kernel_match`: `on` / `off`; default `off` (VpvRendererFields.h:290, SID r2; was `on`; the generic faithful re-base runs when no kernel is identified). An invalid value is logged and the previous value kept.
- In `auto`, the timing and evidence keys `source_resolution_auto_min_confidence`, `source_resolution_evidence_*`, `source_resolution_latch_fixes`, `source_resolution_engage_max_wait_s`, `source_resolution_crossfade_s`, `source_resolution_release_fade_s` decide when the factor changes (input.source_analysis).
- `entrance_rebase` is not read anywhere (planned).
- The Original pathway sets `source_resolution: native` and `rebase_kernel_match: off`.

### User-visible fallbacks / notices

- `re-base precision (<note>)` under "Fallbacks engaged" when a plane's 16-bit format is not renderable and a float intermediate is used (engaged by the entrance segment on a change of `FormatNote`). `FormatNote` describes the last successful `Apply`, so the entry is released when the 16-bit path is used again, and the entrance segment releases it when the main picture is not re-based.
- A failed re-base renders the native frame and pauses the re-base for 5 s, doubling to 60 s while it keeps failing. The pause is a visible `re-base` "paused after a failure" entry under "Fallbacks engaged" (`core/FallbackCatalog.cpp:124`, engaged from `EntrancePlanner.inl:256`; Updated 2026-12-05, it was log-only), and is also logged: "Re-base failed (...); the native frame is rendered" (the first failure of a session only) and "Re-base: paused N s after a failure (...)".
- Re-base wanted while smooth motion or deinterlacing runs: not applied, log only ("Re-base: not applied while ...").
- No identified kernel: the polar filter, logged as "Re-base kernel: none identified (the polar filter)". This is the designed path, not a fallback.
- The planned entry `Re-base: off (<reason>)` is still never engaged; the only similar text is the log line "Re-base: off (source_resolution ...)". The failure case is covered by the engaged `re-base` entry above (Updated 2026-12-05).

### Dependencies to lift it

- `KernelInverse.*`: only the C++ standard library (and `pch.h`); compiled into VideoProcessor-Lib.
- `SourceRebase.*`: libplacebo (dispatch, custom compute shaders, sampling), `VP-V/core/ChromaSiting.h`, and `KernelInverse` (`<VP-V/modules/scaling/rebase/KernelInverse.h>`); compiled into the renderer DLL and the test project.
- The factors and the kernel come from the source-resolution monitor (input.source_analysis) through the host; the stage call needs `EntranceSegment::Host` (GPU, dispatch, fallbacks) and `Bindings` (pointers to the host's module and factors).
- Forwarding headers src/VideoProcessor-Lib/KernelInverse.h and src/VideoProcessor-Lib/vprenderer/SourceRebase.h keep old includes building until M2 step 0.

### Test it standalone

Build x64 Release, then run single-threaded from the repo root and read the TRX:

```
vstest.console.exe x64\Release\VideoProcessor-Test.dll /Platform:x64 /TestCaseFilter:"FullyQualifiedName~KernelInverseTests" /Logger:"trx;LogFileName=rebase.trx"
vstest.console.exe x64\Release\VideoProcessor-Test.dll /Platform:x64 /TestCaseFilter:"FullyQualifiedName~EntranceSegmentTests" /Logger:"trx;LogFileName=entrance.trx"
```

- CPU only:
  - `KernelInverseTests`. `RealUpscalesAreIdentifiedAndRecovered` needs `VP_TEST_KERNELID_DIR`, else it is skipped.
  - `SourceResolutionLatchTests`: `UpscalesEngageAtACutWithTheirClassAndKernel` covers the vote; crossfade timing; `RenditionsReBaseToTheirExactSize`. Real-footage cases need `VP_TEST_REAL_FOOTAGE` / `VP_TEST_CUT_FILMS`, else skipped.
  - `CrossfadeMixTests`: the crossfade's CPU mix model.
  - `EntranceSegmentTests` (src/VP-V/tests): the S1 stage list, order and wiring.
- GPU (D3D11; WARP unless `VP_TEST_GPU=hardware`; only when GPU tests are allowed): `LibplaceboLutParserTests` methods `SourceRebaseHandlesAnRgbPlane`, `SourceRebaseKernelInverseRecoversThe1080Picture`, `SourceRebasePlayerSubtitleText`, `SourceRebaseOneAxisScalesThatAxisOnly`, `SourceRebaseRestoresAnUpscaledSourceAndKeepsTheCropEdge`, `SourceRebaseNeverRingsIntoTheBarsInAnyVariant`, `RebasedChartMatchesTheNativeChartThroughTheUpscalePath` (filter `FullyQualifiedName~LibplaceboLutParserTests.SourceRebase`), and `CrossfadeMixGpuTests`.

## Cost

Efficiency review 2026-10-24 (code reading only; estimates from loop bounds and pixel counts x taps, not measured). Ranked by saving.

FitTile cost, used below: for one n x n tile (n = 256 at a 2160-line source, the 2:1 case; 128 at 1080) and m = n/2, each candidate costs n·m·W + m²·W multiply-adds for the inverse (W = 50 taps, 80 for Lanczos 4) and m·n·T + n²·T for the upscale (T = 2r+3 taps). Over the seven candidates (ΣW = 380, ΣT = 53) that is ~24 M multiply-adds per tile. The inner loop is scalar, accumulates in double through one dependent add chain and clamps every tap, so it runs at about 1 ns per tap: ~24 ms per tile, ~50 ms per analysed frame (two tiles), two analysed frames a second.

1. **Render-thread stall on the monitor lock** (largest). `SourceResolutionMonitor::Analyse` (worker thread) takes `mutex` before the tracker updates and holds it through both `FitTile` calls and the snapshot. The render thread takes the same mutex 3-5 times per frame: `SetSelection`, `AutoFactors` (two `Read()`), the kernel `Read()`, and one `Read()` each for VP deband and detail restore when on. While a 2:1 reading is declared or being gathered, a render-thread call that arrives during the fits waits up to ~50 ms (three frames at 60 Hz), twice a second. Fix: read `tracker.Ratio()` / `Candidate()` and advance `kernelFitCounter` under the lock, run the fits unlocked (tiles, spectra and the floor are local), then push the votes under the lock. Byte-identical: yes (same tiles, same vote order; the worker is the only writer). Risk: low. Status: done on branch perf/byte-identical (queue item 165), not merged here.
2. **Kernel fit CPU**: ~100 ms of one core per second (2 tiles x 2/s x ~24 ms) for as long as a 2:1 source plays, also after the kernel stands.
   - Fix a: the fit runs whenever the reading is 2:1, whatever `source_resolution` and `rebase_kernel_match` say (the monitor does not know either). Skip it when the kernel cannot be used (`rebase_kernel_match: off`, or a selection that cannot re-base 2:1, e.g. `native`, which the Original pathway sets). Saves all of item 2 and item 1's stall there. Byte-identical output: yes (the kernel is not used in those cases; only the snapshot's `kernel` / votes fields change). Risk: low.
   - Fix b: compute 4-8 outputs per inner loop with separate accumulators and the edge clamp hoisted out of the interior, each output keeping its own summation order: ~3-4x faster. Byte-identical: yes. Risk: low.
   - Fix c: run the final upscale only over the interior the residual measures (192 x 192 of 256 x 256): ~8 % less. Byte-identical: yes. Risk: low.
   - Fix d: once the kernel stands with a clear margin, fit one tile every Nth analysed frame: up to ~90 % less. Byte-identical: no (vote counts, time to notice a kernel change). Risk: medium.
3. **First `Candidates()` build**: seven 512-point DFTs written as a double loop with two `std::polar` per term (~3.7 M complex exponentials), ~0.1-0.2 s once. It happens on the monitor worker at its first analysed frame, inside the locked section (`KernelInverse::Candidates().size()` in `Analyse`), so the render thread can wait that long once after start. Fix: call `Candidates()` once in the worker before its loop. Byte-identical: yes. Risk: low. (A twiddle table would be ~100x faster, but the weights could differ in the last bits.)
4. **GPU kernel-inverse passes** (luma, per drawn re-based frame, 2160 -> 1080): across pass 1920 x 2160 outputs x 50 taps plus down pass 1920 x 1080 x 50 = ~311 M `texelFetch` per frame (~500 M with Lanczos 4). From nominal texel rates, ~0.5 ms on the 3090 and ~3 ms on the 3050 Ti. Fix: each 16 x 16 group loads its row segment (2·16 + 49 texels) into groupshared memory once: ~10x fewer fetches, saving ~0.3-0.5 ms (3090) / ~2-3 ms (laptop) per frame. Byte-identical: yes in principle (same R16 values, weights and tap order); confirm with the chart test, as the compiler may contract differently. Risk: medium. The 16-bit UNORM intermediate (`inverseTemp`, re-based width x full height) adds ~17 MB of traffic per frame at 4K (~0.02 ms on the 3090): not worth fusing on its own. The float intermediates (32-bit, else half) only appear when R16 is not renderable; they double (or keep) the bytes per texel.
5. **Polar luma path** (no kernel identified, both axes): `pl_shader_sample_polar` EWA Lanczos sharp at a 2x downscale reaches ~6.5 px, about 130 taps per output, ~270 M taps per 1080p frame, against ~74 M for two 1-D Lanczos passes. ~3.5x fewer taps, but not byte-identical, and the code keeps luma polar on purpose (1-D Lanczos rings into black bars). Not recommended.
6. **Monitor tile copy**: `codeTiles[t] = luma` copies every tile for the fit even when no fit can run (not 2:1): 8-16 tiles x 256² floats = 2-4 MB allocated and copied per analysis, 4-8 MB/s, ~1-2 ms CPU per second. Fix: swap instead of copy, or keep the tiles only when the fit runs. Byte-identical: yes. Risk: low.
7. **Look-ahead on the render thread** (`source_resolution: auto` only). `LookAheadFrame` samples 8 tiles x 32 x 32 points through a `std::function` per new queued frame (~8,200 calls, ~0.1-0.25 ms per source frame). At a cut while a change is pending it copies 8 full tiles the same way (8 x 256² = 524,288 calls at 2160, ~5-15 ms) on the render thread under `aheadMutex`. Fix: copy rows in bulk from the prepared analysis frame, or hand the ref-counted frame to `AheadWorker` and copy there. Byte-identical: yes. Risk: low-medium (buffer lifetime). The prepared analysis frame is shared with the active-picture analysis (`PrepareFrameAnalysis` cache): no second conversion.
8. **Small per-frame items**: up to five `Snapshot` copies per frame (three `std::string` members each), ~1-3 µs. Fix: one `Read()` per frame, reused. Output: the same, apart from the race that a single read removes. Risk: low.

Verified as fine: the GPU tile readback never stalls (two-slot ring, `pl_buf_poll(..., 0)`, read only when complete, a busy slot skips the copy; 2-4 MB per copy at 2160, 2 a second). The history CSV (1,200 rows, ~100 KB) is rebuilt and rewritten at most every 5 s on the worker, with no flush. `SourceRebase::Apply` re-creates textures only when their parameters change (`pl_tex_recreate`), and drawn-as-itself pictures reuse the entrance cache. Phase pictures and the extras re-run the re-base: one more set of passes per such draw.

Cost when off: with the factor at 1 (`native`, `auto` reading native, temporal renderer running, failure pause) no re-base pass runs. The monitor still copies and analyses tiles twice a second (it feeds deband and detail restore), and still runs the kernel fit on a 2:1 reading (item 2, fix a). The look-ahead runs only in `auto`.

## Settings

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `entrance_gpu_drain` | [vpv] (global; also read from the profile) | enum | off, flush, finish | off | VP-V > Pipeline (expert) (stored in [vpv]) | Original pathway sets `off` (ADR-0019) | Expert workaround: after the entrance stages ran on a draw, flush submits the GPU queue and finish waits for it before libplacebo renders, so pictures between frames match plain draws byte for byte (without it libplacebo's scaling passes vary by +-1 of 16 bits on scattered textured pixels). Root cause open | same on all (not tiered) |
| `rebase_kernel_match` | profile ([vprenderer.Default] and matching profiles) | bool | on, off | off | VP-V > Scaling > Advanced > Re-base timing | Original pathway sets `off` (ADR-0019) | Kernel-matched re-base: identifies the player's upscale filter and undoes it exactly for an exact 2:1 luma re-base; off = the generic faithful re-base runs when no kernel is identified (opt-in since SID r2). status line: re-base precision: <the re-base's float-intermediate note> | same on all (not tiered) |


- Existing keys: `source_resolution`, `rebase_kernel_match`
- Planned keys: `entrance_rebase`
- Tiers: Classic off; Low off; Mid/Upper on

## Fallbacks

- "Fallbacks engaged" entry: Re-base: off (<reason>) (planned; not implemented). Implemented: `re-base precision (<note>)` and `re-base` (paused after a failure; `FallbackCatalog.cpp:124`; Updated 2026-12-05).
- "Fallbacks engaged" entry `re-base warm-up` (shader warm-up before a re-base; statuses in "Shader warm-up before a re-base" below): engaged while a wanted re-base is held on the current path, was handed back to compile on demand, or skips the warm-up; released when the re-base runs on compiled shaders.
- Behaviour: A failed pass renders the native frame and pauses the re-base 5-60 s (visible `re-base` fallback entry plus a log line); a failed kernel-inverse pass counts as a failed re-base (no Lanczos fallback for that frame); no identified kernel -> polar EWA Lanczos sharp (chroma: separable Lanczos); off -> straight to output scaling.

## Net fingerprint / upstream

- Fingerprint: (planned) the re-base shader identity (kernel-matched inverse or Lanczos, H->V, intermediate format) is part of every downstream net fingerprint
- Upstream modules: `input.source_analysis`

## How to build / test

Build the solution via the shared build-slot runner (see AGENTS.md); tests single-threaded; GPU tests only on mains with `VP_TEST_GPU=hardware` (`VP_TEST_ADAPTER=NVIDIA` picks the GeForce).

Placeholder tests:
- (none yet)

Isolation tests:
- `KernelInverseTests`
- SourceRebase port vs kit (within 1 LSB) (planned; no test yet)

Contract tests:
- per-axis factors (`SourceRebaseOneAxisScalesThatAxisOnly`); crossfade on latch changes (`SourceResolutionLatchTests`)

Chain tests:
- re-base x A-lens/NLS x vectors (high-risk combo)

## Known issues / open items

- ORDER vs repair.encoding PENDING the round-2 A diagnostic (both orders measured)

## Where the code lives (live file list)

Code location: **migrated**. The authoritative list is `live_files` in [MANIFEST.json](MANIFEST.json).

- `src/VP-V/modules/scaling/rebase/KernelInverse.cpp`
- `src/VP-V/modules/scaling/rebase/KernelInverse.h`
- `src/VP-V/modules/scaling/rebase/SourceRebase.cpp`
- `src/VP-V/modules/scaling/rebase/SourceRebase.h`
- `src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp` (host: owns the module, the factors and the crossfade state)

The entrance glue is in the entrance segment, src/VP-V/segments/EntranceSegment.{h,cpp} (listed in `live_files`).

Forwarding headers at the legacy path (early migration, removed in M2; they only keep files on active branches building, new code includes the `<VP-V/...>` path):

- `src/VideoProcessor-Lib/KernelInverse.h`
- `src/VideoProcessor-Lib/vprenderer/SourceRebase.h`

## Migration directive

Code moves into this folder only when this slot is touched (opportunistic until M1, a dedicated phase after M1, finished by M2). A move = `git mv` + project/include updates + this module's `live_files` + `docs/design/components-master.json` (regenerate with `python tools/check_module_manifests.py --write`) in the SAME commit, with the build, this module's tests and the chain-gate subset passing. Never leave a copy behind; one module per change; never during a release/deploy window. Update this README in the same commit as any slot change.

## Links

- Design: [VP-pipeline-final.md](../../../../../docs/design/VP-pipeline-final.md)
- Slot data: [slots.json](../../../../../docs/design/slots.json)
- Decisions: ADR-0005, ADR-0007 in [docs/decisions](../../../../../docs/decisions/README.md)

<!-- vpv-settings-tests:begin (generated by tools/vpv_tests/seed_module_readmes.py) -->

## Settings

- Keys: `source_resolution`, `rebase_kernel_match`, `entrance_gpu_drain`.
- Planned keys (not yet implemented): `entrance_rebase`.
- Tiers: Classic off; Low off; Mid/Upper on.
- VP-V page, Scaling tab: tiers Classic / Low / Mid; tier keys `adaptive_downscale`, `adaptive_w_base`, `source_resolution`.
- Listed under the tier: `rebase_kernel_match`, `source_resolution_text_guard`, `source_resolution_mixed_guard`.
- Plain-language guide: [docs/settings/VP-settings-reference.md#5-scaling](../../../../../docs/settings/VP-settings-reference.md#5-scaling).
- Fallback entry ("Fallbacks engaged"): `re-base precision: <the re-base's float-intermediate note>`.

## Tests

- Placeholder (byte-identity on/off, zero cost): n/a.
- Isolation (fixed inputs, expected outputs, cost): KernelInverse tests; SourceRebase port vs kit (within 1 LSB).
- Contract (formats, geometry, fallback entry): per-axis factors; crossfade on latch changes.
- Chain (total delay at the 4/3/2-frame budgets): re-base x A-lens/NLS x vectors (high-risk combo).
- Combinations: pairwise / high-risk / random lines in `tests/vpv/` that set this slot's unit (`tools/run_combinations.ps1`); matrix: `docs/design/slot-test-matrix.md`.

<!-- vpv-settings-tests:end -->

## Re-based planes as a skeleton product (`kRebasedPlanes`, id 38; CF-D D1)

The re-base stage publishes the planes it already made as ONE product, `rebased_planes` (GPU form, 0 bytes, 0 extra compute, RenderOnly like P13): `Segment::Rebase` (src/VP-V/segments/EntranceSegment.cpp, Path::Main, after a successful `Apply`) calls `VpRebase::OwnerFills::PublishRebasedPlanes(host, sequence, frame)`; the offers are frame-scoped (the owner module drops them at each `Begin`, `GpuReleased` / `Shutdown` forget the host) and keyed by source sequence (A, B and two spare per render frame).

- Key: `VariantKey{ stage = StageAfter(scaling.rebase) = RebasedStage(), plane = the P13 plane number (1 = first plane, 2, 3), width x height of that plane or none }`, built by `RebasedPlaneKey` (axes: stage, plane, size). Owner: this unit (`MakeP38OwnerFill`, registered with the P0 / P6 fills by `EnsureRebaseOwnerFillsRegistered`).
- Result: `gpu.resource` = the plane's `pl_tex` (a view of the stage's own texture, valid for the render frame), `gpu.keepAlive` = the published `Capture::SourcePlaneSet` (planes, components, colour representation, range, crop), read with `RebasedFactsOf`.
- Absence is visible: a frame the stage did not re-base this render frame (or has not yet run for) declines with `rebased planes: the re-base stage published no planes for sequence N this render frame ...`; a missing plane or a size mismatch has its own cause. Readers carry that text into their own fallback line.
- Generation safety: every re-base `Apply` into a slot calls `NoteRebaseApply(host, slot)` (it overwrites or recreates the slot's textures); a published set is stamped with its slot, that slot's run number, the entrance generation and each plane's texture identity and size. `RebasedStampCurrent` and `MakeP38OwnerFill` verify all of those fields (checking `slotRun` first before inspecting texture dimensions). A later Apply into the slot stales the set: the owner fill declines with `rebased planes: the slot was re-used by a later entrance run`, and `RebasedStampCurrent` (checked by `AcquireSourceSet` on a spot acquired earlier in the render frame) says false, so overwritten or dangling textures are never read. `SourceRebase::Module::Release` (`NoteTexturesReleased`) and `Segment::ReleaseDevice` (`NoteRebaseRelease`) clear live sets and bump slot run numbers before destroying handles so no stale stamp can survive a GPU release or rebuild.
- Readers: the grain owners (P10 / P10c, kBandMemo, P11 / P12) serve a key whose stage is `StageAfter(scaling.rebase)` by acquiring this product in place of P13 (`RebasedPlanes.h` `AcquireSourceSet`, which also reads a one-plane RGB frame from the provider's offered set because P13 serves no RGB plane); same kernels, no copy.

## Private GPU textures (skeleton rule)

This module still creates its own GPU textures (see the static test src/VP-V/tests/PrivateTextureScanTests.cpp). It migrates in SA6/SA7/SA8/SA12 (doc D:\codex\vp-handover\51-skeleton-adoption-audit.md section 6): per-render temporaries move to the shared scratch arena (src/VP-V/core/ScratchArena.h) and kept state to skeleton product nodes.


## Shader warm-up before a re-base (`RebaseWarmup.h`, `RebaseWarmupJob.h`; fix FX-RB)

A re-base to a new plane size uses shader variants libplacebo has never compiled in this cache (GLSL to SPIR-V to HLSL to DXBC: 2.4 s measured on the render thread, 51 dropped frames, 2026-11-01 overnight loop). The renderer now makes one call per frame into `VpRebaseWarmup::Controller` (host: call sites only) before it applies a wanted re-base:

- `Gate` (pure, CPU-tested, `tests/RebaseWarmupGateTests.cpp`): per candidate key it answers hold / allow / submit. Not compiled yet: the frame stays on the current path, the candidate is handed to the worker, and the log says "Re-base pending shader warm-up for WxH (current path continues)" (also the fallback entry `re-base warm-up` and the "Preparing shaders" status). Ready: the re-base starts and the log says so. Failed: current path, retry after 5 s, 10 s, ...; each failed or timed-out (45 s) warm-up counts, and after three the re-base is let through compiling on demand, visibly.
- Hold budget: every wanted re-base has a budget of 135 s (3 x the 45 s timeout) from its first held frame to the moment it is allowed. It does not restart when the candidate key changes (key churn cannot hold for ever) and it covers a worker that never answers (a refused submission leaves the key unknown). Past the budget the re-base is let through compiling on demand, visibly (status, log once, fallback entry); a late completion still wins. A wanted re-base that is not asked for 10 s ends its epoch; a Ready ends it too.
- Hold on the factors in force only for the same contract: `FactorsInForce` remembers the contract (the key without its target size: device / settings revision, source and target colour and plane contract, kernel) of the factors in force. A hold keeps those factors while the contract is unchanged; after a source, target or kernel change they are stale for the new frames, so the hold is native (1.0).
- No gate when nothing needs compiling: a candidate equal to the factors in force on an unchanged contract skips the gate; the key and label are rebuilt only when the contract signature or the factors change; the fallback registry is touched only when the status changes.
- Never silent: an unkeyable frame contract, or a disabled shader cache (the render device would not use the worker's compiled variants), skips the warm-up with a visible status and one log line, and the re-base compiles on demand.
- `Job` and `Submit` (GPU worker body and its submission, on the generic `NlsPipelinePreparation` worker): a CPU snapshot of the live source and target frames and render parameters; the worker owns a private D3D11 device, runs `SourceRebase::Module::Apply` (main and crossfade slots) with the live plane sizes, the candidate factors and the identified kernel, then renders the re-based planes to the live target. Only libplacebo's thread-safe `pl_cache` is shared, so the renderer's first real use hits the cache.
- The candidate plane sizes are derived from the source (`SourceRebase::Scaled` of the live textures and the factors); nothing is hard-coded.
- With source_resolution off or native, a paused or temporal re-base, or the Original pathway, the gate is not consulted: behaviour is unchanged.
- Original pathway (refs/113 F2, PHASE 2): the host's per-frame call is gated in Original, so a warm-up announced on the VP-V pathway would otherwise keep "Preparing shaders..." and its fallback entry until Stop. The settings seam entering Original calls `Controller::EnterOriginalPathway()` (CoreSegments.inl UpdatePipelineSlots): pending off, the entry released once, the factors in force forgotten; back on the VP-V pathway the candidate is evaluated afresh. CPU test: `tests/suite/OriginalPathwaySiteGateTests.cpp`.

### Settings (doc 70 section 3 table; the warm-up has no key)

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| none (always on in the VP pathway; Original pathway / source_resolution off bypass) | n/a | n/a | n/a | always on while a re-base is wanted | not in Config (no user choice: the hold is brief and visible; see Fallbacks engaged and the "Preparing shaders" line) | n/a (VP-only): the Original pathway never gates and compiles on demand as before | fallback entry `re-base warm-up`; statuses: "re-base pending shader warm-up for WxH (current path continues)"; "re-base waiting: shader warm-up for WxH failed; current path continues, retrying"; "re-base waiting: shader warm-up for WxH is taking too long; current path continues"; "re-base shader warm-up unavailable for WxH; compiling on demand"; "re-base shader warm-up for WxH did not finish within 135 s; compiling on demand"; "re-base shader warm-up skipped for WxH (<reason>); compiling on demand" | same on all: the worker compiles on a private device in the background, the hold ends when the shaders are ready or at the 135 s budget, whatever the hardware |

Not warmed (open item): VP-owned hooks (the crossfade mix, deband, detail stages) belong to the renderer's own device and are not compiled by the worker; the first crossfade of a session can still compile its mix hook on the render thread (586 ms HLSL to DXBC seen at 22:33:30). The persistent shader cache (`VideoProcessorShaderCache.bin`, saved on shutdown) removes it for later sessions.

Open item (key): an either/or key `rebase_warmup` (off = compile on demand, like the Original pathway) is not added yet: it needs the SCHEMA lock (RendererProfileConfig.h, MainConfigSchema.h), held by M2. Add it, with its Settings row and Config placement, when the lock is free.
