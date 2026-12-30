# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""verify_step1_parity.py: Step 1 Python vs Step 2 D3D11 GPU Quick-Set Parity Verifier.

Bridges Step 1 (dj-base) and Step 2 (dejudder_base_gpu_runner.exe --mode parity) across
all 8 Quick-Set pictures in three required configurations:
  1. L12_whole  : L12 preset, part_pixel_luma = false  (Design C Section 8 exact L12 parity)
  2. L12_partpx : L12 preset, part_pixel_luma = true   (MUST-KEEP #13 part-px verification)
  3. ALL_OFF    : All rule switches at off_value       (proves zero hidden GPU rules)

Enforces Design C Section 8 tolerances strictly with zero weakening:
  - Station 5 O_bg (whole / ALL_OFF) : exact MSB-16 uint16 0 ULP on >= 99.99% of pixels
  - Station 5 C_bg (whole / ALL_OFF) : <= 1 code on >= 99.99% of pixels
  - Station 6+7 O  (L12_whole)       : exact MSB-16 uint16 0 ULP on >= 99.95% of pixels;
                                       C <= 1 code >= 99.95%; fr/idx exact >= 99.95%
  - Station 6+7 O  (ALL_OFF)         : exact MSB-16 uint16 0 ULP on >= 99.98% of pixels;
                                       C <= 1 code >= 99.98%; fr/idx exact >= 99.98%
  - Station 6+7 O & C (L12_partpx)   : independent CPU FP64 2-copy B-spline reference
                                       <= 0.61 code on ALL fr/idx-matched pixels & >= 99.95%
                                       overall (both luma O and chroma C; fails closed if ref missing);
                                       plus negative control proving active delta vs L12_whole
  - Station 7 bar/border strip       : exact MSB-16 uint16 0 ULP on 100% of bar luma AND
                                       full-bar chroma texels when barred
  - Station 7 would_need_fallback_pct: <= 0.02 percentage points vs Step 1
  - Fail-closed readback checks      : missing bg_Y.u16 / bg_UV.u16 / fr_idx.u32 on any
                                       non-passthrough frame fails closed immediately

Strict public hygiene: zero hardcoded machine-local paths; pass --dj-base-dir or set DJ_BASE_DIR.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from typing import Any, Dict, List, Optional, Tuple
import numpy as np


# Exact Design C Section 8 parity limits (NEVER weaken).
TOL_BG_O_EXACT_PCT = 99.99
TOL_BG_C_1CODE_PCT = 99.99
TOL_L12_O_EXACT_PCT = 99.95
TOL_L12_C_1CODE_PCT = 99.95
TOL_ALLOFF_O_EXACT_PCT = 99.98
TOL_ALLOFF_C_1CODE_PCT = 99.98
TOL_PARTPX_MAX_CODE = 0.61
TOL_WHOLE_MATCHED_MAX_CODE = 1.0
TOL_FALLBACK_PP = 0.02

# Exact off_value overrides matching MakeAllOffSwitches() and dj-base/settings.json.
ALL_OFF_OVERRIDES: Dict[str, Any] = {
    "time_tolerance_ms": 0.0,
    "thing_outlier_rule": False,
    "bg_no_vote_in_thing": False,
    "thing_stiff_referee": False,
    "bg_frame_agreement": False,
    "bg_covered_stays_bg": False,
    "soft_share": False,
    "outline_pull": False,
    "outline_smoothing": False,
}

TELEMETRY_RE = re.compile(r"would_need_fallback_pct=([0-9]+(?:\.[0-9]+)?)%")
CODE10_MAX_F64 = 65535.0 / 64.0


@dataclass
class ModeParityReport:
    case_id: str
    mode: str
    passed: bool
    bg_o_zero_ulp_pct: float = 0.0
    bg_c_le1_pct: float = 0.0
    out_o_zero_ulp_pct: float = 0.0
    out_c_le1_pct: float = 0.0
    fr_idx_match_pct: float = 0.0
    out_o_max_abs: float = 0.0
    out_c_max_abs: float = 0.0
    out_o_matched_max_abs: float = 0.0
    out_c_matched_max_abs: float = 0.0
    out_o_matched_nonrim_max_ulp: int = 0
    bg_partpx_o_max_abs: float = 0.0
    bg_partpx_c_max_abs: float = 0.0
    bar_max_ulp: int = 0
    bar_y_max_ulp: int = 0
    bar_c_max_ulp: int = 0
    gpu_fallback_pct: float = 0.0
    ref_fallback_pct: float = 0.0
    fallback_diff_pp: float = 0.0
    reasons: List[str] = field(default_factory=list)


def msb16_to_code10(arr_u16: np.ndarray) -> np.ndarray:
    """Convert R16_UNORM MSB-aligned uint16 (code10 * 64) to FP64 10-bit code units."""
    return arr_u16.astype(np.float64) / 64.0


def code10_f32_to_msb16(arr_f32: np.ndarray) -> np.ndarray:
    """Convert FP32/FP64 10-bit code units to exact R16_UNORM MSB-aligned uint16 (code10 * 64)."""
    return np.clip(np.rint(arr_f32.astype(np.float64) * 64.0), 0.0, 65535.0).astype(np.uint16)


def unpack_gpu_fr_idx(fr_idx_u32: np.ndarray) -> Tuple[np.ndarray, np.ndarray]:
    """Unpack Coord.hlsli 32-bit packed fr_idx into Step 1 (fr, idx) int64 arrays (-1 = invalid)."""
    slot = ((fr_idx_u32 >> 23) & 0x7).astype(np.int64)
    idx_inv = ((fr_idx_u32 >> 31) & 1) != 0
    slot_inv = slot == 7
    gpu_fr = np.where(slot_inv, -1, slot)
    gpu_idx = np.where(idx_inv | slot_inv, -1, (fr_idx_u32 & 0x7FFFFF).astype(np.int64))
    return gpu_fr, gpu_idx


# ==============================================================================
# Independent Pure-FP64 2-Copy Cubic B-Spline Reference (Design C Section 3 & 8)
# ==============================================================================
def _derive_bspline_17tap_fp64() -> Tuple[np.ndarray, np.ndarray]:
    """Derive exact DC-normalized 17-tap causal+anticausal cubic B-spline W & lifted T weights in FP64."""
    z = math.sqrt(3.0) - 2.0
    n0 = math.sqrt(3.0)
    w = np.zeros(17, dtype=np.float64)
    for m in range(-7, 8):
        w[m + 8] = n0 * (z ** abs(m))
    w /= w.sum()

    t = np.zeros(17, dtype=np.float64)
    for k in range(17):
        w_prev = w[k - 1] if k > 0 else 0.0
        w_next = w[k + 1] if k + 1 < 17 else 0.0
        t[k] = 1.2 * w[k] - 0.1 * (w_prev + w_next)
    t /= t.sum()
    return w, t


_BSPLINE_W_F64, _BSPLINE_T_F64 = _derive_bspline_17tap_fp64()


def _conv1d_sep_replicate_fp64(img_2d: np.ndarray, taps: np.ndarray) -> np.ndarray:
    """Separable 2D replicate-padded convolution with 17-tap FP64 kernel."""
    h, w = img_2d.shape
    pad_x = np.pad(img_2d, ((0, 0), (8, 8)), mode="edge")
    tmp = np.zeros((h, w), dtype=np.float64)
    for k in range(17):
        wk = float(taps[k])
        if wk != 0.0:
            tmp += wk * pad_x[:, k : k + w]

    pad_y = np.pad(tmp, ((8, 8), (0, 0)), mode="edge")
    out = np.zeros((h, w), dtype=np.float64)
    for k in range(17):
        wk = float(taps[k])
        if wk != 0.0:
            out += wk * pad_y[k : k + h, :]
    return out


def prefilter_2copy_fp64(plane_2d: np.ndarray) -> Tuple[np.ndarray, np.ndarray]:
    """Compute independent FP64 2-copy B-spline prefiltered planes (pre_W, pre_T) without SNORM quantization."""
    arr = np.asarray(plane_2d, dtype=np.float64)
    return (
        _conv1d_sep_replicate_fp64(arr, _BSPLINE_W_F64),
        _conv1d_sep_replicate_fp64(arr, _BSPLINE_T_F64),
    )


def sample_bspline_2copy_fp64(
    raw_2d: np.ndarray,
    pre_w_2d: np.ndarray,
    pre_t_2d: np.ndarray,
    pos_x: np.ndarray,
    pos_y: np.ndarray,
) -> np.ndarray:
    """Evaluate exact FP64 2-copy cubic B-spline at continuous pixel-index coords (pos_x, pos_y).

    Matches Coord.hlsli's exact whole-pixel bypass (f < 1e-3 or f > 0.999 -> raw load)
    and exact 4x4 cubic B-spline + 2-copy lift blend k = 0.45 * (h_x + h_y) in pure FP64.
    """
    h, w = raw_2d.shape
    px = np.asarray(pos_x, dtype=np.float64)
    py = np.asarray(pos_y, dtype=np.float64)

    fl_x = np.floor(px)
    fl_y = np.floor(py)
    fx = px - fl_x
    fy = py - fl_y
    ix0 = fl_x.astype(np.int64)
    iy0 = fl_y.astype(np.int64)

    near_lo_x = fx < 1e-3
    near_hi_x = fx > 0.999
    near_lo_y = fy < 1e-3
    near_hi_y = fy > 0.999
    is_whole = (near_lo_x | near_hi_x) & (near_lo_y | near_hi_y)

    # Exact cubic B-spline weights in FP64 (zero HW 1/256 bilinear quantization).
    gx = 1.0 - fx
    gy = 1.0 - fy
    wx0 = (gx * gx * gx) / 6.0
    wx1 = 0.5 * (fx * fx * fx) - (fx * fx) + (2.0 / 3.0)
    wx3 = (fx * fx * fx) / 6.0
    wx2 = 1.0 - wx0 - wx1 - wx3

    wy0 = (gy * gy * gy) / 6.0
    wy1 = 0.5 * (fy * fy * fy) - (fy * fy) + (2.0 / 3.0)
    wy3 = (fy * fy * fy) / 6.0
    wy2 = 1.0 - wy0 - wy1 - wy3

    wx = (wx0, wx1, wx2, wx3)
    wy = (wy0, wy1, wy2, wy3)
    cx = tuple(np.clip(ix0 + d, 0, w - 1) for d in (-1, 0, 1, 2))
    cy = tuple(np.clip(iy0 + d, 0, h - 1) for d in (-1, 0, 1, 2))

    rw = np.zeros_like(px, dtype=np.float64)
    rt = np.zeros_like(px, dtype=np.float64)
    for j in range(4):
        row_w = np.zeros_like(px, dtype=np.float64)
        row_t = np.zeros_like(px, dtype=np.float64)
        yj = cy[j]
        for i in range(4):
            xi = cx[i]
            row_w += wx[i] * pre_w_2d[yj, xi]
            row_t += wx[i] * pre_t_2d[yj, xi]
        rw += wy[j] * row_w
        rt += wy[j] * row_t

    hx = 4.0 * fx * gx
    hy = 4.0 * fy * gy
    hx *= np.sqrt(np.maximum(hx, 0.0))
    hy *= np.sqrt(np.maximum(hy, 0.0))
    k_blend = 0.45 * (hx + hy)
    out = np.clip((1.0 - k_blend) * rw + k_blend * rt, 0.0, CODE10_MAX_F64)

    if np.any(is_whole):
        qx = np.clip(ix0 + near_hi_x.astype(np.int64), 0, w - 1)
        qy = np.clip(iy0 + near_hi_y.astype(np.int64), 0, h - 1)
        out = np.where(is_whole, raw_2d[qy, qx], out)

    return out


def compute_step1_extra_refs_and_partpx_fp64(
    *,
    dj_base_dir: str,
    case_group: str,
    case_id: str,
    pair_k: int,
    s_req: float,
    preset: str,
    overrides: Dict[str, Any],
    device_str: str,
    need_partpx_ref: bool,
) -> Dict[str, Any]:
    """Run Step 1 Python Stations 1..7 read-only to extract exact (passthrough, ref_fr, ref_idx)
    and — when need_partpx_ref=True — an independent pure-FP64 2-copy B-spline reference for
    both luma O and chroma C (zero GPU code, zero SNORM quantization).
    """
    import torch
    import torch.nn.functional as Fn

    if dj_base_dir not in sys.path:
        sys.path.insert(0, dj_base_dir)

    import ops
    from datasets import FilmPlaceSource, MadeFigureSource, RaceCutoutSource, load_manifest
    from settings import load_registry
    from stations.station1_time import run_station1_time
    from stations.station2_motion_in import run_station2_motion_in
    from stations.station3_things_order import run_station3_things_order
    from stations.station4_thing_motion import run_station4_thing_motion
    from stations.station5_background import run_station5_background
    from stations.station6_drawing import _apply_outline_pull, run_station6_drawing
    from stations.station7_limits_checks import run_station7_limits_checks

    device = torch.device(device_str)
    torch.set_grad_enabled(False)
    manifest = load_manifest()
    registry = load_registry()
    _, sw = registry.resolve_preset(preset, overrides=overrides, rule_comparison=False)

    if case_group == "races":
        spec = next(r for r in manifest["full"]["races"] if r["id"] == case_id)
        src = RaceCutoutSource(spec, manifest, device)
        film_hz = float(spec["film_hz"])
    elif case_group == "film_places":
        spec = next(p for p in manifest["full"]["film_places"] if p["id"] == case_id)
        src = FilmPlaceSource(spec, manifest, device)
        film_hz = 24000.0 / 1001.0
    elif case_group == "made_figures":
        spec = next(f for f in manifest["full"]["made_figures"] if f["id"] == case_id)
        src = MadeFigureSource(spec["kind"], manifest, device)
        film_hz = 24000.0 / 1001.0
    else:
        raise ValueError(f"Unsupported group {case_group!r}")

    time_out, eff_src = run_station1_time(src, pair_k, s_req, sw, film_hz=film_hz)
    motion_in = run_station2_motion_in(eff_src, time_out, sw, device)
    things_out = run_station3_things_order(eff_src, time_out, motion_in, sw, device)
    thing_motion = run_station4_thing_motion(eff_src, time_out, motion_in, things_out, sw, device)
    bg_out = run_station5_background(eff_src, time_out, motion_in, things_out, sw, device)
    draw_out = run_station6_drawing(eff_src, time_out, motion_in, things_out, thing_motion, bg_out, sw, device)
    final_out = run_station7_limits_checks(
        eff_src, time_out, things_out, thing_motion, bg_out, draw_out, sw, device, motion_in=motion_in
    )

    passthrough = time_out.passthrough_frame_idx is not None
    ref_fr = final_out.fr.detach().cpu().numpy().astype(np.int64)
    ref_idx = final_out.idx.detach().cpu().numpy().astype(np.int64)

    result: Dict[str, Any] = {
        "passthrough": passthrough,
        "ref_fr": ref_fr,
        "ref_idx": ref_idx,
        "bar_mask4": None,
        "soft_rim_mask4": None,
        "ref_partpx_bg_o": None,
        "ref_partpx_bg_c": None,
        "ref_partpx_o": None,
        "ref_partpx_c": None,
    }
    if final_out.bar_box4 is None and things_out.cuts_final[time_out.pair_k].barp:
        result["bar_mask4"] = ops.u2(things_out.cuts_final[time_out.pair_k].bar).detach().cpu().numpy().astype(bool)

    if not passthrough:
        k_cur = time_out.pair_k
        s_cur = float(time_out.s_eff)
        P_cut_cur = things_out.cuts_final[k_cur]
        P_tm_cur = thing_motion.motions[k_cur]
        H_cur, W_cur = P_cut_cur.fg.shape[-2:]
        H4_cur, W4_cur = 2 * H_cur, 2 * W_cur
        grid_cur = ops.get_grid(H_cur, W_cur, device)
        F0_cur = tuple(t.to(device) for t in eff_src.frame(k_cur))
        use_pull_cur = bool(sw.get("outline_pull", True))
        fg4_P_cur = _apply_outline_pull(P_cut_cur, F0_cur, grid_cur) if use_pull_cur else P_cut_cur.fg4_pre_pull
        xp_cur, yp_cur = ops.back(P_tm_cur.ma, s_cur, grid_cur)
        ixp_cur, iyp_cur = (2.0 * xp_cur).floor().long(), (2.0 * yp_cur).floor().long()
        ins_p_cur = (ixp_cur >= 0) & (ixp_cur < W4_cur) & (iyp_cur >= 0) & (iyp_cur < H4_cur)
        if bool(sw.get("soft_share", True)):
            h_map_cur = ops.u2(1.5 + P_tm_cur.ma.norm(dim=0) * ops.PLAIN_D0["shut"]).clamp(max=16.0)
            g4_cur = fg4_P_cur.float()
            G_map_cur = torch.zeros_like(g4_cur)
            for r_b, lo_, hi_ in ((2, 0.0, 3.0), (4, 3.0, 6.0), (8, 6.0, 12.0), (16, 12.0, 99.0)):
                G_map_cur = torch.where(
                    (h_map_cur >= lo_) & (h_map_cur < hi_),
                    Fn.avg_pool2d(Fn.pad(g4_cur[None, None], (r_b,) * 4, mode="replicate"), 2 * r_b + 1, 1)[0, 0],
                    G_map_cur,
                )
            g_at_p = ops.rd4(G_map_cur, ixp_cur, iyp_cur)
            rim_t = ins_p_cur & (g_at_p > 0.001) & (g_at_p < 0.999)
        else:
            al_cur = fg4_P_cur.float()
            if ops.PLAIN_D0["grow"]:
                al_cur = Fn.max_pool2d(al_cur[None, None], 2 * ops.PLAIN_D0["grow"] + 1, 1, ops.PLAIN_D0["grow"])[0, 0]
            a_box_cur = Fn.avg_pool2d(al_cur[None, None], 5, 1, 2)[0, 0]
            a_at_p = ops.rd4(a_box_cur, ixp_cur, iyp_cur)
            rim_t = ins_p_cur & (ops.rd4(al_cur, ixp_cur, iyp_cur) > 0.0) & (a_at_p > 0.0) & (a_at_p < 0.999)
        rim_np = rim_t.detach().cpu().numpy().astype(bool)
        if result["bar_mask4"] is not None:
            rim_np = rim_np & (~result["bar_mask4"])
        elif final_out.bar_box4 is not None:
            bx0, by0, bx1, by1 = (int(v) for v in final_out.bar_box4)
            active_box_m = np.zeros((H4_cur, W4_cur), dtype=bool)
            active_box_m[max(0, by0) : min(H4_cur, by1), max(0, bx0) : min(W4_cur, bx1)] = True
            rim_np = rim_np & active_box_m
        result["soft_rim_mask4"] = rim_np

    if not need_partpx_ref:
        src.clear_buffers()
        return result

    if passthrough:
        result["ref_partpx_o"] = final_out.O.detach().cpu().float().numpy()
        result["ref_partpx_c"] = final_out.C.detach().cpu().float().numpy()
        src.clear_buffers()
        return result

    # Build independent FP64 2-copy B-spline prefilters for available stencil frames {A, B, K, N}.
    k = time_out.pair_k
    s = float(time_out.s_eff)
    fr_get = lambda idx_: tuple(t.to(device) for t in eff_src.frame(idx_)) if eff_src.lo <= idx_ <= eff_src.hi else None
    F4 = [fr_get(k), fr_get(k + 1), fr_get(k - 1), fr_get(k + 2)]
    H4, W4 = F4[0][0].shape
    H, W = H4 // 2, W4 // 2
    grid = ops.get_grid(H, W, device)

    raw_y_f64: List[Optional[np.ndarray]] = [None] * 4
    pre_y_f64: List[Optional[Tuple[np.ndarray, np.ndarray]]] = [None] * 4
    raw_uv_f64: List[Optional[np.ndarray]] = [None] * 4
    pre_uv_f64: List[Optional[Tuple[Tuple[np.ndarray, np.ndarray], Tuple[np.ndarray, np.ndarray]]]] = [None] * 4
    for slot in range(4):
        if F4[slot] is None:
            continue
        y_np = F4[slot][0].detach().cpu().numpy().astype(np.float64)
        uv_np = F4[slot][1].detach().cpu().numpy().astype(np.float64)
        raw_y_f64[slot] = y_np
        pre_y_f64[slot] = prefilter_2copy_fp64(y_np)
        raw_uv_f64[slot] = uv_np
        pre_uv_f64[slot] = (prefilter_2copy_fp64(uv_np[0]), prefilter_2copy_fp64(uv_np[1]))

    def _eval_slot_y_and_uv(
        slot: int,
        p4_x: np.ndarray,
        p4_y: np.ndarray,
        mask_y: np.ndarray,
        mask_c: np.ndarray,
        out_o: np.ndarray,
        out_c: np.ndarray,
    ) -> None:
        if raw_y_f64[slot] is None or pre_y_f64[slot] is None:
            return
        if np.any(mask_y):
            out_o[mask_y] = sample_bspline_2copy_fp64(
                raw_y_f64[slot], pre_y_f64[slot][0], pre_y_f64[slot][1],
                p4_x[mask_y] - 0.5, p4_y[mask_y] - 0.5,
            )
        if np.any(mask_c) and raw_uv_f64[slot] is not None and pre_uv_f64[slot] is not None:
            p4_even_x = p4_x[0::2, 0::2]
            p4_even_y = p4_y[0::2, 0::2]
            pos_cx = (p4_even_x[mask_c] - 0.5) * 0.5
            pos_cy = (p4_even_y[mask_c] - 0.5) * 0.5
            for ch in range(2):
                out_c[ch, mask_c] = sample_bspline_2copy_fp64(
                    raw_uv_f64[slot][ch], pre_uv_f64[slot][ch][0], pre_uv_f64[slot][ch][1],
                    pos_cx, pos_cy,
                )

    # 1. Station 5 background continuous coordinates p4 = 2 * pt_half (plus 6-ring hole-fill coord copy).
    x0, y0 = ops.back(bg_out.A_ba, s, grid)
    vb = ops.bil(bg_out.A_ba, x0, y0)
    x1, y1 = x0 + vb[0], y0 + vb[1]
    cand_p4: Dict[int, Tuple[np.ndarray, np.ndarray]] = {
        0: ((2.0 * x0).detach().cpu().numpy().astype(np.float64), (2.0 * y0).detach().cpu().numpy().astype(np.float64)),
        1: ((2.0 * x1).detach().cpu().numpy().astype(np.float64), (2.0 * y1).detach().cpu().numpy().astype(np.float64)),
    }
    if F4[2] is not None:
        v2 = ops.bil(bg_out.A_bb, x0, y0)
        cand_p4[2] = ((2.0 * (x0 + v2[0])).detach().cpu().numpy().astype(np.float64), (2.0 * (y0 + v2[1])).detach().cpu().numpy().astype(np.float64))
    if F4[3] is not None:
        v3 = ops.bil(bg_out.B_ba, x1, y1)
        cand_p4[3] = ((2.0 * (x1 + v3[0])).detach().cpu().numpy().astype(np.float64), (2.0 * (y1 + v3[1])).detach().cpu().numpy().astype(np.float64))

    fb_np = bg_out.fb.detach().cpu().numpy().astype(np.int64)
    seen_np = bg_out.seen.detach().cpu().numpy().astype(bool)
    p4_bg_x = np.zeros((H4, W4), dtype=np.float64)
    p4_bg_y = np.zeros((H4, W4), dtype=np.float64)
    for slot, (cx4, cy4) in cand_p4.items():
        m = seen_np & (fb_np == slot)
        if np.any(m):
            p4_bg_x[m] = cx4[m]
            p4_bg_y[m] = cy4[m]

    # Propagate exact winning seen neighbor's continuous coordinate into ~seen hole-filled pixels.
    unseen_iy, unseen_ix = np.nonzero(~seen_np)
    if len(unseen_iy) > 0:
        iy_t = torch.from_numpy(unseen_iy).to(device)
        ix_t = torch.from_numpy(unseen_ix).to(device)
        w_vec = ops.bil(bg_out.A_ba, (ix_t[None] + 0.5) / 2.0, (iy_t[None] + 0.5) / 2.0)[:, 0]
        u_vec = w_vec / w_vec.norm(dim=0).clamp(min=1.0)
        u_np = u_vec.detach().cpu().numpy().astype(np.float64)
        bc = np.full(len(unseen_iy), 1e9, dtype=np.float64)
        best_x0 = np.full(len(unseen_iy), -1, dtype=np.int64)
        best_y0 = np.full(len(unseen_iy), -1, dtype=np.int64)
        fr_seen_only = np.where(seen_np, fb_np, -1)
        for r in (8, 16, 32, 64, 128, 256):
            for dj, di in ops.N8:
                ny = unseen_iy + dj * r
                nx = unseen_ix + di * r
                ins = (ny >= 0) & (ny < H4) & (nx >= 0) & (nx < W4)
                cy_c = np.clip(ny, 0, H4 - 1)
                cx_c = np.clip(nx, 0, W4 - 1)
                fv = np.where(ins, fr_seen_only[cy_c, cx_c], -1)
                inv_len = 1.0 / math.hypot(float(di), float(dj))
                cv = float(r) * (2.0 - np.abs(u_np[0] * di + u_np[1] * dj) * inv_len)
                gm = (fv >= 0) & (cv < bc)
                bc = np.where(gm, cv, bc)
                best_x0 = np.where(gm, cx_c, best_x0)
                best_y0 = np.where(gm, cy_c, best_y0)
        ok_fill = best_x0 >= 0
        if np.any(ok_fill):
            p4_bg_x[unseen_iy[ok_fill], unseen_ix[ok_fill]] = p4_bg_x[best_y0[ok_fill], best_x0[ok_fill]]
            p4_bg_y[unseen_iy[ok_fill], unseen_ix[ok_fill]] = p4_bg_y[best_y0[ok_fill], best_x0[ok_fill]]

    O_part = np.zeros((H4, W4), dtype=np.float64)
    C_part = np.zeros((2, H, W), dtype=np.float64)
    fb_c = fb_np[0::2, 0::2]
    for slot in range(4):
        _eval_slot_y_and_uv(slot, p4_bg_x, p4_bg_y, fb_np == slot, fb_c == slot, O_part, C_part)

    # Snapshot independent FP64 Station 5 background plate before Station 6 foreground pastes.
    result["ref_partpx_bg_o"] = O_part.copy().astype(np.float32)
    result["ref_partpx_bg_c"] = C_part.copy().astype(np.float32)

    # 2. Station 6 foreground pastes (B then A with exact L12 Wo rim exchange + keep).
    o = dict(ops.PLAIN_D0)
    o["soft"] = 1 if bool(sw.get("soft_share", True)) else 0
    o["share"] = o["soft"]
    o["smooth"] = 1 if bool(sw.get("outline_smoothing", True)) else 0
    use_pull = bool(sw.get("outline_pull", True))

    P_cut = things_out.cuts_final[k]
    Q_cut = things_out.cuts_final[k + 1]
    P_tm = thing_motion.motions[k]
    Q_tm = thing_motion.motions[k + 1]
    fg4_P = _apply_outline_pull(P_cut, F4[0], grid) if use_pull else P_cut.fg4_pre_pull
    fg4_Q = _apply_outline_pull(Q_cut, F4[1], grid) if use_pull else Q_cut.fg4_pre_pull

    # 2a. Paste B (other frame Q, slot=1) where out_q | hid_q.
    xq, yq = ops.back(Q_tm.mb, 1.0 - s, grid)
    vq = ops.bil(Q_tm.mb, xq, yq)
    xa, ya = xq + vq[0], yq + vq[1]
    out_q = (xa < 1) | (xa > W - 1) | (ya < 1) | (ya > H - 1)
    hid_q = ops.rd4(fg4_P.long(), (2 * xa).floor().long(), (2 * ya).floor().long()) > 0
    only_q = out_q | hid_q
    ixq, iyq = (2 * xq).floor().long(), (2 * yq).floor().long()
    ins_q = (ixq >= 0) & (ixq < W4) & (iyq >= 0) & (iyq < H4)
    al_q = fg4_Q.float()
    if o["grow"]:
        al_q = Fn.max_pool2d(al_q[None, None], 2 * o["grow"] + 1, 1, o["grow"])[0, 0]
    on_q_np = (ins_q & (ops.rd4(al_q, ixq, iyq) > 0) & only_q).detach().cpu().numpy().astype(bool)
    p4_qx = (2.0 * xq).detach().cpu().numpy().astype(np.float64)
    p4_qy = (2.0 * yq).detach().cpu().numpy().astype(np.float64)
    _eval_slot_y_and_uv(1, p4_qx, p4_qy, on_q_np, on_q_np[0::2, 0::2], O_part, C_part)

    # 2b. Paste A (closest frame P, slot=0) with exact L12 Wo rim exchange + keep.
    xp, yp = ops.back(P_tm.ma, s, grid)
    ixp, iyp = (2 * xp).floor().long(), (2 * yp).floor().long()
    ins_p = (ixp >= 0) & (ixp < W4) & (iyp >= 0) & (iyp < H4)
    al_p = fg4_P.float()
    if o["grow"]:
        al_p = Fn.max_pool2d(al_p[None, None], 2 * o["grow"] + 1, 1, o["grow"])[0, 0]
    a_p = Fn.avg_pool2d(al_p[None, None], 5, 1, 2)[0, 0] if o["soft"] else al_p
    qp = iyp.clamp(0, H4 - 1) * W4 + ixp.clamp(0, W4 - 1)
    on_p = ins_p & (ops.rd4(al_p, ixp, iyp) > 0)
    aa_p = torch.where(on_p, ops.rd4(a_p, ixp, iyp), 0.0)
    aa_p = torch.where(aa_p > 0.999, 1.0, aa_p)

    Wo = (bg_out.Wo_Y0, bg_out.Wo_C0, bg_out.Wo_seen)
    wo, wc, kn = Wo
    if o["soft"] and o["share"]:
        h_map = ops.u2(1.5 + P_tm.ma.norm(dim=0) * o["shut"]).clamp(max=16.0)
        g4 = fg4_P.float()
        G_map = torch.zeros_like(g4)
        for r_b, lo_, hi_ in ((2, 0.0, 3.0), (4, 3.0, 6.0), (8, 6.0, 12.0), (16, 12.0, 99.0)):
            G_map = torch.where(
                (h_map >= lo_) & (h_map < hi_),
                Fn.avg_pool2d(Fn.pad(g4[None, None], (r_b,) * 4, mode="replicate"), 2 * r_b + 1, 1)[0, 0],
                G_map,
            )
        ins_ = -Fn.max_pool2d(-P_cut.fg.float()[None, None], 5, 1, 2)[0, 0]
        I3 = torch.cat([Fn.avg_pool2d(F4[0][0][None, None], 2)[0], F4[0][1]])
        Tc = ops.fill(I3, ins_, 1e-3)
        Wh = torch.cat([Fn.avg_pool2d(wo[None, None], 2)[0], wc])
        dd = Tc - Wh
        n2 = (dd * dd * grid.WT).sum(0)
        P3 = torch.stack([F4[0][0], ops.u2(F4[0][1][0]), ops.u2(F4[0][1][1])])
        W3 = torch.stack([wo, ops.u2(wc[0]), ops.u2(wc[1])])
        est = ((P3 - W3) * ops.u2(dd) * grid.WT).sum(0) / ops.u2(n2).clamp(min=1)
        est = ops.along(est.clamp(0, 1), G_map, (1, 2, 4) if o["smooth"] else ())
        clear = kn & (ops.u2(n2) ** 0.5 > 4 * P_cut.sc)
        a_ = torch.where(clear, torch.minimum(torch.maximum(est, G_map - 0.4), G_map + 0.4).clamp(0, 1), g4)
        a_ = torch.where(G_map >= 0.999, 1.0, torch.where(G_map <= 0.001, 0.0, a_))
        a_ = torch.where(a_ < 0.03, 0.0, torch.where(a_ > 0.97, 1.0, a_))
        on_p = ins_p & (ops.rd4(a_, ixp, iyp) > 0)
        aa_p = torch.where(on_p, ops.rd4(a_, ixp, iyp), 0.0)

    on_p_np = on_p.detach().cpu().numpy().astype(bool)
    on_p_c_np = on_p_np[0::2, 0::2]
    aa_np = aa_p.detach().cpu().numpy().astype(np.float64)
    al2_np = aa_np[0::2, 0::2]
    p4_px = (2.0 * xp).detach().cpu().numpy().astype(np.float64)
    p4_py = (2.0 * yp).detach().cpu().numpy().astype(np.float64)

    y_p_part = O_part.copy()
    c_p_part = C_part.copy()
    _eval_slot_y_and_uv(0, p4_px, p4_py, on_p_np, on_p_c_np, y_p_part, c_p_part)

    if o["soft"]:
        kn_q = kn.reshape(-1)[qp.reshape(-1)].reshape(H4, W4).detach().cpu().numpy().astype(bool)
        wo_q = wo.reshape(-1)[qp.reshape(-1)].reshape(H4, W4).detach().cpu().numpy().astype(np.float64)
        rim_y = on_p_np & kn_q & (aa_np < 1.0)
        if np.any(rim_y):
            y_p_part[rim_y] = y_p_part[rim_y] + (1.0 - aa_np[rim_y]) * (O_part[rim_y] - wo_q[rim_y])
        wc_q = ops.cub(wc, (ixp - grid.X4)[::2, ::2], (iyp - grid.Y4)[::2, ::2], grid).detach().cpu().numpy().astype(np.float64)
        rim_c = on_p_c_np & kn_q[0::2, 0::2] & (al2_np < 1.0)
        if np.any(rim_c):
            for ch in range(2):
                c_p_part[ch, rim_c] = c_p_part[ch, rim_c] + (1.0 - al2_np[rim_c]) * (C_part[ch, rim_c] - wc_q[ch, rim_c])
        if o["keep"]:
            Ti = torch.where(fg4_P, F4[0][0], torch.nan)
            r_ = 3
            hi_t = Fn.max_pool2d(torch.nan_to_num(Ti, nan=-1e4)[None, None], 2 * r_ + 1, 1, r_)[0, 0]
            lw_t = -Fn.max_pool2d(-torch.nan_to_num(Ti, nan=1e4)[None, None], 2 * r_ + 1, 1, r_)[0, 0]
            hi_np = ops.rd4(hi_t, ixp, iyp).detach().cpu().numpy().astype(np.float64)
            lw_np = ops.rd4(lw_t, ixp, iyp).detach().cpu().numpy().astype(np.float64)
            ok_keep = on_p_np & (aa_np > 0.0) & (aa_np < 1.0) & (hi_np > -1e3)
            if np.any(ok_keep):
                lo_b = np.minimum(lw_np[ok_keep], O_part[ok_keep]) - 8.0
                hi_b = np.maximum(hi_np[ok_keep], O_part[ok_keep]) + 8.0
                y_p_part[ok_keep] = np.clip(y_p_part[ok_keep], lo_b, hi_b)

    O_part = np.where(on_p_np, np.clip(y_p_part, 0.0, CODE10_MAX_F64), O_part)
    C_part = np.where(on_p_c_np[None, :, :], np.clip(c_p_part, 0.0, CODE10_MAX_F64), C_part)

    # 3. Station 7 L12 bar lock when P_cut.barp > 0.
    if P_cut.barp:
        bar_h_np = P_cut.bar.detach().cpu().numpy().astype(bool)
        bar_4_np = ops.u2(P_cut.bar).detach().cpu().numpy().astype(bool)
        O_part = np.where(bar_4_np, raw_y_f64[0], O_part)
        C_part = np.where(bar_h_np[None, :, :], raw_uv_f64[0], C_part)

    result["ref_partpx_o"] = O_part.astype(np.float32)
    result["ref_partpx_c"] = C_part.astype(np.float32)
    src.clear_buffers()
    return result


def evaluate_parity(
    *,
    case_id: str,
    mode: str,
    gpu_o_u16: np.ndarray,
    gpu_c_u16: np.ndarray,
    ref_o_f32: np.ndarray,
    ref_c_f32: np.ndarray,
    gpu_bg_o_u16: Optional[np.ndarray],
    gpu_bg_c_u16: Optional[np.ndarray],
    ref_bg_o_f32: Optional[np.ndarray],
    ref_bg_c_f32: Optional[np.ndarray],
    gpu_fallback_pct: float,
    ref_fallback_pct: float,
    bar_box4: Optional[Tuple[int, int, int, int]] = None,
    bar_mask4: Optional[np.ndarray] = None,
    soft_rim_mask4: Optional[np.ndarray] = None,
    ref_partpx_o_f32: Optional[np.ndarray] = None,
    ref_partpx_c_f32: Optional[np.ndarray] = None,
    ref_partpx_bg_o_f32: Optional[np.ndarray] = None,
    ref_partpx_bg_c_f32: Optional[np.ndarray] = None,
    gpu_fr_idx_u32: Optional[np.ndarray] = None,
    ref_fr_i64: Optional[np.ndarray] = None,
    ref_idx_i64: Optional[np.ndarray] = None,
    passthrough: bool = False,
) -> ModeParityReport:
    """Evaluate GPU readbacks against Step 1 Python reference under Design C Section 8 limits."""
    rep = ModeParityReport(
        case_id=case_id,
        mode=mode,
        passed=True,
        gpu_fallback_pct=float(gpu_fallback_pct),
        ref_fallback_pct=float(ref_fallback_pct),
        fallback_diff_pp=abs(float(gpu_fallback_pct) - float(ref_fallback_pct)),
    )

    h4, w4 = ref_o_f32.shape
    h, w = h4 // 2, w4 // 2

    gpu_o_u16_2d = gpu_o_u16.reshape(h4, w4)
    gpu_c_u16_chw = np.transpose(gpu_c_u16.reshape(h, w, 2), (2, 0, 1))
    gpu_o = msb16_to_code10(gpu_o_u16_2d)
    gpu_c = msb16_to_code10(gpu_c_u16_chw)

    ref_o = ref_o_f32.astype(np.float64)
    ref_c = ref_c_f32.astype(np.float64)
    ref_o_u16 = code10_f32_to_msb16(ref_o_f32)
    ref_c_u16 = code10_f32_to_msb16(ref_c_f32)

    if not (np.all(np.isfinite(gpu_o)) and np.all(np.isfinite(gpu_c))):
        rep.passed = False
        rep.reasons.append("Non-finite NaN/Inf values in GPU output")

    # Station 7 telemetry tolerance (<= 0.02 pp across ALL modes).
    if rep.fallback_diff_pp > TOL_FALLBACK_PP:
        rep.passed = False
        rep.reasons.append(
            f"would_need_fallback_pct delta {rep.fallback_diff_pp:.4f} pp > {TOL_FALLBACK_PP:.2f} pp"
        )

    # Station 7 bar strip exact MSB-16 uint16 0 ULP check (BOTH luma AND full-bar chroma!).
    eff_bar_mask: Optional[np.ndarray] = None
    if bar_mask4 is not None and bool(np.any(bar_mask4)):
        eff_bar_mask = np.asarray(bar_mask4, dtype=bool).reshape(h4, w4)
    elif bar_box4 is not None:
        x0, y0, x1, y1 = (int(v) for v in bar_box4)
        if x0 > 0 or y0 > 0 or x1 < w4 or y1 < h4:
            m = np.ones((h4, w4), dtype=bool)
            m[max(0, y0) : min(h4, y1), max(0, x0) : min(w4, x1)] = False
            if np.any(m):
                eff_bar_mask = m

    if eff_bar_mask is not None:
        bar_y_diff = np.abs(
            gpu_o_u16_2d[eff_bar_mask].astype(np.int64) - ref_o_u16[eff_bar_mask].astype(np.int64)
        )
        rep.bar_y_max_ulp = int(bar_y_diff.max())
        if rep.bar_y_max_ulp != 0:
            rep.passed = False
            rep.reasons.append(f"Bar strip luma max MSB-16 ULP delta {rep.bar_y_max_ulp} != 0")

        # Full-bar 2x2 chroma texels (matching Station7_LimitsTelemetry.hlsl barCnt == 4).
        bar_mask_c = (
            eff_bar_mask[0::2, 0::2]
            & eff_bar_mask[0::2, 1::2]
            & eff_bar_mask[1::2, 0::2]
            & eff_bar_mask[1::2, 1::2]
        )
        if np.any(bar_mask_c):
            bar_c_diff = np.abs(
                gpu_c_u16_chw[:, bar_mask_c].astype(np.int64)
                - ref_c_u16[:, bar_mask_c].astype(np.int64)
            )
            rep.bar_c_max_ulp = int(bar_c_diff.max())
            if rep.bar_c_max_ulp != 0:
                rep.passed = False
                rep.reasons.append(
                    f"Bar strip chroma max MSB-16 ULP delta {rep.bar_c_max_ulp} != 0"
                )
        rep.bar_max_ulp = max(rep.bar_y_max_ulp, rep.bar_c_max_ulp)

    # Station 6+7 fr/idx parity (Design C Section 8: fail-closed when missing on non-passthrough frames!).
    fr_idx_match: Optional[np.ndarray] = None
    if passthrough:
        rep.fr_idx_match_pct = 100.0
        fr_idx_match = np.ones((h4, w4), dtype=bool)
    else:
        if gpu_fr_idx_u32 is None or ref_fr_i64 is None or ref_idx_i64 is None:
            rep.passed = False
            rep.reasons.append("Missing fr_idx.u32 or Step 1 ref fr/idx on non-passthrough frame (fail-closed)")
        else:
            gpu_fr, gpu_idx = unpack_gpu_fr_idx(gpu_fr_idx_u32.reshape(h4, w4))
            ref_fr_norm = np.where(ref_fr_i64 < 0, -1, ref_fr_i64)
            ref_idx_norm = np.where((ref_fr_i64 < 0) | (ref_idx_i64 < 0), -1, ref_idx_i64)
            fr_idx_match = (gpu_fr == ref_fr_norm) & (gpu_idx == ref_idx_norm)
            rep.fr_idx_match_pct = 100.0 * float(fr_idx_match.mean())
            req_fr_pct = TOL_ALLOFF_O_EXACT_PCT if mode == "ALL_OFF" else TOL_L12_O_EXACT_PCT
            if rep.fr_idx_match_pct < req_fr_pct:
                rep.passed = False
                rep.reasons.append(
                    f"{mode} fr/idx exact match {rep.fr_idx_match_pct:.4f}% < {req_fr_pct:.2f}%"
                )

    # Station 5 background plate & Station 6+7 output parity.
    if mode in ("L12_whole", "ALL_OFF"):
        if passthrough:
            rep.bg_o_zero_ulp_pct = 100.0
            rep.bg_c_le1_pct = 100.0
        else:
            if gpu_bg_o_u16 is None or ref_bg_o_f32 is None:
                rep.passed = False
                rep.reasons.append("Missing Station 5 bg_Y.u16 or ref_bg_O on non-passthrough frame (fail-closed)")
            else:
                gpu_bg_o_u16_2d = gpu_bg_o_u16.reshape(h4, w4)
                ref_bg_o_u16 = code10_f32_to_msb16(ref_bg_o_f32)
                bg_o_exact = gpu_bg_o_u16_2d == ref_bg_o_u16
                rep.bg_o_zero_ulp_pct = 100.0 * float(bg_o_exact.mean())
                if rep.bg_o_zero_ulp_pct < TOL_BG_O_EXACT_PCT:
                    rep.passed = False
                    rep.reasons.append(
                        f"St.5 O_bg exact MSB-16 0-ULP {rep.bg_o_zero_ulp_pct:.4f}% < {TOL_BG_O_EXACT_PCT:.2f}%"
                    )

            if gpu_bg_c_u16 is None or ref_bg_c_f32 is None:
                rep.passed = False
                rep.reasons.append("Missing Station 5 bg_UV.u16 or ref_bg_C on non-passthrough frame (fail-closed)")
            else:
                gpu_bg_c = np.transpose(msb16_to_code10(gpu_bg_c_u16.reshape(h, w, 2)), (2, 0, 1))
                ref_bg_c = ref_bg_c_f32.astype(np.float64)
                bg_c_abs = np.abs(gpu_bg_c - ref_bg_c)
                rep.bg_c_le1_pct = 100.0 * float((bg_c_abs <= 1.0001).mean())
                if rep.bg_c_le1_pct < TOL_BG_C_1CODE_PCT:
                    rep.passed = False
                    rep.reasons.append(
                        f"St.5 C_bg <=1 code {rep.bg_c_le1_pct:.4f}% < {TOL_BG_C_1CODE_PCT:.2f}%"
                    )

        out_o_exact = gpu_o_u16_2d == ref_o_u16
        diff_o_abs = np.abs(gpu_o - ref_o)
        diff_c_abs = np.abs(gpu_c - ref_c)
        rep.out_o_zero_ulp_pct = 100.0 * float(out_o_exact.mean())
        rep.out_c_le1_pct = 100.0 * float((diff_c_abs <= 1.0001).mean())
        rep.out_o_max_abs = float(diff_o_abs.max())
        rep.out_c_max_abs = float(diff_c_abs.max())

        if fr_idx_match is not None and np.any(fr_idx_match):
            rep.out_o_matched_max_abs = float(diff_o_abs[fr_idx_match].max())
            fr_idx_match_c = fr_idx_match[0::2, 0::2]
            rep.out_c_matched_max_abs = (
                float(diff_c_abs[:, fr_idx_match_c].max()) if np.any(fr_idx_match_c) else 0.0
            )
            if rep.out_o_matched_max_abs > TOL_WHOLE_MATCHED_MAX_CODE:
                rep.passed = False
                rep.reasons.append(
                    f"{mode} fr/idx-matched luma max abs {rep.out_o_matched_max_abs:.4f} codes > {TOL_WHOLE_MATCHED_MAX_CODE:.2f} codes"
                )
            if soft_rim_mask4 is not None:
                rim_bool = np.asarray(soft_rim_mask4, dtype=bool).reshape(h4, w4)
                nonrim_matched = fr_idx_match & (~rim_bool)
            else:
                nonrim_matched = fr_idx_match
            if np.any(nonrim_matched):
                nonrim_ulp = np.abs(
                    gpu_o_u16_2d[nonrim_matched].astype(np.int64) - ref_o_u16[nonrim_matched].astype(np.int64)
                )
                rep.out_o_matched_nonrim_max_ulp = int(nonrim_ulp.max())
                if rep.out_o_matched_nonrim_max_ulp != 0:
                    rep.passed = False
                    rep.reasons.append(
                        f"{mode} fr/idx-matched non-rim luma max MSB-16 ULP delta {rep.out_o_matched_nonrim_max_ulp} != 0"
                    )

        req_o_pct = 100.0 if passthrough else (TOL_ALLOFF_O_EXACT_PCT if mode == "ALL_OFF" else TOL_L12_O_EXACT_PCT)
        req_c_pct = 100.0 if passthrough else (TOL_ALLOFF_C_1CODE_PCT if mode == "ALL_OFF" else TOL_L12_C_1CODE_PCT)
        if rep.out_o_zero_ulp_pct < req_o_pct:
            rep.passed = False
            rep.reasons.append(
                f"{mode} O exact MSB-16 0-ULP {rep.out_o_zero_ulp_pct:.4f}% < {req_o_pct:.2f}%"
            )
        if rep.out_c_le1_pct < req_c_pct:
            rep.passed = False
            rep.reasons.append(
                f"{mode} C <=1 code {rep.out_c_le1_pct:.4f}% < {req_c_pct:.2f}%"
            )

    elif mode == "L12_partpx":
        # Station 5 part-pixel background plate check (fail-closed on non-passthrough frames!).
        if passthrough:
            rep.bg_o_zero_ulp_pct = 100.0
            rep.bg_c_le1_pct = 100.0
        else:
            if (
                gpu_bg_o_u16 is None
                or gpu_bg_c_u16 is None
                or ref_partpx_bg_o_f32 is None
                or ref_partpx_bg_c_f32 is None
            ):
                rep.passed = False
                rep.reasons.append(
                    "L12_partpx non-passthrough requires Station 5 bg_Y.u16, bg_UV.u16, ref_partpx_bg_o_f32, and ref_partpx_bg_c_f32; fail-closed"
                )
            else:
                gpu_bg_o = msb16_to_code10(gpu_bg_o_u16.reshape(h4, w4))
                gpu_bg_c = np.transpose(msb16_to_code10(gpu_bg_c_u16.reshape(h, w, 2)), (2, 0, 1))
                diff_bg_o = np.abs(gpu_bg_o - ref_partpx_bg_o_f32.astype(np.float64))
                diff_bg_c = np.abs(gpu_bg_c - ref_partpx_bg_c_f32.astype(np.float64))
                rep.bg_o_zero_ulp_pct = 100.0 * float((diff_bg_o <= TOL_PARTPX_MAX_CODE).mean())
                rep.bg_c_le1_pct = 100.0 * float((diff_bg_c <= TOL_PARTPX_MAX_CODE).mean())

                bg_matched: Optional[np.ndarray] = fr_idx_match
                if bg_matched is not None and gpu_fr_idx_u32 is not None:
                    fg_or_water = (gpu_fr_idx_u32.reshape(h4, w4) & ((1 << 27) | (1 << 28))) != 0
                    bg_matched = bg_matched & (~fg_or_water)
                if bg_matched is not None and np.any(bg_matched):
                    rep.bg_partpx_o_max_abs = float(diff_bg_o[bg_matched].max())
                    bg_matched_c = bg_matched[0::2, 0::2]
                    rep.bg_partpx_c_max_abs = (
                        float(diff_bg_c[:, bg_matched_c].max()) if np.any(bg_matched_c) else 0.0
                    )
                else:
                    rep.bg_partpx_o_max_abs = float(diff_bg_o.max())
                    rep.bg_partpx_c_max_abs = float(diff_bg_c.max())

                if rep.bg_partpx_o_max_abs > TOL_PARTPX_MAX_CODE:
                    rep.passed = False
                    rep.reasons.append(
                        f"L12_partpx St.5 bg_Y matched max abs {rep.bg_partpx_o_max_abs:.4f} codes > {TOL_PARTPX_MAX_CODE:.2f} codes"
                    )
                if rep.bg_partpx_c_max_abs > TOL_PARTPX_MAX_CODE:
                    rep.passed = False
                    rep.reasons.append(
                        f"L12_partpx St.5 bg_UV matched max abs {rep.bg_partpx_c_max_abs:.4f} codes > {TOL_PARTPX_MAX_CODE:.2f} codes"
                    )
                if rep.bg_o_zero_ulp_pct < TOL_BG_O_EXACT_PCT:
                    rep.passed = False
                    rep.reasons.append(
                        f"L12_partpx St.5 bg_Y <= {TOL_PARTPX_MAX_CODE:.2f} codes share {rep.bg_o_zero_ulp_pct:.4f}% < {TOL_BG_O_EXACT_PCT:.2f}%"
                    )
                if rep.bg_c_le1_pct < TOL_BG_C_1CODE_PCT:
                    rep.passed = False
                    rep.reasons.append(
                        f"L12_partpx St.5 bg_UV <= {TOL_PARTPX_MAX_CODE:.2f} codes share {rep.bg_c_le1_pct:.4f}% < {TOL_BG_C_1CODE_PCT:.2f}%"
                    )

        # Fail closed unless an independent FP64 2-copy B-spline reference for BOTH luma & chroma is supplied!
        if ref_partpx_o_f32 is None or ref_partpx_c_f32 is None:
            rep.passed = False
            rep.reasons.append(
                "L12_partpx requires independent FP64 B-spline references (ref_partpx_o_f32 and ref_partpx_c_f32); fail-closed"
            )
        else:
            diff_o = np.abs(gpu_o - ref_partpx_o_f32.astype(np.float64))
            diff_c = np.abs(gpu_c - ref_partpx_c_f32.astype(np.float64))
            rep.out_o_max_abs = float(diff_o.max())
            rep.out_c_max_abs = float(diff_c.max())
            rep.out_o_zero_ulp_pct = 100.0 * float((diff_o <= TOL_PARTPX_MAX_CODE).mean())
            rep.out_c_le1_pct = 100.0 * float((diff_c <= TOL_PARTPX_MAX_CODE).mean())

            if fr_idx_match is not None and np.any(fr_idx_match):
                rep.out_o_matched_max_abs = float(diff_o[fr_idx_match].max())
                fr_idx_match_c = fr_idx_match[0::2, 0::2]
                rep.out_c_matched_max_abs = (
                    float(diff_c[:, fr_idx_match_c].max()) if np.any(fr_idx_match_c) else 0.0
                )
            else:
                rep.out_o_matched_max_abs = rep.out_o_max_abs
                rep.out_c_matched_max_abs = rep.out_c_max_abs

            if rep.out_o_matched_max_abs > TOL_PARTPX_MAX_CODE:
                rep.passed = False
                rep.reasons.append(
                    f"L12_partpx matched luma max abs {rep.out_o_matched_max_abs:.4f} codes > {TOL_PARTPX_MAX_CODE:.2f} codes"
                )
            if rep.out_c_matched_max_abs > TOL_PARTPX_MAX_CODE:
                rep.passed = False
                rep.reasons.append(
                    f"L12_partpx matched chroma max abs {rep.out_c_matched_max_abs:.4f} codes > {TOL_PARTPX_MAX_CODE:.2f} codes"
                )
            if rep.out_o_zero_ulp_pct < TOL_L12_O_EXACT_PCT:
                rep.passed = False
                rep.reasons.append(
                    f"L12_partpx luma <= {TOL_PARTPX_MAX_CODE:.2f} codes share {rep.out_o_zero_ulp_pct:.4f}% < {TOL_L12_O_EXACT_PCT:.2f}%"
                )
            if rep.out_c_le1_pct < TOL_L12_C_1CODE_PCT:
                rep.passed = False
                rep.reasons.append(
                    f"L12_partpx chroma <= {TOL_PARTPX_MAX_CODE:.2f} codes share {rep.out_c_le1_pct:.4f}% < {TOL_L12_C_1CODE_PCT:.2f}%"
                )
    else:
        rep.passed = False
        rep.reasons.append(f"Unknown mode {mode!r}")

    return rep


def _write_stencil_yuv420p10(
    src: Any,
    phys_lo: int,
    phys_hi: int,
    out_yuv_path: str,
) -> Tuple[int, int]:
    """Materialize frames [phys_lo..phys_hi] from a Step 1 FrameSource as planar yuv420p10le."""
    w4 = 0
    h4 = 0
    with open(out_yuv_path, "wb") as fh:
        for idx in range(phys_lo, phys_hi + 1):
            y_t, uv_t, _ = src.frame(idx)
            y_np = np.clip(np.rint(y_t.detach().cpu().float().numpy()), 0.0, 1023.0).astype("<u2")
            uv_np = np.clip(np.rint(uv_t.detach().cpu().float().numpy()), 0.0, 1023.0).astype("<u2")
            h4, w4 = y_np.shape
            fh.write(y_np.tobytes())
            fh.write(uv_np[0].tobytes())
            fh.write(uv_np[1].tobytes())
    return w4, h4


def _parse_runner_fallback_pct(stdout_text: str) -> Optional[float]:
    m = TELEMETRY_RE.search(stdout_text)
    if not m:
        return None
    return float(m.group(1))


def run_self_check() -> int:
    """CPU-only self-check verifying tolerance boundaries, fail-closed gates, and negative controls."""
    rng = np.random.default_rng(20261229)
    h4, w4 = 100, 100
    h, w = h4 // 2, w4 // 2
    ref_o = rng.integers(64, 941, size=(h4, w4), dtype=np.int32).astype(np.float32)
    ref_c = rng.integers(128, 896, size=(2, h, w), dtype=np.int32).astype(np.float32)
    gpu_o = code10_f32_to_msb16(ref_o).reshape(-1)
    gpu_c = code10_f32_to_msb16(np.transpose(ref_c, (1, 2, 0))).reshape(-1)

    ref_fr = np.zeros((h4, w4), dtype=np.int64)
    ref_idx = np.arange(h4 * w4, dtype=np.int64).reshape(h4, w4)
    gpu_fr_idx = (ref_idx.astype(np.uint32) | (ref_fr.astype(np.uint32) << 23) | (1 << 26)).reshape(-1)

    # 1. Exact 0-ULP pass in L12_whole & ALL_OFF with valid bg & fr_idx.
    r_ok = evaluate_parity(
        case_id="self_ok", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.26, bar_box4=(0, 10, w4, h4 - 10),
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx, passthrough=False,
    )
    assert r_ok.passed, f"Expected exact parity PASS, got {r_ok.reasons}"

    # 2. Negative control (MUST-FIX #3): +1 MSB-16 uint16 LSB (1/64 code!) MUST NOT be hidden by rint()!
    bad_1lsb = gpu_o.copy()
    bad_1lsb[:6] = np.clip(bad_1lsb[:6].astype(np.int32) + 1, 0, 65535).astype(np.uint16)
    r_bad_1lsb = evaluate_parity(
        case_id="self_neg_1lsb_o", mode="L12_whole",
        gpu_o_u16=bad_1lsb, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_bad_1lsb.passed, "NegControl 1-LSB (+1 uint16) O error should FAIL exact MSB-16 0-ULP"

    bad_1lsb_bg = gpu_o.copy()
    bad_1lsb_bg[:2] = np.clip(bad_1lsb_bg[:2].astype(np.int32) + 1, 0, 65535).astype(np.uint16)
    r_bad_1lsb_bg = evaluate_parity(
        case_id="self_neg_1lsb_bg", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=bad_1lsb_bg, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_bad_1lsb_bg.passed, "NegControl 1-LSB (+1 uint16) O_bg error should FAIL >=99.99%"

    # 3. Negative control: 0.03% (3/10000 px) ALL_OFF O mismatch MUST fail (>= 99.98% limit)
    bad_off = gpu_o.copy()
    bad_off[:3] = np.clip(bad_off[:3].astype(np.int32) + 1, 0, 65535).astype(np.uint16)
    r_bad_off = evaluate_parity(
        case_id="self_neg_alloff", mode="ALL_OFF",
        gpu_o_u16=bad_off, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_bad_off.passed, "NegControl ALL_OFF 0.03% mismatch should FAIL"

    # 4. Negative controls (MUST-FIX #3): 1-LSB bar luma error AND 1-LSB bar chroma error MUST fail!
    bad_bar_y = gpu_o.copy()
    bad_bar_y[0] = np.clip(bad_bar_y[0].astype(np.int32) + 1, 0, 65535).astype(np.uint16)
    r_bad_bar_y = evaluate_parity(
        case_id="self_neg_bar_y", mode="L12_whole",
        gpu_o_u16=bad_bar_y, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25, bar_box4=(0, 10, w4, h4 - 10),
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_bad_bar_y.passed and r_bad_bar_y.bar_y_max_ulp == 1, "NegControl 1-LSB bar luma error should FAIL"

    bad_bar_c = gpu_c.copy()
    bad_bar_c[0] = np.clip(bad_bar_c[0].astype(np.int32) + 1, 0, 65535).astype(np.uint16)
    r_bad_bar_c = evaluate_parity(
        case_id="self_neg_bar_c", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=bad_bar_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25, bar_box4=(0, 10, w4, h4 - 10),
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_bad_bar_c.passed and r_bad_bar_c.bar_c_max_ulp == 1, "NegControl 1-LSB bar chroma error should FAIL"

    # 5. Negative controls (MUST-FIX #2 + fr_idx advisory): missing bg_Y / bg_UV / fr_idx MUST fail closed!
    r_miss_bgy = evaluate_parity(
        case_id="self_neg_miss_bgy", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=None, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx, passthrough=False,
    )
    assert not r_miss_bgy.passed, "NegControl missing bg_Y.u16 on non-passthrough frame MUST fail closed"

    r_miss_bgc = evaluate_parity(
        case_id="self_neg_miss_bgc", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=None, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx, passthrough=False,
    )
    assert not r_miss_bgc.passed, "NegControl missing bg_UV.u16 on non-passthrough frame MUST fail closed"

    r_miss_fridx = evaluate_parity(
        case_id="self_neg_miss_fridx", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        gpu_fr_idx_u32=None, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx, passthrough=False,
    )
    assert not r_miss_fridx.passed, "NegControl missing fr_idx.u32 on non-passthrough frame MUST fail closed"

    # Passthrough frame cleanly exempts bg_Y/bg_UV/fr_idx while enforcing 100% 0-ULP output.
    r_pass_ok = evaluate_parity(
        case_id="self_passthrough_ok", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=None, gpu_bg_c_u16=None, ref_bg_o_f32=None, ref_bg_c_f32=None,
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=None, ref_fr_i64=None, ref_idx_i64=None, passthrough=True,
    )
    assert r_pass_ok.passed, f"Expected passthrough PASS, got {r_pass_ok.reasons}"

    # fr_idx mismatch > 0.05% MUST fail!
    bad_fr_idx = gpu_fr_idx.copy()
    bad_fr_idx[:6] ^= (1 << 23)  # flip slot 0 -> 1 on 6/10000 = 0.06% px
    r_bad_fr = evaluate_parity(
        case_id="self_neg_fridx", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        gpu_fr_idx_u32=bad_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx, passthrough=False,
    )
    assert not r_bad_fr.passed, "NegControl 0.06% fr_idx mismatch should FAIL"

    # 6. Negative control: 0.03 pp fallback delta MUST fail (<= 0.02 pp limit)
    r_bad_fb = evaluate_parity(
        case_id="self_neg_fb", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.28, ref_fallback_pct=1.25,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_bad_fb.passed, "NegControl 0.03 pp fallback mismatch should FAIL"

    # 7. Negative controls (MUST-FIX #1 + T3-F5): L12_partpx fails closed on None out OR bg refs, and rejects 0.65-code spikes!
    r_part_ok = evaluate_parity(
        case_id="self_part_ok", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_c,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert r_part_ok.passed, f"Expected exact L12_partpx PASS, got {r_part_ok.reasons}"

    r_part_none = evaluate_parity(
        case_id="self_neg_part_none", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        ref_partpx_o_f32=None, ref_partpx_c_f32=None,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_part_none.passed, "NegControl L12_partpx with None ref MUST fail closed"

    # Fail-closed when gpu_bg_o_u16 / gpu_bg_c_u16 / ref_partpx_bg_o_f32 / ref_partpx_bg_c_f32 is missing on non-passthrough L12_partpx!
    for miss_tag, bg_kw in (
        ("miss_gpu_bgy", {"gpu_bg_o_u16": None, "gpu_bg_c_u16": gpu_c, "ref_partpx_bg_o_f32": ref_o, "ref_partpx_bg_c_f32": ref_c}),
        ("miss_gpu_bgc", {"gpu_bg_o_u16": gpu_o, "gpu_bg_c_u16": None, "ref_partpx_bg_o_f32": ref_o, "ref_partpx_bg_c_f32": ref_c}),
        ("miss_ref_bgy", {"gpu_bg_o_u16": gpu_o, "gpu_bg_c_u16": gpu_c, "ref_partpx_bg_o_f32": None, "ref_partpx_bg_c_f32": ref_c}),
        ("miss_ref_bgc", {"gpu_bg_o_u16": gpu_o, "gpu_bg_c_u16": gpu_c, "ref_partpx_bg_o_f32": ref_o, "ref_partpx_bg_c_f32": None}),
    ):
        r_miss_bg_part = evaluate_parity(
            case_id=f"self_neg_part_{miss_tag}", mode="L12_partpx",
            gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
            ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
            gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
            ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_c,
            gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx, passthrough=False,
            **bg_kw,
        )
        assert not r_miss_bg_part.passed, f"NegControl L12_partpx {miss_tag} MUST fail closed"

    ref_part_bad_o = ref_o.copy()
    ref_part_bad_o[50, 50] += 0.65
    r_bad_part_o = evaluate_parity(
        case_id="self_neg_partpx_o", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        ref_partpx_o_f32=ref_part_bad_o, ref_partpx_c_f32=ref_c,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_bad_part_o.passed, "NegControl L12_partpx 0.65-code luma error should FAIL"

    ref_part_bad_c = ref_c.copy()
    ref_part_bad_c[1, 25, 25] += 0.65
    r_bad_part_c = evaluate_parity(
        case_id="self_neg_partpx_c", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_part_bad_c,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_bad_part_c.passed, "NegControl L12_partpx 0.65-code chroma error should FAIL"

    # Single 0.65-code spike on Station 5 bg_Y OR bg_UV in L12_partpx MUST also be rejected!
    r_bad_part_bgo = evaluate_parity(
        case_id="self_neg_partpx_bgo", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_c,
        ref_partpx_bg_o_f32=ref_part_bad_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_bad_part_bgo.passed and r_bad_part_bgo.bg_partpx_o_max_abs > TOL_PARTPX_MAX_CODE, (
        "NegControl L12_partpx 0.65-code St.5 bg_Y spike should FAIL"
    )

    r_bad_part_bgc = evaluate_parity(
        case_id="self_neg_partpx_bgc", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_c,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_part_bad_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_bad_part_bgc.passed and r_bad_part_bgc.bg_partpx_c_max_abs > TOL_PARTPX_MAX_CODE, (
        "NegControl L12_partpx 0.65-code St.5 bg_UV spike should FAIL"
    )

    # 7b. T3-F5 Negative Controls for single-pixel spikes & 1-LSB non-rim errors in L12_whole and ALL_OFF!
    rim_mask = np.zeros((h4, w4), dtype=bool)
    rim_mask[40, 40:44] = True  # 4-pixel soft rim (< 0.05% of 10,000 px)

    # Sub-1-code (0.25 code = 16 ULP) soft-rim rounding on 2 rim pixels in L12_whole is allowed,
    # provided non-rim matched pixels are exact 0 ULP and matched max abs <= 1.0 code:
    rim_sub1_o = gpu_o.copy()
    rim_idx0 = 40 * w4 + 40
    rim_sub1_o[rim_idx0] = np.clip(int(rim_sub1_o[rim_idx0]) + 16, 0, 65535).astype(np.uint16)
    r_rim_ok = evaluate_parity(
        case_id="self_rim_sub1_ok", mode="L12_whole",
        gpu_o_u16=rim_sub1_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=rim_mask,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert r_rim_ok.passed and r_rim_ok.out_o_matched_nonrim_max_ulp == 0, (
        f"Expected sub-1-code soft-rim rounding PASS, got {r_rim_ok.reasons}"
    )

    # Single +50-code spike on 1 fr_idx-matched pixel INSIDE soft_rim_mask4 MUST be rejected!
    bad_spike_rim = gpu_o.copy()
    bad_spike_rim[rim_idx0] = np.clip(int(bad_spike_rim[rim_idx0]) + 50 * 64, 0, 65535).astype(np.uint16)
    r_spike_rim = evaluate_parity(
        case_id="self_neg_spike50_rim", mode="L12_whole",
        gpu_o_u16=bad_spike_rim, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=rim_mask,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_spike_rim.passed and r_spike_rim.out_o_matched_max_abs >= 49.0, (
        "NegControl single +50-code spike inside soft_rim_mask4 MUST FAIL"
    )

    # Single +50-code spike on 1 fr_idx-matched pixel OUTSIDE soft_rim_mask4 MUST be rejected!
    nonrim_idx = 55 * w4 + 55
    bad_spike_nonrim = gpu_o.copy()
    bad_spike_nonrim[nonrim_idx] = np.clip(int(bad_spike_nonrim[nonrim_idx]) + 50 * 64, 0, 65535).astype(np.uint16)
    r_spike_nonrim = evaluate_parity(
        case_id="self_neg_spike50_nonrim", mode="L12_whole",
        gpu_o_u16=bad_spike_nonrim, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=rim_mask,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
    )
    assert not r_spike_nonrim.passed, "NegControl single +50-code spike outside soft_rim_mask4 MUST FAIL"

    # Single +1-LSB (+1 uint16) error on 1 fr_idx-matched non-rim pixel MUST be rejected in BOTH L12_whole and ALL_OFF!
    bad_single_1lsb = gpu_o.copy()
    bad_single_1lsb[nonrim_idx] = np.clip(int(bad_single_1lsb[nonrim_idx]) + 1, 0, 65535).astype(np.uint16)
    for m_chk in ("L12_whole", "ALL_OFF"):
        r_1px_1lsb = evaluate_parity(
            case_id=f"self_neg_1px_1lsb_{m_chk}", mode=m_chk,
            gpu_o_u16=bad_single_1lsb, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
            gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
            gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=rim_mask,
            gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        )
        assert not r_1px_1lsb.passed and r_1px_1lsb.out_o_matched_nonrim_max_ulp == 1, (
            f"NegControl single +1-LSB non-rim error in {m_chk} MUST FAIL"
        )

    # 8. Pure-FP64 2-copy B-spline evaluator math check: exact 0 error on whole shift AND linear ramp midpoint!
    yy, xx = np.mgrid[0:64, 0:64].astype(np.float64)
    ramp = 100.0 + 4.0 * xx + 3.0 * yy
    pw, pt = prefilter_2copy_fp64(ramp)
    whole_eval = sample_bspline_2copy_fp64(ramp, pw, pt, xx, yy)
    assert float(np.abs(whole_eval - ramp).max()) == 0.0, "FP64 B-spline whole-shift must be exact 0.0"
    half_eval = sample_bspline_2copy_fp64(ramp, pw, pt, xx + 0.5, yy + 0.5)
    # Interior linear function f(x+0.5, y+0.5) = ramp + 2.0 + 1.5 = ramp + 3.5 exact!
    interior_err = float(np.abs(half_eval[12:52, 12:52] - (ramp[12:52, 12:52] + 3.5)).max())
    assert interior_err < 1e-4, f"FP64 B-spline linear ramp midpoint error {interior_err} >= 1e-4"

    print(
        "[PASS] verify_step1_parity.py --self-check: exact MSB-16 0-ULP, bar luma+chroma 0-ULP, "
        "fail-closed bg/fr_idx/partpx gates, and FP64 B-spline reference all verified."
    )
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    mod_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    repo_root = os.path.abspath(os.path.join(mod_dir, "..", "..", "..", "..", ".."))
    default_runner = os.path.join(repo_root, "x64", "Release", "dejudder_base_gpu", "dejudder_base_gpu_runner.exe")
    default_shaders = os.path.join(mod_dir, "shaders")

    ap = argparse.ArgumentParser(description="Verify Step 2 D3D11 GPU parity against Step 1 Python on the Quick Set")
    ap.add_argument("--dj-base-dir", default=os.environ.get("DJ_BASE_DIR", ""), help="Read-only Step 1 dj-base folder")
    ap.add_argument("--runner-exe", default=default_runner, help="Path to dejudder_base_gpu_runner.exe")
    ap.add_argument("--shader-dir", default=default_shaders, help="Path to Step 2 HLSL shader directory")
    ap.add_argument("--work-dir", default="", help="Optional scratch directory for exported .djpack/readbacks")
    ap.add_argument("--keep-work", action="store_true", help="Keep temporary work directory on exit")
    ap.add_argument("--device", default="cpu", choices=("cpu", "cuda"), help="Device for Step 1 Python export")
    ap.add_argument("--modes", default="L12_whole,L12_partpx,ALL_OFF", help="Comma-separated modes to run")
    ap.add_argument("--cases", default="quick", help="'quick' (all 8 Quick Set pictures) or comma-separated IDs")
    ap.add_argument("--repeats", type=int, default=1, help="Runner --repeats count for GPU timing")
    ap.add_argument("--warp", action="store_true", help="Pass --warp to dejudder_base_gpu_runner.exe")
    ap.add_argument("--json-out", default="", help="Optional path to write full JSON parity summary")
    ap.add_argument("--self-check", action="store_true", help="Run CPU-only tolerance & negative-control self-check")
    args = ap.parse_args(argv)

    if args.self_check:
        return run_self_check()

    if not args.dj_base_dir or not os.path.isdir(args.dj_base_dir):
        print("Error: --dj-base-dir (or DJ_BASE_DIR env var) must point to the read-only dj-base directory.", file=sys.stderr)
        return 2
    if not os.path.isfile(args.runner_exe):
        print(f"Error: runner executable not found: {args.runner_exe}", file=sys.stderr)
        return 2

    tools_dir = os.path.join(mod_dir, "tools")
    for p in (tools_dir, args.dj_base_dir):
        if p not in sys.path:
            sys.path.insert(0, p)

    import torch
    import export_djpack
    from datasets import FilmPlaceSource, MadeFigureSource, RaceCutoutSource, load_manifest, resolve_test_cases

    manifest = load_manifest()
    quick_cases = resolve_test_cases("quick", manifest)
    if args.cases.strip().lower() != "quick":
        wanted = {tok.strip() for tok in args.cases.split(",") if tok.strip()}
        quick_cases = [c for c in quick_cases if c["spec"]["id"] in wanted or c["case_id"] in wanted]
        if not quick_cases:
            print(f"Error: no Quick Set cases matched --cases={args.cases!r}", file=sys.stderr)
            return 2

    modes = [m.strip() for m in args.modes.split(",") if m.strip()]
    settings_json = os.path.join(args.dj_base_dir, "settings.json")

    owned_tmp = not bool(args.work_dir)
    work_dir = args.work_dir or tempfile.mkdtemp(prefix="vpv_djbase_parity_")
    os.makedirs(work_dir, exist_ok=True)

    reports: List[ModeParityReport] = []
    any_fail = False

    try:
        dev = torch.device(args.device)
        for case in quick_cases:
            grp = case["group"]
            spec = case["spec"]
            spec_id = spec["id"]
            case_id = case["case_id"]
            pair_k = int(case["pair_k"])
            s_req = float(case["s"])
            film_hz = float(case["film_hz"])
            raw_display_hz = case.get("display_hz", spec.get("display_hz"))
            if raw_display_hz is not None and float(raw_display_hz) > 0.0:
                display_hz = float(raw_display_hz)
            else:
                scaled_ntsc = film_hz * (1001.0 / 1000.0)
                is_ntsc_frac = (
                    abs(scaled_ntsc - round(scaled_ntsc)) < 1e-3
                    and abs(film_hz - round(film_hz)) > 1e-3
                )
                # GENERAL-REF: Quick-Set parity default display rate matching NTSC 1000/1001 vs integer source
                display_hz = (60000.0 / 1001.0) if is_ntsc_frac else 60.0

            if grp == "races":
                src = RaceCutoutSource(spec, manifest, dev)
            elif grp == "film_places":
                src = FilmPlaceSource(spec, manifest, dev)
            elif grp == "made_figures":
                src = MadeFigureSource(spec["kind"], manifest, dev)
            else:
                raise ValueError(f"Unsupported group {grp!r}")

            case_dir = os.path.join(work_dir, case_id)
            os.makedirs(case_dir, exist_ok=True)

            phys_lo = max(int(src.lo), pair_k - 1)
            phys_hi = min(int(src.hi), pair_k + 2)
            yuv_path = os.path.join(case_dir, "source_stencil.yuv")
            w4, h4 = _write_stencil_yuv420p10(src, phys_lo, phys_hi, yuv_path)
            src.clear_buffers()

            whole_o_for_neg: Optional[np.ndarray] = None
            partpx_o_for_neg: Optional[np.ndarray] = None
            partpx_report_ref: Optional[ModeParityReport] = None

            for mode in modes:
                if mode == "L12_whole":
                    overrides: Dict[str, Any] = {}
                    part_flag = "0"
                elif mode == "L12_partpx":
                    overrides = {}
                    part_flag = "1"
                elif mode == "ALL_OFF":
                    overrides = dict(ALL_OFF_OVERRIDES)
                    part_flag = "0"
                else:
                    raise ValueError(f"Unsupported mode {mode!r}")

                mode_dir = os.path.join(case_dir, mode)
                pack_dir = os.path.join(mode_dir, "packs")
                out_dir = os.path.join(mode_dir, "gpu_out")
                os.makedirs(pack_dir, exist_ok=True)
                os.makedirs(out_dir, exist_ok=True)

                clip_tag = f"{spec_id}_{mode}"
                exp_res = export_djpack.export_pair_from_dj_base(
                    dj_base_dir=args.dj_base_dir,
                    case_group=grp,
                    case_id=spec_id,
                    pair_k=pair_k,
                    s_req=s_req,
                    preset="L12",
                    overrides=overrides,
                    out_dir=pack_dir,
                    clip_tag=clip_tag,
                    device_str=args.device,
                    export_refs=True,
                )
                ref_dir = exp_res["ref_dir"]

                extra_refs = compute_step1_extra_refs_and_partpx_fp64(
                    dj_base_dir=args.dj_base_dir,
                    case_group=grp,
                    case_id=spec_id,
                    pair_k=pair_k,
                    s_req=s_req,
                    preset="L12",
                    overrides=overrides,
                    device_str=args.device,
                    need_partpx_ref=(mode == "L12_partpx"),
                )

                cmd = [
                    args.runner_exe,
                    "--mode", "parity",
                    "--width", str(w4),
                    "--height", str(h4),
                    "--shader-dir", args.shader_dir,
                    "--settings", settings_json,
                    "--preset", "L12",
                    "--part-pixel-luma", part_flag,
                    "--pack-dir", pack_dir,
                    "--clip-tag", clip_tag,
                    "--input-yuv", yuv_path,
                    "--start-idx", str(-phys_lo),
                    "--source-step", "1",
                    "--source-lo", str(int(src.lo)),
                    "--source-hi", str(int(src.hi)),
                    "--pair-k", str(pair_k),
                    "--s", f"{s_req:.8f}",
                    "--source-hz", f"{film_hz:.9f}",
                    "--display-hz", f"{display_hz:.9f}",
                    "--repeats", str(max(1, int(args.repeats))),
                    "--out-dir", out_dir,
                ]
                for k, v in overrides.items():
                    v_str = ("true" if v else "false") if isinstance(v, bool) else str(v)
                    cmd.extend(["--set", f"{k}={v_str}"])
                if args.warp:
                    cmd.append("--warp")

                proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
                if proc.returncode != 0:
                    rep = ModeParityReport(
                        case_id=case_id,
                        mode=mode,
                        passed=False,
                        reasons=[f"runner exited {proc.returncode}: {proc.stderr.strip()[:240]}"],
                    )
                    reports.append(rep)
                    any_fail = True
                    continue

                gpu_fb = _parse_runner_fallback_pct(proc.stdout)
                with open(os.path.join(ref_dir, "ref_meta.json"), "r", encoding="utf-8") as fh:
                    ref_meta = json.load(fh)
                ref_fb = float(ref_meta["would_need_fallback_pct"])
                bar_box4_raw = ref_meta.get("bar_box4")
                bar_box4 = tuple(int(v) for v in bar_box4_raw) if bar_box4_raw else None

                gpu_o_u16 = np.fromfile(os.path.join(out_dir, "out_Y.u16"), dtype=np.uint16)
                gpu_c_u16 = np.fromfile(os.path.join(out_dir, "out_UV.u16"), dtype=np.uint16)
                ref_o_f32 = np.fromfile(os.path.join(ref_dir, "ref_O.f32"), dtype=np.float32).reshape(h4, w4)
                ref_c_f32 = np.fromfile(os.path.join(ref_dir, "ref_C.f32"), dtype=np.float32).reshape(2, h4 // 2, w4 // 2)

                bg_y_p = os.path.join(out_dir, "bg_Y.u16")
                bg_uv_p = os.path.join(out_dir, "bg_UV.u16")
                fr_idx_p = os.path.join(out_dir, "fr_idx.u32")
                gpu_bg_o_u16 = np.fromfile(bg_y_p, dtype=np.uint16) if os.path.isfile(bg_y_p) else None
                gpu_bg_c_u16 = np.fromfile(bg_uv_p, dtype=np.uint16) if os.path.isfile(bg_uv_p) else None
                gpu_fr_idx_u32 = np.fromfile(fr_idx_p, dtype=np.uint32) if os.path.isfile(fr_idx_p) else None
                ref_bg_o_f32 = np.fromfile(os.path.join(ref_dir, "ref_bg_O.f32"), dtype=np.float32).reshape(h4, w4)
                ref_bg_c_f32 = np.fromfile(os.path.join(ref_dir, "ref_bg_C.f32"), dtype=np.float32).reshape(2, h4 // 2, w4 // 2)

                if gpu_fb is None:
                    rep = ModeParityReport(
                        case_id=case_id,
                        mode=mode,
                        passed=False,
                        reasons=["Could not parse would_need_fallback_pct from runner stdout"],
                    )
                else:
                    rep = evaluate_parity(
                        case_id=case_id,
                        mode=mode,
                        gpu_o_u16=gpu_o_u16,
                        gpu_c_u16=gpu_c_u16,
                        ref_o_f32=ref_o_f32,
                        ref_c_f32=ref_c_f32,
                        gpu_bg_o_u16=gpu_bg_o_u16,
                        gpu_bg_c_u16=gpu_bg_c_u16,
                        ref_bg_o_f32=ref_bg_o_f32,
                        ref_bg_c_f32=ref_bg_c_f32,
                        gpu_fallback_pct=gpu_fb,
                        ref_fallback_pct=ref_fb,
                        bar_box4=bar_box4,
                        bar_mask4=extra_refs["bar_mask4"],
                        soft_rim_mask4=extra_refs["soft_rim_mask4"],
                        ref_partpx_o_f32=extra_refs["ref_partpx_o"],
                        ref_partpx_c_f32=extra_refs["ref_partpx_c"],
                        ref_partpx_bg_o_f32=extra_refs["ref_partpx_bg_o"],
                        ref_partpx_bg_c_f32=extra_refs["ref_partpx_bg_c"],
                        gpu_fr_idx_u32=gpu_fr_idx_u32,
                        ref_fr_i64=extra_refs["ref_fr"],
                        ref_idx_i64=extra_refs["ref_idx"],
                        passthrough=bool(extra_refs["passthrough"]),
                    )

                if mode == "L12_whole":
                    whole_o_for_neg = gpu_o_u16
                elif mode == "L12_partpx":
                    partpx_o_for_neg = gpu_o_u16
                    partpx_report_ref = rep

                reports.append(rep)
                if not rep.passed:
                    any_fail = True

            # Negative control: on moving Quick Set pictures (s not 0/1), L12_partpx MUST differ from L12_whole!
            if (
                whole_o_for_neg is not None
                and partpx_o_for_neg is not None
                and partpx_report_ref is not None
                and 0.05 < s_req < 0.95
            ):
                if np.array_equal(whole_o_for_neg, partpx_o_for_neg):
                    partpx_report_ref.passed = False
                    partpx_report_ref.reasons.append(
                        "NegControl FAILED: L12_partpx output is bit-identical to L12_whole (part_pixel_luma silently ignored?)"
                    )
                    any_fail = True

        # Print concise parity summary table.
        print(
            f"{'Case':28s} {'Mode':10s} {'Result':6s} {'O_bg=0%':8s} {'O_pass%':8s} "
            f"{'C_pass%':8s} {'fr_idx%':8s} {'FB_pp':7s} {'BarULP':6s}"
        )
        print("-" * 101)
        for r in reports:
            status = "PASS" if r.passed else "FAIL"
            print(
                f"{r.case_id:28s} {r.mode:10s} {status:6s} {r.bg_o_zero_ulp_pct:8.4f} {r.out_o_zero_ulp_pct:8.4f} "
                f"{r.out_c_le1_pct:8.4f} {r.fr_idx_match_pct:8.4f} {r.fallback_diff_pp:7.4f} {r.bar_max_ulp:6d}"
            )
            for reason in r.reasons:
                print(f"    -> {reason}")

        if args.json_out:
            os.makedirs(os.path.dirname(os.path.abspath(args.json_out)), exist_ok=True)
            with open(args.json_out, "w", encoding="utf-8") as fh:
                json.dump([r.__dict__ for r in reports], fh, indent=2)

        return 1 if any_fail else 0
    finally:
        if owned_tmp and not args.keep_work:
            shutil.rmtree(work_dir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
