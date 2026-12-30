# `dj-base` — One Common Base with Rule Switches (Step 1: Python Reference)

Unified 7-station de-judder drawing reference (`D:\codex\reviews-scratch\dj-base\`) built to spec (`2026-12-29_claude-order-common-base.md`).

## Architecture: 7 Fixed Stations

Every rule lives in **EXACTLY ONE** station (`settings.json`), with explicit input/output contracts (`contracts.py`) and content/switch-hashed stage caching (`cache.py`, keyed on stations `1..k` so changing a switch in station `k` reuses stations `1..k-1` and recalculates ONLY `k..7`):

| Station | Module | Fixed Invariants | Switches Owned |
|---:|---|---|---|
| **1 — Time** | `stations/station1_time.py` | Absolute clock (`Clock`), closest film frame base (mirrored symmetric path for `s > 0.5`), exact film-frame passthrough bit-for-bit | `time_tolerance_ms` |
| **2 — Motion in** | `stations/station2_motion_in.py` | Unified `FrameSource` loader (zero clip names or hardcoded sizes), matcher both ways, NEW camera / stand-in fit, trust | `motion_source` (`raw` \| `repaired` via `frozen_M`), `opt4_unsure_no_vote`, `opt4_scale`, `opt4_hold` |
| **3 — Things & order** | `stations/station3_things_order.py` | Owner map per film frame, pairwise front/behind order (`D`, `q`), thing/background cut | `opt6b_piece_checks`, `opt6b_scale`, `opt6f_fold_rule`, `opt6f_scale`, `opt6n_borrow`, `opt6n_thr` (Hand-over B drop-in hooks), `opt3_water_alone`, `opt3_scale`, `opt3_hold` *(note: `opt6_v5c_check_a` is `state="out"`, code removed!)* |
| **4 — Motion of a thing** | `stations/station4_thing_motion.py` | Smooth bending motion per pixel inside things (never one stiff motion) | `thing_outlier_rule`, `bg_no_vote_in_thing`, `thing_stiff_referee`, `bend_smooth`, `bend_smooth_scale` |
| **5 — Background** | `stations/station5_background.py` | Clean background from up to 4 film frames with own motion + `s=0` rim reference | `bg_frame_agreement`, `bg_covered_stays_bg` |
| **6 — Drawing** | `stations/station6_drawing.py` | Things pasted whole over background, part-pixel cubic chroma, no A/B blending (`run_station6_fold` for `opt6f_fold_rule`) | `soft_share`, `opt5_rim_limits`, `opt5_scale`, `outline_pull`, `outline_smoothing` |
| **7 — Limits & checks** | `stations/station7_limits_checks.py` | Black bars, picture borders, post-decision unsure share (`would_need_fallback_pct`), read-only self-checks as marks | `opt2_black_bar`, `opt2_scale`, `opt1_check_marks`, `opt1_scale`, `fallback` *(planned, OFF by default; NEVER enters BEST or rule comparisons)* |

## Mandatory Table Column: `would_need_fallback_pct` (Added 09:10)
- Every runner table (`CSV`, `JSON`, `Markdown`) reports **`would_need_fallback_pct`** — the honest post-decision share (%) of active pixels still marked unsure after Stations 1..7 finish — per picture AND summarized by group (**races**, **film places**, and **made figures** apart, reporting both mean and worst picture + case ID).
- Switch **`fallback`** (`state: "planned"`, `default: false`, `never_in_best: true`, `never_in_rule_comparison: true`) is deferred until after `6b` and options `2..5`, and is hard-blocked from entering `BEST` or running during `--ablate-best` / rule comparison sweeps so faults are never hidden.

## Presets (`settings.json`)
- **`F`**: Invokes `D:\codex\reviews-scratch\soft\behind\frozen_plain` (`KEPT.txt`) through the common runner interface (bit-for-bit parity).
- **`L12`**: Exact switch set reproducing `D:\codex\reviews-scratch\soft\owner\frozen_L12` **bit-for-bit (`0.0` ULP)** on all six race cut-outs. Zero per-pixel decisions changed yet (all 29 active sites catalogued in `L12_PER_PIXEL_AUDIT.md`).
- **`BEST`**: Starts identical to `L12`; **changes ONLY on explicit Owner/Claude word after viewing contact sheets.**

## Hand-over B Drop-In Hooks (Station 3: `6b / 6f / 6n`)
`stations/opt6b_hook.py` is implemented and exposes `register(register_fn)` calling `register_fn("opt6b_piece_checks", fn_6b)`, `register_fn("opt6f_fold_rule", fn_6f)`, and `register_fn("opt6n_borrow", fn_6n)` (invoked automatically when any of those switches are enabled; `run_station6_fold` handles `opt6f_fold_rule` during Station 6).

## Documented Known Constraints & Audit Notes
- **Resolution divisibility (`F4-01`)**: Core `L12` `avg_pool2d` / `u4` / `scale_factor=4` assume half-res dimensions divisible by 4 (full-res divisible by 8). Left untouched internally to preserve 0.0 ULP frozen `L12` parity.
- **Station 6 lookup truncation (`F4-06`)**: `station6_drawing.py:257` uses `.long()` instead of `.floor().long()`, masked by `out_q = (xa < 1) | ...`. Left untouched to preserve 0.0 ULP frozen `L12`.
- **Unwired experimental modules (`F2-11`, `F4-08`)**: `blur_width.py`, `focus_edge_switches.py`, `things_lite.py`, `lit_front_see_through.py`, `lit_rim_thin_lock.py`, `fast_obj_switches.py`, and `safe_lookback_motion.py` are not yet imported by `pipeline.py` or `station*.py`, and are intentionally omitted from `cache.py:STATION_CODE_FILES` until wired.
- **4K VRAM / FP64 watch items on unwired modules (`F1-06`, `F4-03`, `F4-04`)**:
  - `focus_edge_switches.py:compute_focus_map_v2` allocates concurrent 4K `float64` tensors (~730 MB); `run_sharp_pixel` merges active outline tiles into a single global bbox.
  - `lit_rim_thin_lock.py:_masked_median_3x3` materializes a dense `(C, H, W, 9)` tensor (~1.79 GB at 4K).
- **Range inference (`F1-11`)**: `focus_edge_switches.py:_run_standalone_blur_width` infers 8-bit vs 10-bit from the 99.9th percentile when explicit bit-depth metadata is absent; pass explicit metadata for very dark 10-bit float frames.
- **Large-file / video slice hashing (`F2-03`)**: `cache.py:_hash_file_into` hashes full bytes only up to 64 MiB and `_hash_video_slices_into` samples head/mid/tail 64 KiB slices (speed/IO trade-off).
- **External reference paths (`F4-07`, `F2-12`)**: `ext_modules.py` and runner scripts reference read-only Windows directories (`D:\codex\...`, `C:\dev\...`) for frozen baselines; zero `C:\Users\...` personal paths exist.

## Pure-CPU Verification (Zero GPU Required)
```powershell
$env:CUDA_VISIBLE_DEVICES='-1'
& 'D:\hfr\venv\Scripts\python.exe' -B -m unittest discover -s D:\codex\reviews-scratch\dj-base\tests -v
```

## Ready-to-Run GPU Commands (Run Under `lk.sh` Once RTX 3050 Ti Is Free)

### 1. Preset Bit-for-Bit Proof (`L12 == frozen_L12` & `F == frozen_plain` on all 6 race cut-outs)
```bash
LIM=300 /d/codex/reviews-scratch/soft/owner/frozen_L12/lk.sh /d/hfr/venv/Scripts/python.exe -B /d/codex/reviews-scratch/dj-base/run.py --verify-presets --device cuda
```

### 2. Hand-over A Table Runs (`F`, `L12`, and `L12 + motion_source=repaired`)
```bash
# Quick set (8 representative pictures, < 5 minutes):
LIM=300 /d/codex/reviews-scratch/soft/owner/frozen_L12/lk.sh /d/hfr/venv/Scripts/python.exe -B /d/codex/reviews-scratch/dj-base/run.py --preset F --mode quick --device cuda --tag F_quick
LIM=300 /d/codex/reviews-scratch/soft/owner/frozen_L12/lk.sh /d/hfr/venv/Scripts/python.exe -B /d/codex/reviews-scratch/dj-base/run.py --preset L12 --mode quick --device cuda --tag L12_quick
LIM=300 /d/codex/reviews-scratch/soft/owner/frozen_L12/lk.sh /d/hfr/venv/Scripts/python.exe -B /d/codex/reviews-scratch/dj-base/run.py --preset L12 --set motion_source=repaired --mode quick --device cuda --tag L12_repaired_quick

# Full set (6 race cut-outs + 14 film places + 5 made figures):
LIM=300 /d/codex/reviews-scratch/soft/owner/frozen_L12/lk.sh /d/hfr/venv/Scripts/python.exe -B /d/codex/reviews-scratch/dj-base/run.py --preset F --mode full --device cuda --tag F_full
LIM=300 /d/codex/reviews-scratch/soft/owner/frozen_L12/lk.sh /d/hfr/venv/Scripts/python.exe -B /d/codex/reviews-scratch/dj-base/run.py --preset L12 --mode full --device cuda --tag L12_full
LIM=300 /d/codex/reviews-scratch/soft/owner/frozen_L12/lk.sh /d/hfr/venv/Scripts/python.exe -B /d/codex/reviews-scratch/dj-base/run.py --preset L12 --set motion_source=repaired --mode full --device cuda --tag L12_repaired_full

# Leave-one-out ablation of every active switch in BEST:
LIM=300 /d/codex/reviews-scratch/soft/owner/frozen_L12/lk.sh /d/hfr/venv/Scripts/python.exe -B /d/codex/reviews-scratch/dj-base/run.py --ablate-best --mode quick --device cuda
```
