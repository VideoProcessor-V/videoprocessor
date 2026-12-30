"""blur_width_sheet.py: Real 9-place contact sheet & quantitative diagnostics for VP-V Entry #35 & #36.

Runs pure-CPU `stations/blur_width.py` (loaded directly via `importlib.util.spec_from_file_location`
so frozen `stations/__init__.py` / `torch` is NEVER imported!) on all 9 Entry #34/#35 places:
  O04, O05, O06, B18, B21, B17, O13, Jockey_247, ReadySetGo_362

Inputs per place (100% real shared products / disk fields, ZERO synthetic shortcuts):
  - Native YUV420 luma via `focus_face_bridge.read_native_yuv420_frame` (8-bit << 2 -> 10-bit).
  - Shared-product block grain variance `N` via exact pure-CPU mirror of VP-V `GrainSplit` v5
    (`C:\\dev\\vp-train2-build\\src\\VP-V\\modules\\repair\\grain_split\\GrainSplit.h`).
  - Real disk motion fields:
      * Races (`Jockey_247`, `ReadySetGo_362`): `soft/owner/maps/v5/<pid>_<k>.pt` (`va, vb` per `spacing` frames).
      * Film places (`O04, O05, O06, B18, B21, B17, O13`): `soft/stock/own_film/fields/<pid>_<mode>_<k>.npz`
        with exact `own_film.py:8` 2x-centered 4K coordinate & velocity transform and `fwd[..., 2]` trust mask.
  - Verbatim dumped product `.bin` files for Old `kFocusMap` v2 and `kFaceMask` v1.

Outputs:
  1. `inputs/sheets/blur_width_vs_v2_sheet.png`   — 9-place 4-column comparison sheet (1784 px <= 1800 px)
  2. `inputs/sheets/blur_width_vs_v2_detail.png`  — 5-place zoomed detail sheet (Jockey, ReadySetGo, O04, O05, O06)
  3. `inputs/sheets/blur_width_vs_v2_metrics.json` — full per-place, face-vs-outside, race fg-vs-bg & card_spec JSON

Pure CPU only (`numpy`, `cv2`, stdlib). ZERO `torch`, ZERO CUDA/GPU, ZERO MSBuild.
"""
from __future__ import annotations

import argparse
from dataclasses import asdict
import importlib.util
import json
import math
import os
import re
import sys
import time
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np

_THIS_DIR = os.path.dirname(os.path.abspath(__file__))
if _THIS_DIR not in sys.path:
    sys.path.insert(0, _THIS_DIR)

import focus_face_bridge as ffb
import focus_face_sheet as ffs


def _load_blur_width_module():
    """Load `stations/blur_width.py` directly without importing `stations/__init__.py` (`torch`)."""
    mod_path = os.path.abspath(os.path.join(_THIS_DIR, "..", "stations", "blur_width.py"))
    if not os.path.isfile(mod_path):
        raise FileNotFoundError(f"Missing stations/blur_width.py at {mod_path}")
    spec = importlib.util.spec_from_file_location("blur_width", mod_path)
    if spec is None or spec.loader is None:
        raise ImportError(f"Failed to create module spec for {mod_path}")
    mod = importlib.util.module_from_spec(spec)
    sys.modules["blur_width"] = mod
    spec.loader.exec_module(mod)
    assert "torch" not in sys.modules, "ERROR: torch was imported!"
    return mod


bw = _load_blur_width_module()
assert "torch" not in sys.modules, "ERROR: torch was imported by focus_face helpers!"


# ==============================================================================
# Paths, Visualization Range & Sheet Constants
# ==============================================================================

OWN_FILM_DIR: str = r"D:\codex\reviews-scratch\soft\stock\own_film"
OWN_FILM_FIELDS_DIR: str = os.path.join(OWN_FILM_DIR, "fields")
# Exact set from own_film.py:10 (4K Meridian face places with [4, 6, 8, 10, 12, 14] mode-2 schedule)
OWN_FILM_BIG_O = frozenset({"O01", "O02", "O03", "O04", "O08", "O09", "O10", "O11", "O12", "O13"})

SHEET_W: int = ffs.SHEET_W  # 1784 <= 1800 px
SHEET_MAX_W: int = ffs.SHEET_MAX_W  # 1800 px
PANEL_W: int = ffs.PANEL_W  # 436 px
GAP: int = ffs.GAP  # 8 px
CONF_MIN: float = ffb.FOCUS_MAP_MIN_CONFIDENCE  # 0.3

# Reversed INFERNO display range for optical blur width (px):
# 0.7 px (sharp -> bright yellow) .. 6.0+ px (heavily blurred -> deep indigo/black)
WIDTH_VIS_LO_PX: float = 0.7
WIDTH_VIS_HI_PX: float = 6.0
UNKNOWN_GRAY_BGR: Tuple[int, int, int] = (48, 48, 48)
SWAMPED_CYAN_BGR: Tuple[int, int, int] = (255, 255, 0)  # Bright cyan in BGR

DETAIL_PLACES: Tuple[str, ...] = ("Jockey_247", "ReadySetGo_362", "O04", "O05", "O06")
TOP_FACE_SCORE_MIN: float = 0.70  # Separates real face (e.g. O04 0.90) from low-score FP (clock 0.52)


# ==============================================================================
# Exact Pure-CPU VP-V GrainSplit v5 Shared-Product Noise N (10-bit codes^2)
# ==============================================================================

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
    """Exact pure-CPU NumPy/OpenCV mirror of VP-V GrainSplit::Compute v5 block grain variance N (10-bit codes^2)."""
    y = y10.astype(np.float64, copy=False)
    h, w = y.shape
    b_px = ffb.focus_block_size_for(h)
    scale = b_px / 16.0
    bw_n = (w + b_px - 1) // b_px
    bh_n = (h + b_px - 1) // b_px

    # Base band via V3 half-res law (sigmaBase = 2.5 * scale)
    sigma_base = 2.5 * scale
    half_sigma = math.sqrt(max(sigma_base * sigma_base - 0.25, 0.0)) * 0.5
    k_base = _band_taps(half_sigma, factor=3.5, min_one=True, eps=1e-9)
    yh = _v3_half(y)
    gbh = cv2.sepFilter2D(yh, cv2.CV_64F, k_base, k_base, borderType=cv2.BORDER_REPLICATE)
    base = _v3_low_at(gbh, h, w)
    d_sq = (y - base) ** 2

    # 4x4 sub-blocks per BxB block, mean of 4 quietest * grainCal(2.2)
    quiet = np.zeros((bh_n, bw_n), dtype=np.float64)
    sb = b_px // 4
    fh_blk = h // b_px
    fw_blk = w // b_px
    if fh_blk > 0 and fw_blk > 0:
        sub = d_sq[: fh_blk * b_px, : fw_blk * b_px].reshape(fh_blk, 4, sb, fw_blk, 4, sb)
        sub_means = sub.mean(axis=(2, 5)).transpose(0, 2, 1, 3).reshape(fh_blk, fw_blk, 16)
        part = np.partition(sub_means, 3, axis=-1)[..., :4]
        quiet[:fh_blk, :fw_blk] = 2.2 * part.mean(axis=-1)
    # Partial edge blocks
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

    # 5x5 neighborhood minimum (neighbourhood = 2)
    n_var = cv2.erode(quiet, np.ones((5, 5), dtype=np.uint8), borderType=cv2.BORDER_REPLICATE)

    # NLF cap (GrainSplit.h:281-386)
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
# Real Disk Motion Loaders (Races `om_v5` + Film `own_film/fields`)
# ==============================================================================

def _own_film_frame_list(place: Mapping[str, Any], mode: int) -> List[int]:
    """Exact mirror of `own_film.py:15-17` stored-frame schedule for dynamic `k` lookup."""
    pid = str(place["id"])
    n_frames = int(place["n_frames"])
    if pid.startswith("B"):
        return list(range(0, n_frames, mode))
    if pid in OWN_FILM_BIG_O:
        return [0, 1, 6, 11, 16, 17] if mode == 5 else [4, 6, 8, 10, 12, 14]
    return list(range(0, n_frames, mode))


def _resolve_own_film_npz(
    place: Mapping[str, Any],
    stored_idx: int,
    fields_dir: str = OWN_FILM_FIELDS_DIR,
) -> Tuple[int, int, str]:
    """Dynamically find `(mode, k, npz_path)` matching `stored_idx` (smallest available `mode`)."""
    pid = str(place["id"])
    pat = re.compile(rf"^{re.escape(pid)}_(\d+)_(\d+)\.npz$")
    modes_avail = set()
    if os.path.isdir(fields_dir):
        for fname in os.listdir(fields_dir):
            m = pat.match(fname)
            if m:
                modes_avail.add(int(m.group(1)))

    for mode in sorted(modes_avail):
        fr_list = _own_film_frame_list(place, mode)
        if stored_idx not in fr_list:
            continue
        k = fr_list.index(stored_idx)
        cand = os.path.join(fields_dir, f"{pid}_{mode}_{k}.npz")
        if os.path.isfile(cand):
            return mode, k, cand

    raise FileNotFoundError(
        f"No own_film motion .npz matching {pid} stored_idx={stored_idx} in {fields_dir} "
        f"(available modes={sorted(modes_avail)})"
    )


def resolve_race_film_k(place: Mapping[str, Any], frame_idx: int) -> int:
    """Resolve exact race film-frame index `k` via shared `focus_face_sheet.resolve_race_film_k`."""
    return ffs.resolve_race_film_k(place, frame_idx)


def resolve_owner_map_path(
    place: Mapping[str, Any],
    frame_idx: int,
    owner_maps_dir: str = ffs.OWNER_MAPS_V5_DIR,
) -> Tuple[str, int]:
    """Resolve exact race owner-map path `<pid>_<k>.pt` and film-frame index `k`."""
    return ffs.resolve_owner_map_path(place, frame_idx, owner_maps_dir=owner_maps_dir)


def resolve_t2_mask_path(
    place: Mapping[str, Any],
    frame_idx: int,
    t2_dir: str = ffs.REPAIR_FLD_DIR,
) -> Tuple[str, int]:
    """Resolve exact `T2_v5` thing-label path for `(place, frame_idx)` and film-frame index `k`."""
    return ffs.resolve_t2_mask_path(place, frame_idx, t2_dir=t2_dir)


def load_place_motion(
    place: Mapping[str, Any],
    stored_idx: int,
    owner_maps_dir: str = ffs.OWNER_MAPS_V5_DIR,
    own_film_fields_dir: str = OWN_FILM_FIELDS_DIR,
) -> Tuple[np.ndarray, Optional[np.ndarray], Dict[str, Any]]:
    """Load real full-res velocity `motion_xy` (px/frame) and optional `motion_trust` from disk."""
    pid = str(place["id"])
    w, h = int(place["width"]), int(place["height"])
    group = str(place["group"])

    if group == "races":
        om_path, k = resolve_owner_map_path(place, stored_idx, owner_maps_dir=owner_maps_dir)
        if not os.path.isfile(om_path):
            raise FileNotFoundError(
                f"Missing race owner map for {pid} stored_idx={stored_idx} (k={k}): {om_path}"
            )
        om = ffs._load_pt_numpy(om_path)
        va = om["va"].astype(np.float32)
        vb = om["vb"].astype(np.float32)
        spacing = int(place.get("spacing", 5))
        scale = 2.0 / float(spacing)

        fa = np.isfinite(va[0]) & np.isfinite(va[1])
        fb = np.isfinite(vb[0]) & np.isfinite(vb[1])
        both = fa & fb
        only_a = fa & (~fb)
        only_b = (~fa) & fb
        any_fin = fa | fb

        v = np.full_like(va, np.nan, dtype=np.float32)
        v[:, both] = 0.5 * (va[:, both] - vb[:, both]) * np.float32(scale)
        v[:, only_a] = va[:, only_a] * np.float32(scale)
        v[:, only_b] = -vb[:, only_b] * np.float32(scale)

        spd = np.hypot(v[0, any_fin], v[1, any_fin]) if np.any(any_fin) else np.empty(0, dtype=np.float32)
        info = {
            "motion_source": "owner_map_v5",
            "motion_file": om_path,
            "motion_mode": spacing,
            "motion_k": int(k),
            "motion_spatial_scale": 2.0,
            "motion_trusted_frac": round(float(any_fin.mean()), 4),
            "motion_speed_p50_px": round(float(np.median(spd)), 3) if spd.size > 0 else None,
            "motion_speed_p90_px": round(float(np.percentile(spd, 90)), 3) if spd.size > 0 else None,
            "motion_trust_applied": False,
        }
        return v, None, info

    # Film places: own_film/fields/<pid>_<mode>_<k>.npz
    mode, k, npz_path = _resolve_own_film_npz(place, stored_idx, fields_dir=own_film_fields_dir)
    z = np.load(npz_path)
    fwd = z["fwd"].astype(np.float32)  # (135, 240, 4) on 16-px 4K grid
    if fwd.ndim != 3 or fwd.shape[2] < 3:
        raise ValueError(f"Unexpected own_film fwd shape {fwd.shape} in {npz_path}")

    t_raw = fwd[:, :, 2]
    t_ok = np.isfinite(fwd[:, :, 0]) & np.isfinite(fwd[:, :, 1]) & np.isfinite(t_raw) & (t_raw >= 0.5)

    if w <= 2048:
        # Per own_film.py:8: 1920/2048 wide sources upscaled x2 and centered inside 3840x2160 canvas.
        spatial_scale = 2.0
        vel_div = 2.0 * float(mode)
        pad_top = (2160 - 2 * h) // 2
        pad_left = (3840 - 2 * w) // 2

        x_4k = pad_left + 2.0 * (np.arange(w, dtype=np.float32) + 0.5) - 0.5
        y_4k = pad_top + 2.0 * (np.arange(h, dtype=np.float32) + 0.5) - 0.5
        gx = x_4k / np.float32(16.0) - np.float32(0.5)
        gy = y_4k / np.float32(16.0) - np.float32(0.5)
        map_x = np.ascontiguousarray(np.broadcast_to(gx[None, :], (h, w)), dtype=np.float32)
        map_y = np.ascontiguousarray(np.broadcast_to(gy[:, None], (h, w)), dtype=np.float32)

        trust_nat = cv2.remap(t_raw, map_x, map_y, cv2.INTER_NEAREST, borderMode=cv2.BORDER_REPLICATE)
        # Normalized bilinear over trusted cells only so untrusted dark-wall spikes never bleed:
        vx_c = np.where(t_ok, fwd[:, :, 0] / np.float32(vel_div), np.float32(0.0)).astype(np.float32)
        vy_c = np.where(t_ok, fwd[:, :, 1] / np.float32(vel_div), np.float32(0.0)).astype(np.float32)
        den = cv2.remap(t_ok.astype(np.float32), map_x, map_y, cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE)
        vx_num = cv2.remap(vx_c, map_x, map_y, cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE)
        vy_num = cv2.remap(vy_c, map_x, map_y, cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE)
        ok_nat = np.isfinite(trust_nat) & (trust_nat >= 0.5) & (den > 1e-6)
        vx_nat = np.where(ok_nat, vx_num / np.maximum(den, np.float32(1e-6)), np.nan).astype(np.float32)
        vy_nat = np.where(ok_nat, vy_num / np.maximum(den, np.float32(1e-6)), np.nan).astype(np.float32)

        mot_xy = np.stack([vx_nat, vy_nat], axis=0)
        mot_trust = trust_nat.astype(np.float32)
        spd = np.hypot(vx_nat[ok_nat], vy_nat[ok_nat]) if np.any(ok_nat) else np.empty(0, dtype=np.float32)
        trusted_frac = float(ok_nat.mean())
    else:
        # Native 4K (3840x2160): fwd is exact 16-px grid (135, 240); divide velocity by float(mode).
        spatial_scale = 1.0
        vel_div = float(mode)
        vx_g = np.where(t_ok, fwd[:, :, 0] / np.float32(vel_div), np.nan).astype(np.float32)
        vy_g = np.where(t_ok, fwd[:, :, 1] / np.float32(vel_div), np.nan).astype(np.float32)
        mot_xy = np.stack([vx_g, vy_g], axis=0)
        mot_trust = t_raw.astype(np.float32)
        spd = np.hypot(vx_g[t_ok], vy_g[t_ok]) if np.any(t_ok) else np.empty(0, dtype=np.float32)
        trusted_frac = float(t_ok.mean())

    info = {
        "motion_source": "own_film_fwd",
        "motion_file": npz_path,
        "motion_mode": int(mode),
        "motion_k": int(k),
        "motion_spatial_scale": spatial_scale,
        "motion_trusted_frac": round(trusted_frac, 4),
        "motion_speed_p50_px": round(float(np.median(spd)), 3) if spd.size > 0 else None,
        "motion_speed_p90_px": round(float(np.percentile(spd, 90)), 3) if spd.size > 0 else None,
        "motion_trust_applied": True,
    }
    return mot_xy, mot_trust, info


# ==============================================================================
# Quantitative Diagnostics Helpers
# ==============================================================================

def _pct_dict(vals: np.ndarray) -> Optional[Dict[str, float]]:
    fin = vals[np.isfinite(vals)]
    if fin.size == 0:
        return None
    ps = np.percentile(fin.astype(np.float64), [10, 25, 50, 75, 90])
    return {
        "p10": round(float(ps[0]), 4),
        "p25": round(float(ps[1]), 4),
        "p50": round(float(ps[2]), 4),
        "p75": round(float(ps[3]), 4),
        "p90": round(float(ps[4]), 4),
    }


def _boxes_pixel_mask(boxes: Sequence[Mapping[str, float]], h: int, w: int) -> np.ndarray:
    mask = np.zeros((h, w), dtype=bool)
    for b in boxes:
        x0 = max(0, int(math.floor(float(b["x0"]))))
        y0 = max(0, int(math.floor(float(b["y0"]))))
        x1 = min(w, int(math.ceil(float(b["x1"]))))
        y1 = min(h, int(math.ceil(float(b["y1"]))))
        if x1 > x0 and y1 > y0:
            mask[y0:y1, x0:x1] = True
    return mask


def _summarize_face_vs_outside(
    boxes: Sequence[Mapping[str, float]],
    fm: Mapping[str, Any],
    res: Any,
    h: int,
    w: int,
) -> Optional[Dict[str, Any]]:
    if not boxes:
        return None

    def _eval_subset(sub_boxes: Sequence[Mapping[str, float]]) -> Dict[str, Any]:
        # Old kFocusMap v2 (conf >= 0.3)
        block_px = int(fm["block_px"])
        gw, gh = int(fm["gw"]), int(fm["gh"])
        conf_blk = fm["valid"] & (fm["confidence"] >= np.float32(CONF_MIN))
        fmask_blk = ffs._face_block_mask(sub_boxes, block_px, gw, gh)
        v2_in = fm["in_focus"][conf_blk & fmask_blk]
        v2_out = fm["in_focus"][conf_blk & (~fmask_blk)]
        v2_in_m = float(v2_in.mean()) if v2_in.size > 0 else None
        v2_out_m = float(v2_out.mean()) if v2_out.size > 0 else None

        # New blur_width (full-res pixel-exact areas & edges)
        fmask_px = _boxes_pixel_mask(sub_boxes, h, w)
        in_area_mask = fmask_px & res.areas.valid
        out_area_mask = (~fmask_px) & res.areas.valid
        bw_in = res.areas.width_px[in_area_mask]
        bw_out = res.areas.width_px[out_area_mask]
        bw_in_med = float(np.median(bw_in)) if bw_in.size > 0 else None
        bw_out_med = float(np.median(bw_out)) if bw_out.size > 0 else None

        in_edge = res.edges.width_px[fmask_px & res.edges.edge_mask]
        out_edge = res.edges.width_px[(~fmask_px) & res.edges.edge_mask]
        e_in_med = float(np.median(in_edge)) if in_edge.size > 0 else None
        e_out_med = float(np.median(out_edge)) if out_edge.size > 0 else None

        return {
            "box_count": len(sub_boxes),
            "old_v2": {
                "inside_confident_blocks": int(v2_in.size),
                "outside_confident_blocks": int(v2_out.size),
                "inside_mean_in_focus": round(v2_in_m, 4) if v2_in_m is not None else None,
                "outside_mean_in_focus": round(v2_out_m, 4) if v2_out_m is not None else None,
                "delta_inside_minus_outside": (
                    round(v2_in_m - v2_out_m, 4) if (v2_in_m is not None and v2_out_m is not None) else None
                ),
            },
            "new_blur_width": {
                "inside_area_valid_frac": round(float(in_area_mask.sum()) / float(max(1, int(fmask_px.sum()))), 4),
                "outside_area_valid_frac": round(float(out_area_mask.sum()) / float(max(1, int((~fmask_px).sum()))), 4),
                "inside_area_median_px": round(bw_in_med, 4) if bw_in_med is not None else None,
                "outside_area_median_px": round(bw_out_med, 4) if bw_out_med is not None else None,
                "outside_minus_inside_area_px": (
                    round(bw_out_med - bw_in_med, 4) if (bw_in_med is not None and bw_out_med is not None) else None
                ),
                "outside_over_inside_area_ratio": (
                    round(bw_out_med / max(bw_in_med, 1e-6), 4) if (bw_in_med is not None and bw_out_med is not None) else None
                ),
                "inside_edge_count": int(in_edge.size),
                "outside_edge_count": int(out_edge.size),
                "inside_edge_median_px": round(e_in_med, 4) if e_in_med is not None else None,
                "outside_edge_median_px": round(e_out_med, 4) if e_out_med is not None else None,
                "outside_minus_inside_edge_px": (
                    round(e_out_med - e_in_med, 4) if (e_in_med is not None and e_out_med is not None) else None
                ),
            },
        }

    per_box = []
    for idx, b in enumerate(boxes):
        sub = _eval_subset([b])
        per_box.append(
            {
                "box_index": idx,
                "score": round(float(b["score"]), 4),
                "rect": [round(float(b["x0"]), 1), round(float(b["y0"]), 1), round(float(b["x1"]), 1), round(float(b["y1"]), 1)],
                "old_v2_inside_mean_in_focus": sub["old_v2"]["inside_mean_in_focus"],
                "new_inside_area_median_px": sub["new_blur_width"]["inside_area_median_px"],
                "new_inside_edge_median_px": sub["new_blur_width"]["inside_edge_median_px"],
                "new_inside_area_valid_frac": sub["new_blur_width"]["inside_area_valid_frac"],
            }
        )

    out: Dict[str, Any] = {
        "all_boxes": _eval_subset(boxes),
        "per_box": per_box,
    }
    high_boxes = [b for b in boxes if float(b["score"]) >= TOP_FACE_SCORE_MIN]
    if high_boxes and len(high_boxes) != len(boxes):
        out["high_score_faces_only"] = {
            "score_threshold": TOP_FACE_SCORE_MIN,
            **_eval_subset(high_boxes),
        }
    return out


def _summarize_race_fg_vs_bg(
    pid: str,
    y10: np.ndarray,
    n_grid: np.ndarray,
    mot_xy: np.ndarray,
    fm: Mapping[str, Any],
    res_unlabeled: Any,
    owner_maps_dir: str = ffs.OWNER_MAPS_V5_DIR,
    repair_fld_dir: str = ffs.REPAIR_FLD_DIR,
    *,
    place: Optional[Mapping[str, Any]] = None,
    stored_idx: Optional[int] = None,
) -> Dict[str, Any]:
    """Compare foreground vs camera-panned background on races using `om_v5` and `T2_v5`
    (both unlabeled `blur_width` readout AND secondary `piece_labels=T2_v5` diagnostic run)."""
    h, w = y10.shape
    hh, hw = h // 2, w // 2
    place_rec: Mapping[str, Any] = place if place is not None else {"id": pid}
    if stored_idx is not None:
        fi = int(stored_idx)
    elif place is not None and place.get("sheet_frame_idx") is not None:
        fi = int(place["sheet_frame_idx"])
    elif place is not None and place.get("start_frame") is not None:
        fi = int(place["start_frame"])
    else:
        raise ValueError(
            f"_summarize_race_fg_vs_bg({pid!r}) requires stored_idx or place with "
            "sheet_frame_idx/start_frame (never hardcodes k=0)"
        )
    om_path, resolved_k = resolve_owner_map_path(place_rec, fi, owner_maps_dir=owner_maps_dir)
    t2_path, _ = resolve_t2_mask_path(place_rec, fi, t2_dir=repair_fld_dir)
    old_probe = ffs._compute_motion_blur_leakage_probe(
        pid,
        w,
        h,
        fm,
        owner_maps_dir=owner_maps_dir,
        repair_fld_dir=repair_fld_dir,
        place=place_rec,
        frame_idx=fi,
    )

    def _eval_mask_half(fg_half: np.ndarray, fin_half: np.ndarray, res: Any) -> Dict[str, Any]:
        fg_full = np.repeat(np.repeat(fg_half.astype(bool), 2, axis=0), 2, axis=1)
        fin_full = np.repeat(np.repeat(fin_half.astype(bool), 2, axis=0), 2, axis=1)
        bg_full = fin_full & (~fg_full)

        fg_a_ok = fg_full & res.areas.valid
        bg_a_ok = bg_full & res.areas.valid
        fg_aw = res.areas.width_px[fg_a_ok]
        bg_aw = res.areas.width_px[bg_a_ok]

        fg_e_ok = fg_full & res.edges.edge_mask
        bg_e_ok = bg_full & res.edges.edge_mask
        fg_ew = res.edges.width_px[fg_e_ok]
        bg_ew = res.edges.width_px[bg_e_ok]

        fg_sw = int(np.count_nonzero(fg_full & res.edges.motion_swamped_mask))
        bg_sw = int(np.count_nonzero(bg_full & res.edges.motion_swamped_mask))
        fg_cand = int(np.count_nonzero(fg_full & res.edges.candidate_edge_mask))
        bg_cand = int(np.count_nonzero(bg_full & res.edges.candidate_edge_mask))

        fg_am = float(np.median(fg_aw)) if fg_aw.size > 0 else None
        bg_am = float(np.median(bg_aw)) if bg_aw.size > 0 else None
        fg_em = float(np.median(fg_ew)) if fg_ew.size > 0 else None
        bg_em = float(np.median(bg_ew)) if bg_ew.size > 0 else None

        return {
            "fg_area_valid_frac": round(float(fg_a_ok.sum()) / float(max(1, int(fg_full.sum()))), 4),
            "bg_area_valid_frac": round(float(bg_a_ok.sum()) / float(max(1, int(bg_full.sum()))), 4),
            "fg_area_median_px": round(fg_am, 4) if fg_am is not None else None,
            "bg_area_median_px": round(bg_am, 4) if bg_am is not None else None,
            "bg_minus_fg_area_px": round(bg_am - fg_am, 4) if (fg_am is not None and bg_am is not None) else None,
            "fg_valid_edges": int(fg_ew.size),
            "bg_valid_edges": int(bg_ew.size),
            "fg_edge_median_px": round(fg_em, 4) if fg_em is not None else None,
            "bg_edge_median_px": round(bg_em, 4) if bg_em is not None else None,
            "fg_swamped_edges": fg_sw,
            "bg_swamped_edges": bg_sw,
            "fg_swamped_frac_of_cand": round(fg_sw / float(max(1, fg_cand)), 4),
            "bg_swamped_frac_of_cand": round(bg_sw / float(max(1, bg_cand)), 4),
        }

    out: Dict[str, Any] = {"frame_idx": fi, "film_k": int(resolved_k), "old_v2_probe": old_probe}

    # 1. Owner-map v5 fg/bg mask (unlabeled blur_width readout)
    if os.path.isfile(om_path):
        om = ffs._load_pt_numpy(om_path)
        va = om["va"].astype(np.float32)
        vb = om["vb"].astype(np.float32)
        wa_raw = om["wa"].astype(np.float32)
        wb_raw = om["wb"].astype(np.float32)
        q_raw = om["q"].astype(np.float32)
        wa = np.stack(
            [
                cv2.resize(wa_raw[0], (hw, hh), interpolation=cv2.INTER_LINEAR),
                cv2.resize(wa_raw[1], (hw, hh), interpolation=cv2.INTER_LINEAR),
            ],
            axis=0,
        )
        wb = np.stack(
            [
                cv2.resize(wb_raw[0], (hw, hh), interpolation=cv2.INTER_LINEAR),
                cv2.resize(wb_raw[1], (hw, hh), interpolation=cv2.INTER_LINEAR),
            ],
            axis=0,
        )
        q_up = np.repeat(np.repeat(q_raw, 4, axis=0), 4, axis=1)
        wa_norm = np.linalg.norm(wa, axis=0)
        d = np.minimum(np.linalg.norm(va - wa, axis=0), np.linalg.norm(vb - wb, axis=0))
        thr = ffs.OWNER_FG_TOL_PX + ffs.OWNER_FG_REL_SLOPE * wa_norm
        fin_px = np.isfinite(d) & np.isfinite(thr) & np.isfinite(q_up)
        fg_om = fin_px & (d > thr) & (q_up > 0.0)
        out["unlabeled_on_om_v5"] = _eval_mask_half(fg_om, fin_px, res_unlabeled)

    # 2. Thing labels T2_v5: unlabeled readout + secondary piece_labels=T2_v5 diagnostic run
    if os.path.isfile(t2_path):
        t2 = ffs._load_pt_numpy(t2_path)
        t2_fin = np.isfinite(t2)
        t2_fg = t2_fin & (t2 > 0)
        out["unlabeled_on_T2_v5"] = _eval_mask_half(t2_fg, t2_fin, res_unlabeled)

        t2_full = np.repeat(np.repeat(np.where(t2_fin, t2, 0).astype(np.int32), 2, axis=0), 2, axis=1)
        ts_p = time.perf_counter()
        res_labeled = bw.compute_blur_width(
            y10, grain_var_N=n_grid, motion_xy=mot_xy, piece_labels=t2_full, bits=10
        )
        p_sec = time.perf_counter() - ts_p
        piece_summaries = []
        for piece_id, ps in sorted(res_labeled.areas.piece_stats.items()):
            piece_summaries.append(
                {
                    "piece_id": int(piece_id),
                    "role": "background" if piece_id == 0 else "foreground_piece",
                    "valid": bool(ps.valid),
                    "width_px": round(float(ps.width_px), 4) if math.isfinite(ps.width_px) else None,
                    "relative_width": round(float(ps.relative_width), 4) if math.isfinite(ps.relative_width) else None,
                    "confidence": round(float(ps.confidence), 4),
                    "inner_edge_count": int(ps.inner_edge_count),
                    "excluded_outline_edge_count": int(ps.excluded_outline_edge_count),
                    "motion_swamped_edge_count": int(ps.motion_swamped_edge_count),
                }
            )
        out["piece_labels_T2_v5_diagnostic"] = {
            "source": t2_path,
            "runtime_sec": round(p_sec, 3),
            "readout": _eval_mask_half(t2_fg, t2_fin, res_labeled),
            "piece_count": len(piece_summaries),
            "pieces": piece_summaries,
        }

    return out


# ==============================================================================
# Visualization Rendering (Reversed INFERNO [0.7..6.0 px] + Dark-Gray Unknown + Cyan Swamped)
# ==============================================================================

def _render_width_bgr(width_px: np.ndarray, valid: np.ndarray) -> np.ndarray:
    """Map optical blur width `[0.7, 6.0] px` onto reversed INFERNO (bright yellow = sharp, dark = blurred);
    paint `unknown` (`~valid`) unmistakable solid dark gray `(48, 48, 48)`."""
    ok = valid & np.isfinite(width_px)
    t = np.clip((np.where(ok, width_px, WIDTH_VIS_LO_PX) - WIDTH_VIS_LO_PX) / (WIDTH_VIS_HI_PX - WIDTH_VIS_LO_PX), 0.0, 1.0)
    u8 = np.clip(np.rint((1.0 - t) * 255.0), 0.0, 255.0).astype(np.uint8)
    bgr = cv2.applyColorMap(u8, cv2.COLORMAP_INFERNO)
    bgr[~ok] = UNKNOWN_GRAY_BGR
    return bgr


def _render_edges_crop_panel(
    y10_crop: np.ndarray,
    edge_mask_crop: np.ndarray,
    width_crop: np.ndarray,
    swamped_crop: np.ndarray,
    panel_w: int,
    panel_h: int,
) -> np.ndarray:
    """Render dimmed 0.35*luma background with crisp reversed-INFERNO valid edges + bright CYAN motion-swamped edges."""
    gray = np.clip((y10_crop.astype(np.float32) - 64.0) * (255.0 / 876.0), 0.0, 255.0)
    dim = np.clip(gray * 0.35, 0.0, 255.0).astype(np.uint8)
    dim_rs = cv2.resize(dim, (panel_w, panel_h), interpolation=cv2.INTER_AREA)
    panel = cv2.cvtColor(dim_rs, cv2.COLOR_GRAY2BGR)

    # Dilate by 1 px at native crop res so edges stay sharp & readable on 4K crops:
    k3 = np.ones((3, 3), dtype=np.uint8)
    valid_e = edge_mask_crop & np.isfinite(width_crop)
    v_u8 = cv2.dilate(valid_e.astype(np.uint8), k3)
    s_u8 = cv2.dilate(swamped_crop.astype(np.uint8), k3)

    # Downsample valid edge widths without NaN bleed via normalized INTER_AREA pooling:
    w_fill = np.where(valid_e, width_crop, 0.0).astype(np.float32)
    w_dil_num = cv2.dilate(w_fill, k3)
    v_den_p = cv2.resize(v_u8.astype(np.float32), (panel_w, panel_h), interpolation=cv2.INTER_AREA)
    w_num_p = cv2.resize(w_dil_num, (panel_w, panel_h), interpolation=cv2.INTER_AREA)
    v_panel = v_den_p > 0.05
    if np.any(v_panel):
        w_p = np.full((panel_h, panel_w), np.nan, dtype=np.float32)
        w_p[v_panel] = w_num_p[v_panel] / np.maximum(v_den_p[v_panel], 1e-6)
        e_bgr = _render_width_bgr(w_p, v_panel)
        panel[v_panel] = e_bgr[v_panel]

    s_den_p = cv2.resize(s_u8.astype(np.float32), (panel_w, panel_h), interpolation=cv2.INTER_AREA)
    s_panel = s_den_p > 0.05
    # Show cyan swamped edges unmistakably (where swamped density dominates or no valid edge covers it):
    s_draw = s_panel & ((~v_panel) | (s_den_p >= v_den_p))
    if np.any(s_draw):
        panel[s_draw] = SWAMPED_CYAN_BGR

    return panel


def _make_sheet_header(title: str, subtitle: str, include_cyan_swatch: bool = False) -> np.ndarray:
    hdr = np.full((102, SHEET_W, 3), 20, dtype=np.uint8)
    cv2.putText(hdr, title[:155], (12, 23), cv2.FONT_HERSHEY_SIMPLEX, 0.54, (255, 242, 185), 1, cv2.LINE_AA)
    cv2.putText(hdr, subtitle[:180], (12, 43), cv2.FONT_HERSHEY_SIMPLEX, 0.38, (205, 220, 230), 1, cv2.LINE_AA)

    cb_y0, cb_y1 = 64, 80
    # Colorbar 1: Old v2 in_focus (INFERNO)
    cb1_x0, cb1_w = 12, 260
    ramp = np.linspace(0, 255, cb1_w, dtype=np.uint8)[None, :]
    ramp2d = np.repeat(ramp, cb_y1 - cb_y0, axis=0)
    hdr[cb_y0:cb_y1, cb1_x0 : cb1_x0 + cb1_w] = cv2.applyColorMap(ramp2d, cv2.COLORMAP_INFERNO)
    cv2.rectangle(hdr, (cb1_x0, cb_y0), (cb1_x0 + cb1_w - 1, cb_y1 - 1), (110, 110, 110), 1)
    cv2.putText(hdr, "Old v2 in_focus (0=blur -> 1=sharp)", (cb1_x0, cb_y0 - 4), cv2.FONT_HERSHEY_SIMPLEX, 0.35, (235, 235, 235), 1, cv2.LINE_AA)
    cv2.putText(hdr, "0.0", (cb1_x0, cb_y1 + 13), cv2.FONT_HERSHEY_SIMPLEX, 0.32, (200, 200, 200), 1, cv2.LINE_AA)
    cv2.putText(hdr, "0.5", (cb1_x0 + cb1_w // 2 - 10, cb_y1 + 13), cv2.FONT_HERSHEY_SIMPLEX, 0.32, (200, 200, 200), 1, cv2.LINE_AA)
    cv2.putText(hdr, "1.0", (cb1_x0 + cb1_w - 18, cb_y1 + 13), cv2.FONT_HERSHEY_SIMPLEX, 0.32, (200, 200, 200), 1, cv2.LINE_AA)

    # Colorbar 2: New blur_width reversed INFERNO (0.7 sharp yellow -> 6.0+ blurred dark)
    cb2_x0, cb2_w = 310, 320
    ramp_rev = np.linspace(255, 0, cb2_w, dtype=np.uint8)[None, :]
    ramp_rev2d = np.repeat(ramp_rev, cb_y1 - cb_y0, axis=0)
    hdr[cb_y0:cb_y1, cb2_x0 : cb2_x0 + cb2_w] = cv2.applyColorMap(ramp_rev2d, cv2.COLORMAP_INFERNO)
    cv2.rectangle(hdr, (cb2_x0, cb_y0), (cb2_x0 + cb2_w - 1, cb_y1 - 1), (110, 110, 110), 1)
    cv2.putText(hdr, "New blur_width (px): sharp 0.7 -> blurred 6.0+", (cb2_x0, cb_y0 - 4), cv2.FONT_HERSHEY_SIMPLEX, 0.35, (235, 235, 235), 1, cv2.LINE_AA)
    for lbl, val in (("0.7px", 0.7), ("2.0", 2.0), ("3.5", 3.5), ("6.0+px", 6.0)):
        frac = (val - WIDTH_VIS_LO_PX) / (WIDTH_VIS_HI_PX - WIDTH_VIS_LO_PX)
        tx = cb2_x0 + int(round(frac * (cb2_w - 34)))
        cv2.putText(hdr, lbl, (tx, cb_y1 + 13), cv2.FONT_HERSHEY_SIMPLEX, 0.32, (200, 200, 200), 1, cv2.LINE_AA)

    # Colorbar 3: Confidence grayscale + 0.3 green tick
    cb3_x0, cb3_w = 670, 250
    ramp_c = np.linspace(0, 255, cb3_w, dtype=np.uint8)[None, :]
    ramp_c2d = np.repeat(ramp_c, cb_y1 - cb_y0, axis=0)
    hdr[cb_y0:cb_y1, cb3_x0 : cb3_x0 + cb3_w] = cv2.cvtColor(ramp_c2d, cv2.COLOR_GRAY2BGR)
    cv2.rectangle(hdr, (cb3_x0, cb_y0), (cb3_x0 + cb3_w - 1, cb_y1 - 1), (110, 110, 110), 1)
    tick_x = cb3_x0 + int(round(CONF_MIN * (cb3_w - 1)))
    cv2.line(hdr, (tick_x, cb_y0 - 2), (tick_x, cb_y1 + 2), (0, 255, 0), 2)
    cv2.putText(hdr, f"Confidence (green = {CONF_MIN:.1f})", (cb3_x0, cb_y0 - 4), cv2.FONT_HERSHEY_SIMPLEX, 0.35, (235, 235, 235), 1, cv2.LINE_AA)
    cv2.putText(hdr, "0.0", (cb3_x0, cb_y1 + 13), cv2.FONT_HERSHEY_SIMPLEX, 0.32, (200, 200, 200), 1, cv2.LINE_AA)
    cv2.putText(hdr, f"{CONF_MIN:.1f}", (tick_x - 8, cb_y1 + 13), cv2.FONT_HERSHEY_SIMPLEX, 0.32, (80, 255, 80), 1, cv2.LINE_AA)
    cv2.putText(hdr, "1.0", (cb3_x0 + cb3_w - 18, cb_y1 + 13), cv2.FONT_HERSHEY_SIMPLEX, 0.32, (200, 200, 200), 1, cv2.LINE_AA)

    # Swatch: Unknown = dark gray (48, 48, 48)
    sx = 955
    cv2.rectangle(hdr, (sx, cb_y0), (sx + 20, cb_y1), UNKNOWN_GRAY_BGR, -1)
    cv2.rectangle(hdr, (sx, cb_y0), (sx + 20, cb_y1), (160, 160, 160), 1)
    cv2.putText(hdr, 'unknown / conf<0.3 (NEVER "sharp")', (sx + 26, cb_y1 - 3), cv2.FONT_HERSHEY_SIMPLEX, 0.36, (230, 230, 230), 1, cv2.LINE_AA)

    if include_cyan_swatch:
        cx_s = 1280
        cv2.rectangle(hdr, (cx_s, cb_y0), (cx_s + 20, cb_y1), SWAMPED_CYAN_BGR, -1)
        cv2.rectangle(hdr, (cx_s, cb_y0), (cx_s + 20, cb_y1), (180, 255, 255), 1)
        cv2.putText(hdr, "motion-swamped edge (abstained -> unknown)", (cx_s + 26, cb_y1 - 3), cv2.FONT_HERSHEY_SIMPLEX, 0.36, (255, 255, 160), 1, cv2.LINE_AA)
    else:
        cx_s = 1280
        cv2.putText(
            hdr,
            f"Card: {bw.BLUR_WIDTH_CARD_SPEC.card_ms_est:.1f}ms @4K RTX3050Ti | {bw.BLUR_WIDTH_CARD_SPEC.vram_mb_4k:.0f}MiB | TD 16px cells",
            (cx_s, cb_y1 - 3),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.35,
            (190, 235, 210),
            1,
            cv2.LINE_AA,
        )
    return hdr


# ==============================================================================
# Main Runner: 9-Place Contact Sheets & Quantitative Metrics JSON
# ==============================================================================

def build_blur_width_sheets(
    manifest_path: Optional[str] = None,
    base_dir: Optional[str] = None,
    out_png: Optional[str] = None,
    out_detail_png: Optional[str] = None,
    out_metrics: Optional[str] = None,
    owner_maps_dir: str = ffs.OWNER_MAPS_V5_DIR,
    repair_fld_dir: str = ffs.REPAIR_FLD_DIR,
    own_film_fields_dir: str = OWN_FILM_FIELDS_DIR,
) -> Dict[str, Any]:
    """Run pure-CPU `blur_width` across all 9 Entry #34/#35 places, render both sheets & write JSON."""
    assert "torch" not in sys.modules, "ERROR: torch imported!"
    inp_dir = os.path.abspath(base_dir or _THIS_DIR)
    manifest, places_by_id = ffb.load_places_manifest(manifest_path)
    sheet_ids: List[str] = list(manifest["sheet_places"])
    sheet_notes: Mapping[str, str] = manifest.get("sheet_notes", {})

    sheets_dir = os.path.join(inp_dir, "sheets")
    os.makedirs(sheets_dir, exist_ok=True)
    png_path = os.path.abspath(out_png or os.path.join(sheets_dir, "blur_width_vs_v2_sheet.png"))
    detail_path = os.path.abspath(out_detail_png or os.path.join(sheets_dir, "blur_width_vs_v2_detail.png"))
    metrics_path = os.path.abspath(out_metrics or os.path.join(sheets_dir, "blur_width_vs_v2_metrics.json"))
    for p in (png_path, detail_path, metrics_path):
        os.makedirs(os.path.dirname(p), exist_ok=True)

    main_canvas: List[np.ndarray] = [
        _make_sheet_header(
            f"Entry #35/#36: New blur_width (MS Zhuo-Sim + EZ MRS + erf motion deconv) vs Old kFocusMap v2 | commit {ffb.VPV_PRODUCT_COMMIT}",
            "Cols: Picture | Old kFocusMap v2 (conf>=0.3) | New blur_width Areas (px, unknown=dark gray) | New Confidence (0..1) | Real GrainSplit v5 N + disk motion",
            include_cyan_swatch=False,
        )
    ]

    metrics_by_place: Dict[str, Any] = {}
    detail_cache: Dict[str, Tuple[Dict[str, Any], int, np.ndarray, np.ndarray, Dict[str, Any], Dict[str, Any], Any]] = {}
    t_total0 = time.perf_counter()

    for row_num, pid in enumerate(sheet_ids, start=1):
        place = places_by_id[pid]
        stored_idx = int(place["sheet_frame_idx"])
        w, h = int(place["width"]), int(place["height"])
        bits = int(place["bits"])
        is_hdr = bool(place["hdr"])

        focus_bin = os.path.join(inp_dir, "focus_maps", pid, f"frame_{stored_idx:04d}.bin")
        focus_meta_path = os.path.join(inp_dir, "focus_maps", pid, f"frame_{stored_idx:04d}_meta.json")
        face_bin = os.path.join(inp_dir, "face_masks", pid, f"frame_{stored_idx:04d}.bin")
        face_meta_path = os.path.join(inp_dir, "face_masks", pid, f"frame_{stored_idx:04d}_meta.json")
        if not os.path.isfile(focus_bin) or not os.path.isfile(face_bin):
            raise FileNotFoundError(f"Missing dumped focus/face .bin for {pid} f{stored_idx}")

        ffs._verify_optional_sibling_meta(
            focus_meta_path, ffb.FOCUS_MAP_PRODUCT_ID, ffb.FOCUS_MAP_UNIT_VERSION, pid, stored_idx, w, h
        )
        ffs._verify_optional_sibling_meta(
            face_meta_path, ffb.FACE_MASK_PRODUCT_ID, ffb.FACE_MASK_UNIT_VERSION, pid, stored_idx, w, h
        )

        with open(focus_bin, "rb") as fh:
            fm = ffb.unpack_focus_map_bin(fh.read(), w, h)
        with open(face_bin, "rb") as fh:
            face = ffb.unpack_face_mask_bin(fh.read(), w, h)

        y10, uv10 = ffb.read_native_yuv420_frame(place, stored_idx)
        pic_bgr = ffb.yuv10_to_bgr8(y10, uv10, hdr=is_hdr)

        # Shared-product VP-V GrainSplit v5 noise variance N (10-bit codes^2):
        n_grid, gs_block_px = compute_vpv_grain_split_N(y10)
        # On 8-bit sources (<< 2 to 10-bit), single-frame GrainSplit v5 can collapse to 0.0 on flat
        # H.264-quantized blocks; enforce the exact uniform 8-bit quantization variance (4^2 / 12 = 4/3 codes^2):
        quant_floor_applied = bits == 8
        if quant_floor_applied:
            n_grid = np.maximum(n_grid, np.float32((4.0 ** 2) / 12.0))
        sig_n_grid = np.sqrt(np.maximum(n_grid, 0.0))
        ns_p10, ns_p50, ns_p90 = np.percentile(sig_n_grid, [10, 50, 90])

        # Real motion field from disk:
        mot_xy, mot_trust, mot_info = load_place_motion(
            place, stored_idx, owner_maps_dir=owner_maps_dir, own_film_fields_dir=own_film_fields_dir
        )

        # Run pure-CPU blur_width:
        t0 = time.perf_counter()
        res = bw.compute_blur_width(
            y10,
            grain_var_N=n_grid,
            motion_xy=mot_xy,
            motion_trust=mot_trust,
            bits=10,
        )
        rt_sec = time.perf_counter() - t0

        area_valid_frac = float(res.diagnostics["area_valid_fraction"])
        area_unknown_frac = 1.0 - area_valid_frac
        area_pcts = _pct_dict(res.areas.width_px[res.areas.valid])
        edge_pcts = _pct_dict(res.edges.width_px[res.edges.edge_mask])
        c16 = res.for_td_protect_focus()
        c16_valid_frac = float(np.count_nonzero(c16.valid)) / float(max(1, c16.valid.size))

        # Old v2 summary stats (conf >= 0.3):
        v2_conf_mask = fm["valid"] & (fm["confidence"] >= np.float32(CONF_MIN))
        v2_conf_frac = float(v2_conf_mask.mean())
        v2_conf_med = float(np.median(fm["in_focus"][v2_conf_mask])) if np.any(v2_conf_mask) else None

        face_cmp = _summarize_face_vs_outside(face["boxes"], fm, res, h, w)
        race_cmp = None
        if str(place["group"]) == "races":
            race_cmp = _summarize_race_fg_vs_bg(
                pid,
                y10,
                n_grid,
                mot_xy,
                fm,
                res,
                owner_maps_dir=owner_maps_dir,
                repair_fld_dir=repair_fld_dir,
                place=place,
                stored_idx=stored_idx,
            )

        sharpest_val = round(float(res.frame_sharpest_width_px), 4) if math.isfinite(res.frame_sharpest_width_px) else None
        place_entry: Dict[str, Any] = {
            "place_id": pid,
            "group": str(place["group"]),
            "stored_idx": stored_idx,
            "width": w,
            "height": h,
            "bits": bits,
            "hdr": is_hdr,
            "block_px": int(res.block_px),
            "grain_split_block_px": int(gs_block_px),
            "quant_floor_applied": bool(quant_floor_applied),
            "noise_sigma_10bit": {
                "p10": round(float(ns_p10), 4),
                "p50": round(float(ns_p50), 4),
                "p90": round(float(ns_p90), 4),
            },
            **mot_info,
            "frame_sharpest_width_px": sharpest_val,
            "candidate_edge_count": int(res.diagnostics["candidate_edge_count"]),
            "valid_edge_count": int(res.diagnostics["valid_edge_count"]),
            "confident_edge_count": int(res.diagnostics["confident_edge_count"]),
            "motion_swamped_edge_count": int(res.diagnostics["motion_swamped_edge_count"]),
            "untrusted_motion_edge_count": int(res.diagnostics["untrusted_motion_edge_count"]),
            "out_of_range_rejected_edge_count": int(res.diagnostics.get("out_of_range_rejected_edge_count", 0)),
            "area_valid_frac": round(area_valid_frac, 4),
            "area_unknown_frac": round(area_unknown_frac, 4),
            "area_width_percentiles": area_pcts,
            "edge_width_percentiles": edge_pcts,
            "cells_16px": {
                "cell_px": int(c16.cell_px),
                "shape": [int(c16.valid.shape[0]), int(c16.valid.shape[1])],
                "valid_frac": round(c16_valid_frac, 4),
                "unknown_frac": round(1.0 - c16_valid_frac, 4),
                "width_percentiles": _pct_dict(c16.width_px[c16.valid]),
            },
            "old_v2_summary": {
                "confident_frac": round(v2_conf_frac, 4),
                "confident_median_in_focus": round(v2_conf_med, 4) if v2_conf_med is not None else None,
            },
            "face_vs_outside": face_cmp,
            "race_fg_vs_bg": race_cmp,
            "runtime_sec": round(rt_sec, 3),
        }
        metrics_by_place[pid] = place_entry

        if pid in DETAIL_PLACES:
            detail_cache[pid] = (place, stored_idx, y10, pic_bgr, fm, face, res)

        # ---- Render Main Sheet Row ----
        panel_h = max(120, int(round(PANEL_W * (h / float(w)))))
        hdr_tag = "HDR" if is_hdr else "SDR"
        note = sheet_notes.get(pid, place.get("description") or place.get("kind") or "")
        spd_txt = f"{mot_info['motion_speed_p50_px']:.1f}px/f" if mot_info["motion_speed_p50_px"] is not None else "n/a"
        row_title = (
            f"#{row_num} {pid} [f{stored_idx}] | {w}x{h} {bits}b {hdr_tag} | "
            f"sig_n={ns_p50:.1f} (10b) | mot={mot_info['motion_source']} med={spd_txt} | {rt_sec:.2f}s | {note}"
        )
        rhdr = np.full((26, SHEET_W, 3), 38, dtype=np.uint8)
        cv2.putText(rhdr, row_title[:195], (10, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.40, (240, 245, 240), 1, cv2.LINE_AA)
        main_canvas.append(rhdr)

        # Col 1: Picture
        p1 = ffs._draw_top_bar(
            cv2.resize(pic_bgr, (PANEL_W, panel_h), interpolation=cv2.INTER_AREA),
            f"Picture ({w}x{h} {hdr_tag})",
            f"{pid} frame={stored_idx}",
        )

        # Col 2: Old kFocusMap v2 (conf >= 0.3 masked dark gray)
        v2_rgb = ffs._render_focus_rgb(fm["in_focus"], fm["valid"], conf_mask=v2_conf_mask)
        p2_raw = ffs._crop_grid_view(v2_rgb, w, h, (0, 0, w, h), PANEL_W, panel_h, fm["block_px"])
        v2_line2 = (
            f"conf>=0.3:{100.0 * v2_conf_frac:.0f}% med_in_focus={v2_conf_med:.2f}"
            if v2_conf_med is not None
            else "0 confident blocks (conf < 0.3)"
        )
        p2 = ffs._draw_top_bar(p2_raw, "Old kFocusMap v2 (conf>=0.3)", v2_line2)

        # Col 3: New blur_width Areas (px, reversed INFERNO, unknown=dark gray)
        bw_rgb = _render_width_bgr(res.areas.width_px, res.areas.valid)
        p3_raw = cv2.resize(bw_rgb, (PANEL_W, panel_h), interpolation=cv2.INTER_AREA)
        if area_pcts is not None:
            bw_line2 = (
                f"med={area_pcts['p50']:.2f}px p10={area_pcts['p10']:.2f} p90={area_pcts['p90']:.2f} | "
                f"unk={100.0 * area_unknown_frac:.0f}%"
            )
        else:
            bw_line2 = f"100% unknown (0 confident edges)"
        p3 = ffs._draw_top_bar(p3_raw, "New blur_width (px; dark gray=unknown)", bw_line2)

        # Col 4: New Confidence (0..1 grayscale) + rich stats bar
        c_bgr = ffs._render_conf_bgr(res.areas.confidence, res.areas.valid)
        p4_raw = cv2.resize(c_bgr, (PANEL_W, panel_h), interpolation=cv2.INTER_AREA)
        sh_txt = f"{sharpest_val:.2f}" if sharpest_val is not None else "NaN"
        med_txt = f"{area_pcts['p50']:.2f}" if area_pcts is not None else "NaN"
        c_line2 = (
            f"val:{100.0 * area_valid_frac:.0f}% unk:{100.0 * area_unknown_frac:.0f}% "
            f"med:{med_txt} p10:{sh_txt} sw:{int(res.diagnostics['motion_swamped_edge_count'])}"
        )
        p4 = ffs._draw_top_bar(p4_raw, "New Confidence (0..1)", c_line2)

        gap_c = np.full((panel_h, GAP, 3), 18, dtype=np.uint8)
        strip = np.hstack([gap_c, p1, gap_c, p2, gap_c, p3, gap_c, p4, gap_c])
        if strip.shape[1] != SHEET_W or strip.shape[1] > SHEET_MAX_W:
            raise AssertionError(f"Unexpected sheet width {strip.shape[1]} (expected {SHEET_W} <= {SHEET_MAX_W})")
        main_canvas.append(strip)
        main_canvas.append(np.full((GAP, SHEET_W, 3), 18, dtype=np.uint8))

        print(
            f"  [{row_num}/9] {pid:14s} | {rt_sec:5.2f}s | sig_n={ns_p50:4.1f} | "
            f"edges={res.diagnostics['valid_edge_count']:6d} sw={res.diagnostics['motion_swamped_edge_count']:5d} | "
            f"val={100*area_valid_frac:4.1f}% unk={100*area_unknown_frac:4.1f}% | "
            f"sharp_p10={sh_txt:>5s} med={med_txt:>5s}"
        )

    main_sheet = np.vstack(main_canvas)
    if not cv2.imwrite(png_path, main_sheet):
        raise RuntimeError(f"Failed to write main sheet PNG: {png_path}")

    # ==========================================================================
    # Sheet 2: Zoomed 5-Place Detail Sheet (Jockey_247, ReadySetGo_362, O04, O05, O06)
    # ==========================================================================
    detail_canvas: List[np.ndarray] = [
        _make_sheet_header(
            f"Entry #35/#36 Detail: Motion-Blur Deconv / Abstention & Face-vs-Background Separation | commit {ffb.VPV_PRODUCT_COMMIT}",
            "Cols: Picture Crop | Old kFocusMap v2 (conf>=0.3) | New blur_width Areas (px) | New Edges Only (px on 0.35*Y; cyan=motion-swamped)",
            include_cyan_swatch=True,
        )
    ]
    detail_crops_recorded: Dict[str, Any] = {}

    for d_pid in DETAIL_PLACES:
        if d_pid not in detail_cache:
            continue
        place, stored_idx, y10, pic_bgr, fm, face, res = detail_cache[d_pid]
        w, h = int(place["width"]), int(place["height"])
        if place.get("crop") is not None:
            crop = tuple(int(v) for v in place["crop"])
            crop_src = "manifest_crop"
        else:
            crop, crop_src = ffs._derive_face_or_center_crop(w, h, face["boxes"])
        cx, cy, cw, ch = crop
        detail_crops_recorded[d_pid] = {"crop": [cx, cy, cw, ch], "derivation": crop_src}

        panel_h = max(140, int(round(PANEL_W * (ch / float(cw)))))
        me = metrics_by_place[d_pid]
        extra = ""
        if me.get("race_fg_vs_bg") and me["race_fg_vs_bg"].get("unlabeled_on_om_v5"):
            ro = me["race_fg_vs_bg"]["unlabeled_on_om_v5"]
            fg_s = f"{ro['fg_area_median_px']:.2f}px" if ro["fg_area_median_px"] is not None else "unk"
            bg_s = f"{ro['bg_area_median_px']:.2f}px" if ro["bg_area_median_px"] is not None else "unk"
            extra = f" | fg={fg_s} bg={bg_s} bg_swamp={ro['bg_swamped_edges']} ({100*ro['bg_swamped_frac_of_cand']:.0f}%)"
        elif me.get("face_vs_outside"):
            fc_sub = me["face_vs_outside"].get("high_score_faces_only") or me["face_vs_outside"]["all_boxes"]
            nb = fc_sub["new_blur_width"]
            if nb["inside_area_median_px"] is not None and nb["outside_area_median_px"] is not None:
                extra = (
                    f" | face={nb['inside_area_median_px']:.2f}px vs outside={nb['outside_area_median_px']:.2f}px "
                    f"(ratio={nb['outside_over_inside_area_ratio']:.2f}x)"
                )

        rhdr = np.full((26, SHEET_W, 3), 38, dtype=np.uint8)
        rtitle = f"{d_pid} [f{stored_idx}] | crop=[{cx},{cy},{cw},{ch}] ({crop_src}){extra}"
        cv2.putText(rhdr, rtitle[:195], (10, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.40, (240, 245, 240), 1, cv2.LINE_AA)
        detail_canvas.append(rhdr)

        # Col 1: Picture Crop
        pic_crop = pic_bgr[cy : cy + ch, cx : cx + cw]
        dp1 = ffs._draw_top_bar(
            cv2.resize(pic_crop, (PANEL_W, panel_h), interpolation=cv2.INTER_AREA),
            f"Picture Crop ({cw}x{ch})",
            f"{d_pid} frame={stored_idx}",
        )

        # Col 2: Old kFocusMap v2 (conf >= 0.3)
        v2_cm = fm["valid"] & (fm["confidence"] >= np.float32(CONF_MIN))
        v2_rgb = ffs._render_focus_rgb(fm["in_focus"], fm["valid"], conf_mask=v2_cm)
        dp2 = ffs._draw_top_bar(
            ffs._crop_grid_view(v2_rgb, w, h, crop, PANEL_W, panel_h, fm["block_px"]),
            "Old kFocusMap v2 (conf>=0.3)",
            "dark gray = conf < 0.3",
        )

        # Col 3: New blur_width Areas Crop
        bw_area_crop = _render_width_bgr(
            res.areas.width_px[cy : cy + ch, cx : cx + cw],
            res.areas.valid[cy : cy + ch, cx : cx + cw],
        )
        dp3 = ffs._draw_top_bar(
            cv2.resize(bw_area_crop, (PANEL_W, panel_h), interpolation=cv2.INTER_AREA),
            "New blur_width Areas (px)",
            "yellow=0.7px .. dark=6+px | gray=unknown",
        )

        # Col 4: New Edges Only (valid edges reversed INFERNO + cyan motion-swamped on 0.35*Y)
        ec_valid = res.edges.edge_mask[cy : cy + ch, cx : cx + cw]
        ec_swamp = res.edges.motion_swamped_mask[cy : cy + ch, cx : cx + cw]
        dp4_raw = _render_edges_crop_panel(
            y10[cy : cy + ch, cx : cx + cw],
            ec_valid,
            res.edges.width_px[cy : cy + ch, cx : cx + cw],
            ec_swamp,
            PANEL_W,
            panel_h,
        )
        dp4 = ffs._draw_top_bar(
            dp4_raw,
            "New Edges Only (cyan=swamped)",
            f"crop valid={int(ec_valid.sum())} swamped={int(ec_swamp.sum())}",
        )

        gap_c = np.full((panel_h, GAP, 3), 18, dtype=np.uint8)
        strip = np.hstack([gap_c, dp1, gap_c, dp2, gap_c, dp3, gap_c, dp4, gap_c])
        detail_canvas.append(strip)
        detail_canvas.append(np.full((GAP, SHEET_W, 3), 18, dtype=np.uint8))

    detail_sheet = np.vstack(detail_canvas)
    if not cv2.imwrite(detail_path, detail_sheet):
        raise RuntimeError(f"Failed to write detail sheet PNG: {detail_path}")

    total_sec = time.perf_counter() - t_total0
    assert "torch" not in sys.modules, "ERROR: torch was imported!"

    metrics_doc: Dict[str, Any] = {
        "schema_version": 1,
        "entry": "Entry #35 & #36 (blur_width vs kFocusMap v2)",
        "product_commit": ffb.VPV_PRODUCT_COMMIT,
        "pure_cpu_no_torch": True,
        "total_runtime_sec": round(total_sec, 3),
        "width_vis_range_px": [WIDTH_VIS_LO_PX, WIDTH_VIS_HI_PX],
        "min_confidence": CONF_MIN,
        "td_cell_px": int(bw.TD_CELL_PX),
        "card_spec": asdict(bw.BLUR_WIDTH_CARD_SPEC),
        "sheet_png": png_path,
        "sheet_shape": list(main_sheet.shape),
        "detail_png": detail_path,
        "detail_shape": list(detail_sheet.shape),
        "detail_crops": detail_crops_recorded,
        "sheet_order": sheet_ids,
        "places": metrics_by_place,
    }
    with open(metrics_path, "w", encoding="utf-8") as fh:
        json.dump(metrics_doc, fh, indent=2)

    return metrics_doc


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Render Entry #35/#36 blur_width vs Old kFocusMap v2 9-place contact sheets & metrics JSON (pure CPU)."
    )
    parser.add_argument("--manifest", default=None, help="Path to focus_face_places.json")
    parser.add_argument("--base-dir", default=None, help="Base inputs directory holding focus_maps/ and face_masks/")
    parser.add_argument("--out-png", default=None, help="Output path for 9-place sheet PNG")
    parser.add_argument("--out-detail-png", default=None, help="Output path for 5-place zoomed detail PNG")
    parser.add_argument("--out-metrics", default=None, help="Output path for blur_width_vs_v2_metrics.json")
    args = parser.parse_args(argv)

    doc = build_blur_width_sheets(
        manifest_path=args.manifest,
        base_dir=args.base_dir,
        out_png=args.out_png,
        out_detail_png=args.out_detail_png,
        out_metrics=args.out_metrics,
    )
    print(
        f"BLUR_WIDTH_SHEET_OK | total={doc['total_runtime_sec']:.2f}s | "
        f"main={doc['sheet_png']} {tuple(doc['sheet_shape'])} | "
        f"detail={doc['detail_png']} {tuple(doc['detail_shape'])} | "
        f"metrics={args.out_metrics or os.path.join(_THIS_DIR, 'sheets', 'blur_width_vs_v2_metrics.json')}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
