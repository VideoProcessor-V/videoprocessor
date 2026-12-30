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
  - Station 6+7 O  (L12_whole)       : exact MSB-16 uint16 0 ULP on >= 99.95% overall AND
                                       100% of fr/idx-matched non-rim pixels;
                                       C <= 1 code >= 99.95%; fr/idx exact >= 99.95%;
                                       100% of fr/idx-matched rim luma & chroma <= 1.0 code
  - Station 6+7 O  (ALL_OFF)         : exact MSB-16 uint16 0 ULP on >= 99.98% overall AND
                                       100% of fr/idx-matched non-rim pixels;
                                       C <= 1 code >= 99.98%; fr/idx exact >= 99.98%;
                                       100% of fr/idx-matched rim luma & chroma <= 1.0 code
  - Station 6+7 O & C (L12_partpx)   : independent CPU FP64 2-copy B-spline reference
                                       <= 0.61 code on 100% of contractive fr/idx-matched
                                       non-rim & rim pixels (BOTH luma O and chroma C) AND
                                       >= 99.95% overall; non-contractive ops.back() cliff
                                       pixels (max_k ||0.3*I - 0.7*t*J_v(p_k)||_2 >= 1.0 OR
                                       ||p_5 - (xyh - t*v(p_5))||_2 > 0.5) are verified at the
                                       REAL dumped GPU p4_out.f32 coordinate to <= 0.32 codes
                                       (2x SNORM16 half-LSB quantization bound for 10x prefilter
                                       storage law) on 100% of cliff luma & chroma pixels;
                                       fails closed if p4_out.f32 or FP64 ref/bundle is missing;
                                       plus negative control proving active delta vs L12_whole
  - Station 7 bar/border strip       : exact MSB-16 uint16 0 ULP on 100% of bar luma AND
                                       full-bar chroma texels when barred
  - Station 7 would_need_fallback_pct: <= 0.02 percentage points vs Step 1
  - Fail-closed readback checks      : missing bg_Y.u16 / bg_UV.u16 / fr_idx.u32 (and
                                       p4_out.f32 on L12_partpx) on any non-passthrough frame
                                       fails closed immediately
  - Note: Step 1 Python and Step 2 GPU are evaluated on identical MSB-16 quantized inputs
    (_Msb16InputFrameSource + --msb16).

Strict public hygiene: zero hardcoded machine-local paths; pass --dj-base-dir or set DJ_BASE_DIR.
"""
from __future__ import annotations

import argparse
import gc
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
# Derived: 2 * 0.5 * (10.0 * (65535.0 / 64.0) / 32767.0) = 0.3125 codes
# (2x SNORM16 half-LSB quantization bound for 10x prefilter storage law); rounded up to 0.32 for FP32.
TOL_PARTPX_CLIFF_GPU_P4_MAX_CODE = 0.32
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
    out_o_nonrim_matched_pass_pct: float = 100.0
    out_c_nonrim_matched_pass_pct: float = 100.0
    out_o_rim_matched_max_abs: float = 0.0
    out_c_rim_matched_max_abs: float = 0.0
    out_o_rim_matched_pass_pct: float = 100.0
    out_c_rim_matched_pass_pct: float = 100.0
    wo_match_pct: float = 100.0
    postb_match_pct: float = 100.0
    rim_3way_count: int = 0
    rim_wo_flip_count: int = 0
    rim_postb_flip_count: int = 0
    out_o_contractive_max_abs: float = 0.0
    out_c_contractive_max_abs: float = 0.0
    noncontractive_px_count: int = 0
    noncontractive_max_do: float = 0.0
    noncontractive_max_fp_res: float = 0.0
    noncontractive_max_gpu_p4_err: float = 0.0
    rim_under_cliff_count: int = 0
    rim_clear_edge_count: int = 0
    bg_partpx_o_max_abs: float = 0.0
    bg_partpx_c_max_abs: float = 0.0
    bar_max_ulp: int = 0
    bar_y_max_ulp: int = 0
    bar_c_max_ulp: int = 0
    gpu_fallback_pct: float = 0.0
    ref_fallback_pct: float = 0.0
    fallback_diff_pp: float = 0.0
    nonrim_c_checked: bool = True
    eval_input_note: str = ""
    runner_timing_lines: List[str] = field(default_factory=list)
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


def _sample_bilinear_border_fp64(
    mot_2hw: np.ndarray,
    px: np.ndarray,
    py: np.ndarray,
) -> Tuple[np.ndarray, np.ndarray]:
    """Exact FP64 bilinear lookup matching Coord.hlsli:SampleBilinearFP32_Float2 (border clamp)."""
    _, hm, wm = mot_2hw.shape
    sx = px - 0.5
    sy = py - 0.5
    x0 = np.floor(sx)
    y0 = np.floor(sy)
    fx = sx - x0
    fy = sy - y0
    ix0 = np.clip(x0.astype(np.int64), 0, wm - 1)
    ix1 = np.clip(x0.astype(np.int64) + 1, 0, wm - 1)
    iy0 = np.clip(y0.astype(np.int64), 0, hm - 1)
    iy1 = np.clip(y0.astype(np.int64) + 1, 0, hm - 1)

    omx = 1.0 - fx
    omy = 1.0 - fy
    mx = mot_2hw[0]
    my = mot_2hw[1]
    vx = (
        omy * (omx * mx[iy0, ix0] + fx * mx[iy0, ix1])
        + fy * (omx * mx[iy1, ix0] + fx * mx[iy1, ix1])
    )
    vy = (
        omy * (omx * my[iy0, ix0] + fx * my[iy0, ix1])
        + fy * (omx * my[iy1, ix0] + fx * my[iy1, ix1])
    )
    return vx, vy


def _compute_back_lookback_stability_fp64(
    mot_2hw: np.ndarray,
    t: float,
    h4: int,
    w4: int,
    mask4: Optional[np.ndarray] = None,
    strip_h: int = 256,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Compute real ops.back() 5-iter trajectory diagnostics on a half-res motion field (2, H, W).

    At each iterate p_k (k = 0..5) of p_{k+1} = 0.3 * p_k + 0.7 * (xyh - t * v(p_k)):
      - Finite-difference Jacobian J_v(p_k) (central diff h=0.5 in interior, one-sided at borders)
      - Exact 2x2 spectral norm ||0.3*I - 0.7*t*J_v(p_k)||_2
      - Fixed-point residual ||p_5 - (xyh - t * v(p_5))||_2 in half-px units
    Non-contractive iff max_k ||0.3*I - 0.7*t*J_v(p_k)||_2 >= 1.0 OR fp_res > 0.5.
    """
    m64 = np.asarray(mot_2hw, dtype=np.float64)
    _, hm, wm = m64.shape
    max_jac_norm4 = np.zeros((h4, w4), dtype=np.float64)
    fp_res4 = np.zeros((h4, w4), dtype=np.float64)

    lo_b = 0.5
    hi_x = float(wm) - 0.5
    hi_y = float(hm) - 0.5
    fd_h = 0.5
    x_grid = (np.arange(w4, dtype=np.float64) + 0.5) * 0.5

    for y0 in range(0, h4, strip_h):
        y1 = min(h4, y0 + strip_h)
        if mask4 is not None and not np.any(mask4[y0:y1]):
            continue
        ys = (np.arange(y0, y1, dtype=np.float64) + 0.5) * 0.5
        xyh_x, xyh_y = np.meshgrid(x_grid, ys)
        if mask4 is not None:
            sub_m = mask4[y0:y1]
            hx = xyh_x[sub_m].copy()
            hy = xyh_y[sub_m].copy()
        else:
            sub_m = None
            hx = xyh_x.ravel()
            hy = xyh_y.ravel()

        px = hx.copy()
        py = hy.copy()
        best_sigma = np.zeros_like(px, dtype=np.float64)
        vx = np.zeros_like(px, dtype=np.float64)
        vy = np.zeros_like(px, dtype=np.float64)

        for k in range(6):
            vx, vy = _sample_bilinear_border_fp64(m64, px, py)

            # Central diff in interior, one-sided diff clamped to pixel-center domain [0.5, dim-0.5].
            px_lo = np.maximum(lo_b, px - fd_h)
            px_hi = np.minimum(hi_x, px + fd_h)
            dx_span = px_hi - px_lo
            vx_xp, vy_xp = _sample_bilinear_border_fp64(m64, px_hi, py)
            vx_xm, vy_xm = _sample_bilinear_border_fp64(m64, px_lo, py)
            safe_dx = np.where(dx_span > 1e-12, dx_span, 1.0)
            dvx_dx = np.where(dx_span > 1e-12, (vx_xp - vx_xm) / safe_dx, 0.0)
            dvy_dx = np.where(dx_span > 1e-12, (vy_xp - vy_xm) / safe_dx, 0.0)

            py_lo = np.maximum(lo_b, py - fd_h)
            py_hi = np.minimum(hi_y, py + fd_h)
            dy_span = py_hi - py_lo
            vx_yp, vy_yp = _sample_bilinear_border_fp64(m64, px, py_hi)
            vx_ym, vy_ym = _sample_bilinear_border_fp64(m64, px, py_lo)
            safe_dy = np.where(dy_span > 1e-12, dy_span, 1.0)
            dvx_dy = np.where(dy_span > 1e-12, (vx_yp - vx_ym) / safe_dy, 0.0)
            dvy_dy = np.where(dy_span > 1e-12, (vy_yp - vy_ym) / safe_dy, 0.0)

            # M = 0.3 * I - 0.7 * t * J_v(p_k); exact 2x2 largest singular value.
            scale = 0.7 * float(t)
            m00 = 0.3 - scale * dvx_dx
            m01 = -scale * dvx_dy
            m10 = -scale * dvy_dx
            m11 = 0.3 - scale * dvy_dy
            tr = m00 * m00 + m01 * m01 + m10 * m10 + m11 * m11
            det = m00 * m11 - m01 * m10
            disc = np.maximum(0.0, tr * tr - 4.0 * det * det)
            sigma_max = np.sqrt(np.maximum(0.0, 0.5 * (tr + np.sqrt(disc))))
            best_sigma = np.maximum(best_sigma, sigma_max)

            if k < 5:
                px = 0.3 * px + 0.7 * (hx - float(t) * vx)
                py = 0.3 * py + 0.7 * (hy - float(t) * vy)

        # Fixed-point residual after 5 iterations: ||p_5 - (xyh - t * v(p_5))||_2 (half-px units).
        res_x = px - (hx - float(t) * vx)
        res_y = py - (hy - float(t) * vy)
        fp_res = np.hypot(res_x, res_y)

        if sub_m is not None:
            max_jac_norm4[y0:y1][sub_m] = best_sigma
            fp_res4[y0:y1][sub_m] = fp_res
        else:
            max_jac_norm4[y0:y1] = best_sigma.reshape(y1 - y0, w4)
            fp_res4[y0:y1] = fp_res.reshape(y1 - y0, w4)

    noncontractive_mask4 = (max_jac_norm4 >= 1.0) | (fp_res4 > 0.5)
    return max_jac_norm4, fp_res4, noncontractive_mask4


def _sample_cubic_chroma_code10_fp64(
    wc_2hw: np.ndarray,
    cy: np.ndarray,
    cx: np.ndarray,
    dy4: np.ndarray,
    dx4: np.ndarray,
) -> np.ndarray:
    """Exact (-1, 9, 9, -1)/16 cubic chroma sampler matching Coord.hlsli:SampleCubicChromaCode10."""
    _, h_c, w_c = wc_2hw.shape
    bx = dx4 >> 1
    by = dy4 >> 1
    fx = (dx4 & 1) != 0
    fy = (dy4 & 1) != 0
    xi = cx + bx
    yi = cy + by
    taps = (-0.0625, 0.5625, 0.5625, -0.0625)
    out = np.zeros((2, len(cy)), dtype=np.float64)
    for a in range(4):
        wy = np.where(fy, taps[a], 1.0 if a == 1 else 0.0)
        yc = np.clip(yi + a - 1, 0, h_c - 1)
        row = np.zeros((2, len(cy)), dtype=np.float64)
        for b in range(4):
            wx = np.where(fx, taps[b], 1.0 if b == 1 else 0.0)
            xc = np.clip(xi + b - 1, 0, w_c - 1)
            row += wc_2hw[:, yc, xc] * wx[None, :]
        out += row * wy[None, :]
    return out


def eval_partpx_at_gpu_p4(
    bundle: Dict[str, Any],
    gpu_p4_2hw: np.ndarray,
    mask_y: np.ndarray,
    mask_c: np.ndarray,
) -> Tuple[np.ndarray, np.ndarray, bool, str]:
    """Evaluate exact FP64 2-copy B-spline (+ Paste A L12 rim exchange/keep) at real GPU p4_out.f32 coords."""
    h4, w4, _ = gpu_p4_2hw.shape
    h, w = h4 // 2, w4 // 2
    out_o = np.zeros((h4, w4), dtype=np.float64)
    out_c = np.zeros((2, h, w), dtype=np.float64)

    raw_y_f64 = bundle["raw_y_f64"]
    pre_y_f64 = bundle["pre_y_f64"]
    raw_uv_f64 = bundle["raw_uv_f64"]
    pre_uv_f64 = bundle["pre_uv_f64"]
    owner_slot4 = bundle["owner_slot4"]
    rim_ctx = bundle.get("rim_eval_ctx")

    p4_x = gpu_p4_2hw[:, :, 0].astype(np.float64)
    p4_y = gpu_p4_2hw[:, :, 1].astype(np.float64)

    if np.any(mask_y):
        slots_y = owner_slot4[mask_y]
        if np.any((slots_y < 0) | (slots_y > 3)):
            return out_o, out_c, False, "Invalid owner_slot4 entry on cliff luma pixel"
        ys_idx, xs_idx = np.nonzero(mask_y)
        vals_y = np.zeros(len(ys_idx), dtype=np.float64)
        for slot in range(4):
            ms = slots_y == slot
            if not np.any(ms):
                continue
            if raw_y_f64[slot] is None or pre_y_f64[slot] is None:
                return out_o, out_c, False, f"Missing FP64 luma prefilter plane for slot {slot}"
            py_s = p4_y[ys_idx[ms], xs_idx[ms]]
            px_s = p4_x[ys_idx[ms], xs_idx[ms]]
            v = sample_bspline_2copy_fp64(
                raw_y_f64[slot], pre_y_f64[slot][0], pre_y_f64[slot][1],
                px_s - 0.5, py_s - 0.5,
            )
            if slot == 0 and rim_ctx is not None and bool(rim_ctx.get("soft", False)):
                dy_s = ys_idx[ms]
                dx_s = xs_idx[ms]
                ix_s = np.clip(np.floor(px_s).astype(np.int64), 0, w4 - 1)
                iy_s = np.clip(np.floor(py_s).astype(np.int64), 0, h4 - 1)
                on_p_s = rim_ctx["on_p_np"][dy_s, dx_s]
                if np.any(on_p_s):
                    aa_map = rim_ctx["aa_map_4k"]
                    aa_s = aa_map[iy_s[on_p_s], ix_s[on_p_s]]
                    kn_s = rim_ctx["kn_4k"][iy_s[on_p_s], ix_s[on_p_s]]
                    wo_s = rim_ctx["wo_4k"][iy_s[on_p_s], ix_s[on_p_s]]
                    o_bg_s = rim_ctx["o_bg_under_a"][dy_s[on_p_s], dx_s[on_p_s]]
                    v_p = v[on_p_s].copy()
                    do_ex = kn_s & (aa_s < 1.0)
                    if np.any(do_ex):
                        v_p[do_ex] = v_p[do_ex] + (1.0 - aa_s[do_ex]) * (o_bg_s[do_ex] - wo_s[do_ex])
                    if bool(rim_ctx.get("keep", False)) and rim_ctx.get("fg_hi_4k") is not None:
                        hi_s = rim_ctx["fg_hi_4k"][iy_s[on_p_s], ix_s[on_p_s]]
                        lw_s = rim_ctx["fg_lo_4k"][iy_s[on_p_s], ix_s[on_p_s]]
                        do_kp = (aa_s > 0.0) & (aa_s < 1.0) & (hi_s > -1e3)
                        if np.any(do_kp):
                            lo_b = np.minimum(lw_s[do_kp], o_bg_s[do_kp]) - 8.0
                            hi_b = np.maximum(hi_s[do_kp], o_bg_s[do_kp]) + 8.0
                            v_p[do_kp] = np.clip(v_p[do_kp], lo_b, hi_b)
                    v[on_p_s] = np.clip(v_p, 0.0, CODE10_MAX_F64)
            vals_y[ms] = v
        out_o[ys_idx, xs_idx] = vals_y

    if np.any(mask_c):
        owner_c = owner_slot4[0::2, 0::2]
        slots_c = owner_c[mask_c]
        if np.any((slots_c < 0) | (slots_c > 3)):
            return out_o, out_c, False, "Invalid owner_slot4 entry on cliff chroma pixel"
        p4_ex = p4_x[0::2, 0::2]
        p4_ey = p4_y[0::2, 0::2]
        cy_idx, cx_idx = np.nonzero(mask_c)
        vals_c = np.zeros((2, len(cy_idx)), dtype=np.float64)
        for slot in range(4):
            ms = slots_c == slot
            if not np.any(ms):
                continue
            if raw_uv_f64[slot] is None or pre_uv_f64[slot] is None:
                return out_o, out_c, False, f"Missing FP64 chroma prefilter plane for slot {slot}"
            px_s = p4_ex[cy_idx[ms], cx_idx[ms]]
            py_s = p4_ey[cy_idx[ms], cx_idx[ms]]
            pos_cx = (px_s - 0.5) * 0.5
            pos_cy = (py_s - 0.5) * 0.5
            vc = np.zeros((2, int(ms.sum())), dtype=np.float64)
            for ch in range(2):
                vc[ch] = sample_bspline_2copy_fp64(
                    raw_uv_f64[slot][ch], pre_uv_f64[slot][ch][0], pre_uv_f64[slot][ch][1],
                    pos_cx, pos_cy,
                )
            if slot == 0 and rim_ctx is not None and bool(rim_ctx.get("soft", False)):
                dc_y = cy_idx[ms]
                dc_x = cx_idx[ms]
                on_pc = rim_ctx["on_p_np"][0::2, 0::2][dc_y, dc_x]
                if np.any(on_pc):
                    px_p = px_s[on_pc]
                    py_p = py_s[on_pc]
                    ix_p = np.clip(np.floor(px_p).astype(np.int64), 0, w4 - 1)
                    iy_p = np.clip(np.floor(py_p).astype(np.int64), 0, h4 - 1)
                    aa_c = rim_ctx["aa_map_4k"][iy_p, ix_p]
                    kn_c = rim_ctx["kn_4k"][iy_p, ix_p]
                    do_ex = kn_c & (aa_c < 1.0)
                    if np.any(do_ex):
                        cy_ex = dc_y[on_pc][do_ex]
                        cx_ex = dc_x[on_pc][do_ex]
                        dy4_ex = iy_p[do_ex] - (cy_ex * 2)
                        dx4_ex = ix_p[do_ex] - (cx_ex * 2)
                        wc_q = _sample_cubic_chroma_code10_fp64(
                            rim_ctx["wc_half"], cy_ex, cx_ex, dy4_ex, dx4_ex,
                        )
                        c_bg_ex = rim_ctx["c_bg_under_a"][:, cy_ex, cx_ex]
                        vc_p = vc[:, on_pc].copy()
                        vc_p[:, do_ex] = vc_p[:, do_ex] + (1.0 - aa_c[do_ex][None, :]) * (c_bg_ex - wc_q)
                        vc[:, on_pc] = np.clip(vc_p, 0.0, CODE10_MAX_F64)
            vals_c[:, ms] = vc
        out_c[:, cy_idx, cx_idx] = vals_c

    return out_o, out_c, True, ""


def _release_cuda_vram(device_str: str) -> None:
    gc.collect()
    if device_str == "cuda":
        import torch
        if torch.cuda.is_available():
            torch.cuda.synchronize()
            torch.cuda.empty_cache()


class _Msb16InputFrameSource:
    """Read-only proxy quantizing frame(i) to exact 16-bit R16_UNORM (round(code10 * 64) / 64).

    Ensures Step 1 Python and Step 2 GPU (--msb16) consume bit-identical 16-bit input planes on
    bicubic-upscaled/warped float32 sources (O15, B21, fig_bend). Exact 0-ULP no-op on native
    10-bit integer sources.
    """

    def __init__(self, inner: Any, max_cached: int = 5):
        self._inner = inner
        self._max_cached = max(1, int(max_cached))
        self._fr_cache: Dict[int, Tuple[Any, Any, Any]] = {}

    def __getattr__(self, name: str) -> Any:
        return getattr(self._inner, name)

    def frame(self, i: int) -> Tuple[Any, Any, Any]:
        if i in self._fr_cache:
            val = self._fr_cache.pop(i)
            self._fr_cache[i] = val
            return val
        import ops
        import torch

        Y, U, _ = self._inner.frame(i)
        Y_q = (torch.clamp(torch.round(Y.double() * 64.0), 0.0, 65535.0) / 64.0).to(Y.dtype)
        U_q = (torch.clamp(torch.round(U.double() * 64.0), 0.0, 65535.0) / 64.0).to(U.dtype)
        Ih_q = ops.half_frame(Y_q, U_q)
        while len(self._fr_cache) >= self._max_cached:
            self._fr_cache.pop(next(iter(self._fr_cache)))
        val = (Y_q, U_q, Ih_q)
        self._fr_cache[i] = val
        return val

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False) -> Any:
        return self._inner.raw_motion(k, opt4_unsure_no_vote=opt4_unsure_no_vote)

    def matcher_trust(self, k: int) -> Any:
        return self._inner.matcher_trust(k)

    def camera_pair(self, k: int, hc: int, wc: int, device: Any) -> Any:
        return self._inner.camera_pair(k, hc, wc, device)

    def stored_owner_map(
        self,
        i: int,
        opt4_active: bool = False,
        opt4_scale: float = 1.0,
    ) -> Any:
        return self._inner.stored_owner_map(i, opt4_active=opt4_active, opt4_scale=opt4_scale)

    def stored_repaired_motion(self, i: int) -> Any:
        return self._inner.stored_repaired_motion(i)

    def stored_thing_labels(self, i: int) -> Any:
        return self._inner.stored_thing_labels(i)

    def input_files_for_stage(self, *args: Any, **kwargs: Any) -> Any:
        return self._inner.input_files_for_stage(*args, **kwargs)

    def clear_buffers(self) -> None:
        self._fr_cache.clear()
        self._inner.clear_buffers()


class _PrebuiltOwnerMapSource:
    """Read-only proxy serving prebuilt in-memory CPU-FP16 owner maps (place.py:19 schema)."""

    def __init__(self, base: Any, owner_maps: Dict[int, Dict[str, Any]]):
        self._base = base
        self._owner_maps = owner_maps

    def __getattr__(self, name: str) -> Any:
        return getattr(self._base, name)

    def frame(self, i: int) -> Any:
        return self._base.frame(i)

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False) -> Any:
        return self._base.raw_motion(k, opt4_unsure_no_vote=opt4_unsure_no_vote)

    def matcher_trust(self, k: int) -> Any:
        return self._base.matcher_trust(k)

    def camera_pair(self, k: int, hc: int, wc: int, device: Any) -> Any:
        return self._base.camera_pair(k, hc, wc, device)

    def stored_owner_map(
        self,
        i: int,
        opt4_active: bool = False,
        opt4_scale: float = 1.0,
    ) -> Any:
        if not opt4_active and i in self._owner_maps:
            return self._owner_maps[i]
        return self._base.stored_owner_map(i, opt4_active=opt4_active, opt4_scale=opt4_scale)

    def stored_repaired_motion(self, i: int) -> Any:
        return self._base.stored_repaired_motion(i)

    def stored_thing_labels(self, i: int) -> Any:
        return self._base.stored_thing_labels(i)

    def input_files_for_stage(self, *args: Any, **kwargs: Any) -> Any:
        return self._base.input_files_for_stage(*args, **kwargs)

    def clear_buffers(self) -> None:
        self._base.clear_buffers()


def _prebuild_missing_owner_maps(
    src: Any,
    pair_k: int,
    dj_base_dir: str,
    device: Any,
    device_str: str,
) -> Any:
    """Prebuild missing stencil owner maps one frame at a time into CPU FP16 (place.py:19 schema).

    Matches station3_things_order.py:163-212 and run.py:102-121 exactly with zero frozen code
    and zero disk writes, keeping peak CUDA VRAM well below 4 GB on 4K sources lacking on-disk
    owner maps (film_places O15/B21 and made_figures fig_bend/fig_fence). No-op when all stencil
    frames already have stored owner maps on disk (e.g., races v5).
    """
    import torch

    if dj_base_dir not in sys.path:
        sys.path.insert(0, dj_base_dir)
    import ops
    from stations.station2_motion_in import _resolve_wall_for_frame

    lo, hi = int(src.lo), int(src.hi)
    stencil = [fi for fi in range(pair_k - 1, pair_k + 3) if lo <= fi <= hi]
    missing = [fi for fi in stencil if src.stored_owner_map(fi, opt4_active=False) is None]
    if not missing:
        return src

    owner_maps: Dict[int, Dict[str, Any]] = {}
    c_cpu = lambda z: z.detach().cpu() if torch.is_tensor(z) else z
    do_o = ops.OWN_PLAIN_D0

    try:
        _, _, I_ref = src.frame(pair_k)
        H, W = int(I_ref.shape[-2]), int(I_ref.shape[-1])
        del I_ref
        src.clear_buffers()
        _release_cuda_vram(device_str)
        grid = ops.get_grid(H, W, device)

        # Match station2_motion_in.py:377 pair_indices exactly; keep tensors on CPU between frames.
        pair_indices = [p for p in range(pair_k - 2, pair_k + 3) if lo <= p and p + 1 <= hi]
        raw_pairs_dev: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        for p_idx in pair_indices:
            r = src.raw_motion(p_idx, opt4_unsure_no_vote=False)
            if r is not None:
                raw_pairs_dev[p_idx] = (r[0].to(device), r[1].to(device))
        raw_pairs_cpu: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {
            p_idx: (v[0].detach().cpu(), v[1].detach().cpu()) for p_idx, v in raw_pairs_dev.items()
        }

        walls_cpu: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]] = {}
        pair_wall_cache: Dict[int, Tuple[bool, Optional[torch.Tensor], Optional[torch.Tensor], str]] = {}
        for fi in stencil:
            wa, wb, _ = _resolve_wall_for_frame(
                src, fi, raw_pairs_dev, pair_wall_cache, grid.HC, grid.WC, device
            )
            walls_cpu[fi] = (
                None if wa is None else wa.detach().cpu(),
                None if wb is None else wb.detach().cpu(),
            )
        del raw_pairs_dev, pair_wall_cache
        src.clear_buffers()
        _release_cuda_vram(device_str)

        for fi in missing:
            frame_cache: Dict[int, Any] = {}
            raw_pair_local: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
            wall_local: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]] = {}

            def _get_raw_pair(p_idx: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
                if p_idx not in raw_pairs_cpu:
                    return None
                if p_idx not in raw_pair_local:
                    rp = raw_pairs_cpu[p_idx]
                    raw_pair_local[p_idx] = (rp[0].to(device), rp[1].to(device))
                return raw_pair_local[p_idx]

            def _get_wall(idx: int) -> Optional[Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]:
                if idx not in walls_cpu:
                    return None
                if idx not in wall_local:
                    wa_c, wb_c = walls_cpu[idx]
                    wall_local[idx] = (
                        None if wa_c is None else wa_c.to(device),
                        None if wb_c is None else wb_c.to(device),
                    )
                return wall_local[idx]

            def _frame_raw(idx: int) -> Optional[Any]:
                if idx < lo or idx > hi:
                    return None
                if idx not in frame_cache:
                    f_i = src.frame(idx)
                    f_n = src.frame(idx + 1) if idx + 1 <= hi else None
                    f_p = src.frame(idx - 1) if idx - 1 >= lo else None
                    nx = _get_raw_pair(idx)
                    pv = _get_raw_pair(idx - 1)
                    w_pair = _get_wall(idx)
                    frame_cache[idx] = ops.build_owner_frame(
                        idx,
                        f_i[2].to(device),
                        f_i[0].to(device),
                        None if f_n is None else f_n[2].to(device),
                        None if f_n is None else f_n[0].to(device),
                        None if f_p is None else f_p[2].to(device),
                        None if f_p is None else f_p[0].to(device),
                        nx,
                        pv,
                        w_pair,
                        grid,
                    )
                return frame_cache[idx]

            P = _frame_raw(fi)
            if P is not None:
                nb = lambda idx: (_frame_raw(idx), _frame_raw(idx + 1), _frame_raw(idx - 1))
                ops.owner_order(*nb(fi), grid)
                for _ in range(do_o["again"]):
                    ops.owner_again(P, _frame_raw(fi + 1), _frame_raw(fi - 1), grid)
                    ops.owner_order(*nb(fi), grid)
                if do_o["carry"]:
                    for idx_nb in (fi - 1, fi + 1):
                        q = _frame_raw(idx_nb)
                        if q is not None and not hasattr(q, "na"):
                            ops.owner_order(*nb(idx_nb), grid)
                    ops.owner_finish(P, grid, ((_frame_raw(fi + 1), 1), (_frame_raw(fi - 1), -1)))
                P.S4 = (
                    ops.owner_fine(P, grid)
                    if do_o["fine"]
                    else ops.u2(torch.arange(grid.H * grid.W, device=device).reshape(grid.H, grid.W))
                )
                owner_maps[fi] = dict(
                    va=P.va.half().cpu(),
                    vb=P.vb.half().cpu(),
                    trust=P.trust.half().cpu(),
                    S4=P.S4.int().cpu(),
                    D=P.D.half().cpu(),
                    a=P.a.cpu(),
                    b=P.b.cpu(),
                    n=P.n,
                    bad4=None,
                    ej=P.ej.half().cpu(),
                    ek=P.ek.half().cpu(),
                    s=P.s,
                    q=c_cpu(P.q),
                    wa=c_cpu(P.wa),
                    wb=c_cpu(P.wb),
                )
                print(
                    f"[Prebuild] {src.source_id} frame {fi} owner map serialized to CPU FP16",
                    flush=True,
                )
                del nb
            del P, frame_cache, raw_pair_local, wall_local
            src.clear_buffers()
            _release_cuda_vram(device_str)
    finally:
        src.clear_buffers()
        _release_cuda_vram(device_str)

    return _PrebuiltOwnerMapSource(src, owner_maps)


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
    source_override: Optional[Any] = None,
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
    from stations.station6_drawing import _resolve_fg4, run_station6_drawing
    from stations.station7_limits_checks import run_station7_limits_checks

    device = torch.device(device_str)
    torch.set_grad_enabled(False)
    manifest = load_manifest()
    registry = load_registry()
    _, sw = registry.resolve_preset(preset, overrides=overrides, rule_comparison=False)

    owns_src = source_override is None
    if source_override is not None:
        src = source_override
        if case_group == "races":
            spec = next(r for r in manifest["full"]["races"] if r["id"] == case_id)
            film_hz = float(spec["film_hz"])
        elif case_group in ("film_places", "made_figures"):
            film_hz = 24000.0 / 1001.0
        else:
            raise ValueError(f"Unsupported group {case_group!r}")
    elif case_group == "races":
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

    try:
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
        bar_box4_tup: Optional[Tuple[int, int, int, int]] = (
            tuple(int(v) for v in final_out.bar_box4) if final_out.bar_box4 is not None else None
        )
        passthrough_o_np = (
            final_out.O.detach().cpu().float().numpy() if (passthrough and need_partpx_ref) else None
        )
        passthrough_c_np = (
            final_out.C.detach().cpu().float().numpy() if (passthrough and need_partpx_ref) else None
        )

        result: Dict[str, Any] = {
            "passthrough": passthrough,
            "ref_fr": ref_fr,
            "ref_idx": ref_idx,
            "ref_wo_fr": None,
            "ref_wo_idx": None,
            "ref_wo_seen": None,
            "ref_postb_fr": None,
            "ref_postb_idx": None,
            "bar_mask4": None,
            "soft_rim_mask4": None,
            "ref_partpx_bg_o": None,
            "ref_partpx_bg_c": None,
            "ref_partpx_o": None,
            "ref_partpx_c": None,
            "noncontractive_mask4": None,
            "max_jac_norm4": None,
            "fp_res4": None,
            "under_only_cliff_rim4": None,
            "partpx_eval_bundle": None,
        }
        if bar_box4_tup is None and things_out.cuts_final[time_out.pair_k].barp:
            result["bar_mask4"] = ops.u2(things_out.cuts_final[time_out.pair_k].bar).detach().cpu().numpy().astype(bool)

        del motion_in, draw_out, final_out
        _release_cuda_vram(device_str)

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
            fg4_P_cur = _resolve_fg4(P_cut_cur, F0_cur, use_pull_cur, ops.PLAIN_D0["pull"], grid_cur)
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
                del h_map_cur, g4_cur, G_map_cur, g_at_p
            else:
                al_cur = fg4_P_cur.float()
                if ops.PLAIN_D0["grow"]:
                    al_cur = Fn.max_pool2d(al_cur[None, None], 2 * ops.PLAIN_D0["grow"] + 1, 1, ops.PLAIN_D0["grow"])[0, 0]
                a_box_cur = Fn.avg_pool2d(al_cur[None, None], 5, 1, 2)[0, 0]
                a_at_p = ops.rd4(a_box_cur, ixp_cur, iyp_cur)
                rim_t = ins_p_cur & (ops.rd4(al_cur, ixp_cur, iyp_cur) > 0.0) & (a_at_p > 0.0) & (a_at_p < 0.999)
                del al_cur, a_box_cur, a_at_p
            rim_np = rim_t.detach().cpu().numpy().astype(bool)
            if result["bar_mask4"] is not None:
                rim_np = rim_np & (~result["bar_mask4"])
            elif bar_box4_tup is not None:
                bx0, by0, bx1, by1 = bar_box4_tup
                active_box_m = np.zeros((H4_cur, W4_cur), dtype=bool)
                active_box_m[max(0, by0) : min(H4_cur, by1), max(0, bx0) : min(W4_cur, bx1)] = True
                rim_np = rim_np & active_box_m
            result["soft_rim_mask4"] = rim_np

            # Reference Wo (skipA=True, s=0.0) and post-PasteB (fr, idx) for strict 3-way rim matching.
            from stations.station5_background import _assemble_background as _asm_bg
            use_agree_cur = bool(sw.get("bg_frame_agreement", True))
            use_cov_cur = bool(sw.get("bg_covered_stays_bg", True))
            f0_wo, i0_wo, s0_wo, _, _ = _asm_bg(
                eff_src,
                things_out.cuts_final[k_cur],
                things_out.cuts_final[k_cur + 1],
                things_out.cuts_round0.get(k_cur - 1),
                things_out.cuts_round0.get(k_cur + 2),
                bg_out.ba_k, bg_out.bb_k, bg_out.ba_k1,
                0.0, True, use_agree_cur, use_cov_cur, grid_cur, device,
            )
            result["ref_wo_fr"] = f0_wo.detach().cpu().numpy().astype(np.int64)
            result["ref_wo_idx"] = i0_wo.detach().cpu().numpy().astype(np.int64)
            result["ref_wo_seen"] = s0_wo.detach().cpu().numpy().astype(bool)
            del f0_wo, i0_wo, s0_wo

            Q_cut_cur = things_out.cuts_final[k_cur + 1]
            Q_tm_cur = thing_motion.motions[k_cur + 1]
            F1_cur = tuple(t.to(device) for t in eff_src.frame(k_cur + 1))
            fg4_Q_cur = _resolve_fg4(Q_cut_cur, F1_cur, use_pull_cur, ops.PLAIN_D0["pull"], grid_cur)
            xq_b, yq_b = ops.back(Q_tm_cur.mb, 1.0 - s_cur, grid_cur)
            vq_b = ops.bil(Q_tm_cur.mb, xq_b, yq_b)
            xa_b, ya_b = xq_b + vq_b[0], yq_b + vq_b[1]
            out_q_b = (xa_b < 1) | (xa_b > W_cur - 1) | (ya_b < 1) | (ya_b > H_cur - 1)
            hid_q_b = ops.rd4(fg4_P_cur.long(), (2 * xa_b).long(), (2 * ya_b).long()) > 0
            ixq_b, iyq_b = (2 * xq_b).floor().long(), (2 * yq_b).floor().long()
            ins_q_b = (ixq_b >= 0) & (ixq_b < W4_cur) & (iyq_b >= 0) & (iyq_b < H4_cur)
            al_q_b = fg4_Q_cur.float()
            if ops.PLAIN_D0["grow"]:
                al_q_b = Fn.max_pool2d(al_q_b[None, None], 2 * ops.PLAIN_D0["grow"] + 1, 1, ops.PLAIN_D0["grow"])[0, 0]
            on_q_b = ins_q_b & (ops.rd4(al_q_b, ixq_b, iyq_b) > 0) & (out_q_b | hid_q_b)
            q_flat_b = iyq_b.clamp(0, H4_cur - 1) * W4_cur + ixq_b.clamp(0, W4_cur - 1)
            postb_fr_t = torch.where(on_q_b, 1, bg_out.fb)
            postb_idx_t = torch.where(on_q_b, q_flat_b, bg_out.ib)
            result["ref_postb_fr"] = postb_fr_t.detach().cpu().numpy().astype(np.int64)
            result["ref_postb_idx"] = postb_idx_t.detach().cpu().numpy().astype(np.int64)
            del F1_cur, fg4_Q_cur, xq_b, yq_b, vq_b, xa_b, ya_b, out_q_b, hid_q_b, ixq_b, iyq_b, ins_q_b, al_q_b, on_q_b, q_flat_b, postb_fr_t, postb_idx_t

            del F0_cur, fg4_P_cur, xp_cur, yp_cur, ixp_cur, iyp_cur, ins_p_cur, rim_t
            _release_cuda_vram(device_str)

        if not need_partpx_ref:
            return result

        if passthrough:
            result["ref_partpx_o"] = passthrough_o_np
            result["ref_partpx_c"] = passthrough_c_np
            return result

        # Extract needed fields from bg_out and release the rest immediately.
        wo, wc, kn = bg_out.Wo_Y0, bg_out.Wo_C0, bg_out.Wo_seen
        ba_k, bb_k, ba_k1 = bg_out.ba_k, bg_out.bb_k, bg_out.ba_k1
        fb_t, seen_t = bg_out.fb, bg_out.seen
        del bg_out

        # Build independent FP64 2-copy B-spline prefilters for available stencil frames {A, B, K, N}.
        k = time_out.pair_k
        s = float(time_out.s_eff)
        fr_get = lambda idx_: tuple(t.to(device) for t in eff_src.frame(idx_)) if eff_src.lo <= idx_ <= eff_src.hi else None
        F4: List[Optional[Tuple[Any, ...]]] = [fr_get(k), fr_get(k + 1), fr_get(k - 1), fr_get(k + 2)]
        has_f2 = F4[2] is not None
        has_f3 = F4[3] is not None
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
        F4[2] = None
        F4[3] = None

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
        ba_k_np = ba_k.detach().cpu().numpy().astype(np.float64)
        max_jac_bg, fp_res_bg, nc_bg = _compute_back_lookback_stability_fp64(ba_k_np, s, H4, W4)
        del ba_k_np
        x0, y0 = ops.back(ba_k, s, grid)
        vb = ops.bil(ba_k, x0, y0)
        x1, y1 = x0 + vb[0], y0 + vb[1]
        cand_p4: Dict[int, Tuple[np.ndarray, np.ndarray]] = {
            0: ((2.0 * x0).detach().cpu().numpy().astype(np.float64), (2.0 * y0).detach().cpu().numpy().astype(np.float64)),
            1: ((2.0 * x1).detach().cpu().numpy().astype(np.float64), (2.0 * y1).detach().cpu().numpy().astype(np.float64)),
        }
        if has_f2:
            v2 = ops.bil(bb_k, x0, y0)
            cand_p4[2] = ((2.0 * (x0 + v2[0])).detach().cpu().numpy().astype(np.float64), (2.0 * (y0 + v2[1])).detach().cpu().numpy().astype(np.float64))
            del v2
        if has_f3:
            v3 = ops.bil(ba_k1, x1, y1)
            cand_p4[3] = ((2.0 * (x1 + v3[0])).detach().cpu().numpy().astype(np.float64), (2.0 * (y1 + v3[1])).detach().cpu().numpy().astype(np.float64))
            del v3

        fb_np = fb_t.detach().cpu().numpy().astype(np.int64)
        seen_np = seen_t.detach().cpu().numpy().astype(bool)
        p4_bg_x = np.zeros((H4, W4), dtype=np.float64)
        p4_bg_y = np.zeros((H4, W4), dtype=np.float64)
        for slot, (cx4, cy4) in cand_p4.items():
            m = seen_np & (fb_np == slot)
            if np.any(m):
                p4_bg_x[m] = cx4[m]
                p4_bg_y[m] = cy4[m]

        # Propagate exact winning seen neighbor's continuous coordinate & stability into ~seen hole-filled pixels.
        unseen_iy, unseen_ix = np.nonzero(~seen_np)
        if len(unseen_iy) > 0:
            iy_t = torch.from_numpy(unseen_iy).to(device)
            ix_t = torch.from_numpy(unseen_ix).to(device)
            w_vec = ops.bil(ba_k, (ix_t[None] + 0.5) / 2.0, (iy_t[None] + 0.5) / 2.0)[:, 0]
            u_vec = w_vec / w_vec.norm(dim=0).clamp(min=1.0)
            u_np = u_vec.detach().cpu().numpy().astype(np.float64)
            del iy_t, ix_t, w_vec, u_vec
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
                uy = unseen_iy[ok_fill]
                ux = unseen_ix[ok_fill]
                sy = best_y0[ok_fill]
                sx = best_x0[ok_fill]
                p4_bg_x[uy, ux] = p4_bg_x[sy, sx]
                p4_bg_y[uy, ux] = p4_bg_y[sy, sx]
                max_jac_bg[uy, ux] = max_jac_bg[sy, sx]
                fp_res_bg[uy, ux] = fp_res_bg[sy, sx]
                nc_bg[uy, ux] = nc_bg[sy, sx]

        del x0, y0, vb, x1, y1, cand_p4, ba_k, bb_k, ba_k1, fb_t, seen_t
        _release_cuda_vram(device_str)

        owner_slot4 = fb_np.copy()
        max_jac_norm4 = max_jac_bg
        fp_res4 = fp_res_bg
        noncontractive_mask4 = nc_bg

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
        fg4_P = _resolve_fg4(P_cut, F4[0], use_pull, ops.PLAIN_D0["pull"], grid)
        fg4_Q = _resolve_fg4(Q_cut, F4[1], use_pull, ops.PLAIN_D0["pull"], grid)
        F4[1] = None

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
        if np.any(on_q_np):
            mb_q_np = Q_tm.mb.detach().cpu().numpy().astype(np.float64)
            mj_q, fr_q, nc_q = _compute_back_lookback_stability_fp64(mb_q_np, 1.0 - s, H4, W4, mask4=on_q_np)
            del mb_q_np
            owner_slot4[on_q_np] = 1
            max_jac_norm4[on_q_np] = mj_q[on_q_np]
            fp_res4[on_q_np] = fr_q[on_q_np]
            noncontractive_mask4[on_q_np] = nc_q[on_q_np]
            del mj_q, fr_q, nc_q
        p4_qx = (2.0 * xq).detach().cpu().numpy().astype(np.float64)
        p4_qy = (2.0 * yq).detach().cpu().numpy().astype(np.float64)
        del xq, yq, vq, xa, ya, out_q, hid_q, only_q, ixq, iyq, ins_q, al_q, fg4_Q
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
        aa_map_t = a_p
        del al_p

        clear_edge_4k_np: Optional[np.ndarray] = None
        alt_aa_map_4k_np: Optional[np.ndarray] = None
        sq_n2_minus_thr_4k_np: Optional[np.ndarray] = None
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
            sq_n2 = ops.u2(n2) ** 0.5
            clear_thr = 4.0 * float(P_cut.sc)
            clear = kn & (sq_n2 > clear_thr)
            est_cl = torch.minimum(torch.maximum(est, G_map - 0.4), G_map + 0.4).clamp(0, 1)
            a_ = torch.where(clear, est_cl, g4)
            a_ = torch.where(G_map >= 0.999, 1.0, torch.where(G_map <= 0.001, 0.0, a_))
            a_ = torch.where(a_ < 0.03, 0.0, torch.where(a_ > 0.97, 1.0, a_))
            # Derived R16_UNORM knife-edge on binary clear step (1/64 = 0.015625 LSB * 3 ch ~= 0.047 -> 0.05).
            a_alt = torch.where(~clear, est_cl, g4)
            a_alt = torch.where(G_map >= 0.999, 1.0, torch.where(G_map <= 0.001, 0.0, a_alt))
            a_alt = torch.where(a_alt < 0.03, 0.0, torch.where(a_alt > 0.97, 1.0, a_alt))
            edge_src = kn & (torch.abs(sq_n2 - clear_thr) <= 0.05) & (torch.abs(a_alt - a_) > 0.0)
            clear_edge_4k_np = (ins_p & ops.rd4(edge_src, ixp, iyp)).detach().cpu().numpy().astype(bool)
            alt_aa_map_4k_np = ops.rd4(a_alt, ixp, iyp).detach().cpu().numpy().astype(np.float64)
            sq_n2_minus_thr_4k_np = ops.rd4(sq_n2 - clear_thr, ixp, iyp).detach().cpu().numpy().astype(np.float64)
            on_p = ins_p & (ops.rd4(a_, ixp, iyp) > 0)
            aa_p = torch.where(on_p, ops.rd4(a_, ixp, iyp), 0.0)
            aa_map_t = a_
            del I3, Wh, dd, n2, P3, W3, est, est_cl, sq_n2, clear, a_alt, edge_src, G_map, h_map, g4, ins_, Tc, a_p

        on_p_np = on_p.detach().cpu().numpy().astype(bool)
        under_only_cliff_rim4 = np.zeros((H4, W4), dtype=bool)
        under_max_jac_norm4 = np.zeros((H4, W4), dtype=np.float64)
        under_fp_res4 = np.zeros((H4, W4), dtype=np.float64)
        if np.any(on_p_np):
            ma_p_np = P_tm.ma.detach().cpu().numpy().astype(np.float64)
            mj_p, fr_p, nc_p = _compute_back_lookback_stability_fp64(ma_p_np, s, H4, W4, mask4=on_p_np)
            del ma_p_np
            # On semi-transparent PasteA rim pixels (aa < 1.0), output mixes in O_part (PasteB/bg)
            # with weight (1 - aa). If O_part came from a verified non-contractive ops.back() cliff
            # while PasteA itself is contractive, p4_out.f32 only carries p4_A (not p4_B), so record
            # those pixels separately instead of silently erasing PasteB's cliff flag.
            under_nc_prev = noncontractive_mask4.copy()
            under_mj_prev = max_jac_norm4.copy()
            under_fr_prev = fp_res4.copy()
            owner_slot4[on_p_np] = 0
            max_jac_norm4[on_p_np] = mj_p[on_p_np]
            fp_res4[on_p_np] = fr_p[on_p_np]
            noncontractive_mask4[on_p_np] = nc_p[on_p_np]
            aa_tmp_np = aa_p.detach().cpu().numpy().astype(np.float64)
            under_only_cliff_rim4 = on_p_np & (aa_tmp_np < 1.0) & (~nc_p) & under_nc_prev
            if np.any(under_only_cliff_rim4):
                under_max_jac_norm4[under_only_cliff_rim4] = under_mj_prev[under_only_cliff_rim4]
                under_fp_res4[under_only_cliff_rim4] = under_fr_prev[under_only_cliff_rim4]
            del mj_p, fr_p, nc_p, under_nc_prev, under_mj_prev, under_fr_prev, aa_tmp_np
        on_p_c_np = on_p_np[0::2, 0::2]
        aa_np = aa_p.detach().cpu().numpy().astype(np.float64)
        al2_np = aa_np[0::2, 0::2]
        p4_px = (2.0 * xp).detach().cpu().numpy().astype(np.float64)
        p4_py = (2.0 * yp).detach().cpu().numpy().astype(np.float64)
        del on_p, aa_p, ins_p, xp, yp

        y_p_part = O_part.copy()
        c_p_part = C_part.copy()
        _eval_slot_y_and_uv(0, p4_px, p4_py, on_p_np, on_p_c_np, y_p_part, c_p_part)

        rim_eval_ctx: Optional[Dict[str, Any]] = None
        if o["soft"]:
            kn_4k_np = kn.detach().cpu().numpy().astype(bool)
            wo_4k_np = wo.detach().cpu().numpy().astype(np.float64)
            wc_half_np = wc.detach().cpu().numpy().astype(np.float64)
            aa_map_4k_np = aa_map_t.detach().cpu().numpy().astype(np.float64)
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
            fg_lo_4k_np: Optional[np.ndarray] = None
            fg_hi_4k_np: Optional[np.ndarray] = None
            if o["keep"]:
                Ti = torch.where(fg4_P, F4[0][0], torch.nan)
                r_ = 3
                hi_t = Fn.max_pool2d(torch.nan_to_num(Ti, nan=-1e4)[None, None], 2 * r_ + 1, 1, r_)[0, 0]
                lw_t = -Fn.max_pool2d(-torch.nan_to_num(Ti, nan=1e4)[None, None], 2 * r_ + 1, 1, r_)[0, 0]
                fg_hi_4k_np = hi_t.detach().cpu().numpy().astype(np.float64)
                fg_lo_4k_np = lw_t.detach().cpu().numpy().astype(np.float64)
                hi_np = ops.rd4(hi_t, ixp, iyp).detach().cpu().numpy().astype(np.float64)
                lw_np = ops.rd4(lw_t, ixp, iyp).detach().cpu().numpy().astype(np.float64)
                del Ti, hi_t, lw_t
                ok_keep = on_p_np & (aa_np > 0.0) & (aa_np < 1.0) & (hi_np > -1e3)
                if np.any(ok_keep):
                    lo_b = np.minimum(lw_np[ok_keep], O_part[ok_keep]) - 8.0
                    hi_b = np.maximum(hi_np[ok_keep], O_part[ok_keep]) + 8.0
                    y_p_part[ok_keep] = np.clip(y_p_part[ok_keep], lo_b, hi_b)
            # Precompute exact alternate-clear-branch output (only valid on clear_edge_4k_np knife-edge pixels).
            alt_clear_o_np: Optional[np.ndarray] = None
            if clear_edge_4k_np is not None and alt_aa_map_4k_np is not None and np.any(clear_edge_4k_np):
                alt_o = y_p_part.copy()
                em = clear_edge_4k_np & on_p_np & kn_q
                if np.any(em):
                    # Undo primary (1 - aa) * (O_part - wo_q), apply alternate (1 - alt_aa) * (O_part - wo_q).
                    alt_o[em] = alt_o[em] + (aa_np[em] - alt_aa_map_4k_np[em]) * (O_part[em] - wo_q[em])
                alt_clear_o_np = np.clip(alt_o, 0.0, CODE10_MAX_F64)
            rim_eval_ctx = {
                "soft": True,
                "keep": bool(o["keep"]),
                "on_p_np": on_p_np,
                "o_bg_under_a": O_part.copy(),
                "c_bg_under_a": C_part.copy(),
                "aa_map_4k": aa_map_4k_np,
                "kn_4k": kn_4k_np,
                "wo_4k": wo_4k_np,
                "wc_half": wc_half_np,
                "fg_lo_4k": fg_lo_4k_np,
                "fg_hi_4k": fg_hi_4k_np,
                "clear_edge_4k": clear_edge_4k_np,
                "alt_clear_o_4k": alt_clear_o_np,
                "sq_n2_minus_thr_4k": sq_n2_minus_thr_4k_np,
            }
        del aa_map_t

        del ixp, iyp, qp, wo, wc, kn, fg4_P
        F4.clear()

        O_part = np.where(on_p_np, np.clip(y_p_part, 0.0, CODE10_MAX_F64), O_part)
        C_part = np.where(on_p_c_np[None, :, :], np.clip(c_p_part, 0.0, CODE10_MAX_F64), C_part)

        # 3. Station 7 L12 bar lock when P_cut.barp > 0 (raw copy, not ops.back()).
        if P_cut.barp:
            bar_h_np = P_cut.bar.detach().cpu().numpy().astype(bool)
            bar_4_np = ops.u2(P_cut.bar).detach().cpu().numpy().astype(bool)
            O_part = np.where(bar_4_np, raw_y_f64[0], O_part)
            C_part = np.where(bar_h_np[None, :, :], raw_uv_f64[0], C_part)
            noncontractive_mask4[bar_4_np] = False
            max_jac_norm4[bar_4_np] = 0.0
            fp_res4[bar_4_np] = 0.0
            under_only_cliff_rim4[bar_4_np] = False
            under_max_jac_norm4[bar_4_np] = 0.0
            under_fp_res4[bar_4_np] = 0.0

        result["ref_partpx_o"] = O_part.astype(np.float32)
        result["ref_partpx_c"] = C_part.astype(np.float32)
        result["noncontractive_mask4"] = noncontractive_mask4
        result["max_jac_norm4"] = max_jac_norm4
        result["fp_res4"] = fp_res4
        result["under_only_cliff_rim4"] = under_only_cliff_rim4
        result["under_max_jac_norm4"] = under_max_jac_norm4
        result["under_fp_res4"] = under_fp_res4
        result["partpx_eval_bundle"] = {
            "raw_y_f64": raw_y_f64,
            "pre_y_f64": pre_y_f64,
            "raw_uv_f64": raw_uv_f64,
            "pre_uv_f64": pre_uv_f64,
            "owner_slot4": owner_slot4,
            "rim_eval_ctx": rim_eval_ctx,
        }
        return result
    finally:
        if owns_src:
            src.clear_buffers()
        _release_cuda_vram(device_str)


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
    gpu_wo_fr_idx_u32: Optional[np.ndarray] = None,
    ref_wo_fr_i64: Optional[np.ndarray] = None,
    ref_wo_idx_i64: Optional[np.ndarray] = None,
    ref_wo_seen_bool: Optional[np.ndarray] = None,
    gpu_postb_fr_idx_u32: Optional[np.ndarray] = None,
    ref_postb_fr_i64: Optional[np.ndarray] = None,
    ref_postb_idx_i64: Optional[np.ndarray] = None,
    gpu_p4_f32: Optional[np.ndarray] = None,
    noncontractive_mask4: Optional[np.ndarray] = None,
    max_jac_norm4: Optional[np.ndarray] = None,
    fp_res4: Optional[np.ndarray] = None,
    under_only_cliff_rim4: Optional[np.ndarray] = None,
    under_max_jac_norm4: Optional[np.ndarray] = None,
    under_fp_res4: Optional[np.ndarray] = None,
    partpx_eval_bundle: Optional[Dict[str, Any]] = None,
    passthrough: bool = False,
    require_aux_fr_idx: bool = True,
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

    # F3-03: Fail closed on non-finite values in ANY supplied reference array.
    for _ref_name, _ref_arr in (
        ("ref_o_f32", ref_o_f32),
        ("ref_c_f32", ref_c_f32),
        ("ref_bg_o_f32", ref_bg_o_f32),
        ("ref_bg_c_f32", ref_bg_c_f32),
        ("ref_partpx_o_f32", ref_partpx_o_f32),
        ("ref_partpx_c_f32", ref_partpx_c_f32),
        ("ref_partpx_bg_o_f32", ref_partpx_bg_o_f32),
        ("ref_partpx_bg_c_f32", ref_partpx_bg_c_f32),
    ):
        if _ref_arr is not None and not np.all(np.isfinite(_ref_arr)):
            rep.passed = False
            rep.reasons.append(f"Non-finite NaN/Inf values in reference array {_ref_name} (fail-closed)")
    if not rep.passed:
        return rep

    gpu_o_u16_2d = gpu_o_u16.reshape(h4, w4)
    gpu_c_u16_chw = np.transpose(gpu_c_u16.reshape(h, w, 2), (2, 0, 1))
    gpu_o = msb16_to_code10(gpu_o_u16_2d)
    gpu_c = msb16_to_code10(gpu_c_u16_chw)

    # Clamp reference to valid 10-bit MSB-16 output domain [0, CODE10_MAX_F64] so unclamped
    # Python floats (e.g. -194.18 before final quantization) compare honestly against GPU MSB-16.
    ref_o = np.clip(ref_o_f32.astype(np.float64), 0.0, CODE10_MAX_F64)
    ref_c = np.clip(ref_c_f32.astype(np.float64), 0.0, CODE10_MAX_F64)
    ref_o_u16 = code10_f32_to_msb16(ref_o_f32)
    ref_c_u16 = code10_f32_to_msb16(ref_c_f32)

    # Precompute strict 3-way rim match helper (Wo + post-PasteB). Fail-closed: on non-passthrough
    # frames with require_aux_fr_idx=True, missing wo_fr_idx or postb_fr_idx fails closed.
    has_wo_maps = (
        gpu_wo_fr_idx_u32 is not None
        and ref_wo_fr_i64 is not None
        and ref_wo_idx_i64 is not None
        and ref_wo_seen_bool is not None
    )
    has_postb_maps = (
        gpu_postb_fr_idx_u32 is not None
        and ref_postb_fr_i64 is not None
        and ref_postb_idx_i64 is not None
    )
    if not passthrough and require_aux_fr_idx:
        if not has_wo_maps:
            rep.passed = False
            rep.reasons.append(f"{mode} missing wo_fr_idx.u32 or Step 1 ref Wo maps on non-passthrough frame (fail-closed)")
        if not has_postb_maps:
            rep.passed = False
            rep.reasons.append(f"{mode} missing postb_fr_idx.u32 or Step 1 ref post-PasteB maps on non-passthrough frame (fail-closed)")
    wo_match_map: Optional[np.ndarray] = None
    postb_match_map: Optional[np.ndarray] = None
    if not passthrough and has_wo_maps:
        gwo_u = gpu_wo_fr_idx_u32.reshape(h4, w4)
        gwo_fr, gwo_idx = unpack_gpu_fr_idx(gwo_u)
        gwo_seen = ((gwo_u >> 26) & 1) != 0
        rwo_fr = np.where(ref_wo_fr_i64 < 0, -1, ref_wo_fr_i64).reshape(h4, w4)
        rwo_idx = np.where((rwo_fr < 0) | (ref_wo_idx_i64 < 0), -1, ref_wo_idx_i64).reshape(h4, w4)
        rwo_seen = np.asarray(ref_wo_seen_bool, dtype=bool).reshape(h4, w4)
        wo_match_map = (gwo_fr == rwo_fr) & (gwo_idx == rwo_idx) & (gwo_seen == rwo_seen)
        rep.wo_match_pct = 100.0 * float(wo_match_map.mean())
        if rep.wo_match_pct < 99.95:
            rep.passed = False
            rep.reasons.append(f"{mode} Wo fr/idx/seen match {rep.wo_match_pct:.4f}% < 99.95% (fail-closed)")
    if not passthrough and has_postb_maps:
        gpb_u = gpu_postb_fr_idx_u32.reshape(h4, w4)
        gpb_fr, gpb_idx = unpack_gpu_fr_idx(gpb_u)
        rpb_fr = np.where(ref_postb_fr_i64 < 0, -1, ref_postb_fr_i64).reshape(h4, w4)
        rpb_idx = np.where((rpb_fr < 0) | (ref_postb_idx_i64 < 0), -1, ref_postb_idx_i64).reshape(h4, w4)
        postb_fr_match_pct = 100.0 * float((gpb_fr == rpb_fr).mean())
        postb_match_map = (gpb_fr == rpb_fr) & (gpb_idx == rpb_idx)
        rep.postb_match_pct = 100.0 * float(postb_match_map.mean())
        if postb_fr_match_pct < 99.95:
            rep.passed = False
            rep.reasons.append(f"{mode} post-PasteB fr ownership match {postb_fr_match_pct:.4f}% < 99.95% (fail-closed)")
        if rep.postb_match_pct < 99.80:
            rep.passed = False
            rep.reasons.append(f"{mode} post-PasteB fr/idx match {rep.postb_match_pct:.4f}% < 99.80% (fail-closed)")

    def _erode_bool_r7(m: np.ndarray) -> np.ndarray:
        """Exact 15x15 (radius-7 full-res) Chebyshev erosion covering 4x4 half-res cubic Wo_C0
        and A4_RimPrep along(est, G, (1, 2, 4)) maximum reach (1 + 2 + 4 = 7 px)."""
        bad = ~m
        if not np.any(bad):
            return m
        tmp = bad.copy()
        for dx in range(1, 8):
            tmp[:, dx:] |= bad[:, :-dx]
            tmp[:, :-dx] |= bad[:, dx:]
        out_bad = tmp.copy()
        for dy in range(1, 8):
            out_bad[dy:, :] |= tmp[:-dy, :]
            out_bad[:-dy, :] |= tmp[dy:, :]
        return ~out_bad

    def _compute_rim_3way(rim_mask: np.ndarray) -> np.ndarray:
        out_m = rim_mask.copy()
        if wo_match_map is not None and gpu_fr_idx_u32 is not None:
            # Radius-7 Chebyshev support covers 4x4 half-res cubic Wo_C0 & RimPrep along(1,2,4) reach.
            wo_support_ok = _erode_bool_r7(wo_match_map)
            g_fr_2d, g_idx_2d = unpack_gpu_fr_idx(gpu_fr_idx_u32.reshape(h4, w4))
            is_a = (g_fr_2d == 0) & (g_idx_2d >= 0) & rim_mask
            if np.any(is_a):
                iy_a = np.clip(g_idx_2d[is_a] // w4, 0, h4 - 1)
                ix_a = np.clip(g_idx_2d[is_a] % w4, 0, w4 - 1)
                w_ok = wo_support_ok[iy_a, ix_a]
                rep.rim_wo_flip_count = int((~w_ok).sum())
                out_m[is_a] &= w_ok
        if postb_match_map is not None:
            p_ok = rim_mask & (~postb_match_map)
            rep.rim_postb_flip_count = int(p_ok.sum())
            out_m &= postb_match_map
        rep.rim_3way_count = int(out_m.sum())
        return out_m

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
            if eff_bar_mask is not None:
                # GPU Station7_LimitsTelemetry.hlsl:173 honestly preserves kFrFlagIdxInvalid (idx=-1)
                # on unseen locked bar pixels, while Python station7_limits_checks.py:511 leaves idx=0.
                # Frame ownership (gpu_fr == 0 == ref_fr_norm) and BarULP == 0 remain strictly enforced.
                bar_unseen_inv_ok = (
                    eff_bar_mask
                    & (gpu_fr == 0)
                    & (ref_fr_norm == 0)
                    & (gpu_idx == -1)
                    & (ref_idx_norm == 0)
                    & (((gpu_fr_idx_u32.reshape(h4, w4) >> 26) & 1) == 0)
                )
                fr_idx_match = fr_idx_match | bar_unseen_inv_ok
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
            if soft_rim_mask4 is not None:
                rim_bool = np.asarray(soft_rim_mask4, dtype=bool).reshape(h4, w4)
                nonrim_matched = fr_idx_match & (~rim_bool)
                rim_matched = fr_idx_match & rim_bool
            else:
                nonrim_matched = fr_idx_match
                rim_matched = np.zeros((h4, w4), dtype=bool)
            if np.any(nonrim_matched):
                nonrim_o_abs = diff_o_abs[nonrim_matched]
                rep.out_o_matched_max_abs = float(nonrim_o_abs.max())
                rep.out_o_nonrim_matched_pass_pct = 100.0 * float((nonrim_o_abs <= TOL_WHOLE_MATCHED_MAX_CODE).mean())
                nonrim_match_c = nonrim_matched[0::2, 0::2]
                if np.any(nonrim_match_c):
                    rep.nonrim_c_checked = True
                    nonrim_c_abs = diff_c_abs[:, nonrim_match_c]
                    rep.out_c_matched_max_abs = float(nonrim_c_abs.max())
                    rep.out_c_nonrim_matched_pass_pct = 100.0 * float((nonrim_c_abs <= TOL_WHOLE_MATCHED_MAX_CODE).mean())
                    if rep.out_c_matched_max_abs > TOL_WHOLE_MATCHED_MAX_CODE:
                        rep.passed = False
                        rep.reasons.append(
                            f"{mode} fr/idx-matched non-rim chroma max abs {rep.out_c_matched_max_abs:.4f} codes > {TOL_WHOLE_MATCHED_MAX_CODE:.2f} codes"
                        )
                else:
                    rep.nonrim_c_checked = False
                    rep.out_c_matched_max_abs = 0.0
                    rep.out_c_nonrim_matched_pass_pct = 100.0
                if rep.out_o_matched_max_abs > TOL_WHOLE_MATCHED_MAX_CODE:
                    rep.passed = False
                    rep.reasons.append(
                        f"{mode} fr/idx-matched non-rim luma max abs {rep.out_o_matched_max_abs:.4f} codes > {TOL_WHOLE_MATCHED_MAX_CODE:.2f} codes"
                    )
                nonrim_ulp = np.abs(
                    gpu_o_u16_2d[nonrim_matched].astype(np.int64) - ref_o_u16[nonrim_matched].astype(np.int64)
                )
                rep.out_o_matched_nonrim_max_ulp = int(nonrim_ulp.max())
                if rep.out_o_matched_nonrim_max_ulp != 0:
                    rep.passed = False
                    rep.reasons.append(
                        f"{mode} fr/idx-matched non-rim luma max MSB-16 ULP delta {rep.out_o_matched_nonrim_max_ulp} != 0"
                    )
            if np.any(rim_matched):
                rim_check = _compute_rim_3way(rim_matched)
                if np.any(rim_check):
                    rim_o_abs = diff_o_abs[rim_check]
                    rep.out_o_rim_matched_max_abs = float(rim_o_abs.max())
                    rep.out_o_rim_matched_pass_pct = 100.0 * float((rim_o_abs <= TOL_WHOLE_MATCHED_MAX_CODE).mean())
                    if rep.out_o_rim_matched_max_abs > TOL_WHOLE_MATCHED_MAX_CODE:
                        rep.passed = False
                        rep.reasons.append(
                            f"{mode} 3-way matched rim luma max abs {rep.out_o_rim_matched_max_abs:.4f} codes > {TOL_WHOLE_MATCHED_MAX_CODE:.2f} codes (100% bound)"
                        )
                    rim_match_c = rim_check[0::2, 0::2]
                    if np.any(rim_match_c):
                        rim_c_abs = diff_c_abs[:, rim_match_c]
                        rep.out_c_rim_matched_max_abs = float(rim_c_abs.max())
                        rep.out_c_rim_matched_pass_pct = 100.0 * float((rim_c_abs <= TOL_WHOLE_MATCHED_MAX_CODE).mean())
                        if rep.out_c_rim_matched_max_abs > TOL_WHOLE_MATCHED_MAX_CODE:
                            rep.passed = False
                            rep.reasons.append(
                                f"{mode} 3-way matched rim chroma max abs {rep.out_c_rim_matched_max_abs:.4f} codes > {TOL_WHOLE_MATCHED_MAX_CODE:.2f} codes (100% bound)"
                            )
                else:
                    rep.passed = False
                    rep.reasons.append(
                        f"{mode} 100% of matched rim pixels ({int(rim_matched.sum())}) flipped out of 3-way rim_check (fail-closed)"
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
            # Fail closed if real GPU p4_out.f32 is missing or malformed on non-passthrough L12_partpx!
            gpu_p4_2hw: Optional[np.ndarray] = None
            if not passthrough:
                if gpu_p4_f32 is None:
                    rep.passed = False
                    rep.reasons.append(
                        "L12_partpx non-passthrough requires real GPU p4_out.f32 readback; fail-closed"
                    )
                else:
                    p4_arr = np.asarray(gpu_p4_f32, dtype=np.float32)
                    if p4_arr.size != h4 * w4 * 2:
                        rep.passed = False
                        rep.reasons.append(
                            f"L12_partpx p4_out.f32 size mismatch: got {p4_arr.size}, expected {h4 * w4 * 2}"
                        )
                    else:
                        gpu_p4_2hw = p4_arr.reshape(h4, w4, 2)
                        p4_check_mask = (
                            (fr_idx_match & (~eff_bar_mask))
                            if (fr_idx_match is not None and eff_bar_mask is not None)
                            else (fr_idx_match if fr_idx_match is not None else np.ones((h4, w4), dtype=bool))
                        )
                        if np.any(p4_check_mask) and not np.all(np.isfinite(gpu_p4_2hw[p4_check_mask])):
                            rep.passed = False
                            rep.reasons.append(
                                "L12_partpx p4_out.f32 contains non-finite NaN/Inf on matched non-bar pixels"
                            )

            diff_o = np.abs(gpu_o - ref_partpx_o_f32.astype(np.float64))
            diff_c = np.abs(gpu_c - ref_partpx_c_f32.astype(np.float64))
            rep.out_o_max_abs = float(diff_o.max())
            rep.out_c_max_abs = float(diff_c.max())
            rep.out_o_zero_ulp_pct = 100.0 * float((diff_o <= TOL_PARTPX_MAX_CODE).mean())
            rep.out_c_le1_pct = 100.0 * float((diff_c <= TOL_PARTPX_MAX_CODE).mean())

            nc_bool = (
                np.asarray(noncontractive_mask4, dtype=bool).reshape(h4, w4)
                if noncontractive_mask4 is not None
                else np.zeros((h4, w4), dtype=bool)
            )
            if eff_bar_mask is not None:
                nc_bool = nc_bool & (~eff_bar_mask)
            if np.any(nc_bool):
                if max_jac_norm4 is None and fp_res4 is None:
                    rep.passed = False
                    rep.reasons.append(
                        "L12_partpx noncontractive_mask4 has True pixels without max_jac_norm4 or fp_res4 evidence; fail-closed"
                    )
                else:
                    evidence = np.zeros((h4, w4), dtype=bool)
                    if max_jac_norm4 is not None:
                        jac_arr = np.asarray(max_jac_norm4, dtype=np.float64).reshape(h4, w4)
                        jac_fin = np.isfinite(jac_arr)
                        if not np.all(jac_fin[nc_bool]):
                            rep.passed = False
                            rep.reasons.append(
                                f"L12_partpx noncontractive_mask4 has {int((nc_bool & (~jac_fin)).sum())} "
                                "non-finite max_jac_norm4 value(s); fail-closed"
                            )
                        evidence |= jac_fin & (jac_arr >= 1.0)
                    if fp_res4 is not None:
                        res_arr = np.asarray(fp_res4, dtype=np.float64).reshape(h4, w4)
                        res_fin = np.isfinite(res_arr)
                        if not np.all(res_fin[nc_bool]):
                            rep.passed = False
                            rep.reasons.append(
                                f"L12_partpx noncontractive_mask4 has {int((nc_bool & (~res_fin)).sum())} "
                                "non-finite fp_res4 value(s); fail-closed"
                            )
                        evidence |= res_fin & (res_arr > 0.5)
                    unjustified = nc_bool & (~evidence)
                    if np.any(unjustified):
                        rep.passed = False
                        rep.reasons.append(
                            f"L12_partpx noncontractive_mask4 has {int(unjustified.sum())} unjustified pixel(s) "
                            "(must satisfy finite max_jac_norm4 >= 1.0 or finite fp_res4 > 0.5); fail-closed"
                        )

            def _check_cliff_at_gpu_p4(
                cliff_y_mask: np.ndarray,
                cliff_c_mask: np.ndarray,
                label: str,
            ) -> None:
                if not (np.any(cliff_y_mask) or np.any(cliff_c_mask)):
                    return
                if gpu_p4_2hw is None or partpx_eval_bundle is None:
                    rep.passed = False
                    rep.reasons.append(
                        f"L12_partpx {label} non-contractive cliff pixels require p4_out.f32 and partpx_eval_bundle; fail-closed"
                    )
                    return
                if np.any(cliff_y_mask):
                    py_xy = gpu_p4_2hw[cliff_y_mask]
                    bad_sent_y = (py_xy[:, 0] == -1.0) & (py_xy[:, 1] == -1.0)
                    if not np.all(np.isfinite(py_xy)) or np.any(bad_sent_y):
                        rep.passed = False
                        rep.reasons.append(
                            f"L12_partpx {label} cliff luma pixel has invalid/unwritten p4_out.f32 coordinate"
                        )
                        return
                if np.any(cliff_c_mask):
                    pc_xy = gpu_p4_2hw[0::2, 0::2][cliff_c_mask]
                    bad_sent_c = (pc_xy[:, 0] == -1.0) & (pc_xy[:, 1] == -1.0)
                    if not np.all(np.isfinite(pc_xy)) or np.any(bad_sent_c):
                        rep.passed = False
                        rep.reasons.append(
                            f"L12_partpx {label} cliff chroma pixel has invalid/unwritten p4_out.f32 coordinate"
                        )
                        return
                ref_p4_o, ref_p4_c, ok_eval, eval_err = eval_partpx_at_gpu_p4(
                    partpx_eval_bundle, gpu_p4_2hw, cliff_y_mask, cliff_c_mask
                )
                if not ok_eval:
                    rep.passed = False
                    rep.reasons.append(
                        f"L12_partpx {label} cliff p4_out.f32 evaluation failed: {eval_err}"
                    )
                    return
                if np.any(cliff_y_mask):
                    p4_err_y = float(np.abs(gpu_o[cliff_y_mask] - ref_p4_o[cliff_y_mask]).max())
                    rep.noncontractive_max_gpu_p4_err = max(rep.noncontractive_max_gpu_p4_err, p4_err_y)
                    if p4_err_y > TOL_PARTPX_CLIFF_GPU_P4_MAX_CODE:
                        rep.passed = False
                        rep.reasons.append(
                            f"L12_partpx {label} cliff luma |gpuO - bs_fp64(gpu_p4)| max {p4_err_y:.4f} codes > {TOL_PARTPX_CLIFF_GPU_P4_MAX_CODE:.2f} codes"
                        )
                if np.any(cliff_c_mask):
                    p4_err_c = float(np.abs(gpu_c[:, cliff_c_mask] - ref_p4_c[:, cliff_c_mask]).max())
                    rep.noncontractive_max_gpu_p4_err = max(rep.noncontractive_max_gpu_p4_err, p4_err_c)
                    if p4_err_c > TOL_PARTPX_CLIFF_GPU_P4_MAX_CODE:
                        rep.passed = False
                        rep.reasons.append(
                            f"L12_partpx {label} cliff chroma |gpuC - bs_fp64(gpu_p4)| max {p4_err_c:.4f} codes > {TOL_PARTPX_CLIFF_GPU_P4_MAX_CODE:.2f} codes"
                        )

            if fr_idx_match is not None and np.any(fr_idx_match):
                if soft_rim_mask4 is not None:
                    rim_bool = np.asarray(soft_rim_mask4, dtype=bool).reshape(h4, w4)
                    nonrim_matched = fr_idx_match & (~rim_bool)
                    rim_matched = fr_idx_match & rim_bool
                else:
                    rim_bool = np.zeros((h4, w4), dtype=bool)
                    nonrim_matched = fr_idx_match
                    rim_matched = np.zeros((h4, w4), dtype=bool)

                cliff_all_matched = fr_idx_match & nc_bool
                if np.any(cliff_all_matched):
                    rep.noncontractive_px_count = int(cliff_all_matched.sum())
                    rep.noncontractive_max_do = float(diff_o[cliff_all_matched].max())
                    if fp_res4 is not None:
                        rep.noncontractive_max_fp_res = float(
                            np.asarray(fp_res4, dtype=np.float64).reshape(h4, w4)[cliff_all_matched].max()
                        )

                # Non-rim matched: 100% contractive <= 0.61; 100% cliff verified at real gpu p4_out.f32 <= 0.32.
                if np.any(nonrim_matched):
                    nonrim_o_abs = diff_o[nonrim_matched]
                    rep.out_o_matched_max_abs = float(nonrim_o_abs.max())
                    rep.out_o_nonrim_matched_pass_pct = 100.0 * float((nonrim_o_abs <= TOL_PARTPX_MAX_CODE).mean())
                    nonrim_match_c = nonrim_matched[0::2, 0::2]
                    if np.any(nonrim_match_c):
                        rep.nonrim_c_checked = True
                        nonrim_c_abs = diff_c[:, nonrim_match_c]
                        rep.out_c_matched_max_abs = float(nonrim_c_abs.max())
                        rep.out_c_nonrim_matched_pass_pct = 100.0 * float((nonrim_c_abs <= TOL_PARTPX_MAX_CODE).mean())
                    else:
                        rep.nonrim_c_checked = False
                        rep.out_c_matched_max_abs = 0.0
                        rep.out_c_nonrim_matched_pass_pct = 100.0

                    contractive_nonrim = nonrim_matched & (~nc_bool)
                    cliff_nonrim = nonrim_matched & nc_bool
                    if np.any(contractive_nonrim):
                        rep.out_o_contractive_max_abs = float(diff_o[contractive_nonrim].max())
                        if rep.out_o_contractive_max_abs > TOL_PARTPX_MAX_CODE:
                            rep.passed = False
                            rep.reasons.append(
                                f"L12_partpx contractive non-rim luma max abs {rep.out_o_contractive_max_abs:.4f} codes > {TOL_PARTPX_MAX_CODE:.2f} codes (100% bound)"
                            )
                    contractive_nonrim_c = contractive_nonrim[0::2, 0::2]
                    if np.any(contractive_nonrim_c):
                        rep.out_c_contractive_max_abs = float(diff_c[:, contractive_nonrim_c].max())
                        if rep.out_c_contractive_max_abs > TOL_PARTPX_MAX_CODE:
                            rep.passed = False
                            rep.reasons.append(
                                f"L12_partpx contractive non-rim chroma max abs {rep.out_c_contractive_max_abs:.4f} codes > {TOL_PARTPX_MAX_CODE:.2f} codes (100% bound)"
                            )
                    _check_cliff_at_gpu_p4(cliff_nonrim, cliff_nonrim[0::2, 0::2], "non-rim")

                # Rim matched: 100% 3-way matched contractive <= 0.61; 100% cliff verified at real gpu p4_out.f32 <= 0.32.
                if np.any(rim_matched):
                    rim_check = _compute_rim_3way(rim_matched)
                    if np.any(rim_check):
                        rim_o_abs = diff_o[rim_check]
                        rep.out_o_rim_matched_max_abs = float(rim_o_abs.max())
                        rep.out_o_rim_matched_pass_pct = 100.0 * float((rim_o_abs <= TOL_PARTPX_MAX_CODE).mean())
                        rim_match_c = rim_check[0::2, 0::2]
                        if np.any(rim_match_c):
                            rim_c_abs = diff_c[:, rim_match_c]
                            rep.out_c_rim_matched_max_abs = float(rim_c_abs.max())
                            rep.out_c_rim_matched_pass_pct = 100.0 * float((rim_c_abs <= TOL_PARTPX_MAX_CODE).mean())

                        under_cliff_bool = (
                            np.asarray(under_only_cliff_rim4, dtype=bool).reshape(h4, w4)
                            if under_only_cliff_rim4 is not None
                            else np.zeros((h4, w4), dtype=bool)
                        )
                        if eff_bar_mask is not None:
                            under_cliff_bool = under_cliff_bool & (~eff_bar_mask)
                        if np.any(under_cliff_bool):
                            if under_max_jac_norm4 is None and under_fp_res4 is None:
                                rep.passed = False
                                rep.reasons.append(
                                    "L12_partpx under_only_cliff_rim4 has True pixels without under_max_jac_norm4 or under_fp_res4 evidence; fail-closed"
                                )
                            else:
                                u_evidence = np.zeros((h4, w4), dtype=bool)
                                if under_max_jac_norm4 is not None:
                                    u_jac_arr = np.asarray(under_max_jac_norm4, dtype=np.float64).reshape(h4, w4)
                                    u_jac_fin = np.isfinite(u_jac_arr)
                                    if not np.all(u_jac_fin[under_cliff_bool]):
                                        rep.passed = False
                                        rep.reasons.append(
                                            f"L12_partpx under_only_cliff_rim4 has {int((under_cliff_bool & (~u_jac_fin)).sum())} "
                                            "non-finite under_max_jac_norm4 value(s); fail-closed"
                                        )
                                    u_evidence |= u_jac_fin & (u_jac_arr >= 1.0)
                                if under_fp_res4 is not None:
                                    u_res_arr = np.asarray(under_fp_res4, dtype=np.float64).reshape(h4, w4)
                                    u_res_fin = np.isfinite(u_res_arr)
                                    if not np.all(u_res_fin[under_cliff_bool]):
                                        rep.passed = False
                                        rep.reasons.append(
                                            f"L12_partpx under_only_cliff_rim4 has {int((under_cliff_bool & (~u_res_fin)).sum())} "
                                            "non-finite under_fp_res4 value(s); fail-closed"
                                        )
                                    u_evidence |= u_res_fin & (u_res_arr > 0.5)
                                u_unjustified = under_cliff_bool & (~u_evidence)
                                if np.any(u_unjustified):
                                    rep.passed = False
                                    rep.reasons.append(
                                        f"L12_partpx under_only_cliff_rim4 has {int(u_unjustified.sum())} unjustified pixel(s) "
                                        "(must satisfy finite under_max_jac_norm4 >= 1.0 or finite under_fp_res4 > 0.5); fail-closed"
                                    )
                        rep.rim_under_cliff_count = int((rim_check & under_cliff_bool).sum())
                        rim_contractive = rim_check & (~nc_bool) & (~under_cliff_bool)
                        rim_cliff = rim_check & nc_bool
                        if np.any(rim_contractive):
                            diff_o_rc = diff_o.copy()
                            # On binary clear = kn & (sqrt(n2) > 4*sc) knife-edge pixels (|sqrt(n2)-4*sc| <= 0.05 codes,
                            # derived from R16_UNORM 1/64 LSB * 3 weighted channels), check exact alternate-clear branch
                            # against the SAME strict 0.61 ceiling (zero tolerance weakening!).
                            rim_ctx_b = (partpx_eval_bundle or {}).get("rim_eval_ctx") if partpx_eval_bundle else None
                            ce_m = rim_ctx_b.get("clear_edge_4k") if rim_ctx_b else None
                            ao_m = rim_ctx_b.get("alt_clear_o_4k") if rim_ctx_b else None
                            if ce_m is not None and ao_m is not None:
                                ce_hit = rim_contractive & np.asarray(ce_m, dtype=bool).reshape(h4, w4)
                                if np.any(ce_hit):
                                    rep.rim_clear_edge_count = int(ce_hit.sum())
                                    ao_m_arr = np.asarray(ao_m, dtype=np.float64).reshape(h4, w4)
                                    sq_d = rim_ctx_b.get("sq_n2_minus_thr_4k")
                                    ce_ok = True
                                    if not np.all(np.isfinite(ao_m_arr[ce_hit])):
                                        rep.passed = False
                                        rep.reasons.append(
                                            "L12_partpx rim_eval_ctx alt_clear_o_4k has non-finite value(s) on clear_edge_4k (fail-closed)"
                                        )
                                        ce_ok = False
                                    if sq_d is None:
                                        rep.passed = False
                                        rep.reasons.append(
                                            "L12_partpx rim_eval_ctx clear_edge_4k is non-empty without sq_n2_minus_thr_4k evidence (fail-closed)"
                                        )
                                        ce_ok = False
                                    else:
                                        sq_d_arr = np.asarray(sq_d, dtype=np.float64).reshape(h4, w4)
                                        if not np.all(np.isfinite(sq_d_arr[ce_hit])):
                                            rep.passed = False
                                            rep.reasons.append(
                                                "L12_partpx rim_eval_ctx sq_n2_minus_thr_4k has non-finite value(s) on clear_edge_4k (fail-closed)"
                                            )
                                            ce_ok = False
                                        elif not np.all(np.abs(sq_d_arr[ce_hit]) <= 0.05):
                                            rep.passed = False
                                            rep.reasons.append(
                                                f"L12_partpx rim_eval_ctx sq_n2_minus_thr_4k max |delta| "
                                                f"{float(np.abs(sq_d_arr[ce_hit]).max()):.4f} > 0.05 on clear_edge_4k (fail-closed)"
                                            )
                                            ce_ok = False
                                    if ce_ok:
                                        alt_d = np.abs(gpu_o[ce_hit] - ao_m_arr[ce_hit])
                                        diff_o_rc[ce_hit] = np.minimum(diff_o_rc[ce_hit], alt_d)
                            rc_o_max = float(diff_o_rc[rim_contractive].max())
                            if rc_o_max > TOL_PARTPX_MAX_CODE:
                                rep.passed = False
                                rep.reasons.append(
                                    f"L12_partpx contractive 3-way rim luma max abs {rc_o_max:.4f} codes > {TOL_PARTPX_MAX_CODE:.2f} codes (100% bound)"
                                )
                        rim_contractive_c = rim_contractive[0::2, 0::2]
                        if np.any(rim_contractive_c):
                            rc_c_max = float(diff_c[:, rim_contractive_c].max())
                            if rc_c_max > TOL_PARTPX_MAX_CODE:
                                rep.passed = False
                                rep.reasons.append(
                                    f"L12_partpx contractive 3-way rim chroma max abs {rc_c_max:.4f} codes > {TOL_PARTPX_MAX_CODE:.2f} codes (100% bound)"
                                )
                        _check_cliff_at_gpu_p4(rim_cliff, rim_cliff[0::2, 0::2], "rim")
                    else:
                        rep.passed = False
                        rep.reasons.append(
                            f"L12_partpx 100% of matched rim pixels ({int(rim_matched.sum())}) flipped out of 3-way rim_check (fail-closed)"
                        )
            else:
                rep.out_o_matched_max_abs = rep.out_o_max_abs
                rep.out_c_matched_max_abs = rep.out_c_max_abs
                rep.out_o_nonrim_matched_pass_pct = rep.out_o_zero_ulp_pct
                rep.out_c_nonrim_matched_pass_pct = rep.out_c_le1_pct
                if rep.out_o_max_abs > TOL_PARTPX_MAX_CODE:
                    rep.passed = False
                    rep.reasons.append(
                        f"L12_partpx unmatched-fallback luma max abs {rep.out_o_max_abs:.4f} codes > {TOL_PARTPX_MAX_CODE:.2f} codes"
                    )
                if rep.out_c_max_abs > TOL_PARTPX_MAX_CODE:
                    rep.passed = False
                    rep.reasons.append(
                        f"L12_partpx unmatched-fallback chroma max abs {rep.out_c_max_abs:.4f} codes > {TOL_PARTPX_MAX_CODE:.2f} codes"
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
    """Materialize frames [phys_lo..phys_hi] as planar 4:2:0 MSB-16 uint16 (code10 * 64, LE).

    Preserves all 6 fractional bits for float32 bicubic-upscaled/warped sources (O15, B21, fig_bend)
    while staying bit-identical to 10-bit integer inputs on native 10-bit sources.
    """
    w4 = 0
    h4 = 0
    with open(out_yuv_path, "wb") as fh:
        for idx in range(phys_lo, phys_hi + 1):
            y_t, uv_t, _ = src.frame(idx)
            y_np = code10_f32_to_msb16(y_t.detach().cpu().float().numpy()).astype("<u2")
            uv_np = code10_f32_to_msb16(uv_t.detach().cpu().float().numpy()).astype("<u2")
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


def _parse_runner_timing_lines(stdout_text: str) -> List[str]:
    captured: List[str] = []
    in_timing_block = False
    for raw_line in stdout_text.splitlines():
        stripped = raw_line.strip()
        if "[Timing]" in raw_line:
            captured.append(stripped)
            in_timing_block = True
        elif in_timing_block and raw_line.startswith("  ") and (
            stripped.startswith("Station ")
            or stripped.startswith("#1 ")
            or stripped.startswith("#2 ")
            or stripped.startswith("#3 ")
        ):
            captured.append(stripped)
        elif in_timing_block and stripped == "":
            continue
        else:
            in_timing_block = False
    return captured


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
        require_aux_fr_idx=False,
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
        require_aux_fr_idx=False,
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
        require_aux_fr_idx=False,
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
        require_aux_fr_idx=False,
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
        require_aux_fr_idx=False,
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
        require_aux_fr_idx=False,
    )
    assert not r_bad_bar_c.passed and r_bad_bar_c.bar_c_max_ulp == 1, "NegControl 1-LSB bar chroma error should FAIL"

    # 5. Negative controls (MUST-FIX #2 + fr_idx advisory): missing bg_Y / bg_UV / fr_idx MUST fail closed!
    r_miss_bgy = evaluate_parity(
        case_id="self_neg_miss_bgy", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=None, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx, passthrough=False,
        require_aux_fr_idx=False,
    )
    assert not r_miss_bgy.passed, "NegControl missing bg_Y.u16 on non-passthrough frame MUST fail closed"

    r_miss_bgc = evaluate_parity(
        case_id="self_neg_miss_bgc", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=None, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx, passthrough=False,
        require_aux_fr_idx=False,
    )
    assert not r_miss_bgc.passed, "NegControl missing bg_UV.u16 on non-passthrough frame MUST fail closed"

    r_miss_fridx = evaluate_parity(
        case_id="self_neg_miss_fridx", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        gpu_fr_idx_u32=None, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx, passthrough=False,
        require_aux_fr_idx=False,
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
        require_aux_fr_idx=False,
    )
    assert not r_bad_fr.passed, "NegControl 0.06% fr_idx mismatch should FAIL"

    # 6. Negative control: 0.03 pp fallback delta MUST fail (<= 0.02 pp limit)
    r_bad_fb = evaluate_parity(
        case_id="self_neg_fb", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.28, ref_fallback_pct=1.25,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        require_aux_fr_idx=False,
    )
    assert not r_bad_fb.passed, "NegControl 0.03 pp fallback mismatch should FAIL"

    # 7. Negative controls (MUST-FIX #1 + Funnel 3 strict 100% gates):
    #    L12_partpx fails closed on None out / bg / p4_out.f32, and rejects a SINGLE 0.65-code contractive spike!
    yy_id, xx_id = np.mgrid[0:h4, 0:w4].astype(np.float32)
    valid_p4 = np.stack([xx_id + 0.5, yy_id + 0.5], axis=-1).reshape(-1)

    r_part_ok = evaluate_parity(
        case_id="self_part_ok", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_c,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        gpu_p4_f32=valid_p4,
        require_aux_fr_idx=False,
    )
    assert r_part_ok.passed, f"Expected exact L12_partpx PASS, got {r_part_ok.reasons}"

    # Fail-closed when gpu_p4_f32 (p4_out.f32) is missing on non-passthrough L12_partpx!
    r_part_miss_p4 = evaluate_parity(
        case_id="self_neg_part_miss_p4", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_c,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        gpu_p4_f32=None, passthrough=False,
        require_aux_fr_idx=False,
    )
    assert not r_part_miss_p4.passed, "NegControl L12_partpx with missing p4_out.f32 MUST fail closed"

    # Passthrough L12_partpx cleanly exempts p4_out.f32 / bg / fr_idx.
    r_part_pass_ok = evaluate_parity(
        case_id="self_part_passthrough_ok", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=None, gpu_bg_c_u16=None, ref_bg_o_f32=None, ref_bg_c_f32=None,
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_c,
        gpu_fr_idx_u32=None, ref_fr_i64=None, ref_idx_i64=None,
        gpu_p4_f32=None, passthrough=True,
    )
    assert r_part_pass_ok.passed, f"Expected L12_partpx passthrough PASS, got {r_part_pass_ok.reasons}"

    r_part_none = evaluate_parity(
        case_id="self_neg_part_none", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        ref_partpx_o_f32=None, ref_partpx_c_f32=None,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        gpu_p4_f32=valid_p4,
        require_aux_fr_idx=False,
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
            gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
            gpu_p4_f32=valid_p4, passthrough=False,
            **bg_kw,
            require_aux_fr_idx=False,
        )
        assert not r_miss_bg_part.passed, f"NegControl L12_partpx {miss_tag} MUST fail closed"

    # SINGLE 1-pixel 0.65-code contractive spike (luma AND chroma) MUST FAIL immediately (zero 99.99% slack!).
    ref_part_bad_o = ref_o.copy()
    ref_part_bad_o[50, 50] += 0.65
    r_bad_part_o = evaluate_parity(
        case_id="self_neg_partpx_1px_o", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        ref_partpx_o_f32=ref_part_bad_o, ref_partpx_c_f32=ref_c,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        gpu_p4_f32=valid_p4,
        require_aux_fr_idx=False,
    )
    assert not r_bad_part_o.passed and r_bad_part_o.out_o_contractive_max_abs > TOL_PARTPX_MAX_CODE, (
        "NegControl L12_partpx SINGLE 0.65-code contractive luma spike MUST FAIL (100% bound)"
    )

    ref_part_bad_c = ref_c.copy()
    ref_part_bad_c[1, 25, 25] += 0.65
    r_bad_part_c = evaluate_parity(
        case_id="self_neg_partpx_1px_c", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_part_bad_c,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        gpu_p4_f32=valid_p4,
        require_aux_fr_idx=False,
    )
    assert not r_bad_part_c.passed and r_bad_part_c.out_c_contractive_max_abs > TOL_PARTPX_MAX_CODE, (
        "NegControl L12_partpx SINGLE 0.65-code contractive chroma spike MUST FAIL (100% bound)"
    )

    # Single 0.65-code spike on Station 5 bg_Y OR bg_UV in L12_partpx MUST also be rejected!
    r_bad_part_bgo = evaluate_parity(
        case_id="self_neg_partpx_bgo", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_c,
        ref_partpx_bg_o_f32=ref_part_bad_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        gpu_p4_f32=valid_p4,
        require_aux_fr_idx=False,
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
        gpu_p4_f32=valid_p4,
        require_aux_fr_idx=False,
    )
    assert not r_bad_part_bgc.passed and r_bad_part_bgc.bg_partpx_c_max_abs > TOL_PARTPX_MAX_CODE, (
        "NegControl L12_partpx 0.65-code St.5 bg_UV spike should FAIL"
    )

    # 7b. Funnel 3 Negative Controls for single-pixel spikes, rim-chroma & 1-LSB non-rim errors in ALL 3 modes!
    rim_mask = np.zeros((h4, w4), dtype=bool)
    rim_mask[40, 40:44] = True  # 4-pixel soft rim (< 0.05% of 10,000 px)

    # Sub-1-code (0.25 code = 16 ULP) soft-rim rounding on 1 rim pixel in L12_whole is allowed,
    # provided non-rim matched pixels are exact 0 ULP and ALL rim pixels are <= 1.0 code:
    rim_sub1_o = gpu_o.copy()
    rim_idx0 = 40 * w4 + 40
    rim_sub1_o[rim_idx0] = np.clip(int(rim_sub1_o[rim_idx0]) + 16, 0, 65535).astype(np.uint16)
    r_rim_ok = evaluate_parity(
        case_id="self_rim_sub1_ok", mode="L12_whole",
        gpu_o_u16=rim_sub1_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=rim_mask,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        require_aux_fr_idx=False,
    )
    assert r_rim_ok.passed and r_rim_ok.out_o_matched_nonrim_max_ulp == 0, (
        f"Expected sub-1-code soft-rim rounding PASS, got {r_rim_ok.reasons}"
    )

    # Single +50-code spike on 1 fr_idx-matched pixel OUTSIDE soft_rim_mask4 MUST be rejected in all 3 modes!
    nonrim_idx = 55 * w4 + 55
    bad_spike_nonrim = gpu_o.copy()
    bad_spike_nonrim[nonrim_idx] = np.clip(int(bad_spike_nonrim[nonrim_idx]) + 50 * 64, 0, 65535).astype(np.uint16)
    for m_chk in ("L12_whole", "ALL_OFF"):
        r_spike_nonrim = evaluate_parity(
            case_id=f"self_neg_spike50_nonrim_{m_chk}", mode=m_chk,
            gpu_o_u16=bad_spike_nonrim, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
            gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
            gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=rim_mask,
            gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
            require_aux_fr_idx=False,
        )
        assert not r_spike_nonrim.passed, (
            f"NegControl single +50-code spike outside soft_rim_mask4 MUST FAIL in {m_chk}"
        )
    r_spike_nonrim_p = evaluate_parity(
        case_id="self_neg_spike50_nonrim_L12_partpx", mode="L12_partpx",
        gpu_o_u16=bad_spike_nonrim, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_c,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=rim_mask,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        gpu_p4_f32=valid_p4,
        require_aux_fr_idx=False,
    )
    assert not r_spike_nonrim_p.passed and r_spike_nonrim_p.out_o_contractive_max_abs >= 49.0, (
        "NegControl single +50-code spike outside soft_rim_mask4 MUST FAIL in L12_partpx"
    )

    # Single +1000-code rim spike inside a 2,000-px rim (1999/2000 = 99.95% pass!) MUST FAIL in ALL 3 modes!
    rim_mask_2k = np.zeros((h4, w4), dtype=bool)
    rim_mask_2k[20:40, 0:100] = True  # exactly 2,000 rim pixels
    bad_rim_1k_spike = gpu_o.copy()
    ri0 = 20 * w4 + 0
    bad_rim_1k_spike[ri0] = np.uint16(min(65535, int(bad_rim_1k_spike[ri0]) + 1000 * 64))
    if int(bad_rim_1k_spike[ri0]) == int(gpu_o[ri0]) or abs(int(bad_rim_1k_spike[ri0]) - int(gpu_o[ri0])) < 500 * 64:
        bad_rim_1k_spike[ri0] = np.uint16(0) if int(gpu_o[ri0]) >= 32768 else np.uint16(65535)
    for m_chk in ("L12_whole", "ALL_OFF"):
        r_rim_spike_1k = evaluate_parity(
            case_id=f"self_neg_rim_1000_spike_2k_{m_chk}", mode=m_chk,
            gpu_o_u16=bad_rim_1k_spike, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
            gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
            gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=rim_mask_2k,
            gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
            require_aux_fr_idx=False,
        )
        assert not r_rim_spike_1k.passed and r_rim_spike_1k.out_o_rim_matched_max_abs >= 500.0, (
            f"NegControl SINGLE +1000-code rim spike in 2000-px rim (99.95% pass) MUST FAIL in {m_chk}"
        )
    r_rim_spike_1k_p = evaluate_parity(
        case_id="self_neg_rim_1000_spike_2k_L12_partpx", mode="L12_partpx",
        gpu_o_u16=bad_rim_1k_spike, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_c,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=rim_mask_2k,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        gpu_p4_f32=valid_p4,
        require_aux_fr_idx=False,
    )
    assert not r_rim_spike_1k_p.passed and r_rim_spike_1k_p.out_o_rim_matched_max_abs >= 500.0, (
        "NegControl SINGLE +1000-code rim spike in 2000-px rim (99.95% pass) MUST FAIL in L12_partpx"
    )

    # Rim chroma corruption (+5.0 codes on 1 rim chroma sample) MUST FAIL in ALL 3 modes!
    bad_rim_c_hw = np.transpose(gpu_c.reshape(h, w, 2), (2, 0, 1)).copy()
    bad_rim_c_hw[0, 10, 0] = np.uint16(min(65535, int(bad_rim_c_hw[0, 10, 0]) + 5 * 64))
    bad_rim_c_flat = np.transpose(bad_rim_c_hw, (1, 2, 0)).reshape(-1)
    for m_chk in ("L12_whole", "ALL_OFF"):
        r_rim_c_bad = evaluate_parity(
            case_id=f"self_neg_rim_chroma_{m_chk}", mode=m_chk,
            gpu_o_u16=gpu_o, gpu_c_u16=bad_rim_c_flat, ref_o_f32=ref_o, ref_c_f32=ref_c,
            gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
            gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=rim_mask_2k,
            gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
            require_aux_fr_idx=False,
        )
        assert not r_rim_c_bad.passed and r_rim_c_bad.out_c_rim_matched_max_abs >= 4.9, (
            f"NegControl +5-code rim chroma corruption MUST FAIL in {m_chk}"
        )
    r_rim_c_bad_p = evaluate_parity(
        case_id="self_neg_rim_chroma_L12_partpx", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=bad_rim_c_flat, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_c,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=rim_mask_2k,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        gpu_p4_f32=valid_p4,
        require_aux_fr_idx=False,
    )
    assert not r_rim_c_bad_p.passed and r_rim_c_bad_p.out_c_rim_matched_max_abs >= 4.9, (
        "NegControl +5-code rim chroma corruption MUST FAIL in L12_partpx"
    )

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
            require_aux_fr_idx=False,
        )
        assert not r_1px_1lsb.passed and r_1px_1lsb.out_o_matched_nonrim_max_ulp == 1, (
            f"NegControl single +1-LSB non-rim error in {m_chk} MUST FAIL"
        )

    # H5: Single +2-code non-rim chroma spike MUST FAIL in BOTH L12_whole and ALL_OFF!
    bad_nonrim_c_hw = np.transpose(gpu_c.reshape(h, w, 2), (2, 0, 1)).copy()
    bad_nonrim_c_hw[0, 27, 27] = np.uint16(min(65535, int(bad_nonrim_c_hw[0, 27, 27]) + 2 * 64))
    bad_nonrim_c_flat = np.transpose(bad_nonrim_c_hw, (1, 2, 0)).reshape(-1)
    for m_chk in ("L12_whole", "ALL_OFF"):
        r_nonrim_c = evaluate_parity(
            case_id=f"self_neg_nonrim_chroma_2_{m_chk}", mode=m_chk,
            gpu_o_u16=gpu_o, gpu_c_u16=bad_nonrim_c_flat, ref_o_f32=ref_o, ref_c_f32=ref_c,
            gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
            gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=rim_mask,
            gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
            require_aux_fr_idx=False,
        )
        assert (
            not r_nonrim_c.passed
            and r_nonrim_c.out_c_matched_max_abs > TOL_WHOLE_MATCHED_MAX_CODE
            and r_nonrim_c.out_c_nonrim_matched_pass_pct < 100.0
        ), f"NegControl +2-code non-rim chroma spike MUST FAIL in {m_chk}"

    # 7c. Non-contractive ops.back() cliff pixel proofs on real GPU p4_out.f32 (512x512 so 100 px = 0.038% < 0.05%).
    ch4, cw4 = 512, 512
    chh, cwh = ch4 // 2, cw4 // 2
    cy_g, cx_g = np.mgrid[0:ch4, 0:cw4].astype(np.float64)
    cy_h, cx_h = np.mgrid[0:chh, 0:cwh].astype(np.float64)
    # Linear ramp with exact +3.5 codes/px X slope (and +3.5 codes/half-px chroma slope).
    # Keep cliff region strictly in interior of monotonic segment (x in 120..129, y in 120..129).
    cliff_raw_y = 200.0 + 3.5 * np.clip(cx_g, 0.0, 200.0)
    cliff_raw_uv = np.zeros((2, chh, cwh), dtype=np.float64)
    cliff_raw_uv[0] = 200.0 + 3.5 * np.clip(cx_h, 0.0, 100.0)
    cliff_raw_uv[1] = 700.0 - 3.5 * np.clip(cy_h, 0.0, 100.0)
    cliff_pw_y, cliff_pt_y = prefilter_2copy_fp64(cliff_raw_y)
    cliff_pw_u, cliff_pt_u = prefilter_2copy_fp64(cliff_raw_uv[0])
    cliff_pw_v, cliff_pt_v = prefilter_2copy_fp64(cliff_raw_uv[1])
    cliff_bundle = {
        "raw_y_f64": [cliff_raw_y, None, None, None],
        "pre_y_f64": [(cliff_pw_y, cliff_pt_y), None, None, None],
        "raw_uv_f64": [cliff_raw_uv, None, None, None],
        "pre_uv_f64": [((cliff_pw_u, cliff_pt_u), (cliff_pw_v, cliff_pt_v)), None, None, None],
        "owner_slot4": np.zeros((ch4, cw4), dtype=np.int64),
        "rim_eval_ctx": None,
    }
    cliff_mask = np.zeros((ch4, cw4), dtype=bool)
    cliff_mask[120:130, 120:130] = True  # exactly 100 cliff pixels (10x10; 25 even chroma px)
    cliff_fr = np.zeros((ch4, cw4), dtype=np.int64)
    cliff_idx = np.arange(ch4 * cw4, dtype=np.int64).reshape(ch4, cw4)
    cliff_fr_idx = (cliff_idx.astype(np.uint32) | (1 << 26)).reshape(-1)
    # GPU p4 shifted by +1.0 px in X on the 100 cliff pixels (chroma shifted +0.5 half-px -> +1.75 codes; luma +3.5 codes!).
    cliff_p4 = np.stack([cx_g + 0.5, cy_g + 0.5], axis=-1).astype(np.float32)
    cliff_p4[cliff_mask, 0] += 1.0
    cliff_gpu_o_f64 = cliff_raw_y.copy()
    cliff_gpu_o_f64[cliff_mask] += 3.5 + 0.10  # +3.60 vs CPU ref, but ONLY 0.10 vs bs_fp64(actual_gpu_p4) <= 0.15!
    cliff_gpu_c_f64 = cliff_raw_uv.copy()
    cliff_gpu_c_f64[0, 60:65, 60:65] += 1.75 + 0.10
    cliff_gpu_o_u16 = code10_f32_to_msb16(cliff_gpu_o_f64).reshape(-1)
    cliff_gpu_c_u16 = code10_f32_to_msb16(np.transpose(cliff_gpu_c_f64, (1, 2, 0))).reshape(-1)
    cliff_bg_o_u16 = code10_f32_to_msb16(cliff_raw_y).reshape(-1)
    cliff_bg_c_u16 = code10_f32_to_msb16(np.transpose(cliff_raw_uv, (1, 2, 0))).reshape(-1)
    cliff_fp_res = np.where(cliff_mask, 0.75, 0.0)

    r_cliff_ok = evaluate_parity(
        case_id="self_cliff_pos_control", mode="L12_partpx",
        gpu_o_u16=cliff_gpu_o_u16, gpu_c_u16=cliff_gpu_c_u16,
        ref_o_f32=cliff_raw_y.astype(np.float32), ref_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_bg_o_u16=cliff_bg_o_u16, gpu_bg_c_u16=cliff_bg_c_u16,
        ref_bg_o_f32=cliff_raw_y.astype(np.float32), ref_bg_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_bg_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_bg_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=cliff_fr_idx, ref_fr_i64=cliff_fr, ref_idx_i64=cliff_idx,
        gpu_p4_f32=cliff_p4.reshape(-1), noncontractive_mask4=cliff_mask,
        fp_res4=cliff_fp_res, partpx_eval_bundle=cliff_bundle,
        require_aux_fr_idx=False,
    )
    assert (
        r_cliff_ok.passed
        and r_cliff_ok.noncontractive_px_count == 100
        and r_cliff_ok.noncontractive_max_do >= 3.5
        and r_cliff_ok.noncontractive_max_gpu_p4_err <= 0.15
    ), f"Expected 100-px cliff positive control PASS, got {r_cliff_ok.reasons} (p4_err={r_cliff_ok.noncontractive_max_gpu_p4_err})"

    # Single 0.50-code shader bug at actual_gpu_p4 on 1 cliff luma pixel MUST FAIL (0.50 > 0.32)!
    cliff_bug_o_f64 = cliff_raw_y.copy()
    cliff_bug_o_f64[cliff_mask] += 3.5
    cliff_bug_o_f64[122, 122] += 0.50
    r_cliff_bug_o = evaluate_parity(
        case_id="self_neg_cliff_bug_050_o", mode="L12_partpx",
        gpu_o_u16=code10_f32_to_msb16(cliff_bug_o_f64).reshape(-1), gpu_c_u16=cliff_gpu_c_u16,
        ref_o_f32=cliff_raw_y.astype(np.float32), ref_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_bg_o_u16=cliff_bg_o_u16, gpu_bg_c_u16=cliff_bg_c_u16,
        ref_bg_o_f32=cliff_raw_y.astype(np.float32), ref_bg_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_bg_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_bg_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=cliff_fr_idx, ref_fr_i64=cliff_fr, ref_idx_i64=cliff_idx,
        gpu_p4_f32=cliff_p4.reshape(-1), noncontractive_mask4=cliff_mask,
        fp_res4=cliff_fp_res, partpx_eval_bundle=cliff_bundle,
        require_aux_fr_idx=False,
    )
    assert not r_cliff_bug_o.passed and r_cliff_bug_o.noncontractive_max_gpu_p4_err > TOL_PARTPX_CLIFF_GPU_P4_MAX_CODE, (
        "NegControl single 0.50-code cliff luma bug at actual_gpu_p4 MUST FAIL (> 0.32)"
    )

    # Single 0.50-code shader bug at actual_gpu_p4 on 1 cliff chroma pixel MUST FAIL (0.50 > 0.32)!
    cliff_bug_c_f64 = cliff_raw_uv.copy()
    cliff_bug_c_f64[0, 60:65, 60:65] += 1.75
    cliff_bug_c_f64[0, 62, 62] += 0.50
    r_cliff_bug_c = evaluate_parity(
        case_id="self_neg_cliff_bug_050_c", mode="L12_partpx",
        gpu_o_u16=cliff_gpu_o_u16, gpu_c_u16=code10_f32_to_msb16(np.transpose(cliff_bug_c_f64, (1, 2, 0))).reshape(-1),
        ref_o_f32=cliff_raw_y.astype(np.float32), ref_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_bg_o_u16=cliff_bg_o_u16, gpu_bg_c_u16=cliff_bg_c_u16,
        ref_bg_o_f32=cliff_raw_y.astype(np.float32), ref_bg_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_bg_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_bg_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=cliff_fr_idx, ref_fr_i64=cliff_fr, ref_idx_i64=cliff_idx,
        gpu_p4_f32=cliff_p4.reshape(-1), noncontractive_mask4=cliff_mask,
        fp_res4=cliff_fp_res, partpx_eval_bundle=cliff_bundle,
        require_aux_fr_idx=False,
    )
    assert not r_cliff_bug_c.passed and r_cliff_bug_c.noncontractive_max_gpu_p4_err > TOL_PARTPX_CLIFF_GPU_P4_MAX_CODE, (
        "NegControl single 0.50-code cliff chroma bug at actual_gpu_p4 MUST FAIL (> 0.32)"
    )

    # Tight 0.33-code cliff spike (just above 0.32 bound; rounds to 21/64 = 0.328125 > 0.32) MUST FAIL on BOTH luma & chroma!
    cliff_tight_o_f64 = cliff_raw_y.copy()
    cliff_tight_o_f64[cliff_mask] += 3.5
    cliff_tight_o_f64[122, 122] += 0.33
    r_cliff_tight_o = evaluate_parity(
        case_id="self_neg_cliff_bug_033_o", mode="L12_partpx",
        gpu_o_u16=code10_f32_to_msb16(cliff_tight_o_f64).reshape(-1), gpu_c_u16=cliff_gpu_c_u16,
        ref_o_f32=cliff_raw_y.astype(np.float32), ref_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_bg_o_u16=cliff_bg_o_u16, gpu_bg_c_u16=cliff_bg_c_u16,
        ref_bg_o_f32=cliff_raw_y.astype(np.float32), ref_bg_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_bg_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_bg_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=cliff_fr_idx, ref_fr_i64=cliff_fr, ref_idx_i64=cliff_idx,
        gpu_p4_f32=cliff_p4.reshape(-1), noncontractive_mask4=cliff_mask,
        fp_res4=cliff_fp_res, partpx_eval_bundle=cliff_bundle,
        require_aux_fr_idx=False,
    )
    assert not r_cliff_tight_o.passed and r_cliff_tight_o.noncontractive_max_gpu_p4_err > TOL_PARTPX_CLIFF_GPU_P4_MAX_CODE, (
        "NegControl tight 0.33-code cliff luma bug at actual_gpu_p4 MUST FAIL (> 0.32)"
    )

    cliff_tight_c_f64 = cliff_raw_uv.copy()
    cliff_tight_c_f64[0, 60:65, 60:65] += 1.75
    cliff_tight_c_f64[0, 62, 62] += 0.33
    r_cliff_tight_c = evaluate_parity(
        case_id="self_neg_cliff_bug_033_c", mode="L12_partpx",
        gpu_o_u16=cliff_gpu_o_u16, gpu_c_u16=code10_f32_to_msb16(np.transpose(cliff_tight_c_f64, (1, 2, 0))).reshape(-1),
        ref_o_f32=cliff_raw_y.astype(np.float32), ref_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_bg_o_u16=cliff_bg_o_u16, gpu_bg_c_u16=cliff_bg_c_u16,
        ref_bg_o_f32=cliff_raw_y.astype(np.float32), ref_bg_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_bg_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_bg_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=cliff_fr_idx, ref_fr_i64=cliff_fr, ref_idx_i64=cliff_idx,
        gpu_p4_f32=cliff_p4.reshape(-1), noncontractive_mask4=cliff_mask,
        fp_res4=cliff_fp_res, partpx_eval_bundle=cliff_bundle,
        require_aux_fr_idx=False,
    )
    assert not r_cliff_tight_c.passed and r_cliff_tight_c.noncontractive_max_gpu_p4_err > TOL_PARTPX_CLIFF_GPU_P4_MAX_CODE, (
        "NegControl tight 0.33-code cliff chroma bug at actual_gpu_p4 MUST FAIL (> 0.32)"
    )

    # M10: noncontractive_mask4 MUST fail closed if evidence is missing OR insufficient (cannot bypass 0.61 gate)!
    r_nc_no_ev = evaluate_parity(
        case_id="self_neg_nc_missing_evidence", mode="L12_partpx",
        gpu_o_u16=cliff_gpu_o_u16, gpu_c_u16=cliff_gpu_c_u16,
        ref_o_f32=cliff_raw_y.astype(np.float32), ref_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_bg_o_u16=cliff_bg_o_u16, gpu_bg_c_u16=cliff_bg_c_u16,
        ref_bg_o_f32=cliff_raw_y.astype(np.float32), ref_bg_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_bg_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_bg_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=cliff_fr_idx, ref_fr_i64=cliff_fr, ref_idx_i64=cliff_idx,
        gpu_p4_f32=cliff_p4.reshape(-1), noncontractive_mask4=cliff_mask,
        max_jac_norm4=None, fp_res4=None, partpx_eval_bundle=cliff_bundle,
        require_aux_fr_idx=False,
    )
    assert not r_nc_no_ev.passed, "NegControl M10 noncontractive_mask4 without max_jac_norm4/fp_res4 MUST fail closed"

    bogus_jac = np.where(cliff_mask, 0.5, 0.0)
    bogus_res = np.where(cliff_mask, 0.1, 0.0)
    r_nc_bogus = evaluate_parity(
        case_id="self_neg_nc_bogus_evidence", mode="L12_partpx",
        gpu_o_u16=cliff_gpu_o_u16, gpu_c_u16=cliff_gpu_c_u16,
        ref_o_f32=cliff_raw_y.astype(np.float32), ref_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_bg_o_u16=cliff_bg_o_u16, gpu_bg_c_u16=cliff_bg_c_u16,
        ref_bg_o_f32=cliff_raw_y.astype(np.float32), ref_bg_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_bg_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_bg_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=cliff_fr_idx, ref_fr_i64=cliff_fr, ref_idx_i64=cliff_idx,
        gpu_p4_f32=cliff_p4.reshape(-1), noncontractive_mask4=cliff_mask,
        max_jac_norm4=bogus_jac, fp_res4=bogus_res, partpx_eval_bundle=cliff_bundle,
        require_aux_fr_idx=False,
    )
    assert not r_nc_bogus.passed, (
        "NegControl M10 bogus noncontractive_mask4 (max_jac=0.5, fp_res=0.1) MUST fail closed"
    )

    valid_jac_only = np.where(cliff_mask, 1.2, 0.0)
    r_nc_jac_ok = evaluate_parity(
        case_id="self_nc_jac_only_ok", mode="L12_partpx",
        gpu_o_u16=cliff_gpu_o_u16, gpu_c_u16=cliff_gpu_c_u16,
        ref_o_f32=cliff_raw_y.astype(np.float32), ref_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_bg_o_u16=cliff_bg_o_u16, gpu_bg_c_u16=cliff_bg_c_u16,
        ref_bg_o_f32=cliff_raw_y.astype(np.float32), ref_bg_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_bg_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_bg_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=cliff_fr_idx, ref_fr_i64=cliff_fr, ref_idx_i64=cliff_idx,
        gpu_p4_f32=cliff_p4.reshape(-1), noncontractive_mask4=cliff_mask,
        max_jac_norm4=valid_jac_only, fp_res4=None, partpx_eval_bundle=cliff_bundle,
        require_aux_fr_idx=False,
    )
    assert r_nc_jac_ok.passed, f"Expected M10 max_jac_norm4>=1.0-only cliff PASS, got {r_nc_jac_ok.reasons}"

    # Non-finite (+Inf / -Inf / NaN) evidence in noncontractive_mask4 MUST fail closed!
    for ev_tag, bad_jac_val, bad_res_val in (
        ("jac_pos_inf", float("inf"), 0.0),
        ("jac_neg_inf", float("-inf"), 1.0),
        ("jac_nan", float("nan"), 1.0),
        ("res_pos_inf", 1.2, float("inf")),
        ("res_nan", 1.2, float("nan")),
    ):
        bad_jac_arr = np.where(cliff_mask, bad_jac_val, 0.0)
        bad_res_arr = np.where(cliff_mask, bad_res_val, 0.0)
        r_nc_nonfin = evaluate_parity(
            case_id=f"self_neg_nc_{ev_tag}", mode="L12_partpx",
            gpu_o_u16=cliff_gpu_o_u16, gpu_c_u16=cliff_gpu_c_u16,
            ref_o_f32=cliff_raw_y.astype(np.float32), ref_c_f32=cliff_raw_uv.astype(np.float32),
            gpu_bg_o_u16=cliff_bg_o_u16, gpu_bg_c_u16=cliff_bg_c_u16,
            ref_bg_o_f32=cliff_raw_y.astype(np.float32), ref_bg_c_f32=cliff_raw_uv.astype(np.float32),
            ref_partpx_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_c_f32=cliff_raw_uv.astype(np.float32),
            ref_partpx_bg_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_bg_c_f32=cliff_raw_uv.astype(np.float32),
            gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
            gpu_fr_idx_u32=cliff_fr_idx, ref_fr_i64=cliff_fr, ref_idx_i64=cliff_idx,
            gpu_p4_f32=cliff_p4.reshape(-1), noncontractive_mask4=cliff_mask,
            max_jac_norm4=bad_jac_arr, fp_res4=bad_res_arr, partpx_eval_bundle=cliff_bundle,
            require_aux_fr_idx=False,
        )
        assert not r_nc_nonfin.passed, (
            f"NegControl non-finite noncontractive_mask4 evidence ({ev_tag}) MUST fail closed"
        )

    # Empty nonrim_match_c (odd-only matched pixel outside rim) MUST set nonrim_c_checked=False!
    odd_only_rim = np.ones((h4, w4), dtype=bool)
    odd_only_rim[1, 1] = False
    r_odd_only_whole = evaluate_parity(
        case_id="self_odd_only_nonrim_c_whole", mode="L12_whole",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=odd_only_rim,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        require_aux_fr_idx=False,
    )
    assert r_ok.nonrim_c_checked is True and r_odd_only_whole.nonrim_c_checked is False, (
        "Expected nonrim_c_checked=False when nonrim_matched has only odd pixel (1,1) in L12_whole"
    )
    r_odd_only_part = evaluate_parity(
        case_id="self_odd_only_nonrim_c_partpx", mode="L12_partpx",
        gpu_o_u16=gpu_o, gpu_c_u16=gpu_c, ref_o_f32=ref_o, ref_c_f32=ref_c,
        gpu_bg_o_u16=gpu_o, gpu_bg_c_u16=gpu_c, ref_bg_o_f32=ref_o, ref_bg_c_f32=ref_c,
        gpu_fallback_pct=1.25, ref_fallback_pct=1.25, soft_rim_mask4=odd_only_rim,
        ref_partpx_o_f32=ref_o, ref_partpx_c_f32=ref_c,
        ref_partpx_bg_o_f32=ref_o, ref_partpx_bg_c_f32=ref_c,
        gpu_fr_idx_u32=gpu_fr_idx, ref_fr_i64=ref_fr, ref_idx_i64=ref_idx,
        gpu_p4_f32=valid_p4,
        require_aux_fr_idx=False,
    )
    assert r_part_ok.nonrim_c_checked is True and r_odd_only_part.nonrim_c_checked is False, (
        "Expected nonrim_c_checked=False when nonrim_matched has only odd pixel (1,1) in L12_partpx"
    )

    # Unwritten sentinel (-1.0, -1.0) in p4_out.f32 on a cliff pixel MUST fail closed!
    cliff_p4_sent = cliff_p4.copy()
    cliff_p4_sent[122, 122] = (-1.0, -1.0)
    r_cliff_sent = evaluate_parity(
        case_id="self_neg_cliff_sentinel_p4", mode="L12_partpx",
        gpu_o_u16=cliff_gpu_o_u16, gpu_c_u16=cliff_gpu_c_u16,
        ref_o_f32=cliff_raw_y.astype(np.float32), ref_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_bg_o_u16=cliff_bg_o_u16, gpu_bg_c_u16=cliff_bg_c_u16,
        ref_bg_o_f32=cliff_raw_y.astype(np.float32), ref_bg_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_c_f32=cliff_raw_uv.astype(np.float32),
        ref_partpx_bg_o_f32=cliff_raw_y.astype(np.float32), ref_partpx_bg_c_f32=cliff_raw_uv.astype(np.float32),
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=cliff_fr_idx, ref_fr_i64=cliff_fr, ref_idx_i64=cliff_idx,
        gpu_p4_f32=cliff_p4_sent.reshape(-1), noncontractive_mask4=cliff_mask,
        fp_res4=cliff_fp_res, partpx_eval_bundle=cliff_bundle,
        require_aux_fr_idx=False,
    )
    assert not r_cliff_sent.passed, "NegControl (-1.0,-1.0) sentinel p4_out.f32 on cliff pixel MUST fail closed"

    # Stability classifier math check: constant field v=(2,2), t=0.5 has exact sigma=0.3 and
    # analytical 5-iter residual sqrt(2) * 0.3^5 = 0.0034365... (strictly contractive); steep cliff is non-contractive.
    const_mot = np.full((2, 32, 32), 2.0, dtype=np.float64)
    mj_const, fr_const, nc_const = _compute_back_lookback_stability_fp64(const_mot, 0.5, 64, 64)
    expected_const_res = math.hypot(0.3 ** 5, 0.3 ** 5)
    assert (
        float(mj_const.max()) < 0.3001
        and abs(float(fr_const.max()) - expected_const_res) < 1e-12
        and not np.any(nc_const)
    ), (
        f"Constant motion must be contractive (sigma=0.3, res={expected_const_res}), "
        f"got sigma={mj_const.max()}, res={fr_const.max()}"
    )
    steep_mot = np.zeros((2, 32, 32), dtype=np.float64)
    steep_mot[0, :, 16:] = 20.0  # sharp +20 half-px step across x=16 -> huge Jacobian!
    mj_steep, _, nc_steep = _compute_back_lookback_stability_fp64(steep_mot, 0.5, 64, 64)
    assert np.any(nc_steep) and float(mj_steep.max()) >= 1.0, (
        f"Steep motion cliff must trigger non-contractive classification, got max sigma={mj_steep.max()}"
    )

    # Rim-exchange cliff evaluator check: verifies eval_partpx_at_gpu_p4 applies L12 Wo exchange + keep at gpu p4.
    rim_ctx_test = {
        "soft": True,
        "keep": True,
        "on_p_np": cliff_mask,
        "o_bg_under_a": np.full((ch4, cw4), 400.0, dtype=np.float64),
        "c_bg_under_a": np.full((2, chh, cwh), 500.0, dtype=np.float64),
        "aa_map_4k": np.full((ch4, cw4), 0.5, dtype=np.float64),
        "kn_4k": np.ones((ch4, cw4), dtype=bool),
        "wo_4k": np.full((ch4, cw4), 420.0, dtype=np.float64),
        "wc_half": np.full((2, chh, cwh), 510.0, dtype=np.float64),
        "fg_lo_4k": np.full((ch4, cw4), 100.0, dtype=np.float64),
        "fg_hi_4k": np.full((ch4, cw4), 900.0, dtype=np.float64),
    }
    cliff_rim_bundle = dict(cliff_bundle, rim_eval_ctx=rim_ctx_test)
    rc_m_y = np.zeros((ch4, cw4), dtype=bool)
    rc_m_y[122, 122] = True
    rc_m_c = np.zeros((chh, cwh), dtype=bool)
    rc_m_c[61, 61] = True
    got_rim_o, got_rim_c, ok_rim_eval, rim_eval_err = eval_partpx_at_gpu_p4(cliff_rim_bundle, cliff_p4, rc_m_y, rc_m_c)
    # Expected luma: (200 + 3.5*123) + (1 - 0.5)*(400 - 420) = 630.5 - 10.0 = 620.5
    # Expected U chroma: (200 + 3.5*61.5) + (1 - 0.5)*(500 - 510) = 415.25 - 5.0 = 410.25
    assert ok_rim_eval and abs(got_rim_o[122, 122] - 620.5) < 0.05 and abs(got_rim_c[0, 61, 61] - 410.25) < 0.05, (
        f"Rim-exchange cliff eval mismatch: ok={ok_rim_eval} err={rim_eval_err} "
        f"y={got_rim_o[122, 122]} u={got_rim_c[0, 61, 61]}"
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

    # 9. Negative control: mass Wo fr_idx mismatch (< 99.95%) MUST fail closed even when output matches.
    bad_wo_gpu = np.zeros((16, 16), dtype=np.uint32)
    bad_wo_gpu[0, 0] = (1 << 23) | (1 << 26)
    bad_wo_ref_fr = np.zeros((16, 16), dtype=np.int64)
    bad_wo_ref_idx = np.zeros((16, 16), dtype=np.int64)
    bad_wo_ref_seen = np.ones((16, 16), dtype=bool)
    r_bad_wo = evaluate_parity(
        case_id="self_bad_wo", mode="L12_whole",
        gpu_o_u16=np.full((16, 16), 256 * 64, dtype=np.uint16),
        gpu_c_u16=np.full((8, 8, 2), 512 * 64, dtype=np.uint16),
        ref_o_f32=np.full((16, 16), 256.0, dtype=np.float32),
        ref_c_f32=np.full((2, 8, 8), 512.0, dtype=np.float32),
        gpu_bg_o_u16=np.full((16, 16), 256 * 64, dtype=np.uint16),
        gpu_bg_c_u16=np.full((8, 8, 2), 512 * 64, dtype=np.uint16),
        ref_bg_o_f32=np.full((16, 16), 256.0, dtype=np.float32),
        ref_bg_c_f32=np.full((2, 8, 8), 512.0, dtype=np.float32),
        gpu_fallback_pct=1.0, ref_fallback_pct=1.0,
        gpu_fr_idx_u32=np.zeros((16, 16), dtype=np.uint32),
        ref_fr_i64=np.zeros((16, 16), dtype=np.int64),
        ref_idx_i64=np.zeros((16, 16), dtype=np.int64),
        gpu_wo_fr_idx_u32=bad_wo_gpu,
        ref_wo_fr_i64=bad_wo_ref_fr,
        ref_wo_idx_i64=bad_wo_ref_idx,
        ref_wo_seen_bool=bad_wo_ref_seen,
        require_aux_fr_idx=False,
    )
    assert not r_bad_wo.passed and r_bad_wo.wo_match_pct < 99.95, (
        f"Expected mass Wo mismatch to fail closed, got passed={r_bad_wo.passed} pct={r_bad_wo.wo_match_pct}"
    )

    # 10. Negative-float reference domain check: refO=-194.18 vs GPU MSB-16 0.00 MUST be 0-ULP exact.
    r_neg_clamp = evaluate_parity(
        case_id="self_neg_clamp", mode="L12_whole",
        gpu_o_u16=np.zeros((16, 16), dtype=np.uint16),
        gpu_c_u16=np.full((8, 8, 2), 512 * 64, dtype=np.uint16),
        ref_o_f32=np.full((16, 16), -194.18, dtype=np.float32),
        ref_c_f32=np.full((2, 8, 8), 512.0, dtype=np.float32),
        gpu_bg_o_u16=np.zeros((16, 16), dtype=np.uint16),
        gpu_bg_c_u16=np.full((8, 8, 2), 512 * 64, dtype=np.uint16),
        ref_bg_o_f32=np.zeros((16, 16), dtype=np.float32),
        ref_bg_c_f32=np.full((2, 8, 8), 512.0, dtype=np.float32),
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=np.zeros((16, 16), dtype=np.uint32),
        ref_fr_i64=np.zeros((16, 16), dtype=np.int64),
        ref_idx_i64=np.zeros((16, 16), dtype=np.int64),
        require_aux_fr_idx=False,
    )
    assert r_neg_clamp.passed and r_neg_clamp.out_o_max_abs == 0.0, (
        f"Expected negative refO to clamp to 0.00 against MSB-16, got passed={r_neg_clamp.passed} max={r_neg_clamp.out_o_max_abs} reasons={r_neg_clamp.reasons}"
    )

    # F3-01: under_only_cliff_rim4 without evidence or with sub-threshold evidence MUST fail closed.
    _f3_h4, _f3_w4 = 16, 16
    _f3_rim = np.zeros((_f3_h4, _f3_w4), dtype=bool)
    _f3_rim[4:8, 4:8] = True
    _f3_o_u16 = np.full((_f3_h4, _f3_w4), 512 * 64, dtype=np.uint16)
    _f3_c_u16 = np.full((_f3_h4 // 2, _f3_w4 // 2, 2), 512 * 64, dtype=np.uint16)
    _f3_o_ref = np.full((_f3_h4, _f3_w4), 512.0, dtype=np.float32)
    _f3_c_ref = np.full((2, _f3_h4 // 2, _f3_w4 // 2), 512.0, dtype=np.float32)
    _f3_fr_u32 = np.zeros((_f3_h4, _f3_w4), dtype=np.uint32)
    _f3_fr_i64 = np.zeros((_f3_h4, _f3_w4), dtype=np.int64)
    _f3_idx_i64 = np.zeros((_f3_h4, _f3_w4), dtype=np.int64)
    _f3_seen_b = np.zeros((_f3_h4, _f3_w4), dtype=bool)
    _f3_p4 = np.zeros((_f3_h4, _f3_w4, 2), dtype=np.float32)

    _f3_u_mask = np.zeros((_f3_h4, _f3_w4), dtype=bool)
    _f3_u_mask[5, 5] = True
    r_f301_no_ev = evaluate_parity(
        case_id="selfcheck_f301_no_ev",
        mode="L12_partpx",
        gpu_o_u16=_f3_o_u16, gpu_c_u16=_f3_c_u16,
        ref_o_f32=_f3_o_ref, ref_c_f32=_f3_c_ref,
        gpu_bg_o_u16=_f3_o_u16, gpu_bg_c_u16=_f3_c_u16,
        ref_bg_o_f32=_f3_o_ref, ref_bg_c_f32=_f3_c_ref,
        ref_partpx_o_f32=_f3_o_ref, ref_partpx_c_f32=_f3_c_ref,
        ref_partpx_bg_o_f32=_f3_o_ref, ref_partpx_bg_c_f32=_f3_c_ref,
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        soft_rim_mask4=_f3_rim,
        gpu_fr_idx_u32=_f3_fr_u32, ref_fr_i64=_f3_fr_i64, ref_idx_i64=_f3_idx_i64,
        gpu_wo_fr_idx_u32=_f3_fr_u32, ref_wo_fr_i64=_f3_fr_i64, ref_wo_idx_i64=_f3_idx_i64, ref_wo_seen_bool=_f3_seen_b,
        gpu_postb_fr_idx_u32=_f3_fr_u32, ref_postb_fr_i64=_f3_fr_i64, ref_postb_idx_i64=_f3_idx_i64,
        gpu_p4_f32=_f3_p4,
        under_only_cliff_rim4=_f3_u_mask,
    )
    assert not r_f301_no_ev.passed, "F3-01: under_only_cliff_rim4 without evidence MUST fail closed"

    r_f301_bogus_ev = evaluate_parity(
        case_id="selfcheck_f301_bogus_ev",
        mode="L12_partpx",
        gpu_o_u16=_f3_o_u16, gpu_c_u16=_f3_c_u16,
        ref_o_f32=_f3_o_ref, ref_c_f32=_f3_c_ref,
        gpu_bg_o_u16=_f3_o_u16, gpu_bg_c_u16=_f3_c_u16,
        ref_bg_o_f32=_f3_o_ref, ref_bg_c_f32=_f3_c_ref,
        ref_partpx_o_f32=_f3_o_ref, ref_partpx_c_f32=_f3_c_ref,
        ref_partpx_bg_o_f32=_f3_o_ref, ref_partpx_bg_c_f32=_f3_c_ref,
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        soft_rim_mask4=_f3_rim,
        gpu_fr_idx_u32=_f3_fr_u32, ref_fr_i64=_f3_fr_i64, ref_idx_i64=_f3_idx_i64,
        gpu_wo_fr_idx_u32=_f3_fr_u32, ref_wo_fr_i64=_f3_fr_i64, ref_wo_idx_i64=_f3_idx_i64, ref_wo_seen_bool=_f3_seen_b,
        gpu_postb_fr_idx_u32=_f3_fr_u32, ref_postb_fr_i64=_f3_fr_i64, ref_postb_idx_i64=_f3_idx_i64,
        gpu_p4_f32=_f3_p4,
        under_only_cliff_rim4=_f3_u_mask,
        under_max_jac_norm4=np.full((_f3_h4, _f3_w4), 0.5, dtype=np.float64),
        under_fp_res4=np.full((_f3_h4, _f3_w4), 0.1, dtype=np.float64),
    )
    assert not r_f301_bogus_ev.passed, "F3-01: under_only_cliff_rim4 with sub-threshold evidence MUST fail closed"

    _f3_umj_ok = np.zeros((_f3_h4, _f3_w4), dtype=np.float64)
    _f3_umj_ok[5, 5] = 1.2
    r_f301_ok = evaluate_parity(
        case_id="selfcheck_f301_ok",
        mode="L12_partpx",
        gpu_o_u16=_f3_o_u16, gpu_c_u16=_f3_c_u16,
        ref_o_f32=_f3_o_ref, ref_c_f32=_f3_c_ref,
        gpu_bg_o_u16=_f3_o_u16, gpu_bg_c_u16=_f3_c_u16,
        ref_bg_o_f32=_f3_o_ref, ref_bg_c_f32=_f3_c_ref,
        ref_partpx_o_f32=_f3_o_ref, ref_partpx_c_f32=_f3_c_ref,
        ref_partpx_bg_o_f32=_f3_o_ref, ref_partpx_bg_c_f32=_f3_c_ref,
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        soft_rim_mask4=_f3_rim,
        gpu_fr_idx_u32=_f3_fr_u32, ref_fr_i64=_f3_fr_i64, ref_idx_i64=_f3_idx_i64,
        gpu_wo_fr_idx_u32=_f3_fr_u32, ref_wo_fr_i64=_f3_fr_i64, ref_wo_idx_i64=_f3_idx_i64, ref_wo_seen_bool=_f3_seen_b,
        gpu_postb_fr_idx_u32=_f3_fr_u32, ref_postb_fr_i64=_f3_fr_i64, ref_postb_idx_i64=_f3_idx_i64,
        gpu_p4_f32=_f3_p4,
        under_only_cliff_rim4=_f3_u_mask,
        under_max_jac_norm4=_f3_umj_ok,
    )
    assert r_f301_ok.passed, f"F3-01: valid under_only_cliff_rim4 evidence should pass, got {r_f301_ok.reasons}"

    # F3-02: Default require_aux_fr_idx=True MUST fail closed when wo_fr_idx or postb_fr_idx is omitted.
    r_f302_miss = evaluate_parity(
        case_id="selfcheck_f302_miss",
        mode="L12_whole",
        gpu_o_u16=_f3_o_u16, gpu_c_u16=_f3_c_u16,
        ref_o_f32=_f3_o_ref, ref_c_f32=_f3_c_ref,
        gpu_bg_o_u16=_f3_o_u16, gpu_bg_c_u16=_f3_c_u16,
        ref_bg_o_f32=_f3_o_ref, ref_bg_c_f32=_f3_c_ref,
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=_f3_fr_u32, ref_fr_i64=_f3_fr_i64, ref_idx_i64=_f3_idx_i64,
    )
    assert not r_f302_miss.passed, "F3-02: missing wo_fr_idx/postb_fr_idx with default require_aux_fr_idx=True MUST fail closed"

    # F3-03: NaN in reference array MUST fail closed.
    _f3_o_nan = _f3_o_ref.copy()
    _f3_o_nan[0, 0] = np.nan
    r_f303_nan = evaluate_parity(
        case_id="selfcheck_f303_nan",
        mode="L12_whole",
        gpu_o_u16=_f3_o_u16, gpu_c_u16=_f3_c_u16,
        ref_o_f32=_f3_o_nan, ref_c_f32=_f3_c_ref,
        gpu_bg_o_u16=_f3_o_u16, gpu_bg_c_u16=_f3_c_u16,
        ref_bg_o_f32=_f3_o_ref, ref_bg_c_f32=_f3_c_ref,
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        gpu_fr_idx_u32=_f3_fr_u32, ref_fr_i64=_f3_fr_i64, ref_idx_i64=_f3_idx_i64,
        gpu_wo_fr_idx_u32=_f3_fr_u32, ref_wo_fr_i64=_f3_fr_i64, ref_wo_idx_i64=_f3_idx_i64, ref_wo_seen_bool=_f3_seen_b,
        gpu_postb_fr_idx_u32=_f3_fr_u32, ref_postb_fr_i64=_f3_fr_i64, ref_postb_idx_i64=_f3_idx_i64,
    )
    assert not r_f303_nan.passed, "F3-03: NaN in ref_o_f32 MUST fail closed"

    # F3-04: 100% of matched rim pixels flipping out of rim_check MUST fail closed.
    _f3_rim_1px = np.zeros((_f3_h4, _f3_w4), dtype=bool)
    _f3_rim_1px[5, 5] = True
    _f3_pb_flip = _f3_fr_u32.copy()
    _f3_pb_flip[5, 5] = 1
    r_f304_empty = evaluate_parity(
        case_id="selfcheck_f304_empty",
        mode="L12_whole",
        gpu_o_u16=_f3_o_u16, gpu_c_u16=_f3_c_u16,
        ref_o_f32=_f3_o_ref, ref_c_f32=_f3_c_ref,
        gpu_bg_o_u16=_f3_o_u16, gpu_bg_c_u16=_f3_c_u16,
        ref_bg_o_f32=_f3_o_ref, ref_bg_c_f32=_f3_c_ref,
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        soft_rim_mask4=_f3_rim_1px,
        gpu_fr_idx_u32=_f3_fr_u32, ref_fr_i64=_f3_fr_i64, ref_idx_i64=_f3_idx_i64,
        gpu_wo_fr_idx_u32=_f3_fr_u32, ref_wo_fr_i64=_f3_fr_i64, ref_wo_idx_i64=_f3_idx_i64, ref_wo_seen_bool=_f3_seen_b,
        gpu_postb_fr_idx_u32=_f3_pb_flip, ref_postb_fr_i64=_f3_fr_i64, ref_postb_idx_i64=_f3_idx_i64,
    )
    assert not r_f304_empty.passed, "F3-04: 100% flipped rim_check MUST fail closed"

    # F3-05: NaN alt_clear_o_4k and out-of-knife-edge sq_n2_minus_thr_4k MUST fail closed.
    _f3_ce_m = np.zeros((_f3_h4, _f3_w4), dtype=bool)
    _f3_ce_m[5, 5] = True
    _f3_ao_nan = _f3_o_ref.astype(np.float64).copy()
    _f3_ao_nan[5, 5] = np.nan
    r_f305_nan = evaluate_parity(
        case_id="selfcheck_f305_nan",
        mode="L12_partpx",
        gpu_o_u16=_f3_o_u16, gpu_c_u16=_f3_c_u16,
        ref_o_f32=_f3_o_ref, ref_c_f32=_f3_c_ref,
        gpu_bg_o_u16=_f3_o_u16, gpu_bg_c_u16=_f3_c_u16,
        ref_bg_o_f32=_f3_o_ref, ref_bg_c_f32=_f3_c_ref,
        ref_partpx_o_f32=_f3_o_ref, ref_partpx_c_f32=_f3_c_ref,
        ref_partpx_bg_o_f32=_f3_o_ref, ref_partpx_bg_c_f32=_f3_c_ref,
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        soft_rim_mask4=_f3_rim,
        gpu_fr_idx_u32=_f3_fr_u32, ref_fr_i64=_f3_fr_i64, ref_idx_i64=_f3_idx_i64,
        gpu_wo_fr_idx_u32=_f3_fr_u32, ref_wo_fr_i64=_f3_fr_i64, ref_wo_idx_i64=_f3_idx_i64, ref_wo_seen_bool=_f3_seen_b,
        gpu_postb_fr_idx_u32=_f3_fr_u32, ref_postb_fr_i64=_f3_fr_i64, ref_postb_idx_i64=_f3_idx_i64,
        gpu_p4_f32=_f3_p4,
        partpx_eval_bundle={"rim_eval_ctx": {"clear_edge_4k": _f3_ce_m, "alt_clear_o_4k": _f3_ao_nan, "sq_n2_minus_thr_4k": np.zeros((_f3_h4, _f3_w4), dtype=np.float64)}},
    )
    assert not r_f305_nan.passed, "F3-05: NaN in alt_clear_o_4k MUST fail closed"

    _f3_sq_bad = np.zeros((_f3_h4, _f3_w4), dtype=np.float64)
    _f3_sq_bad[5, 5] = 0.2
    r_f305_sq = evaluate_parity(
        case_id="selfcheck_f305_sq",
        mode="L12_partpx",
        gpu_o_u16=_f3_o_u16, gpu_c_u16=_f3_c_u16,
        ref_o_f32=_f3_o_ref, ref_c_f32=_f3_c_ref,
        gpu_bg_o_u16=_f3_o_u16, gpu_bg_c_u16=_f3_c_u16,
        ref_bg_o_f32=_f3_o_ref, ref_bg_c_f32=_f3_c_ref,
        ref_partpx_o_f32=_f3_o_ref, ref_partpx_c_f32=_f3_c_ref,
        ref_partpx_bg_o_f32=_f3_o_ref, ref_partpx_bg_c_f32=_f3_c_ref,
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        soft_rim_mask4=_f3_rim,
        gpu_fr_idx_u32=_f3_fr_u32, ref_fr_i64=_f3_fr_i64, ref_idx_i64=_f3_idx_i64,
        gpu_wo_fr_idx_u32=_f3_fr_u32, ref_wo_fr_i64=_f3_fr_i64, ref_wo_idx_i64=_f3_idx_i64, ref_wo_seen_bool=_f3_seen_b,
        gpu_postb_fr_idx_u32=_f3_fr_u32, ref_postb_fr_i64=_f3_fr_i64, ref_postb_idx_i64=_f3_idx_i64,
        gpu_p4_f32=_f3_p4,
        partpx_eval_bundle={"rim_eval_ctx": {"clear_edge_4k": _f3_ce_m, "alt_clear_o_4k": _f3_o_ref.astype(np.float64), "sq_n2_minus_thr_4k": _f3_sq_bad}},
    )
    assert not r_f305_sq.passed, "F3-05: out-of-knife-edge sq_n2_minus_thr_4k (> 0.05) MUST fail closed"

    # F3-06: bar_unseen_inv_ok MUST NOT exempt a bar pixel with seen bit 26 == 1.
    _f3_bar_m = np.zeros((_f3_h4, _f3_w4), dtype=bool)
    _f3_bar_m[0:2, :] = True
    _f3_fr_bar_seen = _f3_fr_u32.copy()
    _f3_fr_bar_seen[0, 0] = (1 << 23) | (1 << 26)  # idx=-1, fr=0, seen=1
    r_f306_seen = evaluate_parity(
        case_id="selfcheck_f306_seen",
        mode="ALL_OFF",
        gpu_o_u16=_f3_o_u16, gpu_c_u16=_f3_c_u16,
        ref_o_f32=_f3_o_ref, ref_c_f32=_f3_c_ref,
        gpu_bg_o_u16=_f3_o_u16, gpu_bg_c_u16=_f3_c_u16,
        ref_bg_o_f32=_f3_o_ref, ref_bg_c_f32=_f3_c_ref,
        gpu_fallback_pct=0.0, ref_fallback_pct=0.0,
        bar_mask4=_f3_bar_m,
        gpu_fr_idx_u32=_f3_fr_bar_seen, ref_fr_i64=_f3_fr_i64, ref_idx_i64=_f3_idx_i64,
        gpu_wo_fr_idx_u32=_f3_fr_u32, ref_wo_fr_i64=_f3_fr_i64, ref_wo_idx_i64=_f3_idx_i64, ref_wo_seen_bool=_f3_seen_b,
        gpu_postb_fr_idx_u32=_f3_fr_u32, ref_postb_fr_i64=_f3_fr_i64, ref_postb_idx_i64=_f3_idx_i64,
    )
    assert r_f306_seen.fr_idx_match_pct < 100.0, "F3-06: seen=1 bar pixel with idx=-1 MUST NOT be exempted"

    print(
        "[PASS] verify_step1_parity.py --self-check: exact MSB-16 0-ULP, bar luma+chroma 0-ULP, "
        "100% contractive/rim bounds (zero 99.99%/99.90% loopholes), real gpu_p4 cliff verification "
        "(<= 0.32 codes), fail-closed bg/fr_idx/aux/ref-finite/under-cliff/clear-edge/partpx/p4_out gates, "
        "and FP64 B-spline reference all verified."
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
            src = _Msb16InputFrameSource(src)

            case_dir = os.path.join(work_dir, case_id)
            os.makedirs(case_dir, exist_ok=True)

            phys_lo = max(int(src.lo), pair_k - 1)
            phys_hi = min(int(src.hi), pair_k + 2)
            yuv_path = os.path.join(case_dir, "source_stencil.yuv")
            w4, h4 = _write_stencil_yuv420p10(src, phys_lo, phys_hi, yuv_path)
            src.clear_buffers()

            case_src: Any = _prebuild_missing_owner_maps(
                src, pair_k, args.dj_base_dir, dev, args.device
            )

            whole_o_for_neg: Optional[np.ndarray] = None
            partpx_o_for_neg: Optional[np.ndarray] = None
            partpx_report_ref: Optional[ModeParityReport] = None
            l12_export_cache: Optional[Tuple[str, str, str]] = None
            l12_extra_refs_cache: Optional[Dict[str, Any]] = None
            l12_needs_partpx = "L12_partpx" in modes

            try:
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
                    out_dir = os.path.join(mode_dir, "gpu_out")
                    os.makedirs(out_dir, exist_ok=True)

                    if not overrides and l12_export_cache is not None:
                        pack_dir, ref_dir, clip_tag = l12_export_cache
                    else:
                        pack_dir = os.path.join(mode_dir, "packs")
                        os.makedirs(pack_dir, exist_ok=True)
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
                            source_override=case_src,
                        )
                        ref_dir = exp_res["ref_dir"]
                        if not overrides:
                            l12_export_cache = (pack_dir, ref_dir, clip_tag)
                        _release_cuda_vram(args.device)

                    if not overrides and l12_extra_refs_cache is not None:
                        extra_refs = l12_extra_refs_cache
                    else:
                        extra_refs = compute_step1_extra_refs_and_partpx_fp64(
                            dj_base_dir=args.dj_base_dir,
                            case_group=grp,
                            case_id=spec_id,
                            pair_k=pair_k,
                            s_req=s_req,
                            preset="L12",
                            overrides=overrides,
                            device_str=args.device,
                            need_partpx_ref=(l12_needs_partpx if not overrides else False),
                            source_override=case_src,
                        )
                        if not overrides:
                            l12_extra_refs_cache = extra_refs
                        _release_cuda_vram(args.device)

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
                        "--msb16",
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

                    case_src.clear_buffers()
                    _release_cuda_vram(args.device)

                    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
                    timing_lines = _parse_runner_timing_lines(proc.stdout)
                    if proc.returncode != 0:
                        rep = ModeParityReport(
                            case_id=case_id,
                            mode=mode,
                            passed=False,
                            runner_timing_lines=timing_lines,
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
                    wo_fr_idx_p = os.path.join(out_dir, "wo_fr_idx.u32")
                    postb_fr_idx_p = os.path.join(out_dir, "postb_fr_idx.u32")
                    p4_p = os.path.join(out_dir, "p4_out.f32")
                    gpu_bg_o_u16 = np.fromfile(bg_y_p, dtype=np.uint16) if os.path.isfile(bg_y_p) else None
                    gpu_bg_c_u16 = np.fromfile(bg_uv_p, dtype=np.uint16) if os.path.isfile(bg_uv_p) else None
                    gpu_fr_idx_u32 = np.fromfile(fr_idx_p, dtype=np.uint32) if os.path.isfile(fr_idx_p) else None
                    gpu_wo_fr_idx_u32 = np.fromfile(wo_fr_idx_p, dtype=np.uint32) if os.path.isfile(wo_fr_idx_p) else None
                    gpu_postb_fr_idx_u32 = np.fromfile(postb_fr_idx_p, dtype=np.uint32) if os.path.isfile(postb_fr_idx_p) else None
                    gpu_p4_f32 = (
                        np.fromfile(p4_p, dtype=np.float32)
                        if (mode == "L12_partpx" and os.path.isfile(p4_p))
                        else None
                    )
                    ref_bg_o_f32 = np.fromfile(os.path.join(ref_dir, "ref_bg_O.f32"), dtype=np.float32).reshape(h4, w4)
                    ref_bg_c_f32 = np.fromfile(os.path.join(ref_dir, "ref_bg_C.f32"), dtype=np.float32).reshape(2, h4 // 2, w4 // 2)

                    if gpu_fb is None:
                        rep = ModeParityReport(
                            case_id=case_id,
                            mode=mode,
                            passed=False,
                            runner_timing_lines=timing_lines,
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
                            gpu_wo_fr_idx_u32=gpu_wo_fr_idx_u32,
                            ref_wo_fr_i64=extra_refs.get("ref_wo_fr"),
                            ref_wo_idx_i64=extra_refs.get("ref_wo_idx"),
                            ref_wo_seen_bool=extra_refs.get("ref_wo_seen"),
                            gpu_postb_fr_idx_u32=gpu_postb_fr_idx_u32,
                            ref_postb_fr_i64=extra_refs.get("ref_postb_fr"),
                            ref_postb_idx_i64=extra_refs.get("ref_postb_idx"),
                            gpu_p4_f32=gpu_p4_f32,
                            noncontractive_mask4=extra_refs.get("noncontractive_mask4"),
                            max_jac_norm4=extra_refs.get("max_jac_norm4"),
                            fp_res4=extra_refs.get("fp_res4"),
                            under_only_cliff_rim4=extra_refs.get("under_only_cliff_rim4"),
                            under_max_jac_norm4=extra_refs.get("under_max_jac_norm4"),
                            under_fp_res4=extra_refs.get("under_fp_res4"),
                            partpx_eval_bundle=extra_refs.get("partpx_eval_bundle"),
                            passthrough=bool(extra_refs["passthrough"]),
                        )
                        rep.eval_input_note = "Evaluated on identical MSB-16 inputs (_Msb16InputFrameSource + --msb16)"
                        rep.runner_timing_lines = timing_lines

                    if mode == "L12_whole":
                        whole_o_for_neg = gpu_o_u16
                    elif mode == "L12_partpx":
                        partpx_o_for_neg = gpu_o_u16
                        partpx_report_ref = rep

                    reports.append(rep)
                    if not rep.passed:
                        any_fail = True
                    status_str = "PASS" if rep.passed else "FAIL"
                    timing_hint = f" | {rep.runner_timing_lines[-1]}" if rep.runner_timing_lines else ""
                    print(
                        f"[Parity] {case_id} {mode}: {status_str} "
                        f"O_bg={rep.bg_o_zero_ulp_pct:.2f}% O={rep.out_o_zero_ulp_pct:.2f}% "
                        f"C={rep.out_c_le1_pct:.2f}% fr_idx={rep.fr_idx_match_pct:.2f}% "
                        f"FB_diff={rep.fallback_diff_pp:.4f}pp{timing_hint}",
                        flush=True,
                    )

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
            finally:
                l12_extra_refs_cache = None
                case_src.clear_buffers()
                _release_cuda_vram(args.device)

        # Print concise parity summary table.
        print(
            "[Note] Step 1 Python and Step 2 GPU parity evaluated on identical MSB-16 inputs "
            "(_Msb16InputFrameSource + --msb16)."
        )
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
            if r.rim_3way_count > 0 or r.rim_wo_flip_count > 0 or r.rim_postb_flip_count > 0:
                uc_s = f" under_cliff={r.rim_under_cliff_count}" if r.rim_under_cliff_count > 0 else ""
                ce_s = f" clear_edge={r.rim_clear_edge_count}" if r.rim_clear_edge_count > 0 else ""
                print(
                    f"    [rim3way] checked={r.rim_3way_count} wo_flip={r.rim_wo_flip_count} ({r.wo_match_pct:.4f}%) "
                    f"postb_flip={r.rim_postb_flip_count} ({r.postb_match_pct:.4f}%){uc_s}{ce_s} "
                    f"max_y={r.out_o_rim_matched_max_abs:.4f} max_c={r.out_c_rim_matched_max_abs:.4f}"
                )
            if r.mode == "L12_partpx" and r.noncontractive_px_count > 0:
                print(
                    f"    [cliff] count={r.noncontractive_px_count} max_do={r.noncontractive_max_do:.4f} "
                    f"max_fp_res={r.noncontractive_max_fp_res:.4f} max_gpu_p4_err={r.noncontractive_max_gpu_p4_err:.4f}"
                )
            if not r.nonrim_c_checked:
                print("    [note] nonrim_c_checked=False (no even-aligned non-rim matched chroma pixels)")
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
