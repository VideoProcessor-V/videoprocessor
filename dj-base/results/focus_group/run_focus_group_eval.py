"""run_focus_group_eval.py: Entry #39 Item 1 evaluation harness for the edge-only focus/face group.

Evaluates the EDGE-ONLY switches FIRST on the single shared `blur_width` measure:
  1. `11b edge_blur_order` (`stations/focus_edge_switches.py:run_edge_blur_order`)
  2. `11c sharp_pixel`     (`stations/focus_edge_switches.py:run_sharp_pixel`, gated by `11b` order_vote)
  3. `7 rim_ramp`          (`stations/focus_edge_switches.py:export_front_optical_rim_width`)
  4. `9 face_whole`        (`stations/fast_obj_switches.py:run_face_whole` on `kFaceMask` .bin)

Produces:
  - `focus_group_11b_table.{md,csv,json}`: how often `11b` votes & how often right, broken down
    by scene kind (`sharp_over_blurred_room`, `blurred_front`, `rack_focus`, `races`, `dark`,
    `synthetic_marshall_2x2`), plus `11c` strand counts, `rim_ramp` widths, and `9 face_whole` weights.
  - `focus_group_l12_comparison.{md,csv,json}`: `L12` vs each switch metrics on ground-truth places
    and the 10 new Entry #39 DOF places (supports `--run-l12` on GPU lock).
  - `focus_group_outlines_sheet.png` (<= 1800 px wide): outlines coloured by the side called "in front"
    (GREEN = Side A called in front, MAGENTA = Side B called in front, CYAN = motion-swamped, GRAY = silent).

Usage:
  Pure-CPU smoke dry-run (ZERO CUDA/GPU):
    python -I -B results/focus_group/run_focus_group_eval.py --mode smoke --device cpu
  Full GPU Focus+Face pass (ONLY when GPU lock is granted):
    python -I -B results/focus_group/run_focus_group_eval.py --mode full --device cuda --run-l12
"""
from __future__ import annotations

import argparse
import csv
import gc
import json
import math
import os
import sys
import time
import warnings
from typing import Any, Callable, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np

_THIS_DIR = os.path.dirname(os.path.abspath(__file__))
_DJ_ROOT = os.path.abspath(os.path.join(_THIS_DIR, "..", ".."))
_INPUTS_DIR = os.path.join(_DJ_ROOT, "inputs")
for _p in (_DJ_ROOT, _INPUTS_DIR):
    if _p not in sys.path:
        sys.path.insert(0, _p)


def _enforce_device_env(device_arg: str) -> str:
    dev = str(device_arg).strip().lower()
    if dev not in ("cpu", "cuda"):
        raise ValueError(f"--device must be 'cpu' or 'cuda', got {device_arg!r}")
    if dev == "cpu":
        os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
        os.environ["ME_DEV"] = "cpu"
    return dev


def _build_synthetic_marshall_cases() -> List[Dict[str, Any]]:
    """4 canonical Marshall 2x2 occlusion cases (known exact front/behind ground truth) for zero-ambiguity validation."""
    h, w = 160, 224
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    x_seam = w * 0.5
    mask_a = xx < x_seam
    mask_b = ~mask_a

    # Sharp 1.0 px vertical stripes vs 4.5 px blurred stripes on each side (period=72 -> 36 px half-period, zero overlap)
    def _tex(sig: float, lo: float, hi: float, phase: float = 0.0) -> np.ndarray:
        sq = np.where((((xx + phase) % 72.0) < 36.0), hi, lo)
        k = max(3, int(2 * math.ceil(3.5 * sig) + 1))
        return cv2.GaussianBlur(sq.astype(np.float32), (k, k), sig, borderType=cv2.BORDER_REPLICATE)

    cases = []
    # (case_id, sig_a, sig_b, front_side, expected_sign: +1=A in front, -1=B in front)
    specs = [
        ("syn_A_sharp_front", 1.0, 4.5, "A", +1),
        ("syn_A_blur_front", 4.5, 1.0, "A", +1),
        ("syn_B_sharp_front", 4.5, 1.0, "B", -1),
        ("syn_B_blur_front", 1.0, 4.5, "B", -1),
    ]
    for idx, (cid, sa, sb, front_side, exp_sign) in enumerate(specs):
        ta = _tex(sa, 240.0, 460.0, phase=18.0)
        tb = _tex(sb, 540.0, 780.0, phase=18.0)
        sig_front = sa if front_side == "A" else sb
        # Exact Marshall 1996 physical occlusion: alpha matte blurred strictly by FRONT object's PSF!
        alpha = 0.5 * (1.0 + np.vectorize(math.erf)((x_seam - xx) / (math.sqrt(2.0) * sig_front)))
        clean = alpha * ta + (1.0 - alpha) * tb
        rng = np.random.default_rng(12000 + idx)
        y10 = np.clip(clean + rng.normal(0.0, 2.0, size=(h, w)), 0.0, 1023.0).astype(np.float32)
        bgr = cv2.cvtColor(np.clip(np.rint(y10 / 4.0), 0, 255).astype(np.uint8), cv2.COLOR_GRAY2BGR)
        cases.append(
            {
                "case_id": cid,
                "scene_kind": "synthetic_marshall_2x2",
                "y10": y10,
                "bgr": bgr,
                "sigma_noise": 2.0,
                "mask_a": mask_a,
                "mask_b": mask_b,
                "motion_xy": None,
                "motion_trust": None,
                "expected_front_sign": exp_sign,
                "face_bin": None,
                "note": f"sigA={sa} sigB={sb} front={front_side}",
            }
        )
    return cases


DEFAULT_T2_DIR = r"D:\codex\reviews-scratch\soft\repair\fld"


def resolve_t2_mask_path(
    place: Mapping[str, Any],
    frame_idx: int,
    t2_dir: str = DEFAULT_T2_DIR,
) -> Tuple[str, int]:
    """Resolve the exact `T2_v5` mask path and film-frame index `k` for `(place, frame_idx)`.

    When `place` defines numeric `start_frame` and `spacing`, validates exact divisibility and
    computes `k = (frame_idx - start_frame) // spacing`; otherwise uses `k = frame_idx`.
    Never hardcodes `k = 0`.
    """
    pid = str(place["id"])
    fi = int(frame_idx)
    if place.get("start_frame") is not None and place.get("spacing") is not None:
        sf = int(place["start_frame"])
        sp = int(place["spacing"])
        if sp <= 0:
            raise ValueError(f"Invalid non-positive spacing={sp} for place {pid!r}")
        delta = fi - sf
        if delta % sp != 0:
            raise ValueError(
                f"frame_idx={fi} for place {pid!r} is misaligned with "
                f"start_frame={sf}, spacing={sp} (remainder={delta % sp})"
            )
        k = delta // sp
    else:
        k = fi
    t2_path = os.path.join(t2_dir, f"T2_v5_{pid}_{k}_3.0_0.04_3.0_0.03_24_1.5.pt")
    return t2_path, k


def load_t2_fg_mask(
    place: Mapping[str, Any],
    frame_idx: int,
    h: int,
    w: int,
    *,
    t2_dir: str = DEFAULT_T2_DIR,
    allow_fallback: bool = False,
    fallback_mask: Optional[np.ndarray] = None,
    fallback_source_tag: str = "center_half_mask",
) -> Tuple[np.ndarray, str, bool, Optional[str]]:
    """Load and 2x-upsample `T2_v5` foreground mask for `(place, frame_idx)`.

    Fails closed with `FileNotFoundError` when missing and `allow_fallback=False`.
    When `allow_fallback=True`, warns loudly via `warnings.warn` + stderr and returns
    `(fallback_mask, fallback_source_tag, True, f"missing_t2_v5_mask:{t2_path}")`.
    """
    pid = str(place["id"])
    t2_path, k = resolve_t2_mask_path(place, frame_idx, t2_dir=t2_dir)
    if os.path.isfile(t2_path):
        import focus_face_sheet as ffs
        t2 = ffs._load_pt_numpy(t2_path)
        t2_pos = np.where(np.isfinite(t2), t2, 0) > 0
        up = np.repeat(np.repeat(t2_pos, 2, axis=0), 2, axis=1)
        if up.shape[0] >= h and up.shape[1] >= w:
            mask_full = up[:h, :w].astype(bool, copy=False)
        else:
            mask_full = np.zeros((h, w), dtype=bool)
            ch = min(h, up.shape[0])
            cw = min(w, up.shape[1])
            mask_full[:ch, :cw] = up[:ch, :cw]
        return mask_full, f"real_T2_v5_fg_k{k}", False, None

    if not allow_fallback:
        raise FileNotFoundError(
            f"Missing T2_v5 mask for place={pid!r}, frame_idx={int(frame_idx)}, k={k}: {t2_path}"
        )

    reason = f"missing_t2_v5_mask:{t2_path}"
    msg = (
        f"WARNING: Missing T2_v5 mask for place={pid!r}, frame_idx={int(frame_idx)}, k={k} "
        f"({t2_path}); falling back to {fallback_source_tag}"
    )
    warnings.warn(msg, UserWarning, stacklevel=2)
    print(msg, file=sys.stderr)
    if fallback_mask is None:
        fb = np.zeros((h, w), dtype=bool)
        fb[h // 4 : (3 * h) // 4, w // 4 : (3 * w) // 4] = True
    else:
        fb = np.asarray(fallback_mask, dtype=bool)
    return fb, str(fallback_source_tag), True, reason


def _derive_fg_bg_masks_with_diag(
    place: Mapping[str, Any],
    y10: np.ndarray,
    bgr: np.ndarray,
    face_boxes: Sequence[Tuple[float, float, float, float, float]],
) -> Tuple[np.ndarray, np.ndarray, int, str, bool, Optional[str]]:
    """Build clean Side A / Side B masks + expected front sign + explicit fallback diagnostics."""
    h, w = y10.shape
    cat = str(place["category"])
    mask_a = np.zeros((h, w), dtype=bool)
    mask_source = "roi_grabcut_or_box"
    mask_fallback = False
    mask_fallback_reason: Optional[str] = None

    if cat == "blurred_front":
        # Physically, the blurred foreground shoulder (blurred_roi) IS in front of the sharp person (sharp_roi)!
        # Put blurred foreground as Side A (expected front = +1) and sharp person as Side B so 11b is tested
        # on BOTH blurred-in-front (expected +1 where A is blurred!) AND sharp-in-front!
        bx0, by0, bx1, by1 = place["blurred_roi_norm"]
        x0, y0 = int(round(bx0 * w)), int(round(by0 * h))
        x1, y1 = int(round(bx1 * w)), int(round(by1 * h))
        mask_a[y0:y1, x0:x1] = True
        mask_source = "blurred_front_fg_roi"
        expected_sign = +1
    elif cat == "rack_focus":
        # Near object ROI is physically in FRONT of far object ROI (+1 regardless of which plane is in focus!)
        nx0, ny0, nx1, ny1 = place["near_roi_norm"]
        x0, y0 = int(round(nx0 * w)), int(round(ny0 * h))
        x1, y1 = int(round(nx1 * w)), int(round(ny1 * h))
        mask_a[y0:y1, x0:x1] = True
        mask_source = "rack_focus_near_roi"
        expected_sign = +1
    elif face_boxes:
        # High-confidence kFaceMask union expanded slightly to cover head/shoulders
        kept = [b for b in face_boxes if b[4] >= 0.70]
        if not kept:
            kept = list(face_boxes[:1])
        for fx0, fy0, fx1, fy1, _sc in kept:
            bw_f = fx1 - fx0
            bh_f = fy1 - fy0
            x0 = max(0, int(round(fx0 - 0.15 * bw_f)))
            x1 = min(w, int(round(fx1 + 0.15 * bw_f)))
            y0 = max(0, int(round(fy0 - 0.15 * bh_f)))
            y1 = min(h, int(round(fy1 + 0.35 * bh_f)))
            mask_a[y0:y1, x0:x1] = True
        mask_source = "kFaceMask_head_box"
        expected_sign = +1
    else:
        sx0, sy0, sx1, sy1 = place["sharp_roi_norm"]
        x0, y0 = int(round(sx0 * w)), int(round(sy0 * h))
        x1, y1 = int(round(sx1 * w)), int(round(sy1 * h))
        mask_a[y0:y1, x0:x1] = True
        mask_source = "sharp_subject_roi"
        expected_sign = +1

    # Refine ROI boundary onto actual luminance contour via fast 2-iter GrabCut on 1/4-res copy if ROI is rectangular
    if cat in ("sharp_over_blurred_room", "blurred_front") and mask_a.any() and (~mask_a).any():
        try:
            scale_gc = max(1, w // 480)
            sh, sw = max(32, h // scale_gc), max(32, w // scale_gc)
            small_bgr = cv2.resize(bgr, (sw, sh), interpolation=cv2.INTER_AREA)
            ys_m, xs_m = np.nonzero(mask_a)
            rect = (
                max(1, int(xs_m.min()) // scale_gc),
                max(1, int(ys_m.min()) // scale_gc),
                max(8, min(sw - 2, int(xs_m.max() - xs_m.min()) // scale_gc)),
                max(8, min(sh - 2, int(ys_m.max() - ys_m.min()) // scale_gc)),
            )
            if rect[0] + rect[2] < sw and rect[1] + rect[3] < sh:
                gc_mask = np.zeros((sh, sw), dtype=np.uint8)
                bgd = np.zeros((1, 65), dtype=np.float64)
                fgd = np.zeros((1, 65), dtype=np.float64)
                cv2.grabCut(small_bgr, gc_mask, rect, bgd, fgd, 2, cv2.GC_INIT_WITH_RECT)
                fg_s = ((gc_mask == cv2.GC_FGD) | (gc_mask == cv2.GC_PR_FGD)).astype(np.uint8)
                fg_frac = float(fg_s.mean())
                if 0.04 <= fg_frac <= 0.75:
                    mask_a = cv2.resize(fg_s, (w, h), interpolation=cv2.INTER_NEAREST) > 0
                    mask_source = f"{mask_source}+grabcut"
                else:
                    mask_source = f"{mask_source}+grabcut_rejected_frac_{fg_frac:.2f}"
                    mask_fallback = True
                    mask_fallback_reason = f"grabcut_rejected_frac_{fg_frac:.2f}"
                    msg = (
                        f"WARNING: GrabCut rejected for {place.get('place_id', '?')} "
                        f"(fg_frac={fg_frac:.2f} outside [0.04, 0.75]); keeping ROI mask"
                    )
                    warnings.warn(msg, UserWarning, stacklevel=2)
                    print(msg, file=sys.stderr)
        except cv2.error as exc:
            err_type = type(exc).__name__
            mask_source = f"{mask_source}+grabcut_failed:{err_type}"
            mask_fallback = True
            mask_fallback_reason = f"grabcut_failed:{err_type}:{exc}"
            msg = (
                f"WARNING: GrabCut failed for {place.get('place_id', '?')} "
                f"({err_type}: {exc}); keeping ROI mask"
            )
            warnings.warn(msg, UserWarning, stacklevel=2)
            print(msg, file=sys.stderr)

    mask_b = ~mask_a
    return mask_a, mask_b, expected_sign, mask_source, mask_fallback, mask_fallback_reason


def _derive_fg_bg_masks_for_dof_place(
    place: Mapping[str, Any],
    y10: np.ndarray,
    bgr: np.ndarray,
    face_boxes: Sequence[Tuple[float, float, float, float, float]],
) -> Tuple[np.ndarray, np.ndarray, int, str]:
    """Build clean Side A (primary subject / near plane) vs Side B (adjacent plane) masks + expected front sign.

    Convention across all scenes:
      - Side A = foreground / sharp subject (or near/left foreground shoulder on blurred_front).
      - Side B = background / behind plane (so expected_front_sign is +1 when A is physically in front).
    """
    mask_a, mask_b, expected_sign, mask_source, _fb, _reason = _derive_fg_bg_masks_with_diag(
        place, y10, bgr, face_boxes
    )
    return mask_a, mask_b, expected_sign, mask_source


def _render_outline_front_panel(
    bgr: np.ndarray,
    mask_a: np.ndarray,
    order_vote: np.ndarray,
    swamped_mask: np.ndarray,
    panel_w: int,
    panel_h: int,
) -> np.ndarray:
    """Render dimmed picture with outlines coloured by the side 11b called 'in front':
      - Bright GREEN   (0, 240, 80)  : Side A called in front (+1)
      - Bright MAGENTA (240, 40, 240): Side B called in front (-1)
      - Bright CYAN    (255, 255, 0) : Motion-swamped abstention
      - Light GRAY     (170, 170, 170): Silent / unknown outline (vote == 0)
    """
    h, w = mask_a.shape
    dim = np.clip(bgr.astype(np.float32) * 0.42, 0, 255).astype(np.uint8)
    ma_u8 = mask_a.astype(np.uint8)
    k = np.ones((5, 5), dtype=np.uint8)
    outline = (cv2.dilate(ma_u8, k) ^ cv2.erode(ma_u8, k)) > 0

    # Dilate vote masks slightly so thin 4K outlines stay crystal clear when downsampled to <=1800 px sheet
    r_vis = max(3, (w // 480) * 2 + 1)
    kv = np.ones((r_vis, r_vis), dtype=np.uint8)
    ov_pos = cv2.dilate((order_vote > 0).astype(np.uint8), kv) > 0
    ov_neg = cv2.dilate((order_vote < 0).astype(np.uint8), kv) > 0
    ov_sw = cv2.dilate((outline & swamped_mask).astype(np.uint8), kv) > 0
    out_vis = cv2.dilate(outline.astype(np.uint8), kv) > 0

    vis = dim.copy()
    vis[out_vis] = (150, 150, 150)  # silent outline
    vis[ov_sw & (~ov_pos) & (~ov_neg)] = (255, 255, 0)  # cyan motion-swamped
    vis[ov_pos] = (0, 240, 80)  # green: Side A in front
    vis[ov_neg] = (240, 40, 240)  # magenta: Side B in front
    return cv2.resize(vis, (panel_w, panel_h), interpolation=cv2.INTER_AREA)


def _put_bar(panel: np.ndarray, lines: Sequence[str]) -> np.ndarray:
    out = panel.copy()
    lh = 16
    bh = 6 + lh * len(lines)
    cv2.rectangle(out, (0, 0), (out.shape[1] - 1, min(bh, out.shape[0] - 1)), (18, 18, 18), -1)
    y = 14
    for txt in lines:
        cv2.putText(out, txt, (6, y), cv2.FONT_HERSHEY_SIMPLEX, 0.40, (242, 242, 242), 1, cv2.LINE_AA)
        y += lh
    return out


def _expand_2d_grid_nearest(
    grid: np.ndarray,
    h: int,
    w: int,
    block_px: Optional[int] = None,
) -> np.ndarray:
    """Expand a 2D coarse grid `(gh, gw)` to `(h, w)` using exact VP-V `floor(y / b)` indexing when possible."""
    arr = np.asarray(grid)
    gh, gw = int(arr.shape[0]), int(arr.shape[1])
    if (gh, gw) == (h, w):
        return arr
    cand_blocks: List[int] = []
    if block_px is not None and int(block_px) > 0:
        cand_blocks.append(int(block_px))
    for b in (8, 16, 32, 64):
        if b not in cand_blocks:
            cand_blocks.append(b)
    for b in cand_blocks:
        if (h + b - 1) // b == gh and (w + b - 1) // b == gw:
            gy = np.minimum(np.arange(h, dtype=np.int64) // b, gh - 1)
            gx = np.minimum(np.arange(w, dtype=np.int64) // b, gw - 1)
            return arr[np.ix_(gy, gx)]
    if arr.dtype == np.bool_:
        return cv2.resize(arr.astype(np.uint8), (w, h), interpolation=cv2.INTER_NEAREST) > 0
    return cv2.resize(arr.astype(np.float32, copy=False), (w, h), interpolation=cv2.INTER_NEAREST)


def _prepare_motion_full_preserve_nan(
    motion_xy: np.ndarray,
    motion_trust: Optional[np.ndarray],
    h: int,
    w: int,
    *,
    block_px: Optional[int] = None,
) -> np.ndarray:
    """Upsample/align `(2, hm, wm)` motion to `(2, h, w)` while strictly preserving `NaN` on invalid or untrusted pixels.

    Never coerces `NaN` motion to `0.0` (which would falsely bypass Gate 4 untrusted-motion abstention in 11b/11c).
    Uses normalized bilinear interpolation over valid pixels only so invalid/untrusted cells never poison neighbors.
    """
    mxy = np.asarray(motion_xy, dtype=np.float32)
    if mxy.ndim != 3 or mxy.shape[0] < 2:
        raise ValueError(f"Expected motion_xy shape (2+, hm, wm), got {tuple(mxy.shape)}")
    vx = mxy[0]
    vy = mxy[1]
    hm, wm = int(vx.shape[0]), int(vx.shape[1])
    fin = np.isfinite(vx) & np.isfinite(vy)

    if (hm, wm) == (h, w):
        vx_full = np.where(fin, vx, np.nan).astype(np.float32)
        vy_full = np.where(fin, vy, np.nan).astype(np.float32)
    else:
        fin_f = fin.astype(np.float32)
        vx_z = np.where(fin, vx, np.float32(0.0)).astype(np.float32)
        vy_z = np.where(fin, vy, np.float32(0.0)).astype(np.float32)
        den = cv2.resize(fin_f, (w, h), interpolation=cv2.INTER_LINEAR)
        vx_num = cv2.resize(vx_z, (w, h), interpolation=cv2.INTER_LINEAR)
        vy_num = cv2.resize(vy_z, (w, h), interpolation=cv2.INTER_LINEAR)
        near_ok = _expand_2d_grid_nearest(fin, h, w, block_px=block_px)
        ok_full = near_ok & (den > np.float32(1e-6))
        safe_den = np.maximum(den, np.float32(1e-6))
        vx_full = np.where(ok_full, vx_num / safe_den, np.nan).astype(np.float32)
        vy_full = np.where(ok_full, vy_num / safe_den, np.nan).astype(np.float32)

    if motion_trust is not None:
        mt = np.asarray(motion_trust)
        if mt.dtype == np.bool_:
            t_ok = mt
        else:
            mt_f = mt.astype(np.float32, copy=False)
            t_ok = np.isfinite(mt_f) & (mt_f >= np.float32(0.5))
        t_ok_full = _expand_2d_grid_nearest(t_ok, h, w, block_px=block_px)
        vx_full = np.where(t_ok_full, vx_full, np.nan).astype(np.float32)
        vy_full = np.where(t_ok_full, vy_full, np.nan).astype(np.float32)

    return np.ascontiguousarray(np.stack([vx_full, vy_full], axis=0), dtype=np.float32)


def _prepare_sigma_grain_2d(
    grain_var_N: np.ndarray,
    h: int,
    w: int,
    *,
    block_px: Optional[int] = None,
    case_id: str = "",
) -> np.ndarray:
    """Convert VP-V `grain_var_N` variance grid to a finite-safe `(h, w)` spatial `sigma_grain` map.

    Preserves full 2D spatial noise variation instead of collapsing to a scalar median, and warns loudly
    if any non-finite or negative variance entries had to be repaired.
    """
    gv = np.asarray(grain_var_N, dtype=np.float32)
    fin = np.isfinite(gv) & (gv >= np.float32(0.0))
    if not bool(np.all(fin)):
        bad_cnt = int(gv.size - int(np.count_nonzero(fin)))
        if bool(np.any(fin)):
            fill_sig = float(np.median(np.sqrt(gv[fin])))
        else:
            fill_sig = 2.0
        msg = (
            f"WARNING: grain_var_N for {case_id or '?'} contained {bad_cnt} non-finite/negative "
            f"entries; replacing invalid entries with sigma={fill_sig:.4f}"
        )
        warnings.warn(msg, UserWarning, stacklevel=2)
        print(msg, file=sys.stderr)
        sig_raw = np.where(fin, np.sqrt(np.where(fin, gv, np.float32(0.0))), np.float32(fill_sig)).astype(np.float32)
    else:
        sig_raw = np.sqrt(gv).astype(np.float32)

    if sig_raw.ndim == 0:
        return np.full((h, w), float(sig_raw), dtype=np.float32)
    if sig_raw.ndim != 2:
        raise ValueError(f"Expected scalar or 2D grain_var_N, got shape {tuple(sig_raw.shape)}")
    return np.ascontiguousarray(_expand_2d_grid_nearest(sig_raw, h, w, block_px=block_px), dtype=np.float32)


def _read_video_frame_checked(
    path: str,
    frame_idx: int,
    place_id: str,
) -> Tuple[Optional[np.ndarray], Optional[str]]:
    """Open `path` with OpenCV, verify `isOpened()`, seek `frame_idx`, and warn loudly on failure."""
    cap = cv2.VideoCapture(path)
    try:
        if not cap.isOpened():
            reason = f"video_open_failed:{path}"
            msg = f"WARNING: Could not open video for {place_id} ({path}); skipping case"
            warnings.warn(msg, UserWarning, stacklevel=2)
            print(msg, file=sys.stderr)
            return None, reason
        cap.set(cv2.CAP_PROP_POS_FRAMES, float(frame_idx))
        ok, bgr = cap.read()
        if not ok or bgr is None:
            reason = f"video_frame_read_failed:{path}@frame={int(frame_idx)}"
            msg = f"WARNING: Could not read frame {int(frame_idx)} for {place_id} ({path}); skipping case"
            warnings.warn(msg, UserWarning, stacklevel=2)
            print(msg, file=sys.stderr)
            return None, reason
        return bgr, None
    finally:
        cap.release()


def write_l12_comparison_artifacts(
    out_dir: str,
    out_prefix: str,
    l12_out: Mapping[str, Any],
    rows: Sequence[Mapping[str, Any]],
    summary_by_kind: Sequence[Mapping[str, Any]],
) -> Dict[str, str]:
    """Write `{out_prefix}_l12_comparison.{md,csv,json}` companion artifacts when `--run-l12` runs."""
    os.makedirs(out_dir, exist_ok=True)
    l12_rows = list(l12_out.get("l12_ground_truth_rows", []))
    json_path = os.path.join(out_dir, f"{out_prefix}_l12_comparison.json")
    csv_path = os.path.join(out_dir, f"{out_prefix}_l12_comparison.csv")
    md_path = os.path.join(out_dir, f"{out_prefix}_l12_comparison.md")

    with open(json_path, "w", encoding="utf-8") as fh:
        json.dump(
            {
                "device": l12_out.get("device"),
                "mode": l12_out.get("mode"),
                "l12_ground_truth_rows": l12_rows,
                "focus_switch_summary_by_kind": list(summary_by_kind),
                "focus_switch_cases_count": len(rows),
            },
            fh,
            indent=2,
        )

    base_cols = ["case_id", "group", "preset"]
    extra_cols: List[str] = []
    for r in l12_rows:
        for k in r.keys():
            if k not in base_cols and k not in extra_cols:
                extra_cols.append(k)
    fieldnames = base_cols + extra_cols
    with open(csv_path, "w", encoding="utf-8", newline="") as fh:
        w_csv = csv.DictWriter(fh, fieldnames=fieldnames)
        w_csv.writeheader()
        for r in l12_rows:
            w_csv.writerow({k: r.get(k, "") for k in fieldnames})

    md_lines = [
        f"# L12 Baseline vs Focus+Face Switch Comparison (`{l12_out.get('mode')}`, `{l12_out.get('device')}`)",
        "",
        "## L12 Ground-Truth Metrics",
        "",
    ]
    if l12_rows:
        md_lines.append("| " + " | ".join(fieldnames) + " |")
        md_lines.append("|" + "|".join(["---"] * len(fieldnames)) + "|")
        for r in l12_rows:
            md_lines.append("| " + " | ".join(str(r.get(k, "")) for k in fieldnames) + " |")
    else:
        md_lines.append("_No L12 ground-truth rows returned._")

    md_lines += [
        "",
        "## Focus+Face Edge-Only Switches Summary by Scene Kind",
        "",
        "| Scene Kind | Cases | `11b` Votes (%) | `11b` Right (%) |",
        "|---|---:|---:|---:|",
    ]
    for sk in summary_by_kind:
        rp = f"{sk['right_rate_pct']:.2f}%" if sk.get("right_rate_pct") is not None else "n/a (abstain)"
        md_lines.append(f"| `{sk['scene_kind']}` | {sk['cases']} | {sk['vote_rate_pct']:.2f}% | {rp} |")

    with open(md_path, "w", encoding="utf-8") as fh:
        fh.write("\n".join(md_lines) + "\n")

    return {"md": md_path, "csv": csv_path, "json": json_path}


def evaluate_single_case(
    case: Mapping[str, Any],
    *,
    bw_mod: Any,
    fes_mod: Any,
    fos_mod: Any,
    device: Any,
    torch_mod: Any,
) -> Tuple[Dict[str, Any], np.ndarray, np.ndarray]:
    """Run real `blur_width` -> `11b edge_blur_order` -> `11c sharp_pixel` -> `rim_ramp` -> `9 face_whole`."""
    y10: np.ndarray = case["y10"]
    mask_a: np.ndarray = case["mask_a"]
    mask_b: np.ndarray = case["mask_b"]
    h, w = y10.shape
    case_id = str(case.get("case_id", "?"))

    bw_res = None
    y_t = None
    ma_t = None
    mb_t = None
    v_a_t = None
    v_b_t = None
    sig_grain_arg: Any = None
    ebo = None
    sp = None
    fm_t = None
    rim_t = None
    fw = None

    try:
        t0 = time.perf_counter()
        piece_labels = np.where(mask_a, 1, 2).astype(np.int32)
        if "grain_var_N" in case and case["grain_var_N"] is not None:
            bw_res = bw_mod.compute_blur_width(
                y10,
                grain_var_N=case["grain_var_N"],
                motion_xy=case.get("motion_xy"),
                motion_trust=case.get("motion_trust"),
                piece_labels=piece_labels,
                bits=10,
            )
            sig_grain_2d = _prepare_sigma_grain_2d(
                case["grain_var_N"], h, w, block_px=getattr(bw_res, "block_px", None), case_id=case_id
            )
            sig_grain_arg = torch_mod.from_numpy(sig_grain_2d).to(device)
        else:
            sg_val = float(case.get("sigma_noise", 2.0))
            if not math.isfinite(sg_val) or sg_val < 0.0:
                msg = f"WARNING: Invalid sigma_noise={sg_val!r} for {case_id}; falling back to 2.0"
                warnings.warn(msg, UserWarning, stacklevel=2)
                print(msg, file=sys.stderr)
                sg_val = 2.0
            bw_res = bw_mod.compute_blur_width(
                y10,
                sigma_noise=sg_val,
                motion_xy=case.get("motion_xy"),
                motion_trust=case.get("motion_trust"),
                piece_labels=piece_labels,
                bits=10,
            )
            sig_grain_arg = sg_val
        t_bw = time.perf_counter() - t0

        y_t = torch_mod.from_numpy(np.ascontiguousarray(y10, dtype=np.float32)).to(device)
        ma_t = torch_mod.from_numpy(np.ascontiguousarray(mask_a, dtype=bool)).to(device)
        mb_t = torch_mod.from_numpy(np.ascontiguousarray(mask_b, dtype=bool)).to(device)

        if case.get("motion_xy") is not None:
            mxy_full = _prepare_motion_full_preserve_nan(
                case["motion_xy"],
                case.get("motion_trust"),
                h,
                w,
                block_px=getattr(bw_res, "block_px", None),
            )
            v_a_t = torch_mod.from_numpy(mxy_full).to(device)
            v_b_t = v_a_t

        # 1. 11b edge_blur_order (single shared BlurWidthResult!)
        t1 = time.perf_counter()
        ebo = fes_mod.run_edge_blur_order(
            y_t,
            ma_t,
            focus_map=bw_res,
            sigma_grain=sig_grain_arg,
            region_b_mask=mb_t,
            v_a=v_a_t,
            v_b=v_b_t,
            motion_unit="full_px",
        )
        t_11b = time.perf_counter() - t1

        # 2. 11c sharp_pixel (single shared BlurWidthResult + 11b order_vote blurred-fg guard!)
        t2 = time.perf_counter()
        sp = fes_mod.run_sharp_pixel(
            y_t,
            ma_t,
            focus_map=bw_res,
            sigma_grain=sig_grain_arg,
            region_b_mask=mb_t,
            v_a=v_a_t,
            v_b=v_b_t,
            motion_unit="full_px",
            order_vote=ebo,
        )
        t_11c = time.perf_counter() - t2

        # 3. 7 rim_ramp (front optical rim half-width from single shared BlurWidthResult!)
        ov_np = ebo.order_vote.detach().cpu().numpy().copy()
        front_mask_np = mask_a if int((ov_np > 0).sum()) >= int((ov_np < 0).sum()) else mask_b
        fm_t = torch_mod.from_numpy(np.ascontiguousarray(front_mask_np, dtype=bool)).to(device)
        rim_t = fes_mod.export_front_optical_rim_width(bw_res, front_mask=fm_t, out_hw=(h, w))
        rim_np = rim_t.detach().cpu().numpy()
        rim_pos = rim_np[rim_np > 0.0]

        # 4. 9 face_whole (confidence-weighted kFaceMask on real dumped .bin when present)
        face_diag: Dict[str, Any] = {"present": False, "mean_eff_weight": 0.0, "active_frac": 0.0}
        if case.get("face_bin") and os.path.isfile(str(case["face_bin"])):
            fw = fos_mod.run_face_whole(str(case["face_bin"]), target_hw=(h // 2, w // 2), src_hw=(h, w))
            ew = fw.effective_weight.detach().cpu().numpy()
            face_diag = {
                "present": bool(fw.face_record_valid),
                "absence_reason": str(fw.absence_reason),
                "active_frac": round(float((ew > 0.0).mean()), 4),
                "mean_eff_weight": round(float(ew[ew > 0.0].mean()), 4) if np.any(ew > 0.0) else 0.0,
            }

        # Quantify 11b voting rate & right/wrong rate against expected_front_sign (+1 = A front, -1 = B front, 0 = abstain)
        bnd_np = ebo.boundary_mask.detach().cpu().numpy() if hasattr(ebo, "boundary_mask") else (
            (cv2.dilate(mask_a.astype(np.uint8), np.ones((3, 3), np.uint8)) ^ mask_a.astype(np.uint8)) > 0
        )
        n_bnd = int(bnd_np.sum())
        voted = (ov_np != 0) & bnd_np
        n_voted = int(voted.sum())
        n_pos = int(((ov_np > 0) & bnd_np).sum())
        n_neg = int(((ov_np < 0) & bnd_np).sum())
        exp_sign = int(case.get("expected_front_sign", 0))
        if exp_sign in (+1, -1) and n_voted > 0:
            n_right = n_pos if exp_sign == +1 else n_neg
            n_wrong = n_voted - n_right
            right_pct = round(100.0 * n_right / float(n_voted), 2)
        else:
            n_right = None
            n_wrong = None
            right_pct = None

        sp_votes = sp.owner_vote.detach().cpu().numpy() if hasattr(sp, "owner_vote") else np.zeros((h, w), dtype=np.int8)
        sw_np = np.array(bw_res.edges.motion_swamped_mask, dtype=bool, copy=True)
        row = {
            "case_id": case_id,
            "scene_kind": str(case["scene_kind"]),
            "shape": [h, w],
            "mask_source": str(case.get("mask_source", "exact")),
            "mask_fallback": bool(case.get("mask_fallback", False)),
            "mask_fallback_reason": case.get("mask_fallback_reason", None),
            "expected_front_sign": exp_sign,
            "outline_px": n_bnd,
            "voted_px": n_voted,
            "vote_rate_pct": round(100.0 * n_voted / float(max(1, n_bnd)), 2),
            "vote_A_front_px": n_pos,
            "vote_B_front_px": n_neg,
            "right_px": n_right,
            "wrong_px": n_wrong,
            "right_rate_pct": right_pct,
            "abstain_reasons": {k: int(v) for k, v in getattr(ebo, "abstain_reasons", {}).items()},
            "sharp_pixel_pos_px": int((sp_votes > 0).sum()),
            "sharp_pixel_neg_px": int((sp_votes < 0).sum()),
            "rim_median_half_width_px": round(float(np.median(rim_pos)), 3) if rim_pos.size > 0 else 0.0,
            "face_whole": face_diag,
            "runtime_sec": {"blur_width": round(t_bw, 3), "11b": round(t_11b, 3), "11c": round(t_11c, 3)},
            "note": str(case.get("note", "")),
        }
        return row, ov_np, sw_np
    finally:
        if bw_res is not None:
            view_cache = getattr(bw_res, "_torch_view_cache", None)
            if isinstance(view_cache, dict):
                view_cache.clear()
        del y_t, ma_t, mb_t, v_a_t, v_b_t, sig_grain_arg, ebo, sp, fm_t, rim_t, fw, bw_res
        gc.collect()
        if getattr(device, "type", "") == "cuda" and hasattr(torch_mod, "cuda"):
            torch_mod.cuda.empty_cache()


def run_l12_ground_truth_hook(
    device_str: str,
    mode: str,
    *,
    manifest_override: Optional[Dict[str, Any]] = None,
    cases_override: Optional[List[Dict[str, Any]]] = None,
    source_builder: Optional[Callable[[Dict[str, Any], Dict[str, Any], Any, Dict[str, Any]], Any]] = None,
) -> Dict[str, Any]:
    """Run frozen `dj-base` L12 baseline metrics on ground-truth places (enabled via `--run-l12` on GPU lock)."""
    import datasets
    import metrics
    import run as dj_run
    from settings import load_registry
    from stations.pipeline import DejudderPipeline
    import torch

    dev = torch.device(device_str)
    manifest = manifest_override if manifest_override is not None else datasets.load_manifest()
    reg = load_registry()
    pipe = DejudderPipeline(registry=reg, cache=None, device=dev)

    mode_key = "quick" if mode == "smoke" else "full"
    cases = cases_override if cases_override is not None else datasets.resolve_test_cases(mode_key, manifest)
    src_factory = source_builder if source_builder is not None else dj_run._build_source_for_case
    source_pool: Dict[str, Any] = {}
    _, l12_sw = reg.resolve_preset("L12")

    l12_rows: List[Dict[str, Any]] = []
    try:
        for c in cases:
            grp = c["group"]
            spec = c["spec"]
            if grp not in ("races", "made_figures") and not (grp == "film_places" and spec.get("has_truth")):
                continue
            src = src_factory(c, manifest, dev, source_pool)
            cid = c["case_id"]
            k = int(c["pair_k"])
            s = float(c["s"])
            box = tuple(spec["crop"]) if (grp == "races" and spec.get("crop") is not None) else None

            out = pipe.run(src, k, s, switches=l12_sw, engine="dj_base", case_key=cid, film_hz=c["film_hz"])
            O_cpu = out.O.detach().cpu()
            C_cpu = out.C.detach().cpu()
            del out

            row: Dict[str, Any] = {"case_id": cid, "group": grp, "preset": "L12"}
            if grp == "made_figures":
                truth_y, truth_u, truth_labels = src.truth(k, s)
                sc_fig = metrics.score_made_figure(
                    O_cpu,
                    truth_y.detach().cpu(),
                    truth_labels.detach().cpu(),
                    o_uv=C_cpu,
                    t_uv=truth_u.detach().cpu() if truth_u is not None else None,
                )
                row.update(sc_fig)
                del truth_y, truth_u, truth_labels
            else:
                tr = src.truth(k, int(c["j"]))
                if tr is None:
                    del O_cpu, C_cpu
                    continue
                truth_y, truth_u = tr
                frame_k_y, frame_k_u = src.frame(k)[:2]
                frame_k1_y, frame_k1_u = src.frame(k + 1)[:2]
                dual_sc = metrics.score_picture_dual_ref(
                    O_cpu,
                    frame_k_y.detach().cpu(),
                    frame_k1_y.detach().cpu(),
                    truth_y.detach().cpu(),
                    s,
                    box=box,
                    o_uv=C_cpu,
                    frame_k_uv=frame_k_u.detach().cpu() if frame_k_u is not None else None,
                    frame_k1_uv=frame_k1_u.detach().cpu() if frame_k1_u is not None else None,
                    t_uv=truth_u.detach().cpu() if truth_u is not None else None,
                )
                row.update(dual_sc["nearest"])
                hk_sc = dual_sc["hold_k"]
                row["hold_k_removed_pct"] = hk_sc["removed_pct"]
                row["hold_k_damaged_pct"] = hk_sc["damaged_pct"]
                row["hold_k_small_pct"] = hk_sc["small_pct"]
                row["hold_k_held_pct"] = hk_sc["held_pct"]
                if "colour_removed_pct" in hk_sc:
                    row["hold_k_colour_removed_pct"] = hk_sc["colour_removed_pct"]
                    row["hold_k_colour_damaged_pct"] = hk_sc["colour_damaged_pct"]
                del truth_y, truth_u, frame_k_y, frame_k_u, frame_k1_y, frame_k1_u
            del O_cpu, C_cpu
            l12_rows.append(row)
            gc.collect()
            if dev.type == "cuda":
                torch.cuda.empty_cache()
    finally:
        source_pool.clear()
        del pipe
        gc.collect()
        if dev.type == "cuda":
            torch.cuda.empty_cache()
    return {"device": device_str, "mode": mode, "l12_ground_truth_rows": l12_rows}


def main() -> None:
    ap = argparse.ArgumentParser(description="Entry #39 Item 1 Focus+Face Group Evaluation Harness")
    ap.add_argument("--mode", choices=("smoke", "full"), default="smoke")
    ap.add_argument("--device", choices=("cpu", "cuda"), default="cpu")
    ap.add_argument("--run-l12", action="store_true", help="Also run dj-base L12 baseline on ground-truth places")
    ap.add_argument(
        "--allow-mask-fallback",
        action="store_true",
        help="Allow fallback center-half mask if a race T2_v5 mask is missing (default: fail closed)",
    )
    ap.add_argument("--out-prefix", default="focus_group", help="Output filename prefix under results/focus_group/")
    args = ap.parse_args()

    dev_str = _enforce_device_env(args.device)
    # Import pure-CPU blur_width_sheet & focus_face helpers BEFORE torch so blur_width_sheet's no-torch assertion holds cleanly:
    import blur_width_sheet as bws
    import focus_face_bridge as ffb
    import focus_face_sheet as ffs
    import torch
    if dev_str == "cpu":
        assert not torch.cuda.is_available() or os.environ.get("CUDA_VISIBLE_DEVICES") == "-1"
    device = torch.device(dev_str)

    import stations.blur_width as bw_mod
    import stations.focus_edge_switches as fes_mod
    import stations.fast_obj_switches as fos_mod

    rows: List[Dict[str, Any]] = []
    skipped_cases: List[Dict[str, Any]] = []
    sheet_rows: List[np.ndarray] = []
    sheet_w = 1784
    gap = 8
    pw = (sheet_w - 3 * gap) // 2  # 2 wide columns: Picture | Outlines coloured by 'in front'

    def _process_and_release_case(case: Dict[str, Any]) -> None:
        """Evaluate one case, render its downsampled sheet strip, and immediately free 4K frame buffers."""
        try:
            row, ov_np, sw_np = evaluate_single_case(
                case, bw_mod=bw_mod, fes_mod=fes_mod, fos_mod=fos_mod, device=device, torch_mod=torch
            )
            rows.append(row)
            print(
                f"  [{row['scene_kind']:23s}] {row['case_id']:28s}: "
                f"vote={row['vote_rate_pct']:5.1f}% right={str(row['right_rate_pct']):>6s}% "
                f"11c(+/-)={row['sharp_pixel_pos_px']}/{row['sharp_pixel_neg_px']} "
                f"rim={row['rim_median_half_width_px']:.2f}px face_w={row['face_whole']['mean_eff_weight']:.2f}"
            )
            h_c, w_c = case["y10"].shape
            ph = max(160, min(320, int(round(pw * h_c / float(w_c)))))
            p_pic = cv2.resize(case["bgr"], (pw, ph), interpolation=cv2.INTER_AREA)
            p_pic = _put_bar(
                p_pic,
                [
                    f"{row['case_id']} [{row['scene_kind']}] ({w_c}x{h_c})",
                    f"mask={row['mask_source']} | exp_front={row['expected_front_sign']:+d}",
                ],
            )
            p_out = _render_outline_front_panel(case["bgr"], case["mask_a"], ov_np, sw_np, pw, ph)
            p_out = _put_bar(
                p_out,
                [
                    "11b In-Front Outlines: GREEN=SideA (+1) | MAGENTA=SideB (-1) | CYAN=swamped | GRAY=silent",
                    f"vote={row['vote_rate_pct']:.1f}% | right={row['right_rate_pct']}% | 11c(+/-)={row['sharp_pixel_pos_px']}/{row['sharp_pixel_neg_px']} | rim={row['rim_median_half_width_px']:.2f}px",
                ],
            )
            strip = np.full((ph, sheet_w, 3), 18, dtype=np.uint8)
            strip[:, gap : gap + pw] = p_pic
            strip[:, 2 * gap + pw : 2 * gap + 2 * pw] = p_out
            sheet_rows.append(strip)
        finally:
            case.clear()
            gc.collect()
            if device.type == "cuda":
                torch.cuda.empty_cache()

    # Always include 4 synthetic Marshall 2x2 ground-truth cases (negative-control + 2x2 sign check)
    for syn_case in _build_synthetic_marshall_cases():
        _process_and_release_case(syn_case)

    # Load Entry #39 Item 2 10-place DOF manifest if present (streaming 1 frame at a time for 4 GB VRAM safety)
    dof_json = os.path.join(_THIS_DIR, "dof_10_places.json")
    _manifest, places_by_id = ffb.load_places_manifest()
    if os.path.isfile(dof_json):
        with open(dof_json, "r", encoding="utf-8") as fh:
            dof_manifest = json.load(fh)
        dof_list = list(dof_manifest["places"])
        if args.mode == "smoke":
            # Fast pure-CPU smoke subset: 1 sharp_over_blurred_room (O14), 1 blurred_front (B01),
            # keeping runtime under ~15s on CPU!
            keep_ids = {"O14", "B01"}
            dof_list = [p for p in dof_list if p["place_id"] in keep_ids]
        for pl in dof_list:
            pid = pl["place_id"]
            cat = pl["category"]
            face_boxes = []
            face_bin = None
            if pid in places_by_id:
                mp = places_by_id[pid]
                st_idx = int(pl["frame_idx"])
                y10, uv10 = ffb.read_native_yuv420_frame(mp, st_idx)
                bgr = ffb.yuv10_to_bgr8(y10, uv10, hdr=bool(mp.get("hdr", False)))
                y10 = y10.astype(np.float32)
                del uv10
                n_grid, _ = bws.compute_vpv_grain_split_N(y10)
                if int(mp["bits"]) == 8:
                    n_grid = np.maximum(n_grid, np.float32((4.0 ** 2) / 12.0))
                mot_xy, mot_trust, _ = bws.load_place_motion(mp, st_idx)
                fb_cand = os.path.join(_INPUTS_DIR, "face_masks", pid, f"frame_{st_idx:04d}.bin")
                if os.path.isfile(fb_cand):
                    face_bin = fb_cand
                    with open(fb_cand, "rb") as fh_f:
                        frec = ffb.unpack_face_mask_bin(fh_f.read(), int(mp["width"]), int(mp["height"]))
                    face_boxes = [
                        (float(b["x0"]), float(b["y0"]), float(b["x1"]), float(b["y1"]), float(b["score"]))
                        for b in frec["boxes"]
                    ]
            else:
                bgr, skip_reason = _read_video_frame_checked(str(pl["path"]), int(pl["frame_idx"]), pid)
                if bgr is None:
                    skipped_cases.append({"case_id": pid, "scene_kind": cat, "reason": skip_reason})
                    continue
                cb = pl["geometry"]["crop_box"]
                if cb[3] < bgr.shape[0]:
                    bgr = bgr[cb[1] : cb[1] + cb[3], cb[0] : cb[0] + cb[2]].copy()
                b_c, g_c, r_c = (
                    bgr[:, :, 0].astype(np.float32),
                    bgr[:, :, 1].astype(np.float32),
                    bgr[:, :, 2].astype(np.float32),
                )
                y10 = (
                    np.clip(np.rint(16.0 + (219.0 / 255.0) * (0.2126 * r_c + 0.7152 * g_c + 0.0722 * b_c)), 0, 255)
                    * 4.0
                ).astype(np.float32)
                n_grid, _ = bws.compute_vpv_grain_split_N(y10)
                n_grid = np.maximum(n_grid, np.float32((4.0 ** 2) / 12.0))
                mot_xy, mot_trust = None, None
            ma, mb, exp_s, msrc, m_fb, m_fb_reason = _derive_fg_bg_masks_with_diag(pl, y10, bgr, face_boxes)
            _process_and_release_case(
                {
                    "case_id": pid,
                    "scene_kind": cat,
                    "y10": y10,
                    "bgr": bgr,
                    "grain_var_N": n_grid,
                    "mask_a": ma,
                    "mask_b": mb,
                    "mask_source": msrc,
                    "mask_fallback": m_fb,
                    "mask_fallback_reason": m_fb_reason,
                    "motion_xy": mot_xy,
                    "motion_trust": mot_trust,
                    "expected_front_sign": exp_s,
                    "face_bin": face_bin,
                    "note": pl.get("description", "")[:64],
                }
            )
            del y10, bgr, n_grid, ma, mb, mot_xy, mot_trust

    # In full mode also include races (Jockey_247, ReadySetGo_362) and dark (B18, B17) from focus_face_places.json
    if args.mode == "full":
        extra_specs = [
            ("Jockey_247", "races", +1),
            ("ReadySetGo_362", "races", +1),
            ("B18", "dark", 0),
            ("B17", "dark", 0),
        ]
        for pid, skind, exp_s in extra_specs:
            if pid not in places_by_id:
                reason = f"missing_from_places_manifest:{pid}"
                msg = f"WARNING: Extra place {pid!r} ({skind}) not found in places manifest; skipping case"
                warnings.warn(msg, UserWarning, stacklevel=2)
                print(msg, file=sys.stderr)
                skipped_cases.append({"case_id": pid, "scene_kind": skind, "reason": reason})
                continue
            mp = places_by_id[pid]
            st_idx = int(mp["sheet_frame_idx"])
            y10, uv10 = ffb.read_native_yuv420_frame(mp, st_idx)
            bgr = ffb.yuv10_to_bgr8(y10, uv10, hdr=bool(mp.get("hdr", False)))
            y10 = y10.astype(np.float32)
            del uv10
            n_grid, _ = bws.compute_vpv_grain_split_N(y10)
            if int(mp["bits"]) == 8:
                n_grid = np.maximum(n_grid, np.float32((4.0 ** 2) / 12.0))
            mot_xy, mot_trust, _ = bws.load_place_motion(mp, st_idx)
            h, w = y10.shape
            if skind == "races":
                ma, msrc, m_fb, m_fb_reason = load_t2_fg_mask(
                    mp,
                    st_idx,
                    h,
                    w,
                    allow_fallback=bool(args.allow_mask_fallback),
                )
            else:
                ma = np.zeros((h, w), dtype=bool)
                ma[h // 4 : (3 * h) // 4, w // 4 : (3 * w) // 4] = True
                msrc = "center_half_mask"
                m_fb = True
                m_fb_reason = "no_t2_mask_for_dark_scene_using_center_half"
                msg = f"WARNING: {m_fb_reason} (place={pid}, frame_idx={st_idx})"
                warnings.warn(msg, UserWarning, stacklevel=2)
                print(msg, file=sys.stderr)
            _process_and_release_case(
                {
                    "case_id": pid,
                    "scene_kind": skind,
                    "y10": y10,
                    "bgr": bgr,
                    "grain_var_N": n_grid,
                    "mask_a": ma,
                    "mask_b": ~ma,
                    "mask_source": msrc,
                    "mask_fallback": m_fb,
                    "mask_fallback_reason": m_fb_reason,
                    "motion_xy": mot_xy,
                    "motion_trust": mot_trust,
                    "expected_front_sign": exp_s,
                    "face_bin": os.path.join(_INPUTS_DIR, "face_masks", pid, f"frame_{st_idx:04d}.bin"),
                    "note": skind,
                }
            )
            del y10, bgr, n_grid, ma, mot_xy, mot_trust

    # Aggregate summary by scene kind
    by_kind: Dict[str, Dict[str, Any]] = {}
    for r in rows:
        k = r["scene_kind"]
        acc = by_kind.setdefault(k, {"cases": 0, "outline_px": 0, "voted_px": 0, "right_px": 0, "evaluated_voted_px": 0})
        acc["cases"] += 1
        acc["outline_px"] += r["outline_px"]
        acc["voted_px"] += r["voted_px"]
        if r["right_px"] is not None:
            acc["right_px"] += r["right_px"]
            acc["evaluated_voted_px"] += r["voted_px"]
    summary_by_kind = []
    for k, acc in by_kind.items():
        summary_by_kind.append(
            {
                "scene_kind": k,
                "cases": acc["cases"],
                "vote_rate_pct": round(100.0 * acc["voted_px"] / float(max(1, acc["outline_px"])), 2),
                "right_rate_pct": (
                    round(100.0 * acc["right_px"] / float(acc["evaluated_voted_px"]), 2)
                    if acc["evaluated_voted_px"] > 0 else None
                ),
            }
        )

    # Save contact sheet (<= 1800 px)
    hdr = np.full((42, sheet_w, 3), 14, dtype=np.uint8)
    cv2.putText(
        hdr,
        f"Entry #39 Item 1 Focus+Face Edge-Only Harness ({args.mode}, {dev_str}) — Outlines Coloured by Side Called 'In Front'",
        (12, 26),
        cv2.FONT_HERSHEY_SIMPLEX,
        0.56,
        (245, 245, 245),
        1,
        cv2.LINE_AA,
    )
    sep = np.full((gap, sheet_w, 3), 18, dtype=np.uint8)
    parts = [hdr]
    for sr in sheet_rows:
        parts.append(sep)
        parts.append(sr)
    parts.append(sep)
    sheet = np.vstack(parts)
    sheet_png = os.path.join(_THIS_DIR, f"{args.out_prefix}_outlines_sheet.png")
    cv2.imwrite(sheet_png, sheet)
    assert sheet.shape[1] <= 1800

    # Save Markdown + CSV + JSON tables
    md_lines = [
        f"# Focus Group Edge-Only Evaluation (`{args.mode}`, `{dev_str}`)",
        "",
        "## Summary by Scene Kind (`11b edge_blur_order`)",
        "",
        "| Scene Kind | Cases | `11b` Votes (%) | `11b` Right (%) |",
        "|---|---:|---:|---:|",
    ]
    for sk in summary_by_kind:
        rp = f"{sk['right_rate_pct']:.2f}%" if sk["right_rate_pct"] is not None else "n/a (abstain)"
        md_lines.append(f"| `{sk['scene_kind']}` | {sk['cases']} | {sk['vote_rate_pct']:.2f}% | {rp} |")
    md_lines += [
        "",
        "## Per-Place Breakdown (`11b`, `11c`, `rim_ramp`, `9 face_whole`)",
        "",
        "| Case | Scene Kind | Votes (%) | Right (%) | `11c` (+ / -) | `rim` med (px) | `face_whole` wt |",
        "|---|---|---:|---:|---|---:|---:|",
    ]
    for r in rows:
        rp = f"{r['right_rate_pct']:.2f}%" if r["right_rate_pct"] is not None else "n/a"
        md_lines.append(
            f"| `{r['case_id']}` | `{r['scene_kind']}` | {r['vote_rate_pct']:.2f}% | {rp} | "
            f"{r['sharp_pixel_pos_px']} / {r['sharp_pixel_neg_px']} | {r['rim_median_half_width_px']:.2f} | "
            f"{r['face_whole']['mean_eff_weight']:.2f} |"
        )
    md_path = os.path.join(_THIS_DIR, f"{args.out_prefix}_11b_table.md")
    with open(md_path, "w", encoding="utf-8") as fh:
        fh.write("\n".join(md_lines) + "\n")

    csv_path = os.path.join(_THIS_DIR, f"{args.out_prefix}_11b_table.csv")
    fieldnames = [
        "case_id", "scene_kind", "mask_source", "expected_front_sign",
        "outline_px", "voted_px", "vote_rate_pct", "right_px", "wrong_px", "right_rate_pct",
        "sharp_pixel_pos_px", "sharp_pixel_neg_px", "rim_median_half_width_px",
    ]
    with open(csv_path, "w", encoding="utf-8", newline="") as fh:
        w_csv = csv.DictWriter(fh, fieldnames=fieldnames)
        w_csv.writeheader()
        for r in rows:
            w_csv.writerow({k: r[k] for k in fieldnames})

    gc.collect()
    if device.type == "cuda":
        torch.cuda.empty_cache()

    l12_out = run_l12_ground_truth_hook(dev_str, args.mode) if args.run_l12 else None
    l12_files: Optional[Dict[str, str]] = None
    if l12_out is not None:
        l12_files = write_l12_comparison_artifacts(_THIS_DIR, args.out_prefix, l12_out, rows, summary_by_kind)

    mask_fallbacks = [
        {
            "case_id": r["case_id"],
            "scene_kind": r["scene_kind"],
            "mask_source": r["mask_source"],
            "reason": r["mask_fallback_reason"],
        }
        for r in rows
        if r.get("mask_fallback")
    ]
    json_path = os.path.join(_THIS_DIR, f"{args.out_prefix}_11b_table.json")
    with open(json_path, "w", encoding="utf-8") as fh:
        json.dump(
            {
                "mode": args.mode,
                "device": dev_str,
                "sheet_png": sheet_png,
                "sheet_shape": list(sheet.shape),
                "summary_by_kind": summary_by_kind,
                "mask_fallbacks": mask_fallbacks,
                "skipped_cases": skipped_cases,
                "rows": rows,
                "l12_comparison": l12_out,
                "l12_comparison_files": l12_files,
            },
            fh,
            indent=2,
        )
    print(f"Saved {md_path}, {csv_path}, {json_path}, and {sheet_png} ({sheet.shape[1]}x{sheet.shape[0]})")


if __name__ == "__main__":
    main()
