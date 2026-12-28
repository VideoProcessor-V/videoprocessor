# Sparse-Tile Half-Size Dual-Domain Layer Warp — Round 3 (`answer3/picture_build.py`)

## 1. Fault-by-Fault Attribution: Which Version Got It Right, Why, and How We Combined Cheaper

1. **Fault 1 — Holes in a light, plain shirt before busy trees & fences (`v2_ours` 0.5% damaged tiles vs `v4_start` 1.3% on Cut-out 2):**
   - **Who got it right & why:** `v2_ours` (`_clean` `r=12, 5` closing; no `false_occ_halo_A`) and `proto.py` (`kind="a"` `whole()`: connected flat patches inherit one enclosing motion decision). Plain cloth fits every motion (`E0 ~ E1`), so when dappled light/shade moves across a plain shirt (`E1A > 1.10 * sigma_h`) while `p + V0` lands on a second rider or bright fence (`occ_in_B`), `v3`/`v4`'s `false_occ_halo_A` zeros `w1A_2` and `_guided_cleanup_half` refuses to close the hole.
   - **Combined fix:** Exempt enclosed low-texture interiors (`m6_PA1 > 0.72`, `e1_tex <= 0.42 * sigma_h`, `gh <= 0.50 * sigma_h`) from `false_occ_halo` unless `E1 > 2.50 * sigma_h`, require `(E1 > 1.45 * sigma_h) | (E0 < 2.50 * E1)` so high-contrast anti-aliased mast rims (`mast12_pan` `in_piec = 0.50`) never trigger `false_occ_halo`, add zero-texture solid-interior protection (`fg_photo_ok`, `film_1080p` `0.39%/0.41%` vs `v4` `0.47%/0.62%`), and perform per-tile same-tone enclosed plain-piece closing (`r=11` half-px = `46x46` full-px, gated on `|ha - fg_ring_luma| <= 1.05 * sigma_h` so contrasting arm-body openings stay open). `plain_shirt_shade` holes drop **`1.25/1.23% -> 0.27/0.34%`**.

2. **Fault 2 — Thin `5–10 px` DARK/BRIGHT rigging & wires with gaps over glittering water (`v1`/`v2` whole; cut in `v3`/`v4` on Cut-out 3):**
   - **Who got it right & why:** `v1_round1` / `v2_ours` had no median-Laplacian `sigma_grain_full` floor. When glittering water covers `>50%` of a boat frame, `v3`/`v4`'s `np.median(lap_blk)` mistook water chops for `~50`-code film grain, pushing `min_ptp > 100` codes and setting `grad_floor_blk = 1e9` on `6–9 px` dark rigging blocks (`2x2`-attenuated in `hI`), causing Pass 1b `flat_halluc` to wipe rigging vectors to `(0, 0)`. Moreover, when a `5 px` diagonal wire spans `220 px` over `+180` glints and `16x16` block matching detects `0` `fwd` blocks and `1` `bwd` block, fixed-radius `3.5`-block JFA truncated `PA_h` at `~56 px`, while unclamped Catmull-Rom bicubic rang `-56` codes below `5–6 px` dark wires.
   - **Combined fix:** Estimate sensor/film grain from **20th-percentile calm blocks** (`np.percentile(lap_blk, 20)`), measure `full_ptp` on full-res `16x16` blocks in Pass 1a (`0` extra DRAM reads), seed JFA from `direct_fg_self | opp_iso` plus **6-hop photometrically verified Euclidean-frontier (`sd2 >= 7.5`) ridge continuation** (`0` blocks triggered on closed 2D objects), keep `0.04 * fb_w` seed floor across glints, protect verified thin ridges (`speck_verified`), and clamp `cubic_1d` to its central `2x2` stencil (`0` extra reads; `dark_rigging_water` holes **`34.88/38.61% -> 0.83/1.74%`**, unseen `5 px` wire over `+180` glint holes **`0.00%`**).

3. **Fault 3 & Articulated Multi-Layer Shear/Zoom — Soft sub-block rims (ear, muzzle, goggles) & limbs shearing across zooming torsos:**
   - **Who got it right & why:** `proto2.py`/`proto11.py` (*"surely found in both frames"*), `proto9.py` (`explain()`), and `v4_start`'s `8x8` sub-blocks + `2x2` JBU. Two bugs remained in `v3`/`v4`: (a) `self_occ_limb` required `~occ_in_B`, failing when a fast arm shears over a torso where `p + V0` also lands on the torso; and (b) Pass 3a backward probe `vc = np.where(same, vref, vpx)` dragged a fast front arm's pixels (`V1 = (-22, -4)`) along a slower back torso's vector (`vpx = (-6, -2)`), blocking Pass 3b `occ_by_other_limb` rescue.
   - **Combined fix:** Lower JFA halo penalty (`3.0 -> 1.1 * sqrt(sd2)`), gate `bg_A_strict`/`bg_B_strict` on `bg_expl_A_h`/`bg_expl_B_h`, tighten unlocked sub-block smoothing `ctol` (`6.5 -> 4.0 px`), drop `~occ_in_B` from `self_occ_limb`, enforce Pass 3a **source-layer velocity compatibility** (`layer_compat`, rejecting source sub-blocks belonging to another active foreground layer `|V1_sub - vc| > max(6.0, 0.30*|vc|)`), and apply a 2-step zoom fixed-point velocity lookup. `artic_limb_zoom` holes/ghost drop **`5.61%/2.75% -> 5.37%/0.28%`** (`s=0.4`) and **`9.77%/6.36% -> 6.82%/0.53%`** (`s=0.8`); `crossing_3limbs` ghost drops **`0.50/1.69% -> 0.10/0.05%`**; `soft_ear_muzzle` holes drop **`0.63/0.88% -> 0.33/0.41%`**.

4. **Fault 4 & Audit #3 — Double-occluded arm-body openings (`both_occ`, mixed pole/sleeve/wall patches & ray streaks):**
   - **Who got it right & why:** `proto9.py` (`nob` coherent directional stepping) showed direction coherence beats per-pixel ray jumping; `v4_start`'s reverted `16x16` tile winner raised `rider_pan 0.4` ghosts (`1.10 -> 1.46%`) due to fixed-grid overshoot, while `85–95%` of `both_occ` probes ran wastefully under `fg_hits`.
   - **Combined fix:** Mask out foreground first (`vis_both_occ = both_occ & need_bg_eval & ~(fg_B & ~fg_hits)`), keep cleaner local background on soft-rim grazes (`min(pa, pb) <= 0.68`), and on deep double-occlusions (`pa, pb > 0.68`) label **connected opening components at half-size**, picking one shared `(direction, frame)` per compact opening (`<= max(9 px, 1.65 * near_st)`) plus two guard-verified `3x3` offset-smoothing passes. `rider_pan 0.4` ghosts drop **`1.10% -> 0.97%`** (`pcs 15 -> 9`); `opening_rails_water` holes drop **`3.13/4.13% -> 1.97/2.61%`**.

5. **Fault 5 — Background wake streaks & 1D straight-rail aperture-slip specks (`shirt_light_busy 0.8` ghost `2.81% -> 2.25%`):**
   - **Combined fix:** Smooth `A/B` wake blending on the `<1%` soft seam (`|pb_at_bg - pa_at_bg| < 0.12` when `|Ia - Ib| <= 1.8 * sigma`) plus photometrically guarded **1D straight-rail aperture-slip projection** on both `V_self` and cross-projected `V_opp_fwd` (`pure_1d_blk`: `lam2 < 0.032 * lam1`, normal slip `<= 2.4 px`, verified by `lin_bt` so real thin dark wires are preserved; `shirt_light_wrongvec 0.8` ghost drops **`3.22% -> 2.10%`**).

6. **Fault 6 — People cut by the picture edge (`rider_at_edge` & border entry/exit):**
   - **Combined fix:** Add OOB foreground weight `w1_oob = 0.85 * E0 / (sigma + E0)` when `~in_1 & in_0`, exclude OOB pixels from Pass 1c `e_sub`, rescue border-entering/peeking objects (`entered_oob | peeking_entry`) and `override_weak_a` in Pass 3b, initialize `ry = None` safely when `fg_hits` is empty (pure off-screen entry `MAE = 0.00`), and run ambient fast-path only when neither `PA_h` nor `PB_h` has foreground. `edge_enter_leave` holes drop **`13.83/15.79% -> 0.24/1.77%`** (`uvWorse` `0.73/0.58% -> 0.08/0.13%`).

## 2. Per-Change Summary: Fault, Source, What It Brought, and 4K Read-Cost Delta

| Change | Fault / Audit | Source Idea | Verified Gain (`v4_start -> answer3`) | 4K Delta (50% Halo) |
|---|---|---|---|---:|
| Calm-q20 grain, frontier JFA, 2x2-clamped cubic | Fault 2 | `v1`/`v2` + `v4` + new | `dark_rigging_water` holes `34.88/38.61% -> 0.83/1.74%`; 5px wire `0.00%` | `+0.1` reads/px |
| Per-tile plain-piece closing + mast/flat guards | Fault 1 | `v2_ours` + `proto.py` | `plain_shirt` holes `1.25/1.23% -> 0.27/0.34%`; `1080p` `0.39/0.41%` | `+0.3` reads/px |
| Sub-block JFA + `layer_compat` + 2-step zoom + `ctol=4` | Fault 3, Aud #6 | `proto9` + `v4` + new | `artic_limb_zoom` `9.77/6.36% -> 6.82/0.53%`; `grain 0.8` holes `0.21%` | `+0.2` reads/px |
| Half-res connected-opening fill (`pa,pb > 0.68`) | Fault 4, Aud #3 | `proto9` + new | `rider_pan 0.4` ghost `1.10 -> 0.97%`; `opening` holes `4.13 -> 2.61%` | **`-3.8` reads/px** |
| 1D rail slip filter (self+opp) + smooth wake seam | Fault 5 | `v4_start` + physics | `shirt_light_busy 0.8` ghost `2.81 -> 2.25%`; `wrongvec 0.8` `3.22 -> 2.10%` | `+0.1` reads/px |
| OOB `w1_oob`, `peeking_entry`, `override_weak_a` | Fault 6, Aud #5 | `v4_start` Pass 2b | `edge_enter_leave` holes `13.83/15.79% -> 0.24/1.77%`, `rem` `99.0/98.9%` | `+0.1` reads/px |
| `s_eff = g*s` before `s>=1` + `(K,SB)` quad-avg UV | Aud #1, #2 | `v4_start` + new | `g=0.6, s=1` wrong `55.68 -> 0.36%`; `uvWorse` down across suite | **`-1.0` reads/px** |
| Zero-bbox `halo8`/`6x6` qtr aprons, `guard_blk`, 1 gather | Audit §2 | `proto10` + new | **Zero global bbox**; 4K `53.4%`-halo **`35.28` tex (`4.18 ms`) / `37.96` scl (`4.50 ms`)** | **`-46.7` reads/px** |
| `TemporalState`, MC unimodal `dc_shift`, `(p98,p99.9)` `u_code` | Aud #4, #5 | First principles | 2-stream `0.00`; 1% `1400` spec `u=1.000`; 52% truck/spot `dc=0.0000` | `0.0` reads/px |

## 3. Honest Zero-Bbox Per-Region 4K (`3840x2160`) Read Table at `70M reads/ms` (`50%` Quiet / `48%` Halo / `2%` Opening)

Counted with **zero global bounding boxes** and **zero full-plane half-res dilations** (`_box_h_tiles_local`, `_hp_and_bt_halo_tiles`, `_tile10_bt_bounds`, `_guard_bounds_tiles_local`, `_tile6_qtr_apron`), verified via `audit_reads_50.py` hooking **every** `fetch()`, **every** direct `_gather()`, **every full tile apron**, and `4:2:0` UV with **zero hardcoded multiplier formulas** (`8.2944M` 4K luma px / `70M reads/ms` => **`5.30 ms = 44.70 reads/4K luma px`**). Even at **`53.4%` active `halo8`**, First-Picture reads are **`35.28` tex (`4.18 ms`) / `37.96` scalar (`4.50 ms`)** (`6.74` scalar reads/px headroom below `44.70`):

| Pass (`3840x2160` Luma + `1920x1080` `4:2:0` UV) | Quiet (`46.6%`) | Halo (`51.4%`) | Opening (`2.0%`) | First Pic @ `53.4%` Halo (`tex` / `scl`) | Later Pic (`tex` / `scl`) |
|---|---:|---:|---:|---:|---:|
| 1a. Full-res `A, B` scan + half-res `ha, hb` grad/Lap (`Ib, gh_sub` in regs) | `2.50` | `2.50` | `2.50` | `2.50` / `2.50` | `0.00` / `0.00` |
| 1b–c. Active-block `10x10` BT + FB-gated `K_MAX=7` + frontier JFA + sparse LK | `0.38` | `6.10` | `6.10` | `3.43` / `3.43` | `0.00` / `0.00` |
| 2a. `halo8` `14x14` HP+BT (`regs_a/b`) + `6x6`-tiled qtr-size 6-lvl `PA1, PB1` | `0.00` | `9.24` | `9.24` | `4.93` / `5.58` | `0.00` / `0.00` |
| 2b. Bijection + `6x6`-tiled 6-lvl half-res pyrs + `12x12` per-tile guard bounds | `0.00` | `10.12` | `10.12` | `5.40` / `6.41` | `0.00` / `0.00` |
| 3a–c. L1 `guard_blk` + `PA_box_h`/`PA_min_h` hull short-circuit + JBU + rim | `0.00` | `3.22` | `6.40` | `1.78` / `1.78` | `1.71` / `1.71` |
| 3c. Half-res connected-opening ray search (`pa, pb > 0.68` visible only) | `0.00` | `0.00` | `12.00` | `0.24` / `0.24` | `0.24` / `0.24` |
| 3c. Single deferred full-res gather (`1` clamped `cubic` `16` or `lin` `4` / px) | `16.00` | `16.50` | `4.80` | `16.00` / `16.02` | `17.31` / `17.31` |
| 3d. `(K, SB)` quad-consensus single-frame `4:2:0` UV `lin` (`1.0` tex / `2.0` scl) | `1.00` | `1.00` | `1.00` | `1.00` / `2.00` | `1.00` / `2.00` |
| **Total 4K Reads/Luma Px (`<= 44.70` budget = `5.30 ms` at `70M reads/ms`)** | **`19.88`** (`20.88` scl) | **`48.68`** (`52.83` scl) | **`52.16`** (`56.31` scl) | **`35.28` (`4.18 ms`) / `37.96` (`4.50 ms`)** | **`20.26` (`2.40 ms`) / `21.26` (`2.52 ms`)** |

*(At exact `50.0%` active halo: **`34.31` tex (`4.07 ms`) / `36.89` scalar (`4.37 ms`)**; 2-corner opposite-diagonal sparse test at `19.2%` `halo8` vs `~90%` global bbox: **`25.66` tex (`3.04 ms`) / `27.34` scalar (`3.24 ms`)**; L1-resident `<=480x270` block-table probes: `39.24` First / `19.24` Later.)*

## 4. State, Scale/Exposure Generality, Input Sanitization & Switch Audit

- **Per-stream state, pair cache & input hardening (Audit #4):** `TemporalState` / `make_state()` + 8-slot LRU `_STATE_POOL` matched by `prev_hb == ha` (`maxDiff = 0.00` across interleaved streams + seeks). Pair cache stores immutable `.copy()` snapshots and verifies full `np.array_equal` (`0` off-`::16` collisions). `_pad_frame_and_vectors` & `fetch` sanitize `NaN`/`Inf` motion vectors and accept `(bh, bw, 2..4)` fields (`nan_2ch_ok = True`).
- **Zero-false-positive `(p98, p99.9)` bit-depth & motion-compensated flash estimation:** `_unit_code` checks explicit `bit_depth`, pre-cast `orig_dtype` (`uint8 -> 255/1023`, `uint16`), and dual quantiles `(p98, p99.9)` (`[0, 1]` float `MAE = 0.04`; dark 10-bit `float32` night `[45..192]` stays `u_code = 1.000`; `1.0%` `1400.0` specular pixels on 10-bit float stays `u_code = 1.000`). `dc_shift` warps `Ib_blk` along FB-consistent `fwd` blocks and requires quartile concordance + tight IQR (`52.7%` `+600` moving truck & `52.7%` spotlight give `dc_shift = 0.0000`, while `+75` global flash gives `75.1`).
- **Whole-picture switches (Audit #5) & Round-2 hole diagnosis (Audit #6):** Smooth `dc_shift`, `g_amb`, and `w_cut` ramps (`0` hard frame-wide cliffs); FB-gated Pass 1c deduplication (`0.25 px` when `self_fb > 0.55`, `1.80 px` when FB-locked) + `<=2.2 px` `self_locked` averaging fixes both `still_bar_badvectors` (`0.00`) and `rider_grain` (`0.45/0.21%` holes).

## 5. Honest "Still Fails Here" Notes

- **Zero-vector sub-block objects (`mast6_unseen`):** When every `16x16` block in `fwd` and `bwd` is `(0, 0)`, `100%` of the 6-px mast stays unmoved (`0%` broken).
- **Articulated self-disocclusion under fast zoom (`film_r3_artic_limb_zoom`, `5.37%/6.82%` holes, `0.28%/0.53%` ghost):** Sub-block quantization at 3-layer arm/leg/zooming-torso junctions still leaves localized seam errors without dense pixel-level affine zoom flow.
- **Stochastic water glints (`film_r3_dark_rigging_water`):** Rigging cables stay whole (`0.83/1.74%` vs `v4` `34.88/38.61%`), while non-translational specular glints that flash on/off between `A` and `B` keep `33.5–35.1%` near-water residual.
- **Semi-transparent overlays (smoke, spray, reflections) & `>3` stacked crossing motions:** Blended only at 1-px anti-aliased rims and top-3 velocity slots (`C_MAX=8` proposals -> `3` distinct velocities).
