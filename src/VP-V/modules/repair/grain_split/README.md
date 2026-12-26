# GrainSplit (`repair.grain_split`, DRAFT)

Unit **repair** | draft, no slot, no call sites | CPU model + GPU passes | promotes texture_restore's grain estimator to a shared product | hook: prepass (before every reader)

## Purpose

One grain-free picture per presented source frame, computed once and shared by every feature that must not touch grain:

    clean = base + f D,   G = Y - clean   (Y = clean + G exactly, by construction)

A reader works on `clean` and adds its own frame's `G` back at the end, exactly: `Y_out = F(clean) + G`. Structure the
split mistakes for grain is added back unchanged (no gain there, no harm). Grain the split mistakes for structure (dense
texture, where the Wiener share f is near 1) stays in `clean`; a reader that MOVES structure between frames must budget for
that residual itself (temporal_detail does: template averaging over its slots plus a grain budget, and an output-vs-input
grain guard on this same map).

Readers: `repair.temporal_detail` and `scaling.chroma_upscale` (CfL: the grain-free luma guide and the chroma planes'
own splits for its chroma-grain guard). Intended next: mosquito repair, scaling (grain-free kernels, grain re-added at
the output size). Readers run it on their active picture (the bar boundary is the plane edge).

## Estimator (reused, not new)

texture_restore's (`repair.texture_restore`, TextureRestore.cpp): the detail band `D = Y - G(2.5 s) Y` (fine `D1 = Y - G(1 s) Y`,
mid `D2 = D - D1`), a per-block grain level `N` (mean of the 4 quietest of 16 sub-block energies x 2.2, minimum over 5 x 5
blocks) and the per-pixel Wiener share `f = clamp(1 - 2 N / mean3x3(D^2), 0, 1)`. Other VP grain splits were considered:
the debander's grain split (repair.deband, `GrainPreserve::kSplitSigma`) is a pure frequency split (everything above a
sigma-3 low band is "grain"), so fine structure would be added back untransferred; the Stage 8 grain map is a per-block
flag/level, not a per-pixel split. The Wiener split is the one that separates fine structure from grain per pixel.

## Product and cost

Owned as a skeleton product by [input.source_analysis/regions](../../input/source_analysis/regions/README.md) (coordinator
2026-10-31): `RegionEvidence::AppendProducts` declares `grain_split`, `ComputeGrain` makes it once per decoded source frame
(early, on the source, picture extended by mirroring so bars never enter it), `GrainView` is the one read API (clean, grain,
Wiener share, block level). Declared readers: camera-model grain map, temporal_detail, chroma-from-luma grain guard,
grain-safe contrast recovery, the region block stats.

`GrainSplit::kProduct` (`grain.split`): input the picture-extended source luma (lag 0), GpuCompute, history 1. Outputs: base (half-resolution
R16F), s1/s2 = f D1 / f D2 (RG16F), f (R8), N (block grid); `clean` and `G` are formed on read (`base + s1 + s2`, `Y - clean`).
Computed once per frame; readers never recompute it.

**Law v3 (unit version 3, P10 efficiency redesign, refs/116; WAIVER-P10V3-01).** `GrainSplit::Compute` is v3; `ComputeV2` is the retained v2 law (the A/B baseline of the tests). v3 forms the base (sigma 2.5 x Scale) and the low band (sigma 6 x Scale) at HALF resolution: a 2 x 2 box of the plane, a half-resolution separable Gaussian (`BandFromBase::HalfSigma`, the box adds 0.25 px^2 per axis) and a bilinear read where the bands are used. G1 (sigma 1 x Scale) stays at full resolution. The block edge B must be even; the GPU form enforces a minimum low sigma `kV3MinLowSigma` = 0.55 half-pixels (the CPU form does not). The constants of `Params` (QUIET, CAL, kappa) are unchanged.

**Unit 4 (refs/116b, P10 N fix).** The block level N is capped by the frame noise level function: per luma bin (8 bins over the 10-bit-equivalent code range) the 10th percentile of the blocks' quiet values (integer 1/8-octave classes from the float bits, so the CPU and the GPU agree exactly; a bin with fewer than 8 blocks has no level), interpolated linearly between valid bin centres, constant beyond them, no cap when no bin is valid; N_block = min(N_local, cap(block luma)). On the GPU this is one new single-workgroup pass LEVEL between STATS and NMIN (six passes: HALF, DOWN, STATS, LEVEL, NMIN, APPLY; the 8 x 1 rgba32f level table `m_level` is private), and NMIN reads the table. Source depth: `Params::sourceBits` (10 or 12) scales every code-domain limit (energy floor, level key floor, luma range) by 2^(bits-10) (energies by its square); never a hard-coded depth. 12-bit input: `DvTunnelTapLaw` (input/signal) is the 12-bit tap law; Bill's AnalysisLumaSource is NOT edited (rule 32): `DvTunnelTapLaw::SourceTap12` reads the 12-bit code from the same frame bytes. Lane law (slice 21): the lane tap is the Q6 axis for every depth (a 12-bit sample is code12 << 4, msbShift 4), so the lane keeps `sourceBits` 10 and codeUnit 64 / 65535; the test `AxisTapEqualsNativeTwelveLaw` proves it equal to the native law (sourceBits 12, codeUnit 16 / 65535). Recalibration record: the legacy 10-bit tap equals the 12-bit tap >> 2 exactly for limited range and may differ by up to ONE code for full range (the old map rounds at ten-bit precision). The texture-keep >= 0.90 asserts of the 4K-law test are asserted (measured 0.991 / 0.964); `GrainSplitKeepsTextureInClean` (limits 0.10 / 0.02 / 0.001 for rms 3 / 1 / 0) is the texture-leak gate.

**Cost (v3, estimate until the idle timing proof C6; the v2 measurement was 36.85 ms at 4K and 3.04 ms at 1080p on the laptop, refs/116 s1).** Six passes: HALF (2 x 2 box + half-resolution horizontal Gaussian), DOWN (the half-resolution vertical Gaussians for base and low), STATS (one workgroup per block, shared-memory reduction: N, e3, e1, e2), LEVEL (the NLF cap table, refs/116b), NMIN (5 x 5 block minimum) and APPLY (G1 in shared memory, D, 3 x 3 energy, f, split write, Full or Compact). No full-size intermediate exists; the plan target is 1.3-2.0 ms on the laptop GPU at 4K (refs/116 s3).

**Unit 5 (refs/127 A1, WAIVER-P10V5-01, lead 8 2026-11-14).** STATS no longer runs one workgroup per block (at 4K B = 32 that was a 1024-pixel tile per workgroup, few workgroups, poor occupancy): it runs one workgroup per CH x CH chunk (CH = min(B, 16)), every chunk in parallel, and writes per-(sub-block, chunk) partial sums (D^2, d1^2, d2^2, d3^2) to the private rgba32f texture `part`; a new pass REDUCE (one thread per block) adds each sub-block's chunk partials in the unit-4 order and finishes the block exactly as unit 4 did. No atomics, fixed summation order, so the output is bit-identical to unit 4 at every live block edge (B 8/16/32/64, Full and Compact; pinned on WARP by `GrainSplitV3GpuTests::V5ChunkedStatsEqualsUnit4`, hashes recorded with the unit-4 kernel at r2/job1-base f61d18823). Scope of that identity: it holds where every sub-block lies inside one chunk (span 1), which is every edge `RegionEvidence::BlockSizeFor` gives (powers of two). The variant owner's `BlockFor(scale)` can give other edges (B 18, 20, 24, ... at eighth scales); there a sub-block can span two chunks and REDUCE adds the chunk partials, a different float order from unit 4's running sum. That is not a defect (no unit-4 output exists for those variants), but it is not an identity claim either. The law is unchanged; the version is bumped because a pass and the step count changed (7 steps, `kP10SplitterSteps` = 7).

## Files

- `GrainSplit.h`: header-only CPU reference model (`Plane`, `Gauss`, `Params` with texture_restore's values, `Compute`,
  `kProduct`). Deterministic (raster loops, double sums, no threads), C++14-compatible, no Windows headers.
- `GrainSplitGpu.h/.cpp`: the same split as seven libplacebo compute passes on any plane component (unit 5: half, down, stats per chunk, reduce, level, nmin, apply; unit 4 had six) -> `split` (s1, s2, f, base; rgba32f) and `blocks` (N, e3). v3: the passes are HALF, DOWN, STATS, NMIN, APPLY (see Law v3). Matches the v3 model
  on WARP (`GrainSplitGpuMatchesModel`, `tests/GrainSplitV3Tests.cpp`). Intermediates: two half-size rg32f planes (tmp, low), the rgba32f per-(sub-block, chunk) partial sums (part, unit 5) plus the block grid (quiet); the Full product is its own rgba32f texture.
- `Splitter::Step(..., step)` / `Splitter::StepCount()` (70b G2, `GrainSplitGpu.h`): the same seven passes as separate, resumable steps (0..6);
  `Compute()` is the loop over `Step` (same dispatches, same order, byte-identical). The skeleton's lane form runs one step per gap chunk
  (`LaneGpuGrainKernel.h`, `kP10SplitterSteps` = 7) and its live form all seven at once.
- `GpuPassUtil.h`: the compute-pass helpers its readers share.
- `GrainGuard.h` (15b A4, `GrainSplit::Guard`, kUnitVersion 1): the shared output-vs-input grain guard unit - its constants,
  the seven per-block sums (`kSums`), `Violation` (pooled sums -> v), `AddBack` (the immediate add-back share) and `Step`
  (trip / release with hysteresis, fast fall / slow rise of the weight). Imported byte for byte (content; line endings
  normalised by git) from the lead18 set-aside `c5-jb2-setaside/GrainGuard.h` (sha256 eaebc102...b29, CRLF form).
- `GrainGuardGlsl.h` (15b A4): the same law as GLSL - `Defines()` (the constants as `GS_GUARD_*`, formatted by
  `VpvGpu::Define`) and `Functions()` (`gs_guard_violation`, `gs_guard_addback`, `gs_guard_step`).
- `GrainSplitVariantOwner.h` (15b A1): production GPU variant owner fills for both `kP10GrainSplit` (luma) and `kP10cGrainSplitChroma` (Cb/Cr planes), registered in `HubBootstrap.cpp` via `GrainSplit::Gpu::RegisterGrainSplitOwnerModule()` ahead of `GrainLevelModule` (clean handoff: `GrainLevelModule` sees `AlreadyRegistered` for P10).
- `P10gCpu.h` (M2#8): CPU wire layout/codec (`Encode`/`Decode`) and `Acquire` reader for `kP10gGrainLevel` (ProductId 35) (not an owner fill); read by `TemporalDetailModel`'s input monitor with visible fallback when absent.
- `BandMemo.h` / `BandMemoFill.h` (U2 P30, M2#0-M2#4): live `BandMemoModule` GPU + CPU owner fills registered in `HubBootstrap.cpp` via `Vpv::GrainBand::RegisterBandMemoModule()`, serving GPU and CPU consumer switches (`Interpolator`, `VpDebander`, `DetailPulse`, `TextureRestore`, `FrameQuality`) with visible fallbacks when absent/unkeyed; U2 duplicate baseline shrunk `27 -> 1`.
- Tests: see `tests/README.md`.

## Settings

| Key | Section | Type | Range / values | Default | Config placement | Original (Bill) | Fallbacks / status | Tiers |
|---|---|---|---|---|---|---|---|---|
| `grain_separation` | profile ([vprenderer.Default] and matching profiles) | enum | off, auto, full, lean, minimal (aliases: 8+4, 8, 6) | off | VP-V > Repair > Main > Grain separation | Original pathway sets `off` (ADR-0019) | Live multi-frame temporal grain separation (up to 8 back + 4 ahead neighbours); `auto` starts at Full and steps down visibly (`grain_separation_stepdown`: Full -> Lean -> Minimal -> Off) under GPU overload, clamping ahead depth visibly (`grain_separation_queue_clamp`) on shallow/low-latency queues; `off` uses the single-frame path with zero extra GPU passes | not tiered |
| `grain_separation_stepdown_share` | profile ([vprenderer.Default] and matching profiles) | int | 1 - 50 (%) | 12 | VP-V > Repair > Advanced > Grain separation: tuning | Original pathway resets to `12` | Auto-mode GPU budget share threshold (percent of measured source period) sustained for 2 s before stepping down one tier, returning after 10 s below 10/12 of the threshold; locked when `grain_separation = off` | not tiered |
| `grain_sep_repeat_gate` | profile ([vprenderer.Default] and matching profiles) | enum | auto, off | auto | VP-V > Repair > Advanced > Grain separation: tuning | Original pathway resets to `auto` | Filters repeated cadence frames out of the temporal grain window (`auto`); turning `off` engages visible fallback `grain_sep_repeat_gate`; locked when `grain_separation = off` | not tiered |
| `grain_sep_neighbours` | profile ([vprenderer.Default] and matching profiles) | enum | auto, 6, 8, 12 | auto | VP-V > Repair > Advanced > Grain separation: tuning | Original pathway resets to `auto` | Overrides the neighbour frame budget used by standalone multi-frame grain separation (`auto` follows the active tier; `6`, `8`, or `12` pins the neighbour count); locked when `grain_separation = off` | not tiered |
| `grain_sep_dct_shifts` | profile ([vprenderer.Default] and matching profiles) | enum | 4, 2 | 4 | VP-V > Repair > Advanced > Grain separation: tuning | Original pathway resets to `4` | Selects 4 or 2 shifted 8x8 DCT passes for standalone multi-frame grain separation; locked when `grain_separation = off` | not tiered |
| `grain_sep_kappa` | profile ([vprenderer.Default] and matching profiles) | float | 0.5 - 3.0 | 1.0 | VP-V > Repair > Advanced > Grain separation: tuning | Original pathway resets to `1.0` | Threshold multiplier (step 0.25) for standalone multi-frame grain separation DCT shrinkage; locked when `grain_separation = off` | not tiered |

Band memo (band_memo): Settings: none. It adds no setting; it reads the same fixed law.

## Storage layouts and the read accessor (SA2)

The GPU product has two layouts behind an either/or switch (`GrainSplit::Storage`, `Options.storage` of `Splitter::Compute`;
default **Compact** since v3 (decision D2; Full stays selectable). The settings key `grain_split_storage` is declared by the
integrator's node/settings, not here.

| Layout | `Frame::split` | `Frame::splitB` | `Frame::blocks` | bytes/px | bytes/block |
|---|---|---|---|---|---|
| Full | rgba32f `(s1, s2, f, base)` codes | none | rgba32f `(N, e3, e1, e2)` | 16 | 16 |
| Compact | texture A, rg16f `(s1, s2)` codes | texture B, rg16 unorm `(f, base x codeUnit)` | rgba32f `(N, e3, e1, e2)` | 8 | 16 |

N and e3 stay fp32 (they exceed the fp16 range); f and the base (the plane value, 0..1) are unorm16; s1, s2 are half floats in
codes (11 significant bits). `Fits` needs `splitB` for a Compact frame only. `Compact(const Frame*)` tells the layout.

**Intermediates (v3; unit 5 adds part).** tmp, low (both half-size rg32f), part (the rgba32f per-(sub-block, chunk) partial sums, `PartialSize` = bw x sub x span by bh x sub x span) and quiet (the rgba32f block grid) are temporaries, the same in both layouts. With `Options.arena` set they come from the shared scratch arena
(scope `kArenaScope` = 0x0201, owner `grain_split`, tier T0, acquired in the fixed order tmp, low, part, quiet, scope closed by an
RAII guard). The Full product is its own rgba32f texture (or `Targets.split`), not an arena temporary.
`Splitter::ArenaRequests(gpu, w, h, B, storage)` lists the requests (both layouts: half rg32f x2 + part rgba32f x1 + block rgba32f x1 = 4 acquires); `Gpu::WorkingBytes(w, h, B, sub)` is their byte total, built from the same shapes (the lane kernel's `PrivateBytes` reads it).
A null handle makes `Compute` return false with `LastError()` starting `scratch memory short (grain split)` and
`ScratchShort()` true (reset on every Compute); no private temporaries are made then and the arena's `scratch_arena` fallback is
engaged (visible), recovering on the first frame after a larger plan is reserved. `Options.targets` (split, splitB, blocks) lets a
skeleton node supply the output textures; they are never destroyed by the Splitter.

**Read path.** `GrainSplit::Gpu::ViewGlsl(storage, codeUnit)` + `BindView(frame, descriptors)` are the only read path. The GLSL
prelude defines `vec4 gs_fetch(ivec2 p)` (s1, s2, f, base in codes) and `vec2 gs_blocks(ivec2 b)` (N, e3). The Full VIEW still reports no energies (`GS_HAS_ENERGIES` 0) although the Full blocks texture carries them since v3. Full samplers: `split`,
`gblocks`; Compact: `gs_a`, `gs_b`, `gblocks` (Compact: `f = B.x`, `base = B.y / codeUnit`). Readers switch to it in the next job.

**Tests** (`tests/GrainSplitCompactGpuTests.cpp`, WARP, not yet registered in a project): `GrainSplitCompactMatchesFull`,
`GrainSplitFullIsBitIdenticalToToday`, `GrainSplitCompactIsDeterministic`, `GrainSplitArenaShortageIsVisible`,
`GrainSplitCompactWritesIntoTargets`, `GrainSplitViewGlslAndBind`. They log every number: max |clean| and |G| error against
Full (assert <= 0.5 code), std(G) and lag-1 autocorrelation of G per region class (5 %), block exactness, and the accessor's
Compact-vs-Full deviation. Numbers from the first integration run belong here (not measured when this was written: only compiled). The v3 law, the CPU v2-vs-v3 equivalence, the GPU-vs-CPU WARP bounds and the grain-keep metrics are in `tests/GrainSplitV3Tests.cpp` (see `tests/README.md`).
Derived bounds: s1, s2 <= 2^-11 relative (0.03 codes at 64, asserted <= 0.05); base <= half a unorm16 step of the plane value
(0.0078 codes at a 64/65535 code unit, asserted <= 0.05); f <= 1/65535 (asserted <= 1/255); N and e3 exact.

**VRAM per slot (split + blocks).** Block edge B = `RegionEvidence::BlockSizeFor(lines)` = 16 at 1080, 32 at 2160, 64 at 4320 (clamped 8..64); the lane P10 and P11 use it. Blocks = ceil(w/B) x ceil(h/B) = 120 x 68 = 8,160 at every size. NOTE (ticket D6): TemporalDetail's `kBlockPx` gives B = 16 at 4K, which disagrees with BlockSizeFor; v3 keeps BlockSizeFor and TD must align before its build (refs/116 s8 D6). Blocks are 16 B in both layouts.

| Plane | B | Blocks | Full | Compact | Saved |
|---|---|---|---|---|---|
| 1920 x 1080 | 16 | 120 x 68 | 33,308,160 B (31.8 MiB) | 16,719,360 B (15.9 MiB) | 50 % |
| 3840 x 2160 | 32 | 120 x 68 | 132,840,960 B (126.7 MiB) | 66,485,760 B (63.4 MiB) | 50 % |
| 7680 x 4320 | 64 | 120 x 68 | 530,972,160 B (506.4 MiB) | 265,551,360 B (253.3 MiB) | 50 % |

Scratch (arena, shared across scopes, not per slot), unit 5, the same for both layouts (`Gpu::WorkingBytes`): two half-size rg32f planes = 2 x (w/2 x h/2) x 8 B = 4 B/px, plus part (480 x 272 rgba32f at the three sizes below: 120 x 68 blocks x sub 4 x span 1, = 2,088,960 B), plus 16 B/block (quiet): 8,294,400 + 2,088,960 + 130,560 = 10,513,920 B at 1080p, 33,177,600 + 2,088,960 + 130,560 = 35,397,120 B at 4K, 132,710,400 + 2,088,960 + 130,560 = 134,929,920 B at 8K (the lane form holds two splitters). The 8 x 1 rgba32f level table (128 B) is private and not counted. `GrainNode.h` `StorageLedgerLines` still counts the v2 scratch (Full 16 B/px, Compact 32 B/px): known stale, not edited in this package.

## Host call sites (for the wiring package; renderer-side, not in SA1/SA2)

SA1/SA2 add no renderer code. The wiring package that creates the P10 / P10c nodes adds these generic hook call sites (VP-owned module code behind the M2 hook layer, nothing feature-specific in Bill's files):

| Hook call site | What it does |
|---|---|
| node layout (on source-geometry or storage change) | `ChooseNodeLayout(requested, plane format, code unit, desc)`; plan the governor with `GrainRegistryFor(luma nl.choice.storage, chroma nl.choice.storage)`, allocate `ProductTextures` with (`nl.decl`, `nl.layout`), `SetTargets(..., nl.choice.storage)`, and publish `nl.StorageDecision()` to the FallbackCatalog / Config status (visible while a Compact request runs as Full) |
| lane thread start | each lane `SplitterFill::Bind()` on the lane thread before its first Fill (its own Splitter, pl_dispatch and arena; the arena reserved on that thread, or handed over with `Unbind()`) |
| frame start (each owner thread) | `SplitterFill::BeginFrame()`, `ScratchArena::BeginFrame()` |
| render start (seal) / first consumer | `GrainNode::Seal`, `Acquire` (the single live fill), `ReaderFallback` per consumer, `SplitterFill::FillDecision` |
| Fill refused "laid out again" | re-run the node layout call site above (the plane's granted storage changed) |

## One dependency unit, version and stale detection (SA2 audit)

The grain split is ONE unit: the CPU reference (`GrainSplit::Compute`, GrainSplit.h), its GLSL (GrainSplitGpu.cpp) and the storage layouts, versioned by `GrainSplit::kUnitVersion` (= 5; bump on ANY change of the law, a pass or a layout, and update the pin in GrainUnitGpuTests). A produced `Gpu::Frame` carries `seq` (the source frame, `Options::seq`), `version` and `storage`; the GLSL embeds the version as `#define GS_UNIT_VERSION` (also in the `ViewGlsl` prelude). `Splitter::Compute` resets `Out()` first (a failed Compute never leaves the previous frame looking valid). Readers call `Gpu::CheckFit(frame, w, h, B, scale, codeUnit, component, expectedSeq)`: another frame or another unit version is `Stale`, another geometry/unit/component `WrongSize`, nothing `Missing`; each falls back visibly (FallbackCatalog "grain split (<consumer>)") and recovers on the first fitting frame: a reader that keeps its own split runs it; temporal detail has no own split since L-B2 and reads the variant owner's memo variant (`GrainSplitVariantOwner.h`) or refuses the frame visibly. A governor-dropped product is `Shed` (`Params::grainShed`).

The variant owner (`GrainSplitVariantOwner.h`) holds no device (R2; gate C5 SET 4 item 4 MUST-2, option 1, lead 19 R19-27). Its fill takes the frame's luma from P13 (`memo.Acquire(kP13SourceRing, seq, Gpu)`, the bit encoding from `SourcePlanes::FactsOf`). It computes through the unit's context entry `Splitter::Compute(OwnerGpuContext&, ...)`. That entry takes no device handle: the passes run on the context's dispatch (the house cast at the call), the shared-memory check uses `OwnerGpuContext::MaxSharedMemory()`, and the made textures are validated by their ledger formats. Every texture (both outputs, the four intermediates, the level table) is `ctx.Allocate`d and accounted against the variant's reserve. `OwnerFill::reserveFor` = `VariantOwner::ReserveFor` = `ContextShapesOf(...).Bytes()`: the ONE size law, built from the same working shapes as `ArenaRequests` / `WorkingBytes`. The textures are held by the memo spot and freed by the skeleton GPU device. There is no cross-frame pool. The entry is Full-only and byte-identical to `Compute(gpu, dispatch, ..., Options{seq})` (GrainUnitGpuTests::GrainUnitContextEntryEqualsCompute). Refusals are visible as OwnerDeclined with the reason: no context, P13 not serving the frame, a size mismatch, an allocation over the reserve. `VariantOwner::MakeOwnerFill()` is the registered fill: `Register(memo)` registers it on a memo directly (tests), and in production `GrainLevelModule` (`GrainLevelGpu.h`) registers it through the skeleton's external demand (P10g T3; until then nothing in production registered it, so no variant Acquire could be served).

The lane producer and the live-fill path are the same implementation: `GrainNodeGpu.h` `SplitterFill::Fill` calls `Splitter::Compute` into the slot textures of the node's `ProductTextures` (`GrainLayout`, `TargetsFor`, `FrameOf`); `GrainNode::LanePrecompute` and the first consumer's `Acquire` both go through it (test GrainUnitGpuTests::GrainUnitLaneAndLiveFillShareOneCompute: both results equal the plain Splitter result).

One code path, one instance per thread (audit 2): the lane thread and the render thread each own a SplitterFill + Splitter + pl_dispatch (a Splitter has mutable state and private intermediates; a pl_dispatch is not thread-safe), and each uses only its own thread's ScratchArena (the render arena and a lane arena are separate governor-counted pools). A SplitterFill is bound to its owning thread by `Bind()` (called on that thread before the first Fill) or, without it, atomically to the thread of its first Fill (`VpSkeleton::ThreadBinding`, compare-exchange); its status accessors may be read from any thread, and a cross-thread refusal stays visible until the owner's next `BeginFrame()`; a Fill from another thread or with another thread's arena is refused before any GPU work, counted and shown (FallbackCatalog "grain split fill"), and the owning thread recovers at once (GrainUnitFillRefusesAnotherThreadAndAnotherThreadsArena; GrainUnitLaneAndRenderInstancesAreBitIdentical shows the two instances write identical bits). The node's layout comes from `ChooseNodeLayout`: the storage ChooseStorage grants for the plane (a refused Compact is laid out as Full) and a block grid of ceil(w / B) x ceil(h / B) at the node's real block edge (the declaration counts the grid at 16 px, the upper bound; `ProductTexLayout::MatchesDecl` accepts an absolute grid up to it). Targets laid out for a storage the plane no longer grants are refused visibly ("laid out again") rather than failing inside Compute (GrainUnitBlockGridFollowsTheBlockEdge, GrainUnitDowngradedCompactIsLaidOutAsFull).

The declaration follows the GRANTED storage too: `NodeLayout::decl` is `GrainDecl(choice.storage)` (the one core P10 declaration, `AppendGrainSplitProducts`), and the host plans the governor with `GrainRegistryFor(luma grant, chroma grant)` (the chroma planes are granted separately). Declaring the requested storage would make a downgraded Compact (a Full layout at 16 B/px against an 8 B/px declaration) fail every allocation. `ProductTexLayout::MatchesDecl` matches per shift (Compact's A rg16f + B rg16 together carry the declared 8 B/px) and bounds an absolute grid in each axis (GrainNodeTests::DeclarationFollowsTheGrantedStorage, GpuAllocatorTests::ProductTexturesAllocateCompactAtBlock16And32).

Full-mode identity is pinned, not assumed: `Gpu::FullShaderFingerprint()` (FNV-1a 64 over the HALF, DOWN, STATS, STATS32, REDUCE, LEVEL, NMIN, APPLY and APPLY32 header and body texts, carriage returns skipped) is pinned to 0xb91bc301c48fd99f after Wave P3's bit-exact 32x32 4K kernel pass (prior pins: 0xf87972fcfd6ff22c post-seal; 0xf33e0215cda77a66 unit 5; 0x7fe213d86466cc12 unit 4, WAIVER-P10V5-01; 0x8949becef0aab5c9 unit 3, WAIVER-P10V4-01; 0x41cef8707edf809d v2, WAIVER-P10V3-01), while `V5ChunkedStatsEqualsUnit4` stays bit-for-bit identical to unit 4 across every resolution. The temporal-detail shader text with `gs_fetch/gs_blocks` mapped back to `texelFetch(split/gblocks, ...)` equals its pre-SA2 text byte for byte (size + hash, GrainNodeTests). The chroma upscaler's shaders changed structurally (three per-plane accessors), so its Full-mode identity is asserted on output (bit-identical to its own split), not on text.

### Compact storage rules

Compact is refused (Full instead, status + FallbackCatalog "grain split storage") when 1 / codeUnit > 4096 (more than 12 bits of codes: the fp16 s1/s2 would lose precision) and when the plane format is not UNORM/UINT (a float plane can hold blacker-than-black and whiter-than-white that the unorm base would clamp). `Gpu::ChooseStorage`, tests at 12 bit (compact), 16 bit (full) and on a float plane with values < 0 and > 1. Peak bytes incl. the arena scratch (v3: two half-size rg32f planes = 4 B/px for both layouts, plus 16 B per block): compact 8 (ring + live) + 4 B/px against full 16 (ring + live) + 4: compact saves for every ring + live >= 1 (`GrainSplit::StorageLedgerLines`).

### Private grain estimators outside the unit (not reachable in SA2)

These still estimate grain privately and are redirected to the unit in their own packages: TextureRestore N + Wiener (SA8), the debander (SA5), AdaptiveDownscale Laplacian (SA4), the matcher GrainError (SA3), VpFrameAnalysis 8x8 RMS (SA3), the interpolator LOW_HALF (SA3). Redirect in SA5/SA8/SA4/SA3. Region evidence reads the unit's CPU reference (`GrainSplit::Compute` via `ComputeGrain`) and the GPU product through `GrainView`; it has no estimator of its own.

## Private GPU textures (skeleton rule)

This module still creates its own GPU textures through the `VpvGpu::Ensure` wrapper (outputs and, without an arena, the temporaries; see the static test src/VP-V/tests/PrivateTextureScanTests.cpp). It migrates in SA6/SA7/SA8/SA12 (doc D:\codex\vp-handover\51-skeleton-adoption-audit.md section 6): the outputs come from the node's `ProductTextures` (`SplitterFill` with `Targets`), the per-render temporaries already come from the shared scratch arena when `Options::arena` is set and the private ones are then destroyed.

## Stored layout: main map plus modifiers (owner decision)

The node stores one main map and small modifier fields; consumers derive every other map from them (`GrainSplit::GrainFields()` is the table, tested). Base (the main map): `base`, `s1`, `s2` (clean = base + s1 + s2; grain G = Y - clean). Modifiers: per-pixel Wiener share `f`; per-block grain level `N` and focus-band energy `e3`. Derivations: temporal detail and chroma-from-luma work on clean and add G back; region evidence derives grain sigma, texture (E1 + E2 - N), ringing and banding from N and the bands; texture restore (SA8) splits grain from texture with f and uses e3 for acutance; the debander (SA5) gates on N; the camera model grain map reads N. Since v3 the block texel is (N, e3, e1, e2) in BOTH layouts (the Full blocks carry the energies too); a further modifier bumps `kUnitVersion` and the table.

## Base vs modifiers (owner decision, unit version 2; block layout widened in v3)

One shared node stores the MAIN map plus small MODIFIER fields; every component derives its own maps from them on the fly (`GrainSplit::Gpu::GrainFieldTable`, `GrainSplit::GrainFields`; both tested).

| Field | Role | Domain | Full | Compact |
|---|---|---|---|---|
| s1, s2 | base | pixel | split.x, split.y | A.x, A.y (rg16f) |
| base | base | pixel | split.w | B.y x codeUnit (rg16) |
| f (Wiener share) | modifier | pixel | split.z | B.x |
| N (grain level) | modifier | block | blocks.x | blocks.x (rgba32f) |
| e3 (focus band) | modifier | block | blocks.y | blocks.y |
| e1, e2 (block means of d1^2, d2^2) | modifier | block | blocks.z, blocks.w (v3; zw = 0 in v2) | blocks.z, blocks.w |
| spectral tilt | derived | block | not available | `gs_tilt(b)` = log2((e1 + 1e-3) / (e2 + 1e-3)) |

Accessors (every shader reads only these): `gs_fetch(p)` = (s1, s2, f, base) in codes, `gs_blocks(b)` = (N, e3), `gs_energies(b)` = (e1, e2) or (-1, -1) where unavailable, `gs_tilt(b)`; `GS_HAS_ENERGIES` is 1 in Compact, 0 in the Full VIEW (the Full blocks texture holds them since v3; the Full view does not expose them yet): a reader treats "unavailable" as absent and derives its own (visible, as for any missing modifier). The Compact blocks cost 16 B per block (was 8): 8 B/px + 16 B/block against Full's 16 + 16. The Full layout and its pinned shader bodies are untouched; the Compact block passes are separate bodies (same N and e3, plus e1/e2 in raster order, no atomics).

| Consumer | Derives | From | Status |
|---|---|---|---|
| temporal detail (TD) | MEAS E1/E2/E3, guard, admission | e1, e2, e3 (E1/E2 from the pixel sums today; Compact blocks offer them directly), N, f | wired (reads s1, s2, f, base, N, e3 through the accessor; e1/e2 shortcut later) |
| chroma-from-luma (CfL) | per-plane grain guard: clean picture and G | s1, s2, base, f (per plane), N | wired |
| region evidence | block grain level, texture (E1 + E2 - N), ringing, banding | N, e1, e2 (CPU form today) | wired (N); e1/e2 GPU shortcut later |
| deband (SA8) | low band, veto, light level P12 | base (low band), N (veto) | later package |
| detail pulse (SA5) | E1/E2 | e1, e2 | later package |
| texture restore (SA5) | grain / texture split | N + f instead of its own Wiener | later package |
| adaptive downscale (SA8) | grain map | N + e1 | later package |
| interpolator grain bands (SA4) | grain bands | base | later package |
| camera model grain-map refinement (K5) | grain map refinement | N, tilt | later package |
| contrast recovery (WP8) | halo guard | base + energies | later package |

## Camera refinement of the grain-map smoothing (K5-1, pure unit, not wired)

`GrainCameraRefine.h` (CPU reference + GLSL text, one unit) changes where the per-block grain statistic's previous value is fetched:
at the P8 camera model position for camera blocks the accessor lets through, today's rule for everything else (object blocks,
blocks under the trust floor, P8 absent or late = the uncompensated variant, flagged for "grain: camera late"). It changes
smoothing parameters only, never the grain layer or the exact re-add. Today's smoothing site (K5-0): `scaling/output/AdaptiveDownscale.cpp`
MAP_BODY (16x16 blocks, once per source frame). `GrainSplit::kUnitVersion` is not bumped by this refinement (it changes smoothing, not the split law); the variant has
its own stamp (`GrainCameraRefine::VariantStamp`). Tests: `tests/GrainCameraRefineTests.cpp`. Wiring is K5-2.

## All settings (complete list)

Config placement: none; this slot has no key of its own (the split law is fixed). "Original (Bill)" = the Original pathway never builds the split.

| Key | Section | Type | Range | Default | Config placement | What Original (Bill) does | Visible fallbacks / status lines | Tier differences |
|---|---|---|---|---|---|---|---|---|
| `grain_split_storage` (declared by the integrator's node/settings, not read here yet; the skeleton's GPU P10 reads its own `[vpv.skeleton] grain_split_storage`, see `modules/control/skeleton/README.md`) | `[vprenderer.<profile>]` | choice | full, compact | compact | none yet (planned: master VP-V page, Repair sub-page, Advanced) | not built | none (Compact is a visible memory reduction when added) | Compact for the laptop store tier (planned) |
| `GrainCameraRefine` variant (internal; no key yet, K3 adds `camera_*` keys) | internal | enum | Uncompensated, Camera | Uncompensated | none (internal) | not built | `grain: camera late` when P8 is absent or late (the host shows it at K5-2); the frame takes today's rule | same on every tier |

Tiers: not tiered.

**Downstream consumers (TEMPORAL DETAIL, docs 71 section Q5 and 72):** per-pair homography (P7/P9), the object layer (per-object motion), P8 per-block membership + confidence, and K4 guided residuals.

### Unit 4 costs and residuals (refs/116b)

The LEVEL pass adds about 0.04-0.1 ms (one 256-thread workgroup over the block grid) and 128 B (the 8x1 rgba32f level table; not yet counted in `PrivateBytes`). With fewer than one valid level bin the cap is absent and N is the local value (no visible indicator yet). Residual classes: dense texture keeps its detail by the owner ruling (texture wins); the GPU LEVEL table is covered only indirectly (through `V3GpuMatchesCpuReference` N error) and the 12-bit GPU case is not covered: 102b row P10U4-GPU12.

### GrainLevel: CPU law v5 (P10g, brief-S-3c T2)

`GrainLevel.h` (header-only, CPU reference only, no GPU kernel until `lead14\design-grain-chain-cost.md` exists) is the multi-frame grain level law: L1 NLF_t (cross form I_r = E_r - C_r, per-luma-bin p40 over a histogram forgotten with a half-life in SECONDS x the measured rate), L2 coherence gate (rho = C / I, g = clamp((rho - 1) / 3), f' = f + g (1 - f)), N_b = min(N_unit4, c_t NLF_t) with c_t = 1.0, the skip-copy guard, the mirror gate (own switch, DEFAULT OFF), resets on cut / fade start / every MotionValidity epoch cause / settings change, and the B neighbour window (8 back + 4 ahead; low latency 6 back, 10 back only with per-pixel composed vectors; leave-one-out weights, 8x8 DCT Wiener with 4 half-shifts; fewer than 2 usable neighbours = the L1+L2 gains). The bicubic (Catmull-Rom) warp is the CPU stand-in of the ONE shared neighbour-warp product (readers P10g and TD). Fallback is the unit-4 law bit for bit; `Result::mode` / `reason` / counters are the visible-fallback data (never log-only). `GrainLevel::CostRows()` states every step's 4K cost (ESTIMATES from refs/120 s5 and study-borrowed-grain s7; nothing measured); rows follow `lead14\design-grain-chain-cost.md` (row 8 B 8+4 band 2.5-3.9 ms, point 2.9); its 5.4 ms 4K laptop budget is a PROPOSAL the owner has not set, so `BudgetShare()` needs a budget argument. A frame without evidence (engine off, untrusted pair, fade) still ages the forgotten level history by one frame period (the half-life is in seconds). No config key yet (T3 wires them): law parameters `halfLifeSeconds` 0.5, `percentile` 40, `ct` 1.0, `gateA` 1 / `gateB` 4, `mirrorGate` OFF (own switch; owner wants film verification with it ON at T5), `backFrames` 8 / `aheadFrames` 4 / `llBack` 6 / `llBackPerPixel` 10. Deferred (102b rows to be added by the integrator): GPU kernel (T3), mirror ON verification (T5), Config keys. Tests: `tests/GrainLevelLawTests.cpp`, `tests/GrainLevelDetailLossTests.cpp` (not yet run: queue build pending audit).

### GrainLevel product: kP10gGrainLevel (id 35, P10g T3)

Goal: the hybrid upscaler (and every later reader) gets the grain level as ONE shared product through the memo, never a private grain estimate (coreplan-C10-15b-PC-grain.md:19; refs/120 T3). `GrainLevelGpu.h` (header-only) is the owner fill: `memo->Acquire(VpSkeleton::kP10gGrainLevel, seq, VpSkeleton::AcquireForm::Gpu)` (default variant). The result's `gpu.resource` is a `pl_tex`, RGBA32F, one texel per 16-px block of the source luma (`(w+15)/16 x (h+15)/16`, the declared size rule `AddTerm(4, 16)`): x = N_b (codes^2 of D), y = the coherence gate g (0), z = the retained grain share f'^2 x N_b (block mean of f^2 while g = 0, times N_b), w = lag-1 correlation (-1 = not measured). Inputs come only through the producer chain: P13 (luma facts, bit encoding) and the P10 split at scale 1.0 through the variant Acquire, read only through `ViewGlsl` / `BindView`. Device, dispatch and the output texture come only from the request's GPU context; the reserve is derived from the declared size rule at the largest Entrance luma size (as EdgeMapFill.h).

Decisions (lead A20-CB, recorded for the owner batch):
- Single-frame law only. `GrainLevel.h` forbids a GPU kernel for the temporal steps until their 4K cost is MEASURED; `lead14\design-grain-chain-cost.md` holds only ESTIMATES for them (B 8+4 about 2.9 ms). So the fill publishes the unit-4 law, which `GrainLevel.h` already defines as its fallback bit for bit, and says so visibly: a Fallbacks line `grain_level_temporal` once a fill has run. The temporal passes (L1 NLF, L2 gate, B window) replace the z / y / w channels when costed (T4/T5); the layout does not change.
- RGBA32F, not RGBA16F: N_b in codes^2 at 12 bits exceeds the half-float mantissa (rule 7, as EdgeMapFill.h).
- Job class Derived, not added to the regulator's optional list (core/README.md scheduler decisions).
- `GrainLevelModule` also registers the P10 variant owner's fill in production, through the skeleton's external demand (`VariantOwner::RegisterThrough`, so the P10 registration call stays in the P10 owner's file). Side effect: TD's P10 variant Acquires are now served. MERGE NOTE (review-cb-p10g-r1 SHOULD-1): 15b A1 is the SINGLE P10 owner registration. An `AlreadyRegistered` answer (A1, or anyone, first) is benign (`SplitOwnerServedElsewhere()`, no line); any other refusal is shown. When A1 lands, delete this split registration. No separate `HasOwnerFill` pre-check: the module-wide `RegisterOwnerFill` answers `AlreadyRegistered` atomically under the skeleton's owner-fill lock, while a memo check would need `MemoFor` (which creates a memo) and could race with A1.
- Visible surface: no Config key; every line goes to `StatusKind::Fallbacks` (-> `GetFallbacksStatus`: Ctrl+I, Config status, Ctrl+Alt+D). `grain_level_temporal` (single-frame law in use, once a fill ran), `grain_level_declined: <last reason> (N declines)` (while the most recent fill declined; released when a fill publishes again, the count and last reason kept), `grain_level_unregistered: <why>` (a source size was seen but the P10g fill is not ours: no skeleton yet, or the registration's refusal; once no host is live the refused size is retried, and shown again, when it returns) and `grain_split_owner_unregistered: <why>` (the P10 owner refused, other than AlreadyRegistered). The unkeyed `StatusKind::Lines` line of round 1 is gone: `StatusText.h` routes only keyed resync lines, so nothing showed it (review MUST-1). Bill hunks: 0.
- T5 gates (open until the T5 run; listed in the `GrainLevelGpu.h` header): (1) not compiled yet (written code only); (2) the GPU parity test (fill vs GrainSplit's CPU blocks and f^2 block mean); (3) the 4K cost of the single-frame pass; (4) `Products.h` `refRenderMs` 0.05 is a placeholder for gate 3's measured cost.

## Grain guard unit (15b A4): design goal, philosophy and decisions

- Grain guard as one unit (15b A4, 2026-11-15; plan D:\codex\vp-handover\lead18\coreplan-C10-15b-PC-grain.md (c) A4 and
  (d) "A4 IDENTICAL"; refs/129 L-B2 (d)): the output-vs-input grain guard that temporal_detail kept as its own constants
  and inline law is owned here (`GrainGuard.h` + `GrainGuardGlsl.h`), so every reader that changes a grainy picture
  judges grain loss, rise and freeze by the same law and values (one copy; doc 91 D "one computation per shared unit").
  The law and the constants are unchanged (kRiseTrip 0.05, kMaxShare 0.2, kTemplateShare 0.25 and the rest equal to the
  former TD values); the CPU form is `Violation` / `AddBack` / `Step`, the GLSL form mirrors it expression for
  expression. The EMA of the sums stays in the reader (its own block state, time constant `kStatsSeconds`).

## Band memo (job 1, L-B3; product band_memo, id 30)

`band_memo` (kBandMemo; owner fixed id table R14-95, which supersedes the earlier token grain.band) is the live per-frame band memo of this unit (lead 8 allocation 30, 11-14): the ONE low-band blur shared by the interpolator, debander, detail pulse, texture restore, and frame-quality monitor (shared unit U2). Key = (frame, stage, full-resolution sigma in milli, plane); half-resolution float32 plane units; read bilinearly at p/2; discarded after the frame. `BandMemo.h` holds the key codec (`BandKey` <-> `VariantKey`), taps, CPU oracle (`BandMemo::CpuBand`), and GLSL text; `BandMemoFill.h` holds both the GPU and CPU owner fills and `BandMemoModule` (registered in `HubBootstrap.cpp` via `Vpv::GrainBand::RegisterBandMemoModule()`). CF-D D2 / D3 (GPU form): a key at `StageAfter(scaling.rebase)` reads the re-based slot plane from `kRebasedPlanes` (`scaling/rebase/RebasedPlanes.h`), and a one-plane RGB frame is served per component (`BandKey::plane` 0..2 = R, G, B by the frame's component mapping); a Half key of either is made by the 2x2 mean of the U3 half-plane law (`vpu_half_luma_comp`) into one extra R32F (a quarter of the plane, inside the two-plane reserve), a Full key reads the component directly (`vpu_band_from_base_across(...).y / .z`); the CPU form serves stage 0 luma only. P10 / P10c serve a stage key by the same lookup (`VariantFor(..., rect, stage)`), and the P10 luma owner serves an RGB component as plane 1..3 on the luma law. Consumers (`Interpolator`, `VpDebander`, `DetailPulse`, `TextureRestore`, `FrameQuality`) acquire `kBandMemo` on GPU/CPU when available and fall back visibly (counters + last-fallback reason, Rule 4) when absent, cropped, or unkeyed. U2 duplicate baseline shrunk `27 -> 1` (`WAIVER-U2-B6-BASELINES`).

### Design goal, philosophy and decisions

- Goal: one blur computation per (frame, BandKey), read by every consumer (shared unit U2 to zero private copies); the law stays `BandFromBase` / Bill's `GrainPreserve` low band, unchanged (Original = Bill's).
- Key: every BandKey field survives the VariantKey codec exactly (sigma in micro-pixels over `sigmaMilli` + `param0`; edge, law, minOne, factor, eps in `param1`); a key outside the vocabulary declines visibly rather than being rounded (no silent fallback).
- GPU and CPU share one tap list (`BandMemo::TapsOf`) so the GLSL table and the CPU blur cannot drift; a text-identity test is requested.
- Decisions and sources: lead18 coreplan-C8-8-U2.md (slice 8, B1-B4); lead 8 iface-L-B3 rulings a-e (11-14); R14-95 fixed id table (11-14); principles/skeleton-products.md rule 4. Waiver WAIVER-C8-ID30 (reserved count 4 to 3).
- Original text: lead 8 iface-L-B3 rulings a-e; principles/skeleton-products.md rule 4.

## Tuning and evaluation gates (GS 212)

The **two-seed grain isolate** and **`FrozenLeak`** (`GrainLevel::FrozenLeak`, the share of true structure-band energy leaked into the grain layer under frozen Wiener gains `f`) are the authoritative acceptance gates for grain separation.

- **NEVER tune `kappa` or `NLF` (noise level function) against PSNR or VMAF.** PSNR and VMAF reward over-smoothing and bleeding grain into `base`, and penalize faithful grain preservation.
- Judge any change to the split law, `kappa`, or the `NLF` cap strictly by the two-seed grain isolate and `FrozenLeak`, not by PSNR or VMAF.
