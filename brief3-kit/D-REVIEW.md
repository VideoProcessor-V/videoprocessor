# D-REVIEW.md — Independent Adversarial Review (D1, D2, D3)

**Verdict upfront: NONE of D1, D2, or D3 clears the bar.** Every design depends on source-plane B for disocclusion fill, but at `DejudderExtrasPresent.cpp:921` (commit `d10b19e0e`) **only `cached` frame A is passed** to `RenderedWarp::Run`. Frame B is never bound, does not exist yet (B's vectors are computed after A's extras finish at line 1423), and would be in a different color/scaling space than post-entrance-shader `cached` A. Every design also carries concrete pseudo-code bugs that fail the 7 hard tests below.

## 1. Side-by-Side Comparison Matrix

| Criterion | D1 (Forward Atomic Splat) | D2 (Edge-Snapped 2-Layer) | D3 (Gather Repaired Field) |
|---|---|---|---|
| **T1a. `bar-data-22dec` P9 R150 (true 386.7..546.7)** | **FAIL** — 19 px interior from B (grain switch); subpixel phase lost | **PARTIAL** — bridges 10 blocks if both ends valid; fails if flat >192 px | **PARTIAL** — 16-px block quant edge error; B-pull on vacated strip |
| **T1b. `bar-data-22dec` P9 R360 (true 386.7..546.7)** | **FAIL** — `512` rejected/corrupt; hole filled from B | **FAIL** — `512` dropped, 1-sided 6–8 iters = 96–128 px < 160 px bar | **FAIL** — admitted freeze at `367..527` (`512` rejected, inpaint fails) |
| **T1c. `bar-data-today` P9 + P5/P12 (`vy=4.9..5.5`)** | **PARTIAL** — P9 OK modulo integer `rw_cubic`; P5/12 fixed only if `\|vy\|>4` catches | **FAIL** — `\|vy-med_vy\|<=3` keeps clustered bogus `vy` | **PARTIAL** — P9 OK; P5/12 edge blocks survive if neighbors share `vy` |
| **T1d. `bar-data-4k` P4 (`\|vx\|=281.8`) & P10 (`\|vx\|=512.0`)** | **FAIL** — `prio=16` atomic contention + 2x2 splat scatter at huge `\|v\|` | **FAIL** — 12/16 clustered `vy=-4.5..-5.2` pass `\|vy-med_vy\|<=3` | **FAIL** — `\|med_vy_3x3\|>=2` passes corrupt `vy`; `dx=-4..4` = 64 px << 512 px |
| **T2. Still / Textured / Opp-Moving BG** | **FAIL** — opp-moving bg ties fg at `prio=128` (raster order wins) | **FAIL** — ±16 px luma snap grabs textured bg; `v_bg` undefined | **PARTIAL** — 1D horizontal dilation breaks on opp/vert bg |
| **T3. 6-px Slanted Mast & Horse Legs** | **FAIL** — author admits 6-px mast shreds | **FAIL** — `area_blocks(R)<2` drops mast; luma snap grabs grass/waves | **FAIL** — 16×16 block lookup shreds 6-px diagonal mast |
| **T4. Grain & Mixing (<=2% mixed px)** | **FAIL** — 19 px R150 interior pulled from B (visible grain switch) | **PARTIAL** — rigid carry preserves A grain, fails on vacated B mask | **PARTIAL** — vacated/disocclusion pulls B; block-boundary tears |
| **T5. `RenderedWarp.cpp` Feasibility** | **FAIL** — needs B + 32 MB `R32UI` `zbuf` + global `hole_fraction` reduction | **FAIL** — needs B + unlisted GPU per-region median sort/histogram | **FAIL (runs w/o B)** — best fit, but needs B for disocclusions |
| **T6. Rejects the 5 Failed Trials?** | **FAIL** — repeats Trial #2 (block/px B-pull) | **FAIL** — repeats Trial #2 (B-pull) & leans on Trial #3 | **FAIL** — repeats Trial #2 (B-pull) & Trial #5 (`unsure_block` freezes) |
| **T7. Unsure Fallback (safe, no flicker)** | **FAIL** — `hole_fraction` reduction missing; threshold flickers | **FAIL** — `area`/`trusted_block_share` oscillates across frames | **FAIL** — per-block edge freeze right on moving boundaries |
| **Texture Reads / px (claimed vs real)** | Claimed low; real: splat + B-sample + `zbuf` RMW + cubic | Claimed 10–16; real: higher w/ 3-region × 3×3 mask checks | Claimed 7–19; lowest & gather-only (no atomics) |
| **Requires Source-Plane B?** | **YES** (unavailable at line 921) | **YES** (unavailable at line 921) | **YES** for disocclusion fill (degrades to bg/A without it) |
| **4K RTX 3050 Ti Estimate** | 1.4–2.8 ms (atomic L2 hotspot) | 0.7–1.2 ms (excl. unlisted median sort) | **0.4–0.9 ms** (cheapest, gather-only) |
| **Hard Tests Passed (of 7)** | **0 / 7** | **0 / 7** | **0 / 7** |

## 2. Adversarial Attack on D1 (Forward Depth-Ordered Splatting)

- **Missed Bug — Inverted Priority Logic:** `prio = max(prio, 64u) - 32u` evaluates to `32` for an **untrusted still pixel** (`prio=16, t=0`), which **outranks a trusted still pixel** (`prio=16, t=1`). Corrupt unmoving edge blocks beat valid static background in `imageAtomicMax`.
- **Missed Bug — Subpixel Phase Destruction:** Pass 3 calls `rw_cubic(ivec2 q)` with integer unpacked source coordinates `q` instead of fractional `p - s*v`. At `s=0.8`, true displacement is `19.29 px`; truncating to integer injects ±0.5 px stair-stepping and judder across smooth pans.
- **Missed Bug — 2×2 Splat Edge Bias:** Conservative 2×2 splatting widens foreground silhouettes and biases leading edges by up to +1 px (double-thickness haloing on crisp bars).
- **Missed Bug — Missing Pass:** `hole_fraction` requires a global atomic counter/reduction pass across `3840×2160` not budgeted in Passes 0–3.
- **Worked Counterexample (P9 R150, `bar-data-22dec.txt`):**
  - Blocks `400..496` are `(0,0) t=1` (flat interior). They stay unmoved at `p=q`.
  - Block `512` is `(24.1, 0.1) t=1` → moves right by `19.29 px` to `531.3..546.7`.
  - Pixels `496..511` stay unmoved, leaving a **~19-px interior hole (`512..531`)** filled from B → hard grain/color switch inside the bar itself.
- **Tie-Break Failure (Oppositely Moving BG):** Foreground and opposite-moving background both get `prio=128`. `key = (prio<<24) | (q.y<<12) | q.x` breaks ties strictly by bottom-right raster coordinate, not depth or motion coherence.
- **4K Perf & Memory:** `R32UI` `zbuf` is `3840×2160×4 = 33.18 MB` (~31.6 MiB) zero-filled every frame. On still scenes, nearly all 8.3M threads hit `prio=16` into `imageAtomicMax`, causing L2 atomic contention (1.4–2.8 ms best-case).

## 3. Adversarial Attack on D2 (Edge-Snapped Two-Layer Regional Warp)

- **Missed Bug — Pass 1 Fails on Clustered Corrupt `vy`:** Rule keeps blocks where `|vy - med_vy| <= 3.0` when `|vy| > 4.0`. On `bar-data-4k.txt` Pair 4 (`x=608,624 y=1024..1104`), **all 12 trusted blocks** share `vy = -4.5..-5.2`. Thus `med_vy ≈ -4.8`, `|vy - med_vy| ≈ 0.4 <= 3.0`, and **every corrupt vertical vector survives**. Pair 10 (`vy=-7.5`) fails identically when clustered.
- **Missed Bug — 6–8 Ping-Pong Iters Cannot Bridge One-Sided Flat Bars:** The P9 bar is `160 px = 10 blocks` wide. With both ends intact, 6 iters barely bridge `2×6 = 12 blocks` (192 px); any flat bar >192–256 px fails. On **P9 R360**, block `512:(24.0, 9.2)` is rejected/corrupt, so propagation from the left alone reaches only `6×16 = 96 px` to `8×16 = 128 px` < `160 px` → interior remains unbridged.
- **Missed Bug — Unimplemented GPU Median:** Computing `v_R = median` per dynamically numbered connected component requires a GPU sort or 2D histogram reduction over arbitrary region IDs — completely omitted from the 4-pass design and 0.7–1.2 ms budget.
- **Worked Counterexample (Textured BG & Horse Legs):** Pass 3 snaps `M_R(q)` to the nearest strong luma edge within ±16 px. Behind a 6-px slanted mast or horse leg moving over grass/waves/fence, background edges are stronger than soft motion boundaries, pulling background slivers into the moving mask. Meanwhile `area_blocks(R) < 2` drops 1-block thin parts into `unsure_region` fallback.
- **Read Amplification & Undefined `v_bg`:** Checking `snapped_mask(p - s*v_R, R)` across 3 distinct regions in a 3×3 neighborhood multiplies mask fetches before `rw_cubic`. `v_bg` is completely undefined when background is textured or oppositely moving.
- **Flicker:** `area_blocks(R) < 2` and `trusted_block_share` oscillate frame-to-frame as small objects cross block boundaries, popping regions in and out of static fallback.

## 4. Adversarial Attack on D3 (Gather-Only Repaired Field)

- **Missed Bug — `bar-data-4k.txt` Vertical Drift Survives Pass 1a:** Pass 1a rejects `|vy| > 4 && |med_vy_3x3| < 2`. On Pair 4 (`x=608,624 y=1024..1104`, 12 trusted blocks all at `vy = -4.5..-5.2`), `|med_vy_3x3| >= 4.5 >= 2`, so **zero corrupt blocks are rejected**.
- **Missed Bug — 1D Horizontal `dx = -4..4` Caps at 64 px:**
  - `bar-data-4k.txt` Pair 4 has `|vx| = 281.8 px` (**17.6 blocks**); Pair 10 has `|vx| = 512.0 px` (**32 blocks**). Searching `dx = -4..4` (±64 px) completely misses the source block.
  - Purely 1D horizontal dilation breaks immediately on vertical or diagonal motion (camera tilt, rising/falling limbs).
- **Missed Bug — Undefined Primitive & Block Quantization:** `projects_into_block` is undefined in the pseudo-code. `repaired_field(b(q_fg))` is quantized to 16×16 blocks → shreds a 6-px slanted mast and induces 16-px stair-step edge cutouts whenever `b(q_fg)` misses by 1 block.
- **Worked Counterexample (P9 R360, `bar-data-22dec.txt`):** Block `512:(24.0, 9.2) t=1` is rejected (neighbors `496:(0,0)` and `560:(0,0)` pull `med_vy_3x3` down). Horizontal inpaint requires `|vL - vR| <= 3 && |vL| > 1`, which fails against `560:(0,0)`. Author admits **R360 freezes at `367..527`** instead of moving to `386.7..546.7`.
- **Per-Block Boundary Flicker (Trial #5):** `unsure_block(b)` fires when `max_neighbor_speed_diff > 12.0 && trusted_count_3x3 < 4`. On a 24 px/frame bar (`24 > 12`), **individual 16×16 boundary blocks freeze** while adjacent blocks move — repeating Trial #5 ("tighter safety limits, leaves held pieces").

## 5. Final Ranking & Verdict

**Verdict: NONE of D1, D2, or D3 clears the bar.** All three violate the real `DejudderExtrasPresent.cpp:921` pipeline contract by assuming source-plane B exists and shares `cached` A's color/scaling space, and all three fail on `bar-data-4k.txt` clustered `vy` errors and 6-px masts.

1. **Rank #1 — D3 (Gather-Only Repaired Field):** Least broken architecture. Zero atomics, no 32 MB `zbuf`, cheapest at 4K (`0.4–0.9 ms`), and degrades cleanly to frame-A-only if `sample_b` is dropped. Fails hardest on 16-px quantization, 1D `dx=-4..4` range cap, and per-block `unsure_block` freezing.
2. **Rank #2 — D2 (Edge-Snapped 2-Layer Regional Warp):** Best conceptual model for flat-interior bridging and grain preservation, but disqualified by missing GPU median sort, ±16 px luma-snap failures on textured backgrounds, and `|vy-med_vy|<=3` letting clustered corrupt `vy` pass.
3. **Rank #3 — D1 (Forward Depth-Ordered Splatting):** Worst combination of fatal bugs (inverted `prio` formula, integer `rw_cubic`, 2×2 edge bias, missing `hole_fraction` pass), worst 4K perf (1.4–2.8 ms + 32 MB `zbuf` atomic hotspot), 19-px interior grain switch from B, and unfixable opp-moving bg priority ties.

### Single Strongest Hybrid / Kill-Test Recommendation
Build on **D3's gather-only A-only pipeline** (compatible with `RenderedWarp.cpp` line 921, **zero B-reads**, zero atomics) combined with **the existing `RenderedWarp.cpp:90-204` capsule background fill** for vacated strips, **plus** two targeted fixes:
1. Replace D3's `|med_vy_3x3| < 2` and D2's `|vy - med_vy| <= 3` with a **global/frame-level forward-backward + spatial consistency filter** (check `|vf + vb|` and compare `vy` against the *frame-wide* median/mode, not a local 3×3 that corrupt clusters poison).
2. Replace `dx = -4..4` 1D dilation with a **2D multi-scale pyramid upwind pull** scaled to max displacement (`|v| <= 512 px`), and apply **region-level (not per-block) hysteresis** on the `unsure` fallback.

**Kill test (run before writing shader code):** Replay `bar-data-22dec.txt` P9 R360 + `bar-data-4k.txt` P4/P10 + a synthetic 6-px slanted mast over textured waves **with zero source-plane B**. Require: (a) R150 & R360 bright run within `±1 px` of `386.7..546.7`, (b) 0 surviving `|vy| > 4` blocks in P4/P10, (c) 0% mixed-frame grain switch, (d) <= 1.0 ms @ 4K with zero atomics.

UNVERIFIED / GAPS: `part2_review_D.md` was not provided verbatim beyond the 7 checklist items summarized in the prompt; exact `D1.md`, `D2.md`, `D3.md` full source listings and `RenderedWarp.cpp:90-204, 375-425` / `DejudderExtrasPresent.cpp:921, 1423` were evaluated strictly from the ground-truth excerpts provided. Hardware timing on RTX 3050 Ti relies on the stated design estimates and structural bandwidth/atomic analysis rather than a live GPU benchmark.
