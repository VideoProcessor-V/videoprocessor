"""focus_face_hook.py: Station 3 connection for `face_whole`, `edge_blur_order`, and `sharp_pixel` (Change Log #47).

ONLY connecting: the three existing units stay completely untouched:
  - `run_face_whole`      in `stations/fast_obj_switches.py`
  - `run_edge_blur_order` in `stations/focus_edge_switches.py`
  - `run_sharp_pixel`     in `stations/focus_edge_switches.py`
  - `compute_blur_width`  in `stations/blur_width.py`

Invariants enforced here:
  1. Never mutates cached `OwnerData` (`P`, `P.q`, `P.D`, `P.va`, `P.vb`) or baseline `T` in place;
     all modifications operate strictly on fresh copies.
  2. `compute_blur_width` runs ONCE per film frame `(source, base_frame, unit_version, motion_source)`
     on full-res luma with the thing's own motion and VP-V `GrainSplit` v5 `grain_var_N`, cached
     atomically on disk and in a small CPU RAM LRU.
  3. Face masks read from `inputs/face_masks/<place>/frame_<NNNN>.bin` (aligned through exact
     `FilmPlaceSource` 2x + crop/pad geometry when applicable). Missing file = `"absent"`, counted
     and printed visibly, NEVER substituted with an empty mask. Existing file with 0 faces is a
     valid `"present_no_faces"` answer.
  4. `edge_blur_order` pools votes over the WHOLE outline of each connected piece of `d > T` (one
     answer per piece), NEVER overrules decided motion order (`abs(q) >= 0.3`, counting conflicts
     as `"disagrees"`), and decides ONLY where `abs(q) < 0.3`.
  5. `sharp_pixel` runs after final cut on `fg4_pre_pull` ONLY, strictly inside the 8-px outline
     strip, passing `edge_blur_order`'s pooled answer as `order_vote` when enabled; ZERO change
     outside the strip and ZERO change to `fg`, motion, or order.
"""
from __future__ import annotations

from collections import OrderedDict
import csv
import hashlib
import math
import os
import pickle
import sys
import threading
import warnings
from typing import Any, Dict, List, Optional, Sequence, Tuple

import cv2
import numpy as np
import torch
import torch.nn.functional as Fn

import ops
from contracts import FrameCutState, MotionInOutput
from stations.blur_width import BlurWidthResult, TD_CELL_PX, compute_blur_width
from stations.fast_obj_switches import (
    FACE_MASK_CELL_PX,
    FaceMaskRecord,
    K_MIN_CONFIDENCE_FLOOR,
    load_kfacemask,
    run_face_whole,
)
from stations.focus_edge_switches import (
    EDGE_ORDER_AMBIGUITY_MARGIN,
    OUTLINE_TILE_PX,
    OutlinePointMeasurements,
    SilenceReason,
    aggregate_outline_votes_by_piece,
    measure_outline_points,
    run_edge_blur_order,
    run_edge_blur_order_multipiece,
    run_sharp_pixel,
)

# Exact Station 7 / own_plain.D0["lev"] decided-order threshold (0.3).
ORDER_DECIDED_LEV: float = float(ops.OWN_PLAIN_D0["lev"])

_THIS_DIR = os.path.dirname(os.path.abspath(__file__))
_DJ_ROOT = os.path.abspath(os.path.join(_THIS_DIR, ".."))
_DEFAULT_FACE_MASKS_DIR = os.path.join(_DJ_ROOT, "inputs", "face_masks")
_DEFAULT_BLUR_CACHE_DIR = os.path.join(_DJ_ROOT, "cache_blur_width")
_BLUR_CACHE_FORMAT_VERSION = 1


def _compute_blur_width_unit_version() -> str:
    """Deterministic SHA-256 prefix of `stations/blur_width.py` for disk-cache versioning."""
    bw_path = os.path.join(_THIS_DIR, "blur_width.py")
    h = hashlib.sha256()
    h.update(f"bw_cache_v{_BLUR_CACHE_FORMAT_VERSION}:".encode("utf-8"))
    with open(bw_path, "rb") as fh:
        h.update(fh.read())
    return h.hexdigest()[:16]


BLUR_WIDTH_UNIT_VERSION: str = _compute_blur_width_unit_version()

# Small CPU-only LRU cache for per-frame BlurWidthResult + grain_var_N + covered 16-px tile mask (never pins GPU VRAM).
_BLUR_RAM_CACHE: "OrderedDict[str, Tuple[BlurWidthResult, np.ndarray, Optional[np.ndarray]]]" = OrderedDict()
_BLUR_RAM_MAX: int = 16
_BLUR_CACHE_LOCK = threading.Lock()

# Visible absence tracking for face masks (Rule 4 + Change Log #47 Section 1).
_FACE_ABSENT_LOGGED: set = set()
_FACE_ABSENT_TOTAL: int = 0


def reset_focus_face_runtime_state() -> None:
    """Clear in-memory blur LRU and absence counters (useful in deterministic unit tests)."""
    global _FACE_ABSENT_TOTAL
    with _BLUR_CACHE_LOCK:
        _BLUR_RAM_CACHE.clear()
        _FACE_ABSENT_LOGGED.clear()
        _FACE_ABSENT_TOTAL = 0


def get_face_absent_total() -> int:
    return int(_FACE_ABSENT_TOTAL)


# ==============================================================================
# Exact VP-V GrainSplit v5 Block Grain Variance N (10-bit codes^2)
# Matches `inputs/blur_width_sheet.py:compute_vpv_grain_split_N` bit-for-bit
# without triggering blur_width_sheet's top-level no-torch assertion.
# ==============================================================================
def _focus_block_size_for(height: int) -> int:
    if height <= 0:
        return 16
    e = math.floor(math.log2(float(height) / 1080.0) + 0.5)
    shift = int(e)
    b = (16 << min(shift, 2)) if shift >= 0 else (16 >> min(-shift, 1))
    return max(8, min(64, b))


def _band_taps(sigma: float, factor: float = 3.0, min_one: bool = True, eps: float = 0.0) -> np.ndarray:
    r = int(math.ceil(factor * sigma - eps))
    if min_one:
        r = max(1, r)
    i = np.arange(-r, r + 1, dtype=np.float64)
    w = np.exp(-0.5 * (i * i) / (sigma * sigma))
    return w / w.sum()


def _v3_half(y: np.ndarray) -> np.ndarray:
    h, w = y.shape
    hh = (h + 1) // 2
    hw = (w + 1) // 2
    x0 = np.arange(hw) * 2
    x1 = np.minimum(x0 + 1, w - 1)
    y0 = np.arange(hh) * 2
    y1 = np.minimum(y0 + 1, h - 1)
    return 0.25 * (
        y[np.ix_(y0, x0)] + y[np.ix_(y0, x1)] + y[np.ix_(y1, x0)] + y[np.ix_(y1, x1)]
    )


def _v3_low_at(h_plane: np.ndarray, out_h: int, out_w: int) -> np.ndarray:
    hh, hw = h_plane.shape
    hx = (np.arange(out_w, dtype=np.float64) + 0.5) * 0.5 - 0.5
    hy = (np.arange(out_h, dtype=np.float64) + 0.5) * 0.5 - 0.5
    i0 = np.floor(hx).astype(np.int64)
    j0 = np.floor(hy).astype(np.int64)
    fx = (hx - i0)[None, :]
    fy = (hy - j0)[:, None]
    i0c = np.clip(i0, 0, hw - 1)
    i1c = np.clip(i0 + 1, 0, hw - 1)
    j0c = np.clip(j0, 0, hh - 1)
    j1c = np.clip(j0 + 1, 0, hh - 1)
    a = h_plane[np.ix_(j0c, i0c)]
    b = h_plane[np.ix_(j0c, i1c)]
    c = h_plane[np.ix_(j1c, i0c)]
    d = h_plane[np.ix_(j1c, i1c)]
    top = a + (b - a) * fx
    bot = c + (d - c) * fx
    return top + (bot - top) * fy


def compute_vpv_grain_split_N(y10: np.ndarray) -> Tuple[np.ndarray, int]:
    """Exact pure-CPU mirror of VP-V GrainSplit::Compute v5 block grain variance N (10-bit codes^2)."""
    y = y10.astype(np.float64, copy=False)
    h, w = y.shape
    b_px = _focus_block_size_for(h)
    scale = b_px / 16.0
    bw_n = (w + b_px - 1) // b_px
    bh_n = (h + b_px - 1) // b_px

    sigma_base = 2.5 * scale
    half_sigma = math.sqrt(max(sigma_base * sigma_base - 0.25, 0.0)) * 0.5
    k_base = _band_taps(half_sigma, factor=3.5, min_one=True, eps=1e-9)
    yh = _v3_half(y)
    gbh = cv2.sepFilter2D(yh, cv2.CV_64F, k_base, k_base, borderType=cv2.BORDER_REPLICATE)
    base = _v3_low_at(gbh, h, w)
    d_sq = (y - base) ** 2

    quiet = np.zeros((bh_n, bw_n), dtype=np.float64)
    sb = b_px // 4
    fh_blk = h // b_px
    fw_blk = w // b_px
    if fh_blk > 0 and fw_blk > 0:
        sub = d_sq[: fh_blk * b_px, : fw_blk * b_px].reshape(fh_blk, 4, sb, fw_blk, 4, sb)
        sub_means = sub.mean(axis=(2, 5)).transpose(0, 2, 1, 3).reshape(fh_blk, fw_blk, 16)
        part = np.partition(sub_means, 3, axis=-1)[..., :4]
        quiet[:fh_blk, :fw_blk] = 2.2 * part.mean(axis=-1)
    for by in range(bh_n):
        for bx in range(bw_n):
            if by < fh_blk and bx < fw_blk:
                continue
            vals = []
            for sj in range(4):
                y0 = by * b_px + sj * b_px // 4
                y1 = min(h, by * b_px + (sj + 1) * b_px // 4)
                if y1 <= y0:
                    continue
                for si in range(4):
                    x0 = bx * b_px + si * b_px // 4
                    x1 = min(w, bx * b_px + (si + 1) * b_px // 4)
                    if x1 <= x0:
                        continue
                    vals.append(float(d_sq[y0:y1, x0:x1].mean()))
            vals.sort()
            n_q = min(len(vals), 4)
            quiet[by, bx] = (2.2 * sum(vals[:n_q]) / n_q) if n_q > 0 else 0.0

    n_var = cv2.erode(quiet, np.ones((5, 5), dtype=np.uint8), borderType=cv2.BORDER_REPLICATE)

    cx = np.minimum(np.arange(bw_n) * b_px + b_px // 2, w - 1)
    cy = np.minimum(np.arange(bh_n) * b_px + b_px // 2, h - 1)
    block_luma = base[np.ix_(cy, cx)]

    level_bins = 8
    bins = np.clip(np.floor(block_luma * level_bins / 1024.0).astype(np.int64), 0, level_bins - 1)
    k_base_key = 968
    k_keys = 160
    zero_floor = 1.0 / 12.0

    level = np.zeros(level_bins, dtype=np.float64)
    valid = np.zeros(level_bins, dtype=bool)
    q_flat = quiet.ravel()
    b_flat = bins.ravel()
    for j in range(level_bins):
        sel = b_flat == j
        qv = q_flat[sel]
        if j == 0 or j == level_bins - 1:
            qv = qv[qv > zero_floor]
        if qv.size < 8:
            continue
        valid[j] = True
        qf = np.maximum(qv, 1.0 / 64.0).astype(np.float32)
        u32 = qf.view(np.uint32)
        keys = np.clip((u32 >> 20).astype(np.int64) - k_base_key, 0, k_keys - 1)
        keys.sort()
        r_idx = max(1, (10 * keys.size + 99) // 100) - 1
        key_val = int(keys[r_idx])
        mid_u32 = np.uint32(((key_val + k_base_key) << 20) | (1 << 19))
        level[j] = float(np.array([mid_u32], dtype=np.uint32).view(np.float32)[0])

    if np.any(valid):
        pos = block_luma * level_bins / 1024.0 - 0.5
        valid_js = np.where(valid)[0]
        cap = np.interp(pos, valid_js.astype(np.float64), level[valid_js])
        n_var = np.minimum(n_var, cap)

    return n_var.astype(np.float32), b_px


# ==============================================================================
# Source Introspection Helpers (Zero Clip Names / Zero Hardcoded Sizes)
# ==============================================================================
def _unwrap_source_frame(eff_source: Any, frame_idx: int) -> Tuple[Any, int, bool]:
    base_src = getattr(eff_source, "base", eff_source)
    base_idx = int(eff_source.map_frame(frame_idx)) if hasattr(eff_source, "map_frame") else int(frame_idx)
    mirrored = bool(getattr(eff_source, "mirrored", False))
    return base_src, base_idx, mirrored


def _source_bits(base_src: Any) -> int:
    if hasattr(base_src, "bits"):
        return int(base_src.bits)
    clip_info = getattr(base_src, "_clip", None)
    if isinstance(clip_info, dict) and clip_info.get("y4m"):
        return 8
    return 10


def _source_frame_step(base_src: Any) -> int:
    if hasattr(base_src, "spacing"):
        return max(1, int(base_src.spacing))
    if hasattr(base_src, "mode"):
        return max(1, int(base_src.mode))
    return 1


def _detect_dark_bar_half(Y4: torch.Tensor) -> torch.Tensor:
    """Exact same dark-border bar mask as station3_things_order._round0_cut (read-only helper)."""
    Yh = Fn.avg_pool2d(Y4[None, None], 2)[0, 0]
    dark = lambda z: (z.amax(-1) - z.amin(-1) < 16) & (z.mean(-1) < 96)
    run_cum = lambda q: torch.cummin(q.int(), 0).values.bool()
    r_ = dark(Yh)
    c_ = dark(Yh.T)
    r_ = run_cum(r_) | run_cum(r_.flip(0)).flip(0)
    c_ = run_cum(c_) | run_cum(c_.flip(0)).flip(0)
    bar = r_[:, None] | c_[None]
    return bar if float(bar.float().mean()) < 0.6 else (bar & False)


def _expand_2d_grid_nearest(grid: np.ndarray, h: int, w: int, block_px: Optional[int] = None) -> np.ndarray:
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


def _grain_var_to_sigma_tensor(
    grain_var_N: np.ndarray,
    h4: int,
    w4: int,
    block_px: Optional[int],
    device: torch.device,
) -> torch.Tensor:
    gv = np.asarray(grain_var_N, dtype=np.float32)
    fin = np.isfinite(gv) & (gv >= np.float32(0.0))
    if not bool(np.all(fin)):
        fill_sig = float(np.median(np.sqrt(gv[fin]))) if bool(np.any(fin)) else 2.0
        sig_raw = np.where(fin, np.sqrt(np.where(fin, gv, np.float32(0.0))), np.float32(fill_sig)).astype(np.float32)
    else:
        sig_raw = np.sqrt(gv).astype(np.float32)
    if sig_raw.ndim == 0:
        sig_2d = np.full((h4, w4), float(sig_raw), dtype=np.float32)
    else:
        sig_2d = np.ascontiguousarray(_expand_2d_grid_nearest(sig_raw, h4, w4, block_px=block_px), dtype=np.float32)
    return torch.from_numpy(sig_2d).to(device)


def _full_motion_from_owner(
    P: ops.OwnerData,
    base_src: Any,
    h4: int,
    w4: int,
) -> Tuple[np.ndarray, Optional[np.ndarray]]:
    """Build full-res velocity `motion_xy` (2, H4, W4) in full-px/stored-frame from `P.va` & `P.vb`."""
    va = P.va.detach().cpu().numpy().astype(np.float32)
    vb = P.vb.detach().cpu().numpy().astype(np.float32)
    step = _source_frame_step(base_src)
    scale = np.float32(2.0 / float(step))

    fa = np.isfinite(va[0]) & np.isfinite(va[1])
    fb = np.isfinite(vb[0]) & np.isfinite(vb[1])
    both = fa & fb
    only_a = fa & (~fb)
    only_b = (~fa) & fb

    v_half = np.full_like(va, np.nan, dtype=np.float32)
    v_half[:, both] = np.float32(0.5) * (va[:, both] - vb[:, both]) * scale
    v_half[:, only_a] = va[:, only_a] * scale
    v_half[:, only_b] = -vb[:, only_b] * scale

    # Normalized bilinear upsample preserving NaN on invalid cells
    fin = np.isfinite(v_half[0]) & np.isfinite(v_half[1])
    if (v_half.shape[1], v_half.shape[2]) == (h4, w4):
        v_full = v_half
    elif bool(np.all(fin)):
        vx_f = cv2.resize(v_half[0], (w4, h4), interpolation=cv2.INTER_LINEAR)
        vy_f = cv2.resize(v_half[1], (w4, h4), interpolation=cv2.INTER_LINEAR)
        v_full = np.ascontiguousarray(np.stack([vx_f, vy_f], axis=0), dtype=np.float32)
    else:
        fin_f = fin.astype(np.float32)
        den = cv2.resize(fin_f, (w4, h4), interpolation=cv2.INTER_LINEAR)
        vx_n = cv2.resize(np.where(fin, v_half[0], np.float32(0.0)), (w4, h4), interpolation=cv2.INTER_LINEAR)
        vy_n = cv2.resize(np.where(fin, v_half[1], np.float32(0.0)), (w4, h4), interpolation=cv2.INTER_LINEAR)
        near_ok = cv2.resize(fin.astype(np.uint8), (w4, h4), interpolation=cv2.INTER_NEAREST) > 0
        ok = near_ok & (den > np.float32(1e-6))
        sden = np.maximum(den, np.float32(1e-6))
        v_full = np.ascontiguousarray(
            np.stack([np.where(ok, vx_n / sden, np.nan), np.where(ok, vy_n / sden, np.nan)], axis=0),
            dtype=np.float32,
        )

    motion_trust: Optional[np.ndarray] = None
    unconf = getattr(P, "unconfirmed", None)
    if torch.is_tensor(unconf):
        ok_h = (~unconf.detach().cpu().numpy().astype(bool))
        motion_trust = (cv2.resize(ok_h.astype(np.uint8), (w4, h4), interpolation=cv2.INTER_NEAREST) > 0).astype(np.float32)
    return v_full, motion_trust


def _full_bg_motion_from_wa(
    wa: torch.Tensor,
    wb: torch.Tensor,
    base_src: Any,
    h4: int,
    w4: int,
    device: torch.device,
) -> torch.Tensor:
    """Full-res background velocity (2, H4, W4) in full-px/stored-frame from half-res (wa, wb)."""
    step = _source_frame_step(base_src)
    scale = 2.0 / float(step)
    v_h = 0.5 * (wa.float() - wb.float()) * scale
    if v_h.shape[-2:] == (h4, w4):
        return v_h.to(device)
    return Fn.interpolate(v_h.unsqueeze(0), size=(h4, w4), mode="bilinear", align_corners=False)[0].to(device)


# ==============================================================================
# Per-Frame `compute_blur_width` Disk + RAM Cache
# Keyed strictly by (frame, unit_version, motion_source) (+ payload hash for in-memory sources)
# ==============================================================================
def _blur_cache_dir(cache_dir: Optional[str] = None) -> str:
    if cache_dir:
        return cache_dir
    env_d = os.environ.get("DJ_BLUR_CACHE_DIR", "").strip()
    return env_d if env_d else _DEFAULT_BLUR_CACHE_DIR


def _blur_cache_key(
    base_src: Any,
    base_idx: int,
    mirrored: bool,
    motion_in: MotionInOutput,
    y10_np: np.ndarray,
    v_full_np: np.ndarray,
) -> Tuple[str, bool]:
    """Return `(cache_key_str, use_disk)` for one film frame's blur-width product."""
    src_id = str(getattr(base_src, "source_id", "unknown"))
    opt4_tag = f"opt4_{motion_in.opt4_scale:g}" if motion_in.opt4_active else "noopt4"
    h4, w4 = int(y10_np.shape[0]), int(y10_np.shape[1])
    file_backed = hasattr(base_src, "input_files_for_stage") or hasattr(base_src, "kind")
    if file_backed:
        raw_key = (
            f"{src_id}|f{int(base_idx)}|m{int(mirrored)}|"
            f"u{BLUR_WIDTH_UNIT_VERSION}|ms_{motion_in.motion_source}|{opt4_tag}|{h4}x{w4}"
        )
        digest = hashlib.sha256(raw_key.encode("utf-8")).hexdigest()[:20]
        safe_src = "".join(c if (c.isalnum() or c in "-_") else "_" for c in src_id)[:48]
        return f"{safe_src}_f{int(base_idx)}_m{int(mirrored)}_{digest}", True

    # In-memory SyntheticSource: include exact pixel + motion bytes hash so unit tests never collide.
    h = hashlib.blake2b(digest_size=16)
    h.update(f"{src_id}|f{int(base_idx)}|m{int(mirrored)}|u{BLUR_WIDTH_UNIT_VERSION}|{motion_in.motion_source}|{opt4_tag}|".encode("utf-8"))
    h.update(np.ascontiguousarray(y10_np, dtype=np.float32).tobytes())
    h.update(np.ascontiguousarray(v_full_np, dtype=np.float32).tobytes())
    return f"mem_{h.hexdigest()}", False


def _mask_to_tile_grid(mask_4k: np.ndarray, cell_px: int = TD_CELL_PX) -> np.ndarray:
    """Convert a 2D boolean full-res mask `(H4, W4)` into a `(ceil(H4/cell_px), ceil(W4/cell_px))` bool tile grid."""
    h4, w4 = mask_4k.shape
    ch = (h4 + cell_px - 1) // cell_px
    cw = (w4 + cell_px - 1) // cell_px
    ph, pw = ch * cell_px, cw * cell_px
    m_pad = mask_4k if (ph == h4 and pw == w4) else np.pad(mask_4k, ((0, ph - h4), (0, pw - w4)), mode="constant", constant_values=False)
    return m_pad.reshape(ch, cell_px, cw, cell_px).any(axis=(1, 3))


def _outline_needed_band_mask(outline_4k: np.ndarray, h4: int, w4: int) -> np.ndarray:
    """Dilate 1-px outlines strictly to the needed 16-px tile neighborhood for `blur_width` side sampling.

    Covers the outline tile itself PLUS `step_primary = 16 px` side-stepping and local `r_pool = block_px`
    neighborhood (`2` tiles = 32 px at <=1080p, `3` tiles = 48 px at 4K) while leaving distant regions untouched.
    """
    tgrid = _mask_to_tile_grid(outline_4k, TD_CELL_PX)
    if not np.any(tgrid):
        return np.zeros((h4, w4), dtype=bool)
    b_px = _focus_block_size_for(h4)
    # Cover outline tile + side-step (16 px) + local r_pool (block_px) + blur_width 3x3 cell halo (16 px)
    pad_t = max(3, (OUTLINE_TILE_PX + max(OUTLINE_TILE_PX, b_px) + 2 * TD_CELL_PX - 1) // TD_CELL_PX)
    k_t = 2 * pad_t + 1
    t_dil = cv2.dilate(tgrid.astype(np.uint8), np.ones((k_t, k_t), dtype=np.uint8)) > 0
    return np.repeat(np.repeat(t_dil, TD_CELL_PX, axis=0), TD_CELL_PX, axis=1)[:h4, :w4]


def get_or_compute_blur_width(
    eff_source: Any,
    frame_idx: int,
    P: ops.OwnerData,
    motion_in: MotionInOutput,
    *,
    active_mask: Optional[np.ndarray] = None,
    cache_dir: Optional[str] = None,
    allow_disk: bool = True,
) -> Tuple[BlurWidthResult, np.ndarray, str]:
    """Return `(BlurWidthResult, grain_var_N, cache_status)` for effective frame `frame_idx`.

    When `active_mask` (2D bool `(H4, W4)`) is supplied, computes `compute_blur_width` strictly
    on the needed 16-px outline tiles (Change Log #52 #3) instead of the whole picture.
    Subset-aware RAM cache returns `"ram_hit"` whenever a cached frame product already covers
    every tile required by `active_mask` (or is full-frame).
    `cache_status` is one of `"ram_hit"`, `"disk_hit"`, `"computed"`.
    """
    base_src, base_idx, mirrored = _unwrap_source_frame(eff_source, frame_idx)
    Y4_t = eff_source.frame(frame_idx)[0]
    y10_np = np.ascontiguousarray(Y4_t.detach().cpu().numpy(), dtype=np.float32)
    h4, w4 = int(y10_np.shape[0]), int(y10_np.shape[1])
    v_full_np, mot_trust_np = _full_motion_from_owner(P, base_src, h4, w4)

    req_tiles: Optional[np.ndarray] = None
    eff_active_mask: Optional[np.ndarray] = None
    if active_mask is not None:
        eff_active_mask = np.asarray(active_mask, dtype=bool)
        if eff_active_mask.shape != (h4, w4):
            raise ValueError(f"active_mask shape {eff_active_mask.shape} != frame shape {(h4, w4)}")
        req_tiles = _mask_to_tile_grid(eff_active_mask, TD_CELL_PX)
        if bool(np.all(req_tiles)):
            # Full coverage requested: treat identically to full-frame so subsequent callers hit cleanly
            req_tiles = None
            eff_active_mask = None

    ckey, file_backed = _blur_cache_key(base_src, base_idx, mirrored, motion_in, y10_np, v_full_np)
    use_disk = bool(allow_disk and file_backed)

    with _BLUR_CACHE_LOCK:
        hit = _BLUR_RAM_CACHE.get(ckey)
        if hit is not None:
            bw_hit, ng_hit, cov_tiles = hit
            covers_req = (cov_tiles is None) or (req_tiles is not None and not bool(np.any(req_tiles & (~cov_tiles))))
            if covers_req:
                _BLUR_RAM_CACHE.move_to_end(ckey)
                return bw_hit, ng_hit, "ram_hit"

    cdir = _blur_cache_dir(cache_dir)
    tile_tag = ""
    if req_tiles is not None:
        th = hashlib.blake2b(np.packbits(req_tiles.ravel()).tobytes(), digest_size=8).hexdigest()
        tile_tag = f"_t{th}"
    # Prefer full-frame disk cache if already present, otherwise tile-specific disk cache
    cand_paths = [os.path.join(cdir, f"{ckey}.pkl")]
    if tile_tag:
        cand_paths.append(os.path.join(cdir, f"{ckey}{tile_tag}.pkl"))
    if use_disk:
        for idx_p, cpath in enumerate(cand_paths):
            if not os.path.isfile(cpath):
                continue
            exp_key = ckey if idx_p == 0 else f"{ckey}{tile_tag}"
            try:
                with open(cpath, "rb") as fh:
                    env = pickle.load(fh)
                if (
                    isinstance(env, dict)
                    and env.get("v") == _BLUR_CACHE_FORMAT_VERSION
                    and env.get("unit_version") == BLUR_WIDTH_UNIT_VERSION
                    and env.get("key") == exp_key
                ):
                    bw_res = env["blur_width"]
                    n_grid = env["grain_var_N"]
                    cov_t = None if idx_p == 0 else req_tiles
                    with _BLUR_CACHE_LOCK:
                        _BLUR_RAM_CACHE[ckey] = (bw_res, n_grid, cov_t)
                        while len(_BLUR_RAM_CACHE) > _BLUR_RAM_MAX:
                            _BLUR_RAM_CACHE.popitem(last=False)
                    return bw_res, n_grid, "disk_hit"
            except (EOFError, OSError, pickle.UnpicklingError, ValueError, KeyError) as exc:
                warnings.warn(f"blur_width disk cache load failed for {cpath!r}; recomputing: {exc}", RuntimeWarning)

    # Read noise product matching run_focus_group_eval.py (exact VP-V GrainSplit v5 N)
    custom_gv = base_src.grain_var_N(base_idx) if hasattr(base_src, "grain_var_N") and callable(base_src.grain_var_N) else None
    if custom_gv is not None:
        n_grid = np.asarray(custom_gv, dtype=np.float32)
    else:
        n_grid, _ = compute_vpv_grain_split_N(y10_np)
        if _source_bits(base_src) == 8:
            n_grid = np.maximum(n_grid, np.float32((4.0 ** 2) / 12.0))

    # If a previous partial tile mask exists in RAM for this frame, union with req_tiles so future
    # consumers (e.g. sharp_pixel after edge_blur_order) keep hitting the unified tile product.
    union_tiles = req_tiles
    with _BLUR_CACHE_LOCK:
        prev_hit = _BLUR_RAM_CACHE.get(ckey)
        if prev_hit is not None and prev_hit[2] is not None and req_tiles is not None:
            union_tiles = prev_hit[2] | req_tiles
            eff_active_mask = np.repeat(np.repeat(union_tiles, TD_CELL_PX, axis=0), TD_CELL_PX, axis=1)[:h4, :w4]
            if bool(np.all(union_tiles)):
                union_tiles = None
                eff_active_mask = None

    bw_res = compute_blur_width(
        y10_np,
        grain_var_N=n_grid,
        motion_xy=v_full_np,
        motion_trust=mot_trust_np,
        piece_labels=None,
        bits=10,
        active_mask=eff_active_mask,
    )

    if use_disk:
        os.makedirs(cdir, exist_ok=True)
        save_tag = ""
        if union_tiles is not None:
            th_u = hashlib.blake2b(np.packbits(union_tiles.ravel()).tobytes(), digest_size=8).hexdigest()
            save_tag = f"_t{th_u}"
        save_key = f"{ckey}{save_tag}"
        cpath = os.path.join(cdir, f"{save_key}.pkl")
        tmp_p = f"{cpath}.{os.getpid()}.{threading.get_ident()}.tmp"
        vc = getattr(bw_res, "_torch_view_cache", None)
        if isinstance(vc, dict):
            vc.clear()
        payload = {
            "v": _BLUR_CACHE_FORMAT_VERSION,
            "unit_version": BLUR_WIDTH_UNIT_VERSION,
            "key": save_key,
            "blur_width": bw_res,
            "grain_var_N": n_grid,
        }
        try:
            with open(tmp_p, "wb") as fh:
                pickle.dump(payload, fh, protocol=pickle.HIGHEST_PROTOCOL)
            os.replace(tmp_p, cpath)
        except BaseException:
            try:
                os.remove(tmp_p)
            except OSError:
                pass
            raise

    with _BLUR_CACHE_LOCK:
        _BLUR_RAM_CACHE[ckey] = (bw_res, n_grid, union_tiles)
        while len(_BLUR_RAM_CACHE) > _BLUR_RAM_MAX:
            _BLUR_RAM_CACHE.popitem(last=False)

    return bw_res, n_grid, "computed"


# ==============================================================================
# Face Mask Resolution & Exact `FilmPlaceSource` Geometry Alignment
# ==============================================================================
def resolve_face_mask_path(base_src: Any, base_idx: int, face_masks_dir: Optional[str] = None) -> Tuple[Optional[str], Optional[Tuple[int, int]]]:
    """Resolve `(bin_path, native_src_hw)` under `inputs/face_masks/<place>/frame_<NNNN>.bin`."""
    fdir = face_masks_dir or _DEFAULT_FACE_MASKS_DIR
    # RaceCutoutSource
    if hasattr(base_src, "clip_name") and hasattr(base_src, "start_frame") and hasattr(base_src, "spacing"):
        place_id = f"{base_src.clip_name}_{int(base_src.start_frame)}"
        stored_idx = int(base_src.start_frame) + int(base_idx) * int(base_src.spacing)
        cand = os.path.join(fdir, place_id, f"frame_{stored_idx:04d}.bin")
        return cand, (2160, 3840)
    # FilmPlaceSource
    if hasattr(base_src, "name") and hasattr(base_src, "ix") and hasattr(base_src, "w") and hasattr(base_src, "h"):
        ix_list = base_src.ix
        if 0 <= int(base_idx) < len(ix_list):
            stored_idx = int(ix_list[int(base_idx)])
            cand = os.path.join(fdir, str(base_src.name), f"frame_{stored_idx:04d}.bin")
            return cand, (int(base_src.h), int(base_src.w))
        return None, (int(base_src.h), int(base_src.w))
    return None, None


def _align_face_cells_to_canvas_half(
    cell_map: torch.Tensor,
    native_hw: Tuple[int, int],
    target_half_hw: Tuple[int, int],
) -> torch.Tensor:
    """Align native 16-px `kFaceMask` cell grid through exact `FilmPlaceSource._stored` scale + crop/pad."""
    nat_h, nat_w = int(native_hw[0]), int(native_hw[1])
    th, tw = int(target_half_hw[0]), int(target_half_hw[1])
    dev = cell_map.device
    ch, cw = int(cell_map.shape[0]), int(cell_map.shape[1])

    # Determine scaled full-res dimensions matching datasets.py:FilmPlaceSource._stored
    if nat_w <= 2048 and th == 1080 and tw == 1920:
        scaled_h, scaled_w = nat_h * 2, nat_w * 2
    else:
        scaled_h, scaled_w = nat_h, nat_w

    sh_half = max(1, scaled_h // 2)
    sw_half = max(1, scaled_w // 2)

    # Exact floor(coord_src / 16) sampling onto scaled half-res plane
    y_src = (torch.arange(sh_half, dtype=torch.float64, device=dev) + 0.5) * (float(nat_h) / float(sh_half))
    x_src = (torch.arange(sw_half, dtype=torch.float64, device=dev) + 0.5) * (float(nat_w) / float(sw_half))
    cy = torch.floor(y_src / float(FACE_MASK_CELL_PX)).long().clamp(0, ch - 1)
    cx = torch.floor(x_src / float(FACE_MASK_CELL_PX)).long().clamp(0, cw - 1)
    plane = cell_map[cy[:, None], cx[None, :]].float()

    # Center crop / pad to target half-res `(th, tw)` (pad value 0.0 = no face in black bars)
    h_cur, w_cur = int(plane.shape[0]), int(plane.shape[1])
    if w_cur > tw:
        x0 = (w_cur - tw) // 2
        plane = plane[:, x0 : x0 + tw]
        w_cur = tw
    if h_cur > th:
        y0 = (h_cur - th) // 2
        plane = plane[y0 : y0 + th, :]
        h_cur = th
    pad_l = (tw - w_cur) // 2
    pad_t = (th - h_cur) // 2
    if pad_l > 0 or pad_t > 0 or (tw - w_cur - pad_l) > 0 or (th - h_cur - pad_t) > 0:
        plane = Fn.pad(plane[None, None], (pad_l, tw - w_cur - pad_l, pad_t, th - h_cur - pad_t), value=0.0)[0, 0]
    return plane


def resolve_face_mask_for_frame(
    eff_source: Any,
    frame_idx: int,
    target_half_hw: Tuple[int, int],
    device: torch.device,
    *,
    face_masks_dir: Optional[str] = None,
) -> Tuple[Optional[Any], str, Dict[str, Any]]:
    """Resolve face mask for effective frame `frame_idx`.

    Returns `(face_input_for_run_face_whole, status, diag)`.
    Missing file -> `(None, "absent", diag)` (counted and printed visibly; NEVER empty mask!).
    Existing file with 0 faces -> `(aligned_record, "present_no_faces", diag)` (valid answer).
    """
    global _FACE_ABSENT_TOTAL
    base_src, base_idx, _ = _unwrap_source_frame(eff_source, frame_idx)
    src_id = str(getattr(base_src, "source_id", "unknown"))

    # 1. Explicit source hook (used by synthetic tests & custom harnesses)
    if hasattr(base_src, "face_mask") and callable(base_src.face_mask):
        fm_val = base_src.face_mask(base_idx)
        if fm_val is None:
            _record_face_absent(src_id, base_idx, "source.face_mask returned None")
            return None, "absent", {"source_id": src_id, "base_idx": base_idx, "status": "absent", "absent": True, "face_count": 0}
        if isinstance(fm_val, FaceMaskRecord):
            has_pos = bool((fm_val.face_prob > 0).any().item()) or len(fm_val.boxes) > 0
            st_custom = "present" if has_pos else "present_no_faces"
            fc_custom = len(fm_val.boxes) if len(fm_val.boxes) > 0 else (1 if has_pos else 0)
            return fm_val, st_custom, {"source_id": src_id, "base_idx": base_idx, "status": st_custom, "absent": False, "face_count": fc_custom}
        return fm_val, "present", {"source_id": src_id, "base_idx": base_idx, "status": "present", "absent": False, "face_count": -1}

    # 2. Disk lookup under `inputs/face_masks/<place>/frame_<NNNN>.bin`
    cand_path, native_hw = resolve_face_mask_path(base_src, base_idx, face_masks_dir=face_masks_dir)
    if cand_path is None or not os.path.isfile(cand_path):
        reason = f"missing_file:{cand_path}" if cand_path is not None else "no_face_mask_mapping"
        _record_face_absent(src_id, base_idx, reason)
        return None, "absent", {
            "source_id": src_id,
            "base_idx": base_idx,
            "path": cand_path,
            "status": "absent",
            "absent": True,
            "face_count": 0,
        }

    rec = load_kfacemask(cand_path, device=device, src_hw=native_hw)
    if not rec.valid or not rec.detector_ran:
        _record_face_absent(src_id, base_idx, f"invalid_or_unrun:{rec.absence_reason}:{cand_path}")
        return None, "absent", {
            "source_id": src_id,
            "base_idx": base_idx,
            "path": cand_path,
            "status": "absent",
            "absent": True,
            "absence_reason": rec.absence_reason,
            "face_count": 0,
        }

    th, tw = int(target_half_hw[0]), int(target_half_hw[1])
    if native_hw is not None and (native_hw[0] != 2 * th or native_hw[1] != 2 * tw):
        fp_aligned = _align_face_cells_to_canvas_half(rec.face_prob, native_hw, (th, tw))
        cf_aligned = _align_face_cells_to_canvas_half(rec.confidence, native_hw, (th, tw))
        rec_out = FaceMaskRecord(
            valid=True,
            detector_ran=rec.detector_ran,
            absence_reason=rec.absence_reason,
            cells_w=tw,
            cells_h=th,
            face_prob=fp_aligned,
            confidence=cf_aligned,
            boxes=rec.boxes,
            soft_mask=None,
            truncated=rec.truncated,
            single_plane=rec.single_plane,
            nonfinite_sanitized_count=rec.nonfinite_sanitized_count,
        )
    else:
        rec_out = rec

    n_faces = len(rec.boxes)
    status = "present" if n_faces > 0 else "present_no_faces"
    return rec_out, status, {
        "source_id": src_id,
        "base_idx": base_idx,
        "path": cand_path,
        "status": status,
        "absent": False,
        "face_count": n_faces,
    }


def _record_face_absent(src_id: str, base_idx: int, reason: str) -> None:
    global _FACE_ABSENT_TOTAL
    key = (src_id, int(base_idx), reason)
    with _BLUR_CACHE_LOCK:
        _FACE_ABSENT_TOTAL += 1
        first_seen = key not in _FACE_ABSENT_LOGGED
        if first_seen:
            _FACE_ABSENT_LOGGED.add(key)
    if first_seen:
        print(f"[focus_face] face_mask ABSENT (count={_FACE_ABSENT_TOTAL}): {src_id} frame={base_idx} ({reason})", file=sys.stderr)


# ==============================================================================
# Switch 1 (Priority 1): `face_whole`
# Enters `_round0_cut` (`fg_motion_threshold_scale` on T, `cut_suppression` on
# interior face cuts) and `_apply_fix_pre_pull` (`scene_drop_threshold_scale`).
# ==============================================================================
def _compute_camera_photometric_err(
    eff_source: Any,
    frame_idx: int,
    I_h: torch.Tensor,
    wa: torch.Tensor,
    wb: torch.Tensor,
    grid: ops.Grid,
    device: torch.device,
) -> Optional[torch.Tensor]:
    """2-sided camera-warped photometric error in `sc` units (None if no neighbor frames exist)."""
    H, W = grid.H, grid.W
    errs: List[torch.Tensor] = []
    for nb_idx, v_cam in ((frame_idx + 1, wa), (frame_idx - 1, wb)):
        if nb_idx < eff_source.lo or nb_idx > eff_source.hi:
            continue
        I_nb = eff_source.frame(nb_idx)[2].to(device).float()
        x = grid.X + v_cam[0]
        y = grid.Y + v_cam[1]
        ins = (x > 0.5) & (x < float(W) - 0.5) & (y > 0.5) & (y < float(H) - 0.5)
        warped = ops.bil(I_nb, x, y)
        diff = ((I_h.float() - warped).abs() * grid.WT).sum(dim=0)
        errs.append(torch.where(ins, diff, torch.full_like(diff, float("nan"))))
    if not errs:
        return None
    if len(errs) == 1:
        return errs[0]
    return torch.fmin(errs[0], errs[1])


def _compute_covering_evidence_from_order(
    P: ops.OwnerData,
    face_active_half: torch.Tensor,
    wa: torch.Tensor,
    T_base: torch.Tensor,
    q_ord: torch.Tensor,
    grid: ops.Grid,
    device: torch.device,
) -> torch.Tensor:
    """Derive `covering_evidence` in [0, 1] strictly from the owner-map front/behind order (`P.D`, `P.q`).

    Fires ONLY when a genuinely distinct occluder (moving hand/object OR camera-speed post/hand)
    is ordered IN FRONT of a face motion inside `face_active_half`:
      - Never fires on an unoccluded moving face against a background behind it.
      - Fires strongly (> 0.25) where a hand or object passes IN FRONT of the face, preserving its cut!
    """
    H, W = grid.H, grid.W
    cov = torch.zeros((H, W), dtype=torch.float32, device=device)
    if not bool(face_active_half.any()):
        return cov

    # 1. Thing-behind-camera order (`q_ord < 0`): camera/static occluder is in front of the thing!
    cov = torch.maximum(cov, (-q_ord).clamp(0.0, 1.0) * face_active_half.float())

    if getattr(P, "D", None) is None or getattr(P, "a", None) is None or getattr(P, "va", None) is None:
        return cov

    va = P.va.to(device).float()
    non_bg_mask = face_active_half & ((va - wa).norm(dim=0) > T_base)

    # 2. Internal decided front/behind boundaries inside the face region (hand/object edge over face)
    fa_idx = torch.nonzero(face_active_half.reshape(-1), as_tuple=False)[:, 0]
    if fa_idx.numel() == 0:
        return cov

    # Check pairwise order across distinct motions inside the face:
    # (a) Local 8-neighbor motion breaks inside the face (dilated slightly across the cut seam)
    bnd_cov = torch.zeros((H, W), dtype=torch.float32, device=device)
    for j, i_off in ops.N8:
        va_nb = ops.shift(va, j, i_off)
        diff_m = face_active_half & (~ops.like(va, va_nb))
        if not bool(diff_m.any()):
            continue
        # Require at least one side to be non-bg AND ignore face-in-front-of-bg silhouette edges:
        # An occlusion inside the face occurs if EITHER both sides are non-bg (moving hand over moving face)
        # OR a camera-matching pixel (`~non_bg`) is ordered IN FRONT of a non-bg neighbor (static hand/post over moving face)!
        nb_non_bg = (va_nb - wa).norm(dim=0) > T_base
        both_fg = non_bg_mask & nb_non_bg
        bg_vs_fg = (~non_bg_mask) & nb_non_bg
        fg_vs_bg = non_bg_mask & (~nb_non_bg)
        cand = diff_m & (both_fg | bg_vs_fg | fg_vs_bg)
        if not bool(cand.any()):
            continue
        q_px = torch.nonzero(cand.reshape(-1), as_tuple=False)[:, 0]
        v1 = va.reshape(2, -1)[:, q_px]
        v2 = va_nb.reshape(2, -1)[:, q_px]
        rel = ops.owner_rel(P, q_px, v1, v2, grid)
        rel_fin = torch.isfinite(rel)
        if not bool(rel_fin.any()):
            continue
        # For both_fg: either side in front with |rel| > 0.25 indicates an internal occluder cut!
        # For bg_vs_fg: ONLY rel > 0 (bg/static hand IN FRONT of fg face) is covering; rel < 0 is normal face-over-bg!
        # For fg_vs_bg: ONLY rel < 0 (fg face BEHIND static hand) is covering; rel > 0 is normal face-over-bg!
        bf_q = both_fg.reshape(-1)[q_px]
        bvf_q = bg_vs_fg.reshape(-1)[q_px]
        fvb_q = fg_vs_bg.reshape(-1)[q_px]
        ev = torch.where(
            bf_q,
            rel.abs(),
            torch.where(bvf_q, rel.clamp(min=0.0), torch.where(fvb_q, (-rel).clamp(min=0.0), torch.zeros_like(rel))),
        )
        ev = torch.where(rel_fin, ev.clamp(0.0, 1.0), torch.zeros_like(ev))
        flat_b = bnd_cov.reshape(-1)
        flat_b[q_px] = torch.maximum(flat_b[q_px], ev)

    if bool((bnd_cov > K_MIN_CONFIDENCE_FLOOR).any()):
        # Dilate strong occlusion boundary evidence by 2 half-px so the seam itself keeps its cut
        bnd_cov_d = Fn.max_pool2d(bnd_cov[None, None], 5, 1, 2)[0, 0] * face_active_half.float()
        cov = torch.maximum(cov, bnd_cov_d)

    # (b) Interior of an occluding hand/object sitting on top of the face:
    # Estimate dominant face motion among non-bg pixels inside each connected face component;
    # any pixel inside the face whose motion `v_here` differs from `v_dom` AND has `owner_rel(v_here, v_dom) > 0`
    # is ordered IN FRONT of the face -> mark whole occluder interior with covering_evidence!
    fa_np = face_active_half.detach().cpu().numpy().astype(np.uint8)
    n_fc, lbl_fc = cv2.connectedComponents(fa_np, connectivity=8)
    lbl_t = torch.from_numpy(lbl_fc).to(device)
    tr_h = (P.trust if hasattr(P, "trust") else P.P.trust).to(device).float()
    for cid in range(1, n_fc):
        cmask = lbl_t == cid
        fg_in_c = cmask & non_bg_mask
        if int(fg_in_c.sum().item()) < 8:
            continue
        # Find candidate non-bg motion clusters present in this face component (up to 2 distinct motions)
        # Note: ops.like() takes norm over dim=-3 expecting 3D (2, H, W); add a dummy spatial dim and remove it.
        def _like_vec2(a2: torch.Tensor, b2: torch.Tensor) -> torch.Tensor:
            return ops.like(a2[:, None, :], b2[:, None, :])[0]

        fg_idx = torch.nonzero(fg_in_c.reshape(-1), as_tuple=False)[:, 0]
        va_fg = va.reshape(2, -1)[:, fg_idx]
        tr_fg = tr_h.reshape(-1)[fg_idx].clamp(min=0.05)
        # Component-wise median lands directly on the majority motion cluster even when an opposing hand is present!
        v_seed = va_fg.median(dim=1).values
        in_ref = _like_vec2(va_fg, v_seed[:, None])
        # Collect up to 2 representative non-bg motions in the face (face + any distinct moving hand)
        reps: List[torch.Tensor] = []
        if bool(in_ref.any()):
            reps.append((va_fg[:, in_ref] * tr_fg[None, in_ref]).sum(dim=1) / tr_fg[in_ref].sum().clamp(min=1e-6))
        else:
            reps.append(v_seed)
        other_fg = ~in_ref
        if int(other_fg.sum().item()) >= 8:
            va_oth = va_fg[:, other_fg]
            tr_oth = tr_fg[other_fg]
            v_oth_seed = va_oth.median(dim=1).values
            in_oth = _like_vec2(va_oth, v_oth_seed[:, None])
            if bool(in_oth.any()):
                reps.append((va_oth[:, in_oth] * tr_oth[None, in_oth]).sum(dim=1) / tr_oth[in_oth].sum().clamp(min=1e-6))
            else:
                reps.append(v_oth_seed)

        c_idx = torch.nonzero(cmask.reshape(-1), as_tuple=False)[:, 0]
        va_c = va.reshape(2, -1)[:, c_idx]
        cov_c = torch.zeros(c_idx.shape, dtype=torch.float32, device=device)
        for v_rep in reps:
            v_rep_exp = v_rep[:, None].expand_as(va_c)
            diff_rep = ~_like_vec2(va_c, v_rep_exp)
            if not bool(diff_rep.any()):
                continue
            sub_pos = torch.nonzero(diff_rep, as_tuple=False)[:, 0]
            rel_rep = ops.owner_rel(P, c_idx[sub_pos], va_c[:, sub_pos], v_rep_exp[:, sub_pos], grid)
            ev_rep = torch.where(torch.isfinite(rel_rep), rel_rep.clamp(0.0, 1.0), torch.zeros_like(rel_rep))
            cov_c[sub_pos] = torch.maximum(cov_c[sub_pos], ev_rep)
        cov_flat = cov.reshape(-1)
        cov_flat[c_idx] = torch.maximum(cov_flat[c_idx], cov_c)

    return cov.clamp(0.0, 1.0)


def apply_face_whole_round0(
    eff_source: Any,
    frame_idx: int,
    P: ops.OwnerData,
    I_h: torch.Tensor,
    d: torch.Tensor,
    T: torch.Tensor,
    q_ord: torch.Tensor,
    wa: torch.Tensor,
    wb: torch.Tensor,
    sc: float,
    grid: ops.Grid,
    device: torch.device,
    *,
    face_masks_dir: Optional[str] = None,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, Optional[torch.Tensor], Dict[str, Any]]:
    """Apply `face_whole` (Item 9) inside `_round0_cut` WITHOUT mutating `P` or `T`.

    Returns:
      - `T_eff`: copy of `T` scaled by `fg_motion_threshold_scale`
      - `scene_drop_scale`: `(H, W)` float32 in [1, 2] for `_apply_fix_pre_pull`
      - `cut_suppression`: `(H, W)` float32 in [0, 1] for damping uncovered interior cuts inside a face
      - `damped_interior_fill`: optional `(H, W)` bool mask of uncovered interior cuts suppressed by `face_whole`
      - `diag`: explicit Rule 4 diagnostics dict
    """
    H, W = grid.H, grid.W
    ones_f = torch.ones((H, W), dtype=torch.float32, device=device)
    zeros_f = torch.zeros((H, W), dtype=torch.float32, device=device)

    face_input, status, res_diag = resolve_face_mask_for_frame(
        eff_source, frame_idx, (H, W), device, face_masks_dir=face_masks_dir
    )
    if face_input is None:
        return T.clone(), ones_f, zeros_f, None, {**res_diag, "applied": False}

    # Pre-check where face cells are active so covering_evidence is computed only on face regions
    base_fg = (d > T) & (q_ord > 0)
    if isinstance(face_input, FaceMaskRecord):
        rec_probe = face_input
    else:
        rec_probe = load_kfacemask(face_input, device=device, fallback_hw=(max(1, H // 8), max(1, W // 8)))
    if not rec_probe.valid or not rec_probe.detector_ran:
        return T.clone(), ones_f, zeros_f, None, {**res_diag, "applied": False, "absence_reason": rec_probe.absence_reason}

    if rec_probe.face_prob.shape == (H, W):
        face_active = rec_probe.face_prob > 0.0
    else:
        face_active = Fn.interpolate(
            (rec_probe.face_prob > 0.0).float()[None, None], size=(H, W), mode="nearest"
        )[0, 0] > 0.5

    if not bool(face_active.any()):
        # Valid 0-face frame (e.g. YachtRide, B12): fast clean pass-through
        return T.clone(), ones_f, zeros_f, None, {**res_diag, "applied": True, "active_px": 0}

    e_cam = _compute_camera_photometric_err(eff_source, frame_idx, I_h, wa, wb, grid, device)
    cov_ev = _compute_covering_evidence_from_order(P, face_active, wa, T, q_ord, grid, device)

    # Identify candidate interior cuts strictly enclosed/bridged by foreground inside a face
    # (never includes exterior background corners outside the face silhouette).
    fg_in_face = base_fg & face_active
    prop_cut = torch.zeros((H, W), dtype=torch.bool, device=device)
    if bool(fg_in_face.any()):
        fg_f_u8 = fg_in_face.detach().cpu().numpy().astype(np.uint8)
        # Morphological closing inside the face bridges internal cracks/holes while leaving exterior bg untouched
        k_close = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (15, 15))
        closed = cv2.morphologyEx(fg_f_u8, cv2.MORPH_CLOSE, k_close) > 0
        closed_t = torch.from_numpy(closed).to(device)
        prop_cut = face_active & closed_t & (~base_fg)

    fw_out = run_face_whole(
        face_input,
        (H, W),
        motion_diff=d,
        motion_tol=T,
        base_fg=base_fg,
        proposed_interior_cut=prop_cut,
        covering_evidence=cov_ev,
        luma=I_h[0],
        cam_photometric_err=e_cam,
        sc=sc,
        device=device,
    )

    T_eff = T * fw_out.fg_motion_threshold_scale
    damped_fill: Optional[torch.Tensor] = None
    if fw_out.updated_interior_cut is not None and bool(prop_cut.any()):
        damped_fill = prop_cut & (~fw_out.updated_interior_cut) & (q_ord > 0)

    diag = {
        **res_diag,
        "applied": True,
        "active_px": int((fw_out.effective_weight > 0).sum().item()),
        "wall_suppressed_px": int(fw_out.wall_guard_suppressed.sum().item()),
        "covering_override_px": int(fw_out.covering_override_mask.sum().item()),
        "damped_interior_cut_px": int(damped_fill.sum().item()) if damped_fill is not None else 0,
        "mean_effective_weight": float(fw_out.diagnostics.get("mean_effective_weight", 0.0)),
    }
    return T_eff, fw_out.scene_drop_threshold_scale, fw_out.cut_suppression, damped_fill, diag


# ==============================================================================
# Switch 2 (Priority 2): `edge_blur_order` (Change Log #52 One-Pass Architecture)
# Enters `_round0_cut` BEFORE `m = ((d > T) & (q_ord > 0))`.
# Measures ALL active outlines in ONE pass (cost independent of #pieces), computes
# blur_width strictly in the needed outline tiles, skips already-decided pieces
# unless `measure_decided=True` (`edge_blur_order_diag`), and NEVER overrules `|q| >= 0.3`.
# ==============================================================================
def save_dispute_map(
    out_dir: str,
    prefix: str,
    dispute_rows: Sequence[Dict[str, Any]],
    dispute_mask_half: Optional[torch.Tensor],
) -> Tuple[str, Optional[str]]:
    """Write Change Log #52 Points 5, 6 & 7 dispute table CSV and binary `"in dispute"` mask PNG."""
    os.makedirs(out_dir, exist_ok=True)
    csv_path = os.path.join(out_dir, f"{prefix}_dispute_table.csv")
    fieldnames = [
        "frame_idx",
        "base_frame_idx",
        "piece_id",
        "motion_order_state",
        "motion_order_sign",
        "focus_answer",
        "margin",
        "area_half_px",
        "area_full_px",
        "outline_px",
        "outline_voted_px",
        "outline_voted_share",
        "in_dispute",
        "longest_pos_stretch_px",
        "longest_neg_stretch_px",
        "has_opposite_stretches",
        "total_blur_answer",
        "total_blur_margin",
        "total_blur_voted_px",
        "total_blur_voted_share",
        "total_blur_in_dispute",
    ]
    with open(csv_path, "w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=fieldnames)
        w.writeheader()
        for row in dispute_rows:
            w.writerow({k: row.get(k, "") for k in fieldnames})
    mask_path: Optional[str] = None
    if dispute_mask_half is not None:
        mask_path = os.path.join(out_dir, f"{prefix}_dispute_mask.png")
        m_u8 = (dispute_mask_half.detach().cpu().numpy().astype(np.uint8) * 255)
        cv2.imwrite(mask_path, m_u8)
    return csv_path, mask_path


def apply_edge_blur_order_round0(
    eff_source: Any,
    frame_idx: int,
    P: ops.OwnerData,
    motion_in: MotionInOutput,
    Y4: torch.Tensor,
    d: torch.Tensor,
    T_eff: torch.Tensor,
    q_ord: torch.Tensor,
    grid: ops.Grid,
    device: torch.device,
    o: Dict[str, Any],
    *,
    measure_decided: bool = False,
    blur_cache_dir: Optional[str] = None,
) -> Tuple[torch.Tensor, torch.Tensor, Optional[torch.Tensor], Optional[OutlinePointMeasurements], Dict[str, Any]]:
    """Apply ONE-PASS `edge_blur_order` (Item 11b / Change Log #52) on a COPY of `q_ord`.

    Returns:
      - `q_ord_eff`: `(H, W)` float32 copy of `q_ord` updated strictly where `abs(q_ord) < 0.3`
        using ONLY the optical focus reading (NEVER from Point 7 total blur!)
      - `order_vote_4k`: `(2H, 2W)` int8 pooled piece outline vote map (`+1` piece front, `-1` beside front)
      - `dispute_mask_half`: `(H, W)` bool mask `"in dispute"` (decided motion order opposing optical
        or Point 7 total-blur reading) when `measure_decided=True`, else `None` (0.0 ULP zero picture change)
      - `outline_points`: per-point `OutlinePointMeasurements` (position, normal, optical & total-blur
        width, vote, confidence, silence_reason — Change Log #52 Point 6 + Change Log #53 #2)
      - `diag`: explicit JSON-safe per-frame, per-piece, and Points 5/6/7 `dispute_table` diagnostics
    """
    H, W = grid.H, grid.W
    H4, W4 = 2 * H, 2 * W
    q_ord_eff = q_ord.clone()
    order_vote_4k = torch.zeros((H4, W4), dtype=torch.int8, device=device)
    dispute_mask_half: Optional[torch.Tensor] = (
        torch.zeros((H, W), dtype=torch.bool, device=device) if measure_decided else None
    )
    base_src, base_idx, _ = _unwrap_source_frame(eff_source, frame_idx)

    bar_h = _detect_dark_bar_half(Y4)
    bar4 = ops.u2(bar_h)
    cand_half = (d > T_eff) & (~bar_h)
    cand_u8 = cand_half.detach().cpu().numpy().astype(np.uint8)
    n_cc, l_cc, st_cc, _ = cv2.connectedComponentsWithStats(cand_u8, connectivity=8)

    min_area = int(o.get("small", 64))
    valid_pids = [pid for pid in range(1, n_cc) if int(st_cc[pid, 4]) >= min_area]

    if not valid_pids:
        return q_ord_eff, order_vote_4k, dispute_mask_half, None, {
            "one_pass": True,
            "measure_decided": bool(measure_decided),
            "pieces_total": 0,
            "pieces_measured": 0,
            "pieces_skipped_decided": 0,
            "pieces_voted": 0,
            "pieces_silent": 0,
            "pieces_agrees_decided": 0,
            "pieces_disagrees_decided": 0,
            "pieces_undecided_motion": 0,
            "pieces_decided_by_blur": 0,
            "pieces_opposite_stretches": 0,
            "pieces_total_blur_dispute": 0,
            "dispute_pieces": 0,
            "dispute_px_half": 0,
            "outline_point_count": 0,
            "blur_cache_status": "skipped_no_pieces",
            "pieces": [],
            "dispute_table": [],
        }

    # Vectorized O(H*W) per-piece decided / undecided counts via ONE bincount (ZERO per-piece masks!)
    q_np = q_ord.detach().cpu().numpy().astype(np.float32, copy=False)
    l_flat = l_cc.ravel()
    q_flat = q_np.ravel()
    dec_f = (np.abs(q_flat) >= ORDER_DECIDED_LEV).astype(np.float64)
    und_f = 1.0 - dec_f
    dec_counts = np.bincount(l_flat, weights=dec_f, minlength=n_cc)
    und_counts = np.bincount(l_flat, weights=und_f, minlength=n_cc)
    q_dec_sums = np.bincount(l_flat, weights=q_flat.astype(np.float64) * dec_f, minlength=n_cc)

    # Change Log #52 #2: Measure ONLY pieces with an undecided part (`abs(q) < 0.3`),
    # unless diagnostics switch (`measure_decided=True`) requests measuring decided pieces too.
    active_pids: List[int] = []
    skipped_decided_pids: List[int] = []
    for pid in valid_pids:
        if measure_decided or int(round(und_counts[pid])) > 0:
            active_pids.append(pid)
        else:
            skipped_decided_pids.append(pid)

    piece_records: List[Dict[str, Any]] = []
    dispute_table: List[Dict[str, Any]] = []
    for pid in skipped_decided_pids:
        n_dec = int(round(dec_counts[pid]))
        m_sign = (1 if q_dec_sums[pid] > 0.0 else -1) if n_dec > 0 else 0
        area_h = int(st_cc[pid, 4])
        piece_records.append(
            {
                "piece_id": int(pid),
                "area_half_px": area_h,
                "outline_px": 0,
                "vote_pos_px": 0,
                "vote_neg_px": 0,
                "net_margin": 0.0,
                "piece_vote": 0,
                "motion_decided_sign": int(m_sign),
                "decided_px": n_dec,
                "undecided_px": 0,
                "relation_to_decided": "skipped_decided",
                "longest_pos_stretch_px": 0,
                "longest_neg_stretch_px": 0,
                "has_opposite_stretches": False,
                "total_blur_answer": 0,
                "total_blur_margin": 0.0,
                "total_blur_in_dispute": False,
            }
        )

    if not active_pids:
        return q_ord_eff, order_vote_4k, dispute_mask_half, None, {
            "one_pass": True,
            "measure_decided": bool(measure_decided),
            "pieces_total": len(valid_pids),
            "pieces_measured": 0,
            "pieces_skipped_decided": len(skipped_decided_pids),
            "pieces_voted": 0,
            "pieces_silent": 0,
            "pieces_agrees_decided": 0,
            "pieces_disagrees_decided": 0,
            "pieces_undecided_motion": 0,
            "pieces_decided_by_blur": 0,
            "pieces_opposite_stretches": 0,
            "pieces_total_blur_dispute": 0,
            "dispute_pieces": 0,
            "dispute_px_half": 0,
            "outline_point_count": 0,
            "blur_cache_status": "skipped_all_decided",
            "pieces": piece_records,
            "dispute_table": dispute_table,
        }

    # Build ONE compact full-res label map (0=bg, 1..K=active pieces, -1=dark bars) in O(H4*W4)!
    K = len(active_pids)
    compact_lut = np.zeros(n_cc, dtype=np.int32)
    for ci, pid in enumerate(active_pids, start=1):
        compact_lut[pid] = ci
    lbl_half_np = compact_lut[l_cc]
    lbl_half_t = torch.from_numpy(lbl_half_np).to(device)
    lbl_4k_t = ops.u2(lbl_half_t).to(torch.int32)
    lbl_4k_t = torch.where(bar4, torch.full_like(lbl_4k_t, -1), lbl_4k_t)

    # Change Log #52 #3: Compute blur_width ONLY in the outline tiles that are needed!
    lbl_4k_np = lbl_4k_t.detach().cpu().numpy()
    pos_4k = lbl_4k_np > 0
    outline_4k = np.zeros((H4, W4), dtype=bool)
    if H4 > 1:
        dv = (lbl_4k_np[:-1, :] != lbl_4k_np[1:, :]) & (lbl_4k_np[:-1, :] >= 0) & (lbl_4k_np[1:, :] >= 0)
        outline_4k[:-1, :] |= pos_4k[:-1, :] & dv
        outline_4k[1:, :] |= pos_4k[1:, :] & dv
    if W4 > 1:
        dh = (lbl_4k_np[:, :-1] != lbl_4k_np[:, 1:]) & (lbl_4k_np[:, :-1] >= 0) & (lbl_4k_np[:, 1:] >= 0)
        outline_4k[:, :-1] |= pos_4k[:, :-1] & dh
        outline_4k[:, 1:] |= pos_4k[:, 1:] & dh
    needed_mask_4k = _outline_needed_band_mask(outline_4k, H4, W4)

    bw_res, grain_var_N, bw_status = get_or_compute_blur_width(
        eff_source, frame_idx, P, motion_in, active_mask=needed_mask_4k, cache_dir=blur_cache_dir
    )
    sig_grain_t = _grain_var_to_sigma_tensor(grain_var_N, H4, W4, getattr(bw_res, "block_px", None), device)
    v_full_np, _ = _full_motion_from_owner(P, base_src, H4, W4)
    v_full_t = torch.from_numpy(v_full_np).to(device)
    Y4_f = Y4.to(device).float()

    # Change Log #52 #1, #6, #7, #8: ONE pass measuring all outline points first, then summing by label!
    mp = run_edge_blur_order_multipiece(
        Y4_f,
        lbl_4k_t,
        focus_map=bw_res,
        sigma_grain=sig_grain_t,
        num_pieces=K,
        v_a=v_full_t,
        v_b=v_full_t,
        motion_unit="full_px",
    )

    p_votes = mp.piece_vote.detach().cpu().tolist()
    p_margins = mp.piece_net_margin.detach().cpu().tolist()
    p_outlines = mp.piece_outline_px.detach().cpu().tolist()
    p_pos_px = mp.piece_vote_pos_px.detach().cpu().tolist()
    p_neg_px = mp.piece_vote_neg_px.detach().cpu().tolist()
    p_lpos = mp.piece_longest_pos_stretch_px.detach().cpu().tolist() if mp.piece_longest_pos_stretch_px is not None else [0] * K
    p_lneg = mp.piece_longest_neg_stretch_px.detach().cpu().tolist() if mp.piece_longest_neg_stretch_px is not None else [0] * K
    p_hopp = mp.piece_has_opposite_stretches.detach().cpu().tolist() if mp.piece_has_opposite_stretches is not None else [False] * K
    p_tvotes = mp.piece_total_blur_vote.detach().cpu().tolist() if mp.piece_total_blur_vote is not None else [0] * K
    p_tmargins = mp.piece_total_blur_margin.detach().cpu().tolist() if mp.piece_total_blur_margin is not None else [0.0] * K
    p_tpos = mp.piece_total_blur_pos_px.detach().cpu().tolist() if mp.piece_total_blur_pos_px is not None else [0] * K
    p_tneg = mp.piece_total_blur_neg_px.detach().cpu().tolist() if mp.piece_total_blur_neg_px is not None else [0] * K

    # Scatter pooled optical piece votes onto `order_vote_4k` in ONE indexed write (ZERO decision from Point 7!)
    if mp.boundary_y.numel() > 0:
        bnd_p_votes = mp.piece_vote[(mp.side_a_label - 1).long()]
        v_sel = bnd_p_votes != 0
        if bool(v_sel.any()):
            order_vote_4k[mp.boundary_y[v_sel], mp.boundary_x[v_sel]] = bnd_p_votes[v_sel]

    # Build compact LUTs to update `q_ord_eff` (undecided px only, optical vote ONLY!) & `dispute_mask_half`
    vote_q_lut = np.zeros(K + 1, dtype=np.float32)
    dispute_lut = np.zeros(K + 1, dtype=bool)
    pieces_voted = 0
    pieces_silent = 0
    pieces_agrees_decided = 0
    pieces_disagrees_decided = 0
    pieces_undecided_motion = 0
    pieces_decided_by_blur = 0
    pieces_opposite_stretches = 0
    pieces_total_blur_dispute = 0
    dispute_pieces = 0

    for ci, pid in enumerate(active_pids):
        pv = int(p_votes[ci])
        tv = int(p_tvotes[ci])
        n_dec = int(round(dec_counts[pid]))
        n_und = int(round(und_counts[pid]))
        has_dec = n_dec > 0
        has_und = n_und > 0
        if has_und and not has_dec:
            pieces_undecided_motion += 1
        m_sign = (1 if q_dec_sums[pid] > 0.0 else -1) if has_dec else 0
        m_state = "decided" if (has_dec and not has_und) else ("undecided" if not has_dec else "mixed")

        n_out_p = int(p_outlines[ci])
        n_pos_p = int(p_pos_px[ci])
        n_neg_p = int(p_neg_px[ci])
        n_voted_p = n_pos_p + n_neg_p
        voted_share = float(n_voted_p) / float(max(n_out_p, 1))
        margin_val = round(float(p_margins[ci]), 4)
        area_h = int(st_cc[pid, 4])

        lpos_p = int(p_lpos[ci])
        lneg_p = int(p_lneg[ci])
        hopp_p = bool(p_hopp[ci])
        if hopp_p:
            pieces_opposite_stretches += 1

        nt_voted_p = int(p_tpos[ci]) + int(p_tneg[ci])
        tot_voted_share = float(nt_voted_p) / float(max(n_out_p, 1))
        tot_margin_val = round(float(p_tmargins[ci]), 4)
        tot_in_dispute = bool(has_dec and (tv != 0) and (tv != m_sign))
        if tot_in_dispute:
            pieces_total_blur_dispute += 1

        relation = "silent"
        in_dispute = False
        if pv != 0:
            pieces_voted += 1
            if has_dec:
                if pv == m_sign:
                    pieces_agrees_decided += 1
                    relation = "agrees"
                else:
                    pieces_disagrees_decided += 1
                    relation = "disagrees"
                    in_dispute = True
            else:
                relation = "undecided_motion"
            if has_und:
                vote_q_lut[ci + 1] = 1.0 if pv > 0 else -1.0
                pieces_decided_by_blur += 1
        else:
            pieces_silent += 1

        if in_dispute or tot_in_dispute:
            dispute_pieces += 1
            dispute_lut[ci + 1] = True

        piece_records.append(
            {
                "piece_id": int(pid),
                "area_half_px": area_h,
                "outline_px": n_out_p,
                "vote_pos_px": n_pos_p,
                "vote_neg_px": n_neg_p,
                "net_margin": margin_val,
                "piece_vote": pv,
                "motion_decided_sign": int(m_sign),
                "decided_px": n_dec,
                "undecided_px": n_und,
                "relation_to_decided": relation,
                "longest_pos_stretch_px": lpos_p,
                "longest_neg_stretch_px": lneg_p,
                "has_opposite_stretches": hopp_p,
                "total_blur_answer": tv,
                "total_blur_margin": tot_margin_val,
                "total_blur_in_dispute": tot_in_dispute,
            }
        )
        # Points 5, 6 & 7 dispute table row (per film frame, per piece)
        dispute_table.append(
            {
                "frame_idx": int(frame_idx),
                "base_frame_idx": int(base_idx),
                "piece_id": int(pid),
                "motion_order_state": m_state,
                "motion_order_sign": int(m_sign),
                "focus_answer": pv,
                "margin": margin_val,
                "area_half_px": area_h,
                "area_full_px": 4 * area_h,
                "outline_px": n_out_p,
                "outline_voted_px": n_voted_p,
                "outline_voted_share": round(voted_share, 4),
                "in_dispute": bool(in_dispute),
                "longest_pos_stretch_px": lpos_p,
                "longest_neg_stretch_px": lneg_p,
                "has_opposite_stretches": hopp_p,
                "total_blur_answer": tv,
                "total_blur_margin": tot_margin_val,
                "total_blur_voted_px": nt_voted_p,
                "total_blur_voted_share": round(tot_voted_share, 4),
                "total_blur_in_dispute": bool(tot_in_dispute),
            }
        )

    if pieces_decided_by_blur > 0:
        lut_t = torch.from_numpy(vote_q_lut).to(device)
        pv_half = lut_t[lbl_half_t.long()]
        apply_q = (pv_half != 0.0) & (q_ord.abs() < ORDER_DECIDED_LEV)
        q_ord_eff = torch.where(apply_q, pv_half, q_ord_eff)

    dispute_px_half = 0
    if measure_decided:
        dlut_t = torch.from_numpy(dispute_lut).to(device)
        dispute_mask_half = dlut_t[lbl_half_t.long()] & (q_ord.abs() >= ORDER_DECIDED_LEV)
        dispute_px_half = int(dispute_mask_half.sum().item())

    return q_ord_eff, order_vote_4k, dispute_mask_half, mp.outline_points, {
        "one_pass": True,
        "measure_decided": bool(measure_decided),
        "pieces_total": len(valid_pids),
        "pieces_measured": K,
        "pieces_skipped_decided": len(skipped_decided_pids),
        "pieces_voted": pieces_voted,
        "pieces_silent": pieces_silent,
        "pieces_agrees_decided": pieces_agrees_decided,
        "pieces_disagrees_decided": pieces_disagrees_decided,
        "pieces_undecided_motion": pieces_undecided_motion,
        "pieces_decided_by_blur": pieces_decided_by_blur,
        "pieces_opposite_stretches": pieces_opposite_stretches,
        "pieces_total_blur_dispute": pieces_total_blur_dispute,
        "dispute_pieces": dispute_pieces,
        "dispute_px_half": dispute_px_half,
        "outline_point_count": int(mp.boundary_y.numel()),
        "blur_cache_status": bw_status,
        "blur_active_tile_fraction": float(bw_res.diagnostics.get("active_tile_fraction", 1.0)),
        "multipiece_diag": dict(mp.diagnostics),
        "pieces": piece_records,
        "dispute_table": dispute_table,
    }


# ==============================================================================
# Switch 3 (Priority 3): `sharp_pixel`
# Enters AFTER final cut, strictly on `fg4_pre_pull` ONLY, inside the 8-px strip,
# with `edge_blur_order`'s answer as `order_vote` if that is on.
# ZERO change outside the 8-px strip, ZERO change to `fg`, motion, or order!
# ==============================================================================
def apply_sharp_pixel_final(
    eff_source: Any,
    cut_state: FrameCutState,
    motion_in: MotionInOutput,
    grid: ops.Grid,
    device: torch.device,
    *,
    edge_blur_order_on: bool = False,
    blur_cache_dir: Optional[str] = None,
) -> Dict[str, Any]:
    """Refine `cut_state.fg4_pre_pull` strictly inside the 8-px outline strip via `run_sharp_pixel`.

    Never modifies `cut_state.fg`, `cut_state.zone`, `cut_state.owner_map`, `cut_state.mats`,
    `cut_state.wa`, or `cut_state.wb`.
    """
    H4, W4 = 2 * grid.H, 2 * grid.W
    fg4_in = cut_state.fg4_pre_pull.to(device).bool()
    bar4 = ops.u2(cut_state.bar.to(device).bool())
    side_b = (~fg4_in) & (~bar4)

    if not bool(fg4_in.any()) or not bool(side_b.any()):
        return {"applied": False, "reason": "empty_fg_or_bg", "changed_px": 0, "to_fg_px": 0, "to_bg_px": 0}

    fg4_u8 = fg4_in.detach().cpu().numpy().astype(np.uint8)
    k3_u8 = np.ones((3, 3), dtype=np.uint8)
    sp_outline_4k = (cv2.dilate(fg4_u8, k3_u8) ^ cv2.erode(fg4_u8, k3_u8)) > 0
    sp_needed_4k = _outline_needed_band_mask(sp_outline_4k, H4, W4)

    bw_res, grain_var_N, bw_status = get_or_compute_blur_width(
        eff_source, cut_state.frame_idx, cut_state.owner_map, motion_in, active_mask=sp_needed_4k, cache_dir=blur_cache_dir
    )
    sig_grain_t = _grain_var_to_sigma_tensor(grain_var_N, H4, W4, getattr(bw_res, "block_px", None), device)
    base_src, _, _ = _unwrap_source_frame(eff_source, cut_state.frame_idx)
    v_fg_np, _ = _full_motion_from_owner(cut_state.owner_map, base_src, H4, W4)
    v_fg_t = torch.from_numpy(v_fg_np).to(device)
    v_bg_t = _full_bg_motion_from_wa(cut_state.wa, cut_state.wb, base_src, H4, W4, device)
    Y4_f = eff_source.frame(cut_state.frame_idx)[0].to(device).float()

    order_vote_arg = (
        cut_state.edge_blur_order_vote4.to(device)
        if (edge_blur_order_on and cut_state.edge_blur_order_vote4 is not None)
        else None
    )

    sp = run_sharp_pixel(
        Y4_f,
        fg4_in,
        focus_map=bw_res,
        sigma_grain=sig_grain_t,
        region_b_mask=side_b,
        v_a=v_fg_t,
        v_b=v_bg_t,
        motion_unit="full_px",
        strip_radius_px=8,
        order_vote=order_vote_arg,
    )

    # Strict 8-px strip enforcement (zero changes outside strip or inside black bars!)
    in_strip = sp.outline_strip_mask & (~bar4)
    vote_fg = in_strip & (sp.owner_vote > 0)
    vote_bg = in_strip & (sp.owner_vote < 0)
    fg4_new = torch.where(vote_fg, torch.ones_like(fg4_in), torch.where(vote_bg, torch.zeros_like(fg4_in), fg4_in))

    to_fg = int((fg4_new & (~fg4_in)).sum().item())
    to_bg = int(((~fg4_new) & fg4_in).sum().item())
    cut_state.fg4_pre_pull = fg4_new

    return {
        "applied": True,
        "blur_cache_status": bw_status,
        "order_vote_passed": bool(order_vote_arg is not None),
        "n_eligible_px": int(sp.diagnostics.get("n_eligible_px", 0)),
        "n_voted_px": int(sp.diagnostics.get("n_voted_px", 0)),
        "to_fg_px": to_fg,
        "to_bg_px": to_bg,
        "changed_px": to_fg + to_bg,
        "abstain_reasons": dict(sp.abstain_reasons),
    }


__all__ = [
    "BLUR_WIDTH_UNIT_VERSION",
    "ORDER_DECIDED_LEV",
    "compute_vpv_grain_split_N",
    "reset_focus_face_runtime_state",
    "get_face_absent_total",
    "get_or_compute_blur_width",
    "resolve_face_mask_path",
    "resolve_face_mask_for_frame",
    "apply_face_whole_round0",
    "apply_edge_blur_order_round0",
    "apply_sharp_pixel_final",
    "save_dispute_map",
]
