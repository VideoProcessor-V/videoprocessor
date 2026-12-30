# L12 Per-Pixel Decision Audit (`D:\codex\reviews-scratch\soft\owner\frozen_L12\setL\`)

**Purpose:** Exhaustive inventory of EVERY place in `frozen_L12` (`L12.sha1`, 28 Dec 2026) that still decides **per pixel** (4K pixel or half-resolution pixel) rather than per patch, piece, or thing.
**Policy (per `2026-12-29_claude-order-common-base.md`):** **ZERO per-pixel decisions have been changed yet in preset `L12`**, so preset `L12` matches `frozen_L12` bit-for-bit on all six race cut-outs. Decisions on which sites to convert to per-patch/per-piece belong to the Owner/Lead from this list.

---

## Summary Counts

| Scope | File(s) | Per-Pixel Sites | Highest-Risk Suspects (O15 specks, rim dots, flashing seams) |
|---|---|---:|---|
| **Active L12 Drawing & Cut Path** | `plain.py` | **21** | `plain.py:149` (bg source frame), `plain.py:150-153` (unseen bg fallback), `plain.py:180-183` (rim soft share + background exchange), `plain.py:189` (frame-B thing paste gate), `plain.py:97-100` (4K outline pull) |
| **Active L12 Owner Map Path** | `owner.py` | **8** | `owner.py:92-93` (half-px owner label `s.lab`), `owner.py:180-196` (4K per-pixel outline owner `P.S4`), `owner.py:101-105` (cross-check re-decision) |
| **Active L12 Total** | `plain.py` + `owner.py` | **29** | — |
| **Inactive / Legacy Code in `frozen_L12\setL\`** (not called by L12 `plain.py`) | `own_plain.py:draw`, `draw.py`, `wall.py:Walls`, `field.py:labels/clean` | **11** | Listed in Appendix B for completeness only |
| **Grand Total Across `frozen_L12\setL\`** | All files | **40** | — |

*(Note: `steps.py`, `clock.py`, `stiff.py`, `cam.py`, `pair.py`, `data.py`, `chk.py`, `strip.py`, and active cell-level functions in `field.py` (`lean`, `seen`) and `wall.py` (`Pair`) operate at frame/cell level and contain **0** per-pixel discrete choices.)*

---

## Part A — Active `L12` Per-Pixel Decision Sites (29 sites)

### A1. `frozen_L12\setL\plain.py` (21 sites)

| # | `file:line` | Resolution | Decision Category | What It Decides Per Pixel | Exact Code Pattern & Notes |
|---:|---|---|---|---|---|
| 1 | `plain.py:17` (`calm`) | Half-px (`H x W`) | Background motion outlier | Per-pixel rejection of background motion residuals deviating from Gaussian blur by `>= apart` | `w = w * ((r - n).norm(dim=0) < o["apart"])` (2 rounds) |
| 2 | `plain.py:28` (`Cut.__init__`) | Half-px (`H x W`) | Owner (thing vs bg) | Initial binary foreground/background classification per half-res pixel from camera residual & order sign | `d = min(\|\|va - wa\|\|, \|\|vb - wb\|\|); m = (d > T) & (q > 0)` (CC-filtered `< small` only afterwards at line 38) |
| 3 | `plain.py:34` (`Cut.__init__`) | Half-px (`H x W`) | Owner (thing vs bg) | Fallback "other motion" background/thing re-classification when camera covers `< 40%` (`m.mean() > most`) | `m = (d > 2*tol + .03*\|wa\|)` per half-res pixel |
| 4 | `plain.py:40` (`Cut.__init__`) | 4K px (`2H x 2W`) | Owner (4K cut `fg4`) | Maps half-px `fg` to 4K via per-4K-pixel owner index `P.S4`, unioned with eroded interior | `raw = s.fg[P.S4]; s.fg4 = raw \| u2(erode(s.fg))` (inherits per-4K-px choices of `owner.py:fine`) |
| 5 | `plain.py:44` (`Cut.rest`) | Half-px (`H x W`) | Background exclusion zone | Grows outline blur skirt `zone` outward up to `far=6` steps gated per pixel on match error `e > 1.5` | `z = z \| (mx(z, 1) & (e > 1.5))` |
| 6 | `plain.py:46` (`Cut.rest`) | Half-px (`H x W`) | Background motion support | Per-pixel validity gate on which background pixels vote into background residual field `ba, bb` | `bg * ((v_ - w_).norm(dim=0) < T * 1.5)` |
| 7 | `plain.py:51` (`Cut.rest`) | Half-px (`H x W`) | Thing motion model choice | Assigns nearest stiff model `k = r.argmin(0)` and `good` support mask per half-px (blended at line 56 via `blur(..., join)`) | `k = r.argmin(0); good = (r.amin(0) < 4) & s.fg & (tr > .5) & (d > T)` |
| 8 | `plain.py:60-65` (`Cut.rest`) | Half-px (`H x W`) | Thing motion outlier & referee | Per-pixel choice between near (`n1`) vs wide (`n2`) via stiff referee, outlier rejection `bad`, and per-pixel rescue when pixel fits `v` better than `cen` | `cen = where(dis, closer_to_st, n1); bad = \|v - cen\| > lim_; bad &= ~((f(cen) > f(v) + 1.5) & (f(v) < 1) & (tr > 1))` |
| 9 | `plain.py:71-73` (`Cut.doubt`) | Half-px (`H x W`) | Owner / paste veto *(off in L12: `lone=0.`)* | Per-pixel match-failure check against neighbours grown 48 steps inward from outline | `bad = s.fg & (min(f_next, f_prev) > lone)` (dormant in L12 default `lone=0.`) |
| 10 | `plain.py:77-84` (`Cut.loose`) | Half-px (`H x W`) | Owner (hang-on-thing vs covered-bg `un`) | Per-pixel check whether an unmatched background pixel is covered by a thing in every neighbour (`cov & some`), plus 96-step per-pixel flood-fill growth `g` into `fg` vs `un` | `cov &= ins & F[y, x]; c = m & ~(cov & some); g = g \| (c & mx(fg \| g, 1))` |
| 11 | `plain.py:92-95` (`Cut.fix`) | Half-px (`H x W`) | Owner (cut correction off/on) | Per-pixel clean-background comparison peeling `fg` inward (`like_`: `D < 1` & structured/different) and growing `fg` outward (`far_`: `D > 2.5`) for 60 steps each before CC cleanup | `fg = fg & ~(like_ & mx(~fg, 1))` then `fg = fg \| (far_ & mx(fg, 1))` |
| 12 | `plain.py:96` (`Cut.fix`) | 4K px (`2H x 2W`) | Owner (4K cut update) | Per-4K-pixel overwrite of `fg4` wherever half-px `new != s.fg` | `ch = u2(new != s.fg); s.fg4 = where(ch, u2(new), s.fg4)` |
| 13 | `plain.py:97-100` (`pull`) | 4K px (`2H x 2W`) | **Owner (4K outline `fg4`)** | **Re-assigns every 4K pixel in the outline band (`r=3`) to thing or background by colour projection `e > 0.5`** (smoothed along isophote `G`) | `band = (G>0)&(G<1)&n_(ins)&(kn\|n_(out))&(n2**.5 > 4*sc); where(band, e > .5, fg4)` — **SUSPECT for O15 specks & helmet dots** |
| 14 | `plain.py:139-140` (`background`) | 4K px (`2H x 2W`) | Background frame eligibility | Per-4K-pixel validity `ok = ins & (zone == 0)` and covered-unsure split `ok & ~un_` vs `ok & un_` for each of frames `{A, B, K, N}` | Independently evaluates each warped 4K pixel against `C.zone` and `C.un` |
| 15 | `plain.py:141-148` (`background`) | Half-px -> 4K px | Background odd-frame veto (`agree`) | Per-half-pixel 3-frame colour agreement check (`bad[a_]`, 5x5 pooled `< 1.5*sc`) upsampled 2x2 to reject one background frame per pixel | `bad[a_] \|= g & near(c1, c2) & ~near(a_, c1) & ~near(a_, c2); ok & ~u2(bd)` |
| 16 | `plain.py:149` (`background`) | 4K px (`2H x 2W`) | **Source frame (`fr`, `id_`)** | **Chooses background source frame `{0:A, 1:B, 2:K, 3:N}` strictly pixel-by-pixel** by first-valid priority over `VAL + LAST` | `for n, ok, q, _ in VAL + LAST: ok = ok & (fr < 0); fr = where(ok, n, fr)` — **NO patch coherence!** |
| 17 | `plain.py:150-153` (`background`) | 4K px (`2H x 2W`) | **Fallback source frame & pixel (`~seen`)** | For every 4K background pixel unseen in all 4 frames, searches 6 rings × 8 directions independently **per 4K pixel** and copies `fr` & `id_` from the lowest-cost seen pixel | `bc, f2, i2` chosen independently per `(iy, ix)` — can jump source frames between adjacent pixels! |
| 18 | `plain.py:175, 180-182` (`paste`) | 4K px (`2H x 2W`) | **Rim soft share (`a_`, `aa`) & active paste mask (`on`)** | Per-4K-pixel contrast gate `clear = kn & (sqrt(n2) > 4*sc)` (hard snap to `g4` where `~clear`), hard thresholds `a_ < .03 -> 0` / `a_ > .97 -> 1`, and per-pixel paste inclusion `on = ins & (a_ > 0) & only` | **PRIMARY SUSPECT for O15 calm face specks & bright rim dots** (hard `clear` snap + unbounded linear unmixing) |
| 19 | `plain.py:183-185` (`paste`) | 4K px & Half-px | **Rim decontamination & clamp (`keep`)** | Per-4K-pixel switch `where(kn_ & (aa < 1), y2, y_)` for background exchange (`y2 = y_ + (1-aa)*(O - wo)`) and per-4K-pixel luma-only clamp `[min(lw, O)-8, max(hi, O)+8]` (chroma `c2` unclamped!) | Per-pixel switch at `kn_` / `aa < 1` boundary; `±8` slack & unclamped chroma |
| 20 | `plain.py:189` (`draw`) | 4K px (`2H x 2W`) | **Source frame (`B` vs `A` for things)** | **Decides per 4K pixel whether other frame `B` (source frame 1) pastes a thing pixel** (`out \| hid`: where `Q`'s place lands outside `A` or inside `P.fg4`) before `A` pastes on top | `paste(Q, B, Q.mb, 1-s, 1, out \| hid, None)` — **per-4K-pixel source-frame choice!** |
| 21 | `plain.py:193, 195` (`draw`) | 4K px (`2H x 2W`) | Paste veto (`lone`) & black-bar override | Per-4K-pixel `free` veto (when `lone > 0`, off in L12) and per-4K-pixel bar override `where(b4, A[0], O)` | Bar override is strip-structured by `P.bar`, applied per pixel at writeout |

---

### A2. `frozen_L12\setL\owner.py` (8 sites — active when computing owner maps / baked into `maps/v5`)

| # | `file:line` | Resolution | Decision Category | What It Decides Per Pixel | Exact Code Pattern & Notes |
|---:|---|---|---|---|---|
| 22 | `owner.py:61-65` (`Frame.diff`) | Half-px (`H x W`) | Matching cost (BT subpixel) | Per-half-pixel minimum across 4 half-pixel neighbours (Birchfield-Tomasi interval distance) | `d = min(d, ...)` per pixel (continuous cost, feeds site 24) |
| 23 | `owner.py:72-73` (`Frame.volume`) | Half-px (`H x W`) | Temporal side choice (`fmin(dj, dk)`) | Per-half-pixel choice of whether next-frame (`J`) or previous-frame (`K`) error evaluates each candidate `n` | `d = torch.fmin(s.dj, s.dk)` |
| 24 | `owner.py:92-93` (`Frame.decide`) | Half-px (`H x W`) | **Owner label (`s.lab`, `va, vb`)** | **Selects winning motion candidate `s.lab = argmin_n S[n]` independently at EVERY half-res pixel** | Directly creates per-half-pixel owner islands/specks inside smooth or noisy surfaces! |
| 25 | `owner.py:101-105` (`again`) | Half-px (`H x W`) | Cross-check occlusion/validity & re-decision | Per-half-pixel forward-backward match `sm = like(-u, v)`, `ok = sm \| (~sure & (f < 1))`, occlusion excuse `r > .3`, `fmin`/`maximum`, out-of-picture scene excuse, followed by `P.decide()` | Re-runs `P.decide()` per half-res pixel after cross-checking |
| 26 | `owner.py:111-118` (`edges`) | Half-px (`H x W`) | Edge motion-boundary evidence | Per-half-pixel search for contrasting neighbour motion (`oa, ob`) and gradient-step matching vote | Pooled to 4x4 cells at line 119 (affects pairwise order `D` indirectly) |
| 27 | `owner.py:127-128` (`order`) | Half-px (`H x W`) | Occlusion evidence | Per-half-pixel asymmetric visibility test `ok` & occlusion vote weight `w` | Pooled to 4x4 cells at lines 129-131 (affects pairwise order `D` indirectly) |
| 28 | `owner.py:180-196` (`fine`) | 4K px (`2H x 2W`) | **4K Owner (`P.S4`)** | **At every 4K pixel on a motion boundary (`u2(E)`), independently picks the single lowest-cost half-res owner among 9 neighbours `(0,0)+N8` using a 3x3 tone-weighted 4K window** | `S[iy, ix] = sy*W + sx` — **direct per-4K-pixel owner decision feeding `plain.py:40` (`fg4`)!** |
| 29 | `owner.py:198-206` (`join`) | Half-px (`H x W`) | Bilateral motion smoothing gate | Per-half-pixel gating of which neighbours average into smooth `va, vb` (`(c-va).norm < thresh & ~(rel.abs > lev & both)`) | Produces continuous motion (not discrete owner), but uses a hard per-pixel binary gate `w` |

---

## Part B — Appendix: Inactive / Legacy Per-Pixel Sites in `frozen_L12\setL\` (11 sites, NOT executed by L12 `plain.py`)

These modules live in `frozen_L12\setL\` for historical comparison (`own_plain.draw`, `draw.py`, `wall.Walls`, `field.labels*`) and are **NOT** called by L12 (`plain.py`):

| # | `file:line` | Resolution | Decision Category | What It Decides |
|---:|---|---|---|---|
| B1 | `own_plain.py:64-67` (`mixed`) | Half-px -> 4K | Mixed boundary rejection | Per-pixel error `> mixed*P.s` near depth edge |
| B2 | `own_plain.py:74-100` (`splat`, `land`) | 4K px | Owner landing & crack fill | Per-4K-pixel scatter max + `before() > LEV` + gap lookback |
| B3 | `own_plain.py:114-117` (`draw` `over`) | 4K px | Source frame `B` over `A` | Per-4K-pixel `fr = 1` override when `B` stands before `A` |
| B4 | `own_plain.py:119-125` (`draw` `twin`) | 4K px | Source frame twin swap | Per-4K-pixel swap to wall frame `1/2/3` |
| B5 | `own_plain.py:128-132` (`draw` `known`) | 4K px | Source frame odd-motion veto | Per-4K-pixel `odd` mark when `B` motion absent around `A` |
| B6 | `own_plain.py:133-142` (`draw` `four`) | 4K px | Source frame 4-frame hole search | Per-4K-pixel search in `K`/`N` for farthest-behind motion |
| B7 | `own_plain.py:143-152` (`draw` `beside`) | 4K px | Fallback beside copy | Per-4K-pixel directional ring copy from nearest background |
| B8 | `draw.py:18-35` (`draw`) | Half-px & 4K px | Legacy soft-window blend | Per-pixel window winner (`bw`, `bs`, `bk`) and full-res detail source |
| B9 | `wall.py:28-60` (`Walls.__init__/evidence`) | Half-px | Legacy wall/thing classification | Per-half-pixel `wall`, `thing`, `pr`, `ref` |
| B10 | `wall.py:89-112` (`Walls.plate/beside`) | Half-px | Legacy background frame choice | Per-half-pixel `src` frame (`A, B, K, N`) and beside fallback |
| B11 | `field.py:89-121` (`labels1`, `labels`, `clean`) | Half-px | Legacy motion label per pixel | Per-half-pixel 9-candidate label argmin + bilateral vector median (used by `F` / `frozen_plain`, NOT by `L12`) |

---

## Priority Candidates for Future Owner/Lead Review (No Code Changed Yet)

When converting per-pixel choices to per-patch / per-piece choices after Hand-over A, the 5 highest-leverage active `L12` sites are:
1. **`plain.py:180-183` (Station 6 — Rim soft share & background exchange):** Hard per-pixel `clear` fallback (`g4`) and unclamped linear unmixing — prime suspect for `O15` calm-face specks and helmet rim dots (`opt5_rim_limits` directly targets this).
2. **`plain.py:97-100` (Station 6 — `pull`):** Per-4K-pixel colour-projection flip of `fg4` along outlines.
3. **`plain.py:149` & `150-153` (Station 5 — Background source frame & unseen fallback):** Per-4K-pixel choice among frames `{A, B, K, N}` and independent per-pixel ring search on unseen holes — can produce high-frequency grain/seam flicker across adjacent pixels.
4. **`plain.py:189` (Station 6 — Other-frame `B` thing paste `out | hid`):** Per-4K-pixel decision to pull thing pixels from `B` instead of `A`.
5. **`owner.py:92-93` & `180-196` (Station 3 — `decide` & `fine`):** Per-half-pixel owner argmin and per-4K-pixel outline owner `P.S4`.
