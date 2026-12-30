"""metrics_td.py: Part 3 — Measuring, Eye First (contact sheets, 10-shown-picture rows, derived metrics).

Implements:
  1. Contact sheet generator (`<= 1800 px` wide):
       - Columns strictly: `spoiled / OFF / CORE / plain sharpening (matched strength) / original`
       - Enlarged crops at: `skin`, `hair`, `cloth`, `lettering`, `edge of a moving thing`, `plain wall`
       - PLUS WORST places chosen by an explicit rule written right on the sheet (`WORST_PLACE_RULE_TEXT`).
  2. 10-shown-picture row sheet & steadiness/sharpness-pulse metric (Change #13, 2026-12-29 13:15):
       - Supports ten SHOWN pictures mixing film frames (`is_film_frame=True`) and drawn de-judder
         pictures (`is_film_frame=False`), tracking the thing across all 10 shown pictures and
         verifying detail stays on its thing and sharpness does not pulse between film & drawn frames.
  3. Zero-magic-constant derived metrics:
       - Plain sharpening of the EXACT same high-frequency strength as CORE (`plain_sharpen_matched_strength`)
       - Real vs Invented detail share (exact L1 partition of unity `|a_real| + |a_invented| == |a|`)
       - Grain kept (aim 90-95%, measured cleanly against present frame's own pre-separated input grain)
       - Flicker (temporal steadiness across 10-frame rows)
       - Harm at edges and covered places (moving-thing edge & occlusion error + harm delta vs spoiled)
       - Colour apart (separate U and V metrics, NEVER folded into luma).
"""
from __future__ import annotations

import csv
import json
import math
import os
import textwrap
from typing import Any, Dict, List, Optional, Sequence, Tuple

import cv2
import numpy as np
import torch
import torch.nn.functional as Fn

from metrics import yuv_to_bgr8
from td.contracts_td import ShownPictureSample
from td.t3_weights import K_SIGMA_BASE, K_SIGMA_FINE, band_from_base_taps

# Sheet layout constants (strictly <= 1800 px wide matching dj-base)
TD_SHEET_MAX_W: int = 1800
TD_PANEL_W: int = 350
TD_GAP: int = 8
TD_SHEET_W: int = 5 * TD_PANEL_W + 6 * TD_GAP  # 1798 px <= 1800 px

ROW10_TILE_W: int = 172
ROW10_GAP: int = 6
ROW10_SHEET_W: int = 10 * ROW10_TILE_W + 11 * ROW10_GAP  # 1786 px <= 1800 px

BAND_PANEL_W: int = 584
BAND_GAP: int = 10
BAND_SHEET_W: int = 3 * BAND_PANEL_W + 4 * BAND_GAP  # 1792 px <= 1800 px

# Motion-error shift grid (4K pixels) for Entry #19 tolerance curves
MOTION_ERROR_SHIFT_PX: Tuple[float, ...] = (0.1, 0.25, 0.5, 1.0, 2.0)

# Prepared debander comparison status (Entry #19: NOT run yet while after=deband slot is empty)
DEBANDER_PREPARED_STATUS: str = "prepared (after=deband empty — not run yet)"

# Entry #23 contact-sheet colour stamp when chroma is left 0.0 ULP untouched
COLOUR_NOT_PROCESSED_TEXT: str = "colour not processed"

# Entry #38 prepared pulse comparison status (NOT run yet while pulse=product slot is empty)
PULSE_PREPARED_STATUS: str = "prepared (pulse=product empty — not run yet)"

# Explicit deterministic worst-place selection rule written verbatim on every contact sheet
WORST_PLACE_RULE_TEXT: str = (
    "WORST RULE: argmax over non-overlapping 32x32 tiles inside active margin of mean |CORE - original| "
    "(fallback: |CORE - spoiled| if no original); top-2 distinct worst tiles enlarged 2x."
)

# Strictly numerical singularity guard (Rule 1: never a physical threshold)
_EPS_NUM: float = 1e-9

# Detail-wipe ratio floor derived from fp32 rounding dust at 10-bit peak:
# 1-2 fp32 ULPs at 10-bit (~2^-13 ≈ 1.22e-4), i.e. > 99.99% detail energy collapse (|jump| >= 199.96%).
_WIPE_RATIO_FLOOR: float = 1e-4


def _separable_gaussian_2d(plane: torch.Tensor, sigma: float) -> torch.Tensor:
    """Exact U2 `BandFromBase` separable Gaussian blur (used strictly for frequency-band measurement)."""
    taps = band_from_base_taps(sigma)
    r = len(taps) // 2
    k1 = torch.tensor(taps, dtype=plane.dtype, device=plane.device)
    x = plane[None, None]
    x = Fn.conv2d(Fn.pad(x, (r, r, 0, 0), mode="replicate"), k1[None, None, None, :])
    x = Fn.conv2d(Fn.pad(x, (0, 0, r, r), mode="replicate"), k1[None, None, :, None])
    return x[0, 0]


def _highpass_fine(plane: torch.Tensor) -> torch.Tensor:
    """Fine high-pass band `I - G(kSigmaFine)` (`kSigmaFine = 1.0` from BandFromBase.h).

    Evaluated in float64 before casting back to float32 so flat DC planes (e.g. 512.0)
    do not leave ~1 fp32 ULP (6.1e-5) of cancellation dust.
    """
    p = plane.to(dtype=torch.float64)
    return (p - _separable_gaussian_2d(p, K_SIGMA_FINE)).to(dtype=torch.float32)


def _detail_band(plane: torch.Tensor) -> torch.Tensor:
    """Full detail band `I - G(kSigmaBase)` (`M + H`, `kSigmaBase = 2.5` from BandFromBase.h)."""
    p = plane.float()
    return p - _separable_gaussian_2d(p, K_SIGMA_BASE)


def split_luma_bands_lmh(plane: torch.Tensor) -> Dict[str, torch.Tensor]:
    """Exact U2 `BandFromBase.h` 3-band luma split (`K_SIGMA_FINE = 1.0`, `K_SIGMA_BASE = 2.5`):
      - `L = G(2.5)(p)`
      - `M = G(1.0)(p) - G(2.5)(p)`
      - `H = p - G(1.0)(p)`
    Guarantees `L + M + H == p` identically.
    """
    p = plane.float()
    g_fine = _separable_gaussian_2d(p, K_SIGMA_FINE)
    g_base = _separable_gaussian_2d(p, K_SIGMA_BASE)
    return {
        "L": g_base,
        "M": g_fine - g_base,
        "H": p - g_fine,
    }


def _pearson_corr(a: torch.Tensor, b: torch.Tensor) -> float:
    af = a.float().reshape(-1)
    bf = b.float().reshape(-1)
    if af.numel() < 2:
        return 0.0
    am = af - af.mean()
    bm = bf - bf.mean()
    denom = float(torch.sqrt((am * am).sum() * (bm * bm).sum()))
    if denom <= _EPS_NUM:
        return 0.0
    return float((am * bm).sum() / denom)


# ==============================================================================
# Plain Sharpening of the Exact Same Strength as CORE (Zero Magic Constants)
# ==============================================================================
def plain_sharpen_matched_strength(
    spoiled_y: torch.Tensor,
    core_y: torch.Tensor,
    *,
    peak_code: float = 1023.0,
) -> Tuple[torch.Tensor, float]:
    """Compute unsharp-mask plain sharpening matched analytically to CORE's high-frequency RMS strength.

    M5: Because fine Gaussian high-pass `HP(x) = x - G(sigma)(x)` is NOT idempotent (`HP(HP(x)) != HP(x)`):
      `HP(sp + alpha * h_sp) = h_sp + alpha * h2` where `h_sp = HP(sp)` and `h2 = HP(h_sp)`.
    Solves the exact quadratic `||h_sp + alpha * h2||^2 = ||h_co||^2`:
      `a * alpha^2 + 2 * b * alpha + c = 0`, taking the non-negative root `alpha >= 0.0` so
      `rms(HP(plain))` matches `rms(HP(core))` accurately with zero arbitrary constants!
    """
    sp = spoiled_y.float()
    co = core_y.float()
    h_sp = _highpass_fine(sp)
    h_co = _highpass_fine(co)
    rms_sp = float(torch.sqrt((h_sp * h_sp).mean()))
    rms_co = float(torch.sqrt((h_co * h_co).mean()))
    if rms_sp <= _EPS_NUM or rms_co <= rms_sp:
        return sp.clone(), 0.0
    h2 = _highpass_fine(h_sp)
    a_q = float((h2 * h2).mean())
    b_q = float((h_sp * h2).mean())
    c_q = float((h_sp * h_sp).mean()) - float((h_co * h_co).mean())
    if a_q > _EPS_NUM:
        disc = max(0.0, b_q * b_q - a_q * c_q)
        alpha = (-b_q + math.sqrt(disc)) / a_q
    elif b_q > _EPS_NUM:
        alpha = -c_q / (2.0 * b_q)
    else:
        alpha = (rms_co / rms_sp) - 1.0
    alpha = max(0.0, float(alpha))
    sharp = (sp + alpha * h_sp).clamp(0.0, float(peak_code))
    return sharp, float(alpha)


# ==============================================================================
# Metric 1: Real vs Invented Detail Share (Exact Partition of Unity & Per-Band H/M/L)
# ==============================================================================
def _debias_retained_own_grain(
    cand_y: torch.Tensor,
    spoiled_y: torch.Tensor,
    mask: Optional[torch.Tensor],
    own_grain_y: Optional[torch.Tensor],
    spoiled_clean_y: Optional[torch.Tensor],
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Remove retained own-grain projection (beta in [0, 1]) before band scoring (MUST-FIX #5 / L2).

    Note (L2): When `mask` is supplied, the OLS projection scalar `beta` is estimated strictly
    within `mask` and clamped to `[0, 1]` so noise amplification (`beta_raw > 1`) stays attributed
    to invented detail, while full own-grain retention (`beta == 1`) is cleanly removed before
    scoring real vs invented structure.
    """
    if own_grain_y is not None:
        g = own_grain_y.float()
        sp_clean = spoiled_clean_y.float() if spoiled_clean_y is not None else (spoiled_y.float() - g)
        cand_f = cand_y.float()
        if torch.equal(cand_f, spoiled_y.float()):
            return sp_clean, sp_clean
        if mask is not None:
            mk_g = mask.to(device=g.device, dtype=torch.bool)
            g_m = g[mk_g]
            r_m = (cand_f - sp_clean)[mk_g]
        else:
            g_m = g.reshape(-1)
            r_m = (cand_f - sp_clean).reshape(-1)
        g_e = float((g_m * g_m).sum())
        if g_e > _EPS_NUM:
            beta_raw = float((r_m * g_m).sum()) / g_e
            beta = max(0.0, min(1.0, beta_raw))
        else:
            beta = 0.0
        return cand_f - beta * g, sp_clean
    cand_eval = cand_y.float()
    sp_eval = spoiled_clean_y.float() if spoiled_clean_y is not None else spoiled_y.float()
    if torch.equal(cand_eval, spoiled_y.float()):
        return sp_eval, sp_eval
    return cand_eval, sp_eval


def _score_band_real_vs_invented(
    d_cand: torch.Tensor,
    d_sp: torch.Tensor,
    d_orig: torch.Tensor,
    mask: Optional[torch.Tensor] = None,
    *,
    include_band_mae: bool = False,
) -> Dict[str, float]:
    m = d_orig - d_sp
    a = d_cand - d_sp
    e_cand = (d_cand - d_orig).abs()
    e_sp = (d_sp - d_orig).abs()

    if mask is not None:
        mk = mask.to(device=m.device, dtype=torch.bool)
        if not bool(mk.any()):
            out0 = {
                "real_recovered_share": 0.0,
                "real_share_of_added": 0.0,
                "invented_share_of_added": 0.0,
                "real_energy_share_of_missing": 0.0,
                "invented_energy_share_of_added": 0.0,
                "detail_corr": 0.0,
                "missing_detail_rms": 0.0,
                "added_detail_rms": 0.0,
            }
            if include_band_mae:
                out0["band_mae_cand"] = 0.0
                out0["band_mae_spoiled"] = 0.0
                out0["net_mae_gain_vs_spoiled"] = 0.0
            return out0
        m = m[mk]
        a = a[mk]
        e_cand = e_cand[mk]
        e_sp = e_sp[mk]
    else:
        m = m.reshape(-1)
        a = a.reshape(-1)
        e_cand = e_cand.reshape(-1)
        e_sp = e_sp.reshape(-1)

    sign_m = torch.sign(m)
    abs_m = m.abs()
    proj = (a * sign_m).clamp(min=0.0)
    proj = torch.minimum(proj, abs_m)
    a_real = sign_m * proj
    a_inv = a - a_real

    sum_m_l1 = float(abs_m.sum())
    sum_a_l1 = float(a.abs().sum())
    sum_real_l1 = float(a_real.abs().sum())
    sum_inv_l1 = float(a_inv.abs().sum())

    sum_m_l2 = float((m * m).sum())
    sum_a_l2 = float((a * a).sum())
    sum_real_l2 = float((a_real * a_real).sum())
    sum_inv_l2 = float((a_inv * a_inv).sum())

    real_rec = (sum_real_l1 / sum_m_l1) if sum_m_l1 > _EPS_NUM else 0.0
    real_of_added = (sum_real_l1 / sum_a_l1) if sum_a_l1 > _EPS_NUM else 0.0
    inv_of_added = (sum_inv_l1 / sum_a_l1) if sum_a_l1 > _EPS_NUM else 0.0
    real_e_rec = (sum_real_l2 / sum_m_l2) if sum_m_l2 > _EPS_NUM else 0.0
    inv_e_added = (sum_inv_l2 / sum_a_l2) if sum_a_l2 > _EPS_NUM else 0.0

    res = {
        "real_recovered_share": round(real_rec, 6),
        "real_share_of_added": round(real_of_added, 6),
        "invented_share_of_added": round(inv_of_added, 6),
        "real_energy_share_of_missing": round(real_e_rec, 6),
        "invented_energy_share_of_added": round(inv_e_added, 6),
        "detail_corr": round(_pearson_corr(a, m), 6),
        "missing_detail_rms": round(math.sqrt(sum_m_l2 / max(1, m.numel())), 4),
        "added_detail_rms": round(math.sqrt(sum_a_l2 / max(1, a.numel())), 4),
    }
    if include_band_mae:
        mae_c = float(e_cand.mean())
        mae_s = float(e_sp.mean())
        res["band_mae_cand"] = round(mae_c, 6)
        res["band_mae_spoiled"] = round(mae_s, 6)
        res["net_mae_gain_vs_spoiled"] = round(mae_s - mae_c, 6)
    return res


def measure_real_vs_invented_detail(
    cand_y: torch.Tensor,
    spoiled_y: torch.Tensor,
    orig_y: torch.Tensor,
    mask: Optional[torch.Tensor] = None,
    *,
    own_grain_y: Optional[torch.Tensor] = None,
    spoiled_clean_y: Optional[torch.Tensor] = None,
) -> Dict[str, float]:
    """Decompose added clean detail `a = D(cand_clean) - D(spoiled_clean)` against missing real detail
    `m = D(orig) - D(spoiled_clean)` (MUST-FIX #5: zero grain-destruction bias!).

    When `own_grain_y` is provided (scoring a full grainy film frame against grain-free `orig_y`):
      - Estimates retained own-grain share `beta = clamp(<cand - spoiled_clean, own_grain> / ||own_grain||^2, 0, 1)`
      - Subtracts ONLY retained own grain (`cand_clean = cand - beta * own_grain`) before band scoring.
      - Guarantees a grain-stripping denoiser (`cand = spoiled_clean`, `beta = 0`) gets `a = 0` -> ZERO false
        real-detail recovery credit, while grain amplification (`beta_raw > 1`, e.g. plain sharpening of grain)
        stays in `a` as INVENTED detail!

    Exact pointwise partition of unity (`|a_real| + |a_invented| == |a|` everywhere):
      - `a_real = sign(m) * clamp(a * sign(m), 0, |m|)` (portion moving toward original without overshooting)
      - `a_invented = a - a_real` (overshoot, ringing, wrong-sign sharpening, or noise/grain amplification)
    """
    orig_f = orig_y.float()
    cand_eval, sp_eval = _debias_retained_own_grain(cand_y, spoiled_y, mask, own_grain_y, spoiled_clean_y)
    return _score_band_real_vs_invented(
        _detail_band(cand_eval),
        _detail_band(sp_eval),
        _detail_band(orig_f),
        mask=mask,
        include_band_mae=False,
    )


def measure_real_vs_invented_per_band(
    cand_y: torch.Tensor,
    spoiled_y: torch.Tensor,
    orig_y: torch.Tensor,
    mask: Optional[torch.Tensor] = None,
    *,
    own_grain_y: Optional[torch.Tensor] = None,
    spoiled_clean_y: Optional[torch.Tensor] = None,
) -> Dict[str, Dict[str, float]]:
    """Measure real vs invented detail strictly per U2 band (`H`, `M`, `L`) PLUS `total` (Entry #19).

    Removes retained own grain first when `own_grain_y` is provided (exact MUST-FIX #5 debiasing).
    """
    orig_f = orig_y.float()
    cand_eval, sp_eval = _debias_retained_own_grain(cand_y, spoiled_y, mask, own_grain_y, spoiled_clean_y)

    b_orig = split_luma_bands_lmh(orig_f)
    b_sp = split_luma_bands_lmh(sp_eval)
    b_cand = split_luma_bands_lmh(cand_eval)

    out: Dict[str, Dict[str, float]] = {}
    for b_name in ("H", "M", "L"):
        out[b_name] = _score_band_real_vs_invented(
            b_cand[b_name],
            b_sp[b_name],
            b_orig[b_name],
            mask=mask,
            include_band_mae=True,
        )
    out["total"] = _score_band_real_vs_invented(
        _detail_band(cand_eval),
        _detail_band(sp_eval),
        _detail_band(orig_f),
        mask=mask,
        include_band_mae=True,
    )
    return out


# ==============================================================================
# Metric 2: Grain Kept (Aim 90-95%, Against Present Frame's Own Pre-Separated Grain)
# ==============================================================================
def measure_grain_kept(
    cand_y: torch.Tensor,
    clean_ref_y: torch.Tensor,
    own_grain_y: torch.Tensor,
    mask: Optional[torch.Tensor] = None,
) -> Dict[str, float]:
    """Measure retention of present frame's own pre-separated grain (aim 90-95%).

    Uses strictly the pre-separated `own_grain_y` and `clean_ref_y` (zero grain separation computed here).
    """
    r = cand_y.float() - clean_ref_y.float()
    g = own_grain_y.float()
    if mask is not None:
        mk = mask.to(device=r.device, dtype=torch.bool)
        r = r[mk]
        g = g[mk]
    else:
        r = r.reshape(-1)
        g = g.reshape(-1)

    g_e = float((g * g).sum())
    r_e = float((r * r).sum())
    if g_e <= _EPS_NUM:
        return {
            "grain_proj_pct": 100.0,
            "grain_rms_pct": 100.0,
            "grain_corr": 1.0,
            "own_grain_rms": 0.0,
            "out_grain_rms": round(math.sqrt(r_e / max(1, r.numel())), 4),
        }

    proj_pct = 100.0 * float((r * g).sum()) / g_e
    rms_pct = 100.0 * math.sqrt(r_e / g_e)
    return {
        "grain_proj_pct": round(proj_pct, 3),
        "grain_rms_pct": round(rms_pct, 3),
        "grain_corr": round(_pearson_corr(r, g), 6),
        "own_grain_rms": round(math.sqrt(g_e / max(1, g.numel())), 4),
        "out_grain_rms": round(math.sqrt(r_e / max(1, r.numel())), 4),
    }


# ==============================================================================
# Metric 3: Flicker & 10-Shown-Picture Row Steadiness / Sharpness Pulse (Change #13)
# ==============================================================================
def _extract_integer_tracked_patch(
    plane: torch.Tensor,
    crop_box: Tuple[int, int, int, int],
    offset_xy: Tuple[float, float],
) -> torch.Tensor:
    """Extract untouched raw-pixel `(ch, cw)` patch shifted to nearest integer pixel along the tracked thing.

    Avoids introducing measurement-induced bicubic softening at half-pixel offsets when measuring
    sharpness energy (`hf_rms`) of film vs drawn pictures.
    """
    H4, W4 = plane.shape[-2:]
    x0, y0, cw, ch = crop_box
    ix = int(round(float(x0) + float(offset_xy[0])))
    iy = int(round(float(y0) + float(offset_xy[1])))
    ix = max(0, min(max(0, W4 - cw), ix))
    iy = max(0, min(max(0, H4 - ch), iy))
    return plane.float()[iy : iy + ch, ix : ix + cw]


def _extract_tracked_patch(
    plane: torch.Tensor,
    crop_box: Tuple[int, int, int, int],
    offset_xy: Tuple[float, float],
) -> torch.Tensor:
    """Sub-pixel extract `(ch, cw)` patch shifted by `offset_xy=(dx, dy)` along the tracked thing.

    Evaluated in float64 before casting back to float32 so non-power-of-2 `2.0 / W4`
    bicubic grid sampling on flat DC planes does not inject ~4 fp32 ULPs (~2.4e-4) of dust.
    """
    H4, W4 = plane.shape[-2:]
    x0, y0, cw, ch = crop_box
    dx, dy = float(offset_xy[0]), float(offset_xy[1])
    xs = torch.arange(cw, device=plane.device, dtype=torch.float64) + float(x0) + dx
    ys = torch.arange(ch, device=plane.device, dtype=torch.float64) + float(y0) + dy
    yy, xx = torch.meshgrid(ys, xs, indexing="ij")
    gx = (xx + 0.5) * (2.0 / float(W4)) - 1.0
    gy = (yy + 0.5) * (2.0 / float(H4)) - 1.0
    grid = torch.stack([gx, gy], dim=-1)[None]
    return Fn.grid_sample(
        plane.to(dtype=torch.float64)[None, None], grid, mode="bicubic", padding_mode="border", align_corners=False
    )[0, 0].to(dtype=torch.float32)


def measure_temporal_flicker(
    cand_frames_y: Sequence[torch.Tensor],
    orig_frames_y: Optional[Sequence[torch.Tensor]] = None,
    offsets: Optional[Sequence[Tuple[float, float]]] = None,
    *,
    already_band_filtered: bool = False,
    source_bits: int = 10,
) -> Dict[str, float]:
    """Measure temporal steadiness across a frame sequence (e.g. 10-frame row).

    M4: Transient tile thresholds scale cleanly with `source_bits` relative to 10-bit codes
    (`depth_scale = ((1 << source_bits) - 1) / 1023.0`).
    """
    n = len(cand_frames_y)
    if n < 2:
        return {
            "n_frames": float(n),
            "first_diff_mean": 0.0,
            "second_diff_mean": 0.0,
            "worst_1pct_tile_jump": 0.0,
            "comes_and_goes_tiles": 0.0,
        }

    H4, W4 = cand_frames_y[0].shape[-2:]
    seq_e: List[torch.Tensor] = []
    for i in range(n):
        c = cand_frames_y[i].float()
        if orig_frames_y is not None:
            e = c - orig_frames_y[i].float()
        elif already_band_filtered:
            e = c
        else:
            e = _highpass_fine(c)
        if offsets is not None and (offsets[i][0] != 0.0 or offsets[i][1] != 0.0):
            e = _extract_tracked_patch(e, (0, 0, W4, H4), offsets[i])
        seq_e.append(e)

    stack = torch.stack(seq_e, dim=0)  # (N, H4, W4)
    d1 = (stack[1:] - stack[:-1]).abs()
    first_diff_mean = float(d1.mean())
    if n >= 3:
        d2 = (stack[2:] - 2.0 * stack[1:-1] + stack[:-2]).abs()
        second_diff_mean = float(d2.mean())
    else:
        second_diff_mean = 0.0

    # 32x32 tile jump & comes-and-goes tiles (10-bit code units, matching dj-base/metrics.py)
    tile = min(32, H4, W4)
    th, tw = max(1, H4 // tile), max(1, W4 // tile)
    T = (
        stack[:, : th * tile, : tw * tile]
        .reshape(n, th, tile, tw, tile)
        .mean(dim=(2, 4))
    )
    J = (T[1:] - T[:-1]).abs()
    flat_j = torch.sort(J.reshape(-1), descending=True).values
    w1 = float(flat_j[: max(1, flat_j.numel() // 100)].mean())

    comes_goes = 0.0
    if n >= 3:
        m = T.abs()
        nb = torch.maximum(m[:-2], m[2:])
        big = m[1:-1]
        # Exact dj-base/metrics.py contract (8-bit 10 / 4 codes scaled cleanly to source_bits; M4)
        ds = float((1 << int(source_bits)) - 1) / 1023.0
        fl = (big > 40.0 * ds) & (nb < 16.0 * ds)
        comes_goes = float(fl.float().sum()) / float(max(1, n - 2))

    return {
        "n_frames": float(n),
        "first_diff_mean": round(first_diff_mean, 4),
        "second_diff_mean": round(second_diff_mean, 4),
        "worst_1pct_tile_jump": round(w1, 4),
        "comes_and_goes_tiles": round(comes_goes, 4),
    }


def measure_temporal_flicker_per_band(
    cand_frames_y: Sequence[torch.Tensor],
    orig_frames_y: Optional[Sequence[torch.Tensor]] = None,
    offsets: Optional[Sequence[Tuple[float, float]]] = None,
    *,
    source_bits: int = 10,
) -> Dict[str, Dict[str, float]]:
    """Measure temporal flicker strictly per U2 band (`H`, `M`, `L`) PLUS `total` (Entry #19)."""
    cand_split = [split_luma_bands_lmh(f) for f in cand_frames_y]
    orig_split = [split_luma_bands_lmh(f) for f in orig_frames_y] if orig_frames_y is not None else None
    out: Dict[str, Dict[str, float]] = {}
    for b_name in ("H", "M", "L"):
        c_b = [d[b_name] for d in cand_split]
        o_b = [d[b_name] for d in orig_split] if orig_split is not None else None
        out[b_name] = measure_temporal_flicker(
            c_b,
            o_b,
            offsets=offsets,
            already_band_filtered=(o_b is None),
            source_bits=source_bits,
        )
    out["total"] = measure_temporal_flicker(cand_frames_y, orig_frames_y, offsets=offsets, source_bits=source_bits)
    return out


def measure_shown_row_steadiness(
    shown_row: Sequence[ShownPictureSample],
    crop_box: Tuple[int, int, int, int],
    ref_row: Optional[Sequence[ShownPictureSample]] = None,
    *,
    source_bits: int = 10,
) -> Dict[str, Any]:
    """Measure Change #13 (2026-12-29 13:15) steadiness over ten SHOWN pictures (film + drawn interleaved).

    Checks BOTH:
      1. Detail stays on its thing across all shown pictures (tracked-patch HF correlation & drift RMS).
      2. Sharpness does not pulse between film frames (`is_film_frame=True`) and drawn in-between
         pictures (`is_film_frame=False`).
    M6: Uses consistent sub-pixel alignment (`_extract_tracked_patch`) for ALL measurements.
    H4: Reports `"undefined (flat film)"` when `mean_hf_film <= eps`, `"N/A (0 drawn)"` when 0 drawn,
        and sign-free adjacent-pair deviations `pair_hf_dev_rms_pct` / `pair_hf_dev_mae_pct` so
        alternating `+30%/-30%` drawn frames never cancel to `0%`.
    """
    n = len(shown_row)
    if n < 2:
        raise ValueError(f"measure_shown_row_steadiness requires >= 2 shown pictures, got {n}")

    patches: List[torch.Tensor] = []
    hp_patches: List[torch.Tensor] = []
    hf_rms: List[float] = []
    is_film: List[bool] = []
    ref_patches: Optional[List[torch.Tensor]] = [] if ref_row is not None else None

    for i, s in enumerate(shown_row):
        # M6: Consistent sub-pixel tracked patch for BOTH detail correlation/drift AND HF RMS
        p = _extract_tracked_patch(s.luma, crop_box, s.thing_offset_xy)
        hp = _highpass_fine(p)
        patches.append(p)
        hp_patches.append(hp)
        hf_rms.append(float(torch.sqrt((hp * hp).mean())))
        is_film.append(bool(s.is_film_frame))
        if ref_patches is not None and ref_row is not None:
            ref_patches.append(_extract_tracked_patch(ref_row[i].luma, crop_box, ref_row[i].thing_offset_xy))

    # 1. Detail stays on its thing across consecutive shown pictures
    consec_corrs = [_pearson_corr(hp_patches[i], hp_patches[i + 1]) for i in range(n - 1)]
    consec_drifts = [
        float(torch.sqrt(((hp_patches[i + 1] - hp_patches[i]) ** 2).mean())) for i in range(n - 1)
    ]

    # 2. Sharpness pulse between film frames and drawn pictures (Entry #13 / H4)
    film_hf = [e for e, f in zip(hf_rms, is_film) if f]
    drawn_hf = [e for e, f in zip(hf_rms, is_film) if not f]
    mean_hf_all = sum(hf_rms) / len(hf_rms)

    mean_hf_film_val: Optional[float] = (sum(film_hf) / len(film_hf)) if film_hf else None
    mean_hf_drawn_val: Optional[float] = (sum(drawn_hf) / len(drawn_hf)) if drawn_hf else None
    abs_hf_delta_val: Optional[float] = (
        round(abs(mean_hf_drawn_val - mean_hf_film_val), 4)
        if (mean_hf_film_val is not None and mean_hf_drawn_val is not None)
        else None
    )

    pair_devs: List[float] = []
    if len(drawn_hf) == 0:
        pulse_status = "N/A (0 drawn)"
        pulse_ratio_out: Optional[float] = None
        pulse_pct_out: Optional[float] = None
        pair_rms_out: Optional[float] = None
        pair_mae_out: Optional[float] = None
    elif len(film_hf) == 0:
        pulse_status = "N/A (0 film)"
        pulse_ratio_out = None
        pulse_pct_out = None
        pair_rms_out = None
        pair_mae_out = None
    else:
        assert mean_hf_film_val is not None and mean_hf_drawn_val is not None
        if mean_hf_film_val <= _EPS_NUM:
            pulse_status = "undefined (flat film)"
            pulse_ratio_out = None
            pulse_pct_out = None
            pair_rms_out = None
            pair_mae_out = None
        else:
            pulse_status = "measured"
            pulse_ratio_out = round(mean_hf_drawn_val / mean_hf_film_val, 6)
            pulse_pct_out = round(100.0 * abs(mean_hf_drawn_val - mean_hf_film_val) / mean_hf_film_val, 3)
            for i in range(n - 1):
                if is_film[i] != is_film[i + 1]:
                    denom = max(0.5 * (hf_rms[i + 1] + hf_rms[i]), _EPS_NUM)
                    pair_devs.append(100.0 * abs(hf_rms[i + 1] - hf_rms[i]) / denom)
            pair_rms_out = (
                round(math.sqrt(sum(d * d for d in pair_devs) / len(pair_devs)), 4) if pair_devs else 0.0
            )
            pair_mae_out = round(sum(pair_devs) / len(pair_devs), 4) if pair_devs else 0.0

    # Specifically measure jump across film <-> drawn boundary transitions
    trans_jumps = [
        abs(hf_rms[i + 1] - hf_rms[i])
        for i in range(n - 1)
        if is_film[i] != is_film[i + 1]
    ]
    alt_jump_pct = (
        (100.0 * (sum(trans_jumps) / len(trans_jumps)) / max(mean_hf_all, _EPS_NUM))
        if trans_jumps
        else 0.0
    )

    flicker = measure_temporal_flicker(patches, ref_patches, source_bits=source_bits)

    return {
        "n_shown": n,
        "n_film": len(film_hf),
        "n_drawn": len(drawn_hf),
        "pulse_status": pulse_status,
        "mean_detail_corr": round(sum(consec_corrs) / len(consec_corrs), 6),
        "min_detail_corr": round(min(consec_corrs), 6),
        "detail_drift_rms": round(sum(consec_drifts) / len(consec_drifts), 4),
        "mean_hf_film": round(mean_hf_film_val, 4) if mean_hf_film_val is not None else None,
        "mean_hf_drawn": round(mean_hf_drawn_val, 4) if mean_hf_drawn_val is not None else None,
        "abs_hf_delta_drawn_vs_film": abs_hf_delta_val,
        "sharpness_pulse_ratio": pulse_ratio_out,
        "sharpness_pulse_pct": pulse_pct_out,
        "pair_hf_dev_rms_pct": pair_rms_out,
        "pair_hf_dev_mae_pct": pair_mae_out,
        "alternating_hf_jump_pct": round(alt_jump_pct, 3),
        "hf_rms_per_shown": [round(v, 4) for v in hf_rms],
        "flicker": flicker,
    }


# ==============================================================================
# Metric 4: Harm at Edges and Covered Places
# ==============================================================================
def _region_error_stats(
    cand: torch.Tensor,
    spoiled: torch.Tensor,
    orig: torch.Tensor,
    mask: torch.Tensor,
) -> Dict[str, float]:
    mk = mask.to(device=cand.device, dtype=torch.bool)
    n_px = int(mk.sum())
    if n_px == 0:
        return {"pixels": 0.0, "mae": 0.0, "rmse": 0.0, "worst_1pct": 0.0, "spoiled_mae": 0.0, "harm_delta_mae": 0.0}
    ec = (cand.float() - orig.float()).abs()[mk]
    es = (spoiled.float() - orig.float()).abs()[mk]
    mae_c = float(ec.mean())
    mae_s = float(es.mean())
    rmse_c = float(torch.sqrt((ec * ec).mean()))
    top = torch.sort(ec, descending=True).values
    w1 = float(top[: max(1, n_px // 100)].mean())
    return {
        "pixels": float(n_px),
        "mae": round(mae_c, 4),
        "rmse": round(rmse_c, 4),
        "worst_1pct": round(w1, 4),
        "spoiled_mae": round(mae_s, 4),
        "harm_delta_mae": round(mae_c - mae_s, 4),  # > 0 means active harm vs leaving spoiled!
    }


def measure_edge_and_occlusion_harm(
    cand_y: torch.Tensor,
    spoiled_y: torch.Tensor,
    orig_y: torch.Tensor,
    edge_mask: torch.Tensor,
    occluded_mask: torch.Tensor,
) -> Dict[str, Dict[str, float]]:
    """Measure error and harm delta (>0 = harmed vs spoiled) strictly separately at edges, covered places, and interior."""
    e_m = edge_mask.to(device=cand_y.device, dtype=torch.bool)
    o_m = occluded_mask.to(device=cand_y.device, dtype=torch.bool)
    interior = ~(e_m | o_m)
    return {
        "moving_edge": _region_error_stats(cand_y, spoiled_y, orig_y, e_m),
        "covered_occluded": _region_error_stats(cand_y, spoiled_y, orig_y, o_m),
        "interior_unobstructed": _region_error_stats(cand_y, spoiled_y, orig_y, interior),
    }


# ==============================================================================
# Metric 5: Colour Apart (Separate U and V — NEVER Hidden Inside Luma!)
# ==============================================================================
def measure_colour_apart(
    cand_uv: torch.Tensor,
    spoiled_uv: torch.Tensor,
    orig_uv: torch.Tensor,
    mask_h: Optional[torch.Tensor] = None,
) -> Dict[str, Dict[str, float]]:
    """Measure chroma U and V strictly apart from luma (MAE, RMSE, worst-1%, bias, harm delta, detail share)."""
    if cand_uv.shape[0] != 2 or spoiled_uv.shape[0] != 2 or orig_uv.shape[0] != 2:
        raise ValueError(f"Expected (2, H, W) UV tensors, got {cand_uv.shape}")
    out: Dict[str, Dict[str, float]] = {}
    all_mask = (
        mask_h.to(device=cand_uv.device, dtype=torch.bool)
        if mask_h is not None
        else torch.ones(cand_uv.shape[-2:], dtype=torch.bool, device=cand_uv.device)
    )
    for ch_idx, ch_name in ((0, "U"), (1, "V")):
        c = cand_uv[ch_idx].float()
        s = spoiled_uv[ch_idx].float()
        o = orig_uv[ch_idx].float()
        stats = _region_error_stats(c, s, o, all_mask)
        bias = float((c - o)[all_mask].mean()) if bool(all_mask.any()) else 0.0
        det = measure_real_vs_invented_detail(c, s, o, mask=all_mask)
        stats["mean_bias"] = round(bias, 4)
        stats["real_recovered_share"] = det["real_recovered_share"]
        stats["real_share_of_added"] = det["real_share_of_added"]
        stats["invented_share_of_added"] = det["invented_share_of_added"]
        out[ch_name] = stats
    return out


# ==============================================================================
# Entry #37 (Prepared): Chroma Metrics (Colour Error, Outline Bleed, Keyframe Jump)
# ==============================================================================
def _outline_mask_from_thing_labels(lbl: torch.Tensor) -> torch.Tensor:
    """Compute 1-px 4-neighbour boundary mask where adjacent thing labels differ."""
    t = lbl.long()
    h, w = t.shape[-2:]
    m = torch.zeros((h, w), dtype=torch.bool, device=t.device)
    if h >= 2:
        diff_y = t[1:, :] != t[:-1, :]
        m[1:, :] |= diff_y
        m[:-1, :] |= diff_y
    if w >= 2:
        diff_x = t[:, 1:] != t[:, :-1]
        m[:, 1:] |= diff_x
        m[:, :-1] |= diff_x
    return m


def measure_chroma_prepared_metrics(
    cand_frames_uv: Sequence[torch.Tensor],
    orig_frames_uv: Sequence[torch.Tensor],
    *,
    keyframe_indices: Sequence[int] = (),
    outline_masks: Optional[Sequence[torch.Tensor]] = None,
    thing_labels: Optional[Sequence[torch.Tensor]] = None,
) -> Dict[str, Any]:
    """Measure Entry #37 prepared colour metrics strictly on coded chroma `(2, H, W)` planes:
      1. `colour_error_mae` / `colour_error_rmse` (`u_mae`, `v_mae`)
      2. `outline_bleed_mae` (mean abs colour error strictly on thing outline masks)
      3. `keyframe_colour_jump` (mean abs temporal jump across keyframes relative to original).
    """
    n = min(len(cand_frames_uv), len(orig_frames_uv))
    if n == 0:
        raise ValueError("measure_chroma_prepared_metrics requires at least 1 frame")

    u_maes: List[float] = []
    v_maes: List[float] = []
    sq_errs: List[float] = []
    bleed_u_list: List[float] = []
    bleed_v_list: List[float] = []

    c_seq: List[torch.Tensor] = []
    o_seq: List[torch.Tensor] = []
    for i in range(n):
        c = cand_frames_uv[i].float()
        o = orig_frames_uv[i].float().to(c.device)
        if c.ndim != 3 or c.shape[0] != 2 or o.shape != c.shape:
            raise ValueError(f"Expected matching (2, H, W) UV tensors at frame {i}, got {c.shape} vs {o.shape}")
        c_seq.append(c)
        o_seq.append(o)
        diff = (c - o).abs()
        u_maes.append(float(diff[0].mean()))
        v_maes.append(float(diff[1].mean()))
        sq_errs.append(float(((c - o) ** 2).mean()))

        om: Optional[torch.Tensor] = None
        if outline_masks is not None and i < len(outline_masks) and outline_masks[i] is not None:
            om = outline_masks[i].to(device=c.device, dtype=torch.bool)
        elif thing_labels is not None and i < len(thing_labels) and thing_labels[i] is not None:
            om = _outline_mask_from_thing_labels(thing_labels[i].to(device=c.device))
        if om is not None and bool(om.any()):
            bleed_u_list.append(float(diff[0][om].mean()))
            bleed_v_list.append(float(diff[1][om].mean()))

    kf_clean = sorted({int(kf) for kf in keyframe_indices if 0 < int(kf) < n})
    kf_u_jumps: List[float] = []
    kf_v_jumps: List[float] = []
    for kf in kf_clean:
        d_cand = c_seq[kf] - c_seq[kf - 1]
        d_orig = o_seq[kf] - o_seq[kf - 1]
        j_abs = (d_cand - d_orig).abs()
        kf_u_jumps.append(float(j_abs[0].mean()))
        kf_v_jumps.append(float(j_abs[1].mean()))

    u_mae = sum(u_maes) / len(u_maes)
    v_mae = sum(v_maes) / len(v_maes)
    col_mae = 0.5 * (u_mae + v_mae)
    col_rmse = math.sqrt(sum(sq_errs) / len(sq_errs))
    # L2 / H9: NEVER fall back silently to whole-frame MAE when outline masks are missing/empty!
    if bleed_u_list and bleed_v_list:
        bleed_u_val: Optional[float] = round(sum(bleed_u_list) / len(bleed_u_list), 6)
        bleed_v_val: Optional[float] = round(sum(bleed_v_list) / len(bleed_v_list), 6)
        bleed_mae_val: Optional[float] = round(0.5 * (sum(bleed_u_list) / len(bleed_u_list) + sum(bleed_v_list) / len(bleed_v_list)), 6)
        bleed_status = "measured"
    else:
        bleed_u_val = None
        bleed_v_val = None
        bleed_mae_val = None
        bleed_status = "N/A (no outline pixels)"
    kf_u = (sum(kf_u_jumps) / len(kf_u_jumps)) if kf_u_jumps else 0.0
    kf_v = (sum(kf_v_jumps) / len(kf_v_jumps)) if kf_v_jumps else 0.0
    kf_jump = 0.5 * (kf_u + kf_v)
    kf_abs_max = max(kf_u_jumps + kf_v_jumps, default=0.0)

    return {
        "n_frames": int(n),
        "keyframe_indices": kf_clean,
        "u_mae": round(u_mae, 6),
        "v_mae": round(v_mae, 6),
        "colour_error_mae": round(col_mae, 6),
        "colour_error_rmse": round(col_rmse, 6),
        "outline_bleed_u_mae": bleed_u_val,
        "outline_bleed_v_mae": bleed_v_val,
        "outline_bleed_mae": bleed_mae_val,
        "outline_bleed_status": bleed_status,
        "keyframe_colour_jump_u": round(kf_u, 6),
        "keyframe_colour_jump_v": round(kf_v, 6),
        "keyframe_colour_jump": round(kf_jump, 6),
        "keyframe_colour_jump_abs_max": round(kf_abs_max, 6),
    }


# ==============================================================================
# Entry #38 (Prepared): Keyframe Pulsing Metrics, Schema & 8-Before/KF/8-After Sheet
# ==============================================================================
def _ols_slope(xs: Sequence[float], ys: Sequence[float]) -> float:
    n = len(xs)
    if n < 2:
        return 0.0
    mx = sum(xs) / n
    my = sum(ys) / n
    num = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    den = sum((x - mx) ** 2 for x in xs)
    if den <= _EPS_NUM:
        return 0.0
    return num / den


def _shift_mask_by_offset(mk: torch.Tensor, offset_xy: Tuple[float, float]) -> torch.Tensor:
    dx, dy = float(offset_xy[0]), float(offset_xy[1])
    if dx == 0.0 and dy == 0.0:
        return mk
    h_m, w_m = mk.shape[-2:]
    xs = torch.arange(w_m, device=mk.device, dtype=torch.float32) - dx
    ys = torch.arange(h_m, device=mk.device, dtype=torch.float32) - dy
    yy_m, xx_m = torch.meshgrid(ys, xs, indexing="ij")
    gx = (xx_m + 0.5) * (2.0 / float(w_m)) - 1.0
    gy = (yy_m + 0.5) * (2.0 / float(h_m)) - 1.0
    grid = torch.stack([gx, gy], dim=-1)[None]
    sampled = Fn.grid_sample(
        mk.float()[None, None], grid, mode="nearest", padding_mode="zeros", align_corners=False
    )[0, 0]
    return sampled > 0.5


def measure_keyframe_pulsing(
    frames_y: Sequence[torch.Tensor],
    *,
    keyframe_indices: Sequence[int],
    orig_frames_y: Optional[Sequence[torch.Tensor]] = None,
    mask: Optional[torch.Tensor] = None,
    offsets: Optional[Sequence[Tuple[float, float]]] = None,
) -> Dict[str, Any]:
    """Measure Entry #38 keyframe pulsing / GOP breathing strictly per U2 band (`H`, `M`, `L`).

    H2 upgrades:
      - Signed `keyframe_jump_pct` using SYMMETRIC denominator `0.5 * (r[kf] + r[kf - 1])`
        plus sign-free `mean_abs_jump_pct` and `max_abs_jump_pct` so `+25%/-25%` never cancels silently.
      - Explicit `detail_wipe_detected=True` when `r_kf <= eps < r_prev` or `r_prev <= eps < r_kf`
        (emitting `-200.0%` or `+200.0%`, NEVER `0.0%`).
      - Includes leading partial GOP `[0, kf[0])` in slope segments whenever `kf[0] >= 2`
        (reports `n_gop_segments`).
      - Marks `referenced: bool` and `status: "measured" | "measured_unreferenced" | "N/A (<2 keyframes)"`.
      - Supports per-frame `offsets` translating `mask` (or a default center region) per frame.
    """
    n = len(frames_y)
    referenced = orig_frames_y is not None
    kf_sorted = sorted({int(k) for k in keyframe_indices if 0 <= int(k) < n})
    interior_kfs = [k for k in kf_sorted if 0 < k < n]
    if len(kf_sorted) < 2 and len(interior_kfs) == 0:
        status_str = "N/A (<2 keyframes)"
    elif referenced:
        status_str = "measured"
    else:
        status_str = "measured_unreferenced"

    if n < 2:
        empty_b = {
            "keyframe_jump_pct": 0.0,
            "mean_abs_jump_pct": 0.0,
            "max_abs_jump_pct": 0.0,
            "detail_wipe_detected": False,
            "inter_kf_slope_pct_per_frame": 0.0,
            "per_frame_ratio": [1.0] * n,
            "n_keyframes_measured": 0,
            "n_segments": 0,
            "n_gop_segments": 0,
        }
        return {
            "H": dict(empty_b),
            "M": dict(empty_b),
            "L": dict(empty_b),
            "keyframe_indices": kf_sorted,
            "n_keyframes_measured": 0,
            "n_frames": int(n),
            "referenced": referenced,
            "status": "N/A (<2 keyframes)",
        }

    # Build GOP segments [seg_start .. seg_end), including leading partial GOP [0, kf[0]) if kf[0] >= 2 (H2c)
    seg_bounds: List[Tuple[int, int]] = []
    if kf_sorted:
        if kf_sorted[0] >= 2:
            seg_bounds.append((0, kf_sorted[0]))
        for i_k, k_start in enumerate(kf_sorted):
            k_end = kf_sorted[i_k + 1] if (i_k + 1) < len(kf_sorted) else n
            if k_end - k_start >= 2:
                seg_bounds.append((k_start, k_end))
    else:
        seg_bounds.append((0, n))

    def _band_rms(plane: torch.Tensor, band_name: str, mk: Optional[torch.Tensor]) -> float:
        vals = plane[mk] if mk is not None else plane.reshape(-1)
        if vals.numel() == 0:
            return 0.0
        if band_name == "L":
            vals = vals - vals.mean()
        return float(torch.sqrt((vals * vals).mean()))

    cand_e: Dict[str, List[float]] = {"H": [], "M": [], "L": []}
    orig_e: Optional[Dict[str, List[float]]] = {"H": [], "M": [], "L": []} if orig_frames_y is not None else None

    for t in range(n):
        cf = frames_y[t].float()
        mk_t: Optional[torch.Tensor] = None
        if mask is not None:
            mk_t = mask.to(device=cf.device, dtype=torch.bool)
            if offsets is not None and t < len(offsets):
                mk_t = _shift_mask_by_offset(mk_t, offsets[t])
        elif offsets is not None and t < len(offsets):
            h_f, w_f = cf.shape[-2:]
            base_mk = torch.zeros((h_f, w_f), dtype=torch.bool, device=cf.device)
            base_mk[h_f // 4 : (3 * h_f) // 4, w_f // 4 : (3 * w_f) // 4] = True
            mk_t = _shift_mask_by_offset(base_mk, offsets[t])
        bc = split_luma_bands_lmh(cf)
        for b_name in ("H", "M", "L"):
            cand_e[b_name].append(_band_rms(bc[b_name], b_name, mk_t))
        if orig_e is not None and orig_frames_y is not None:
            of = orig_frames_y[t].float().to(cf.device)
            bo = split_luma_bands_lmh(of)
            for b_name in ("H", "M", "L"):
                orig_e[b_name].append(_band_rms(bo[b_name], b_name, mk_t))

    out: Dict[str, Any] = {
        "keyframe_indices": kf_sorted,
        "n_keyframes_measured": len(interior_kfs),
        "n_frames": int(n),
        "referenced": referenced,
        "status": status_str,
    }

    for b_name in ("H", "M", "L"):
        ec = cand_e[b_name]
        if orig_e is not None:
            eo = orig_e[b_name]
            flat_ref = any(v <= _EPS_NUM for v in eo)
            ratios: Optional[List[float]] = None if flat_ref else [ec[t] / eo[t] for t in range(n)]
        else:
            mean_e = sum(ec) / len(ec)
            flat_ref = mean_e <= _EPS_NUM
            ratios = None if flat_ref else [ec[t] / mean_e for t in range(n)]

        if flat_ref or ratios is None:
            out[b_name] = {
                "status": "undefined (flat ref)",
                "keyframe_jump_pct": None,
                "mean_abs_jump_pct": None,
                "max_abs_jump_pct": None,
                "detail_wipe_detected": False,
                "inter_kf_slope_pct_per_frame": None,
                "per_frame_ratio": None,
                "n_keyframes_measured": len(interior_kfs),
                "n_segments": len(seg_bounds),
                "n_gop_segments": len(seg_bounds),
            }
            continue

        jumps: List[float] = []
        detail_wipe = False
        for kf in interior_kfs:
            r_kf = ratios[kf]
            r_prev = ratios[kf - 1]
            sym_denom = 0.5 * (r_kf + r_prev)
            wipe_kf = (r_kf <= _WIPE_RATIO_FLOOR * max(1.0, r_prev)) and (r_prev > _WIPE_RATIO_FLOOR)
            wipe_prev = (r_prev <= _WIPE_RATIO_FLOOR * max(1.0, r_kf)) and (r_kf > _WIPE_RATIO_FLOOR)
            if wipe_kf or wipe_prev:
                detail_wipe = True
                jumps.append(-200.0 if r_kf < r_prev else 200.0)
            elif sym_denom > _EPS_NUM:
                jumps.append(100.0 * (r_kf - r_prev) / sym_denom)
            else:
                jumps.append(0.0)
        mean_jump = (sum(jumps) / len(jumps)) if jumps else 0.0
        mean_abs_jump = (sum(abs(j) for j in jumps) / len(jumps)) if jumps else 0.0
        max_abs_jump = max((abs(j) for j in jumps), default=0.0)

        slopes: List[float] = []
        for s0, s1 in seg_bounds:
            xs = [float(t - s0) for t in range(s0, s1)]
            ys = [100.0 * ratios[t] for t in range(s0, s1)]
            slopes.append(_ols_slope(xs, ys))
        mean_slope = (sum(slopes) / len(slopes)) if slopes else 0.0

        out[b_name] = {
            "keyframe_jump_pct": round(mean_jump, 4),
            "mean_abs_jump_pct": round(mean_abs_jump, 4),
            "max_abs_jump_pct": round(max_abs_jump, 4),
            "detail_wipe_detected": detail_wipe,
            "inter_kf_slope_pct_per_frame": round(mean_slope, 4),
            "per_frame_ratio": [round(v, 6) for v in ratios],
            "n_keyframes_measured": len(interior_kfs),
            "n_segments": len(slopes),
            "n_gop_segments": len(slopes),
        }

    return out


def build_prepared_pulse_comparison_schema(
    rows: Optional[Sequence[Dict[str, Any]]] = None,
) -> Dict[str, Any]:
    """Build Entry #38 prepared pulse comparison schema (`spoiled | td_alone | pulse_alone | td_then_pulse`).

    Explicitly marked `PULSE_PREPARED_STATUS` (not run yet while `pulse=product` slot is empty) and
    cites `docs/agent-reports/detail-pulse-perf.md` RTX 3050 Ti cost basis plus `PipelineSlots.h`.
    """
    schema_rows: List[Dict[str, Any]] = []
    for r in (rows or ()):
        kp = r.get("keyframe_pulsing")
        schema_rows.append(
            {
                "scene_id": str(r.get("scene_id", "")),
                "split": str(r.get("split", "")),
                "spoiled": {
                    "status": "measured" if r.get("spoiled_keyframe_pulsing") is not None else PULSE_PREPARED_STATUS,
                    "keyframe_pulsing": r.get("spoiled_keyframe_pulsing"),
                },
                "td_alone": {
                    "status": "measured" if kp is not None else PULSE_PREPARED_STATUS,
                    "keyframe_pulsing": kp,
                },
                "pulse_alone": {
                    "status": PULSE_PREPARED_STATUS,
                    "owner": "DetailPulse.h",
                    "keyframe_pulsing": None,
                },
                "td_then_pulse": {
                    "status": PULSE_PREPARED_STATUS,
                    "owner": "DetailPulse.h",
                    "placement": "clean picture before present frame own grain goes back",
                    "keyframe_pulsing": None,
                },
            }
        )
    return {
        "status": PULSE_PREPARED_STATUS,
        "arms": ["spoiled", "td_alone", "pulse_alone", "td_then_pulse"],
        "columns": ["spoiled", "td_alone", "pulse_alone", "td_then_pulse"],
        "pulse_owner": "DetailPulse.h",
        "slot_position": (
            "pulse (on T4 clean picture BEFORE present frame's own grain goes back; "
            "dual orderings: pulse=product -> pulse->after->grain, "
            "pulse=product_after_deband -> after->pulse->grain)"
        ),
        "product_order_citation": (
            "PipelineSlots.h (Id::RepairDeband order 80, Id::RepairTextureRestore order 90); "
            "DetailPulse.h runs after VpDebander today."
        ),
        "cost_basis_doc": "docs/agent-reports/detail-pulse-perf.md",
        "cost_basis_rtx_3050_ti_ms": {
            "4k": 1.14,
            "2560x1600": 0.70,
            "1080p": 0.39,
        },
        "metrics_tracked": [
            "keyframe_jump_pct (H, M, L)",
            "inter_kf_slope_pct_per_frame (H, M, L)",
        ],
        "rows": schema_rows,
    }


def build_keyframe_row_sheet(
    rows_by_label: Sequence[Tuple[str, Sequence[Any]]],
    *,
    keyframe_idx: int,
    crop_box: Tuple[int, int, int, int],
    out_path: str,
    title: str = "Entry #38 Keyframe Row (8 before / KF / 8 after)",
    window: int = 8,
    tile_h: int = 96,
    hdr: bool = False,
    source_bits: int = 10,
    colour_note: str = COLOUR_NOT_PROCESSED_TEXT,
) -> Dict[str, Any]:
    """Render an Entry #38 keyframe pulsing row sheet (`<= 1800 px` wide):
    `window` frames before `keyframe_idx`, the keyframe itself (highlighted), and `window` frames after."""
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    win = max(1, int(window))
    kf = int(keyframe_idx)
    n_cols = 2 * win + 1
    gap = 4
    tile_w = min(101, max(16, (TD_SHEET_MAX_W - (n_cols + 1) * gap) // n_cols))
    sheet_w = n_cols * tile_w + (n_cols + 1) * gap
    assert sheet_w <= TD_SHEET_MAX_W

    cn_str = str(colour_note or "").strip()
    hdr_h = 44 + (20 if cn_str else 0)
    hdr_bar = np.full((hdr_h, sheet_w, 3), 22, dtype=np.uint8)
    cv2.putText(
        hdr_bar,
        f"{title} | KF={kf} (window=-{win}..+{win})"[:150],
        (10, 26),
        cv2.FONT_HERSHEY_SIMPLEX,
        0.52,
        (255, 240, 180),
        1,
        cv2.LINE_AA,
    )
    if cn_str:
        cv2.putText(
            hdr_bar,
            f"COLOUR NOTE: {cn_str}"[:150],
            (10, 52),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.46,
            (255, 225, 120),
            1,
            cv2.LINE_AA,
        )

    canvas: List[np.ndarray] = [hdr_bar]
    gap_c = np.full((tile_h, gap, 3), 16, dtype=np.uint8)
    x0, y0, cw, ch = (int(v) for v in crop_box)
    even_cw = max(2, (cw // 2) * 2)
    even_ch = max(2, (ch // 2) * 2)
    row_names: List[str] = []

    for row_label, frames in rows_by_label:
        row_names.append(str(row_label))
        rhdr = np.full((24, sheet_w, 3), 40, dtype=np.uint8)
        cv2.putText(
            rhdr,
            f"ROW: {row_label} | crop=({x0},{y0},{even_cw},{even_ch}) | frames [{kf - win}..{kf + win}]"[:155],
            (10, 17),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.42,
            (235, 245, 235),
            1,
            cv2.LINE_AA,
        )
        canvas.append(rhdr)

        tiles: List[np.ndarray] = []
        n_f = len(frames)
        for rel in range(-win, win + 1):
            fi = kf + rel
            if 0 <= fi < n_f:
                fr = frames[fi]
                if isinstance(fr, (tuple, list)) and len(fr) >= 2 and torch.is_tensor(fr[0]) and torch.is_tensor(fr[1]):
                    y_t = fr[0].detach().cpu().float()
                    uv_t = fr[1].detach().cpu().float()
                    H4, W4 = y_t.shape[-2:]
                    sx0 = max(0, min(W4 - 2, (x0 // 2) * 2))
                    sy0 = max(0, min(H4 - 2, (y0 // 2) * 2))
                    scw = max(2, min(W4 - sx0, even_cw))
                    sch = max(2, min(H4 - sy0, even_ch))
                    bgr_p = yuv_to_bgr8(
                        y_t[sy0 : sy0 + sch, sx0 : sx0 + scw],
                        uv_t[:, sy0 // 2 : (sy0 + sch) // 2, sx0 // 2 : (sx0 + scw) // 2],
                        hdr=hdr,
                    )
                else:
                    y_t = fr.detach().cpu().float()
                    H4, W4 = y_t.shape[-2:]
                    sx0 = max(0, min(W4 - 1, x0))
                    sy0 = max(0, min(H4 - 1, y0))
                    scw = max(1, min(W4 - sx0, even_cw))
                    sch = max(1, min(H4 - sy0, even_ch))
                    y_crop = y_t[sy0 : sy0 + sch, sx0 : sx0 + scw].numpy()
                    peak_sc = 255.0 / float((1 << int(source_bits)) - 1)
                    y8 = np.clip(y_crop * peak_sc, 0.0, 255.0).astype(np.uint8)
                    bgr_p = cv2.cvtColor(y8, cv2.COLOR_GRAY2BGR)
                tile = cv2.resize(bgr_p, (tile_w, tile_h), interpolation=cv2.INTER_NEAREST)
                tile[:18, :] = (tile[:18, :].astype(np.float32) * 0.25).astype(np.uint8)
                tag = f"KF {fi}" if rel == 0 else f"{rel:+d}"
                col = (120, 245, 255) if rel == 0 else (225, 235, 225)
                cv2.putText(tile, tag, (4, 13), cv2.FONT_HERSHEY_SIMPLEX, 0.36, col, 1, cv2.LINE_AA)
                if rel == 0:
                    cv2.rectangle(tile, (0, 0), (tile_w - 1, tile_h - 1), (80, 225, 255), 2)
            else:
                tile = np.full((tile_h, tile_w, 3), 28, dtype=np.uint8)
                cv2.putText(tile, "OOB", (6, tile_h // 2), cv2.FONT_HERSHEY_SIMPLEX, 0.38, (150, 150, 150), 1, cv2.LINE_AA)
            tiles.append(tile)

        parts: List[np.ndarray] = [gap_c]
        for t_im in tiles:
            parts.append(t_im)
            parts.append(gap_c)
        strip = np.hstack(parts)
        assert strip.shape[1] == sheet_w <= TD_SHEET_MAX_W
        canvas.append(strip)
        canvas.append(np.full((gap, sheet_w, 3), 16, dtype=np.uint8))

    sheet = np.vstack(canvas)
    assert sheet.shape[1] <= TD_SHEET_MAX_W
    cv2.imwrite(out_path, sheet)
    return {
        "path": out_path,
        "shape": tuple(int(v) for v in sheet.shape),
        "keyframe_idx": kf,
        "window_before": win,
        "window_after": win,
        "colour_note": str(colour_note),
        "rows": row_names,
    }


# ==============================================================================
# Metric 6 (Entry #19): Banding Metrics, Contrast-Boosted Contact Sheet & Prepared Debander Schema
# ==============================================================================
def _forward_grad_1px(plane: torch.Tensor, interior: bool) -> torch.Tensor:
    if interior:
        dx = plane[1:-1, 2:] - plane[1:-1, 1:-1]
        dy = plane[2:, 1:-1] - plane[1:-1, 1:-1]
    else:
        dx = plane[:-1, 1:] - plane[:-1, :-1]
        dy = plane[1:, :-1] - plane[:-1, :-1]
    return torch.hypot(dx, dy)


def measure_banding_metrics(
    cand_y: torch.Tensor,
    spoiled_y: torch.Tensor,
    orig_y: torch.Tensor,
    *,
    source_bits: int = 10,
    mask: Optional[torch.Tensor] = None,
) -> Dict[str, float]:
    """Measure banding contour steps, false structure, and real gradation recovery (Entry #19).

    Rule 1 derivation (zero invented constants):
      - `peak = (1 << source_bits) - 1`
      - `step_8bit = peak / 255.0` (exact 1 LSB of 8-bit quantization in `source_bits` code space)
      - `half_step = 0.5 * step_8bit` (exact Nyquist / mid-tread half-step contour threshold)
      - `quarter_step = 0.25 * step_8bit` (exact dyadic half of half-step for worsening false steps)
    """
    bits = int(source_bits)
    peak = float((1 << bits) - 1)
    step_8bit = peak / 255.0
    half_step = 0.5 * step_8bit
    quarter_step = 0.25 * step_8bit

    cand_f = cand_y.float()
    dev = cand_f.device
    sp_f = spoiled_y.float().to(dev)
    orig_f = orig_y.float().to(dev)

    H4, W4 = orig_f.shape[-2:]
    use_interior = H4 >= 4 and W4 >= 4
    err_sp_full = sp_f - orig_f
    err_ca_full = cand_f - orig_f

    g_orig = _forward_grad_1px(orig_f, use_interior)
    g_err_sp = _forward_grad_1px(err_sp_full, use_interior)
    g_err_ca = _forward_grad_1px(err_ca_full, use_interior)

    if use_interior:
        e_sp = err_sp_full[1:-1, 1:-1]
        e_ca = err_ca_full[1:-1, 1:-1]
        mask_in = mask[1:-1, 1:-1].to(device=dev, dtype=torch.bool) if mask is not None else None
    else:
        e_sp = err_sp_full[:-1, :-1]
        e_ca = err_ca_full[:-1, :-1]
        mask_in = mask[:-1, :-1].to(device=dev, dtype=torch.bool) if mask is not None else None

    smooth_m = g_orig < step_8bit
    if mask_in is not None:
        smooth_m = smooth_m & mask_in
    if not bool(smooth_m.any()):
        smooth_m = (
            mask_in
            if (mask_in is not None and bool(mask_in.any()))
            else torch.ones_like(g_orig, dtype=torch.bool)
        )

    ge_sp = g_err_sp[smooth_m]
    ge_ca = g_err_ca[smooth_m]
    es_m = e_sp[smooth_m]
    ec_m = e_ca[smooth_m]

    ws_sp_m = ge_sp >= half_step
    ws_ca_m = ge_ca >= half_step
    fs_m = (ge_ca >= half_step) & (ge_ca > (ge_sp + quarter_step))

    ws_sp = float(ws_sp_m.float().mean())
    ws_ca = float(ws_ca_m.float().mean())
    excess_sp = float((ge_sp - half_step).clamp(min=0.0).mean()) / max(step_8bit, _EPS_NUM)
    excess_ca = float((ge_ca - half_step).clamp(min=0.0).mean()) / max(step_8bit, _EPS_NUM)
    ws_ratio = (ws_ca / ws_sp) if ws_sp > _EPS_NUM else 0.0

    fs_frac = float(fs_m.float().mean())
    if bool(fs_m.any()):
        fs_diff = (ge_ca[fs_m] - ge_sp[fs_m]).clamp(min=0.0)
        fs_rms = float(torch.sqrt((fs_diff * fs_diff).mean()))
    else:
        fs_rms = 0.0

    rmse_sp = float(torch.sqrt((es_m * es_m).mean()))
    rmse_ca = float(torch.sqrt((ec_m * ec_m).mean()))
    real_grad_back = (1.0 - rmse_ca / rmse_sp) if rmse_sp > _EPS_NUM else 0.0

    mean_g_sp = float(ge_sp.mean())
    mean_g_ca = float(ge_ca.mean())
    grad_smooth_rec = (1.0 - mean_g_ca / mean_g_sp) if mean_g_sp > _EPS_NUM else 0.0

    return {
        "source_bits": float(bits),
        "step_8bit": round(step_8bit, 6),
        "half_step_8bit": round(half_step, 6),
        "smooth_pixels": float(int(smooth_m.sum())),
        "wrong_steps_spoiled": round(ws_sp, 6),
        "wrong_steps_spoiled_pct": round(100.0 * ws_sp, 4),
        "wrong_steps_spoiled_excess_steps": round(excess_sp, 6),
        "wrong_steps_left": round(ws_ca, 6),
        "wrong_steps_left_pct": round(100.0 * ws_ca, 4),
        "wrong_steps_left_excess_steps": round(excess_ca, 6),
        "wrong_steps_remaining_ratio": round(ws_ratio, 6),
        "false_structure": round(fs_frac, 6),
        "steps_not_in_source_pct": round(100.0 * fs_frac, 4),
        "false_structure_rms": round(fs_rms, 6),
        "rmse_smooth_spoiled": round(rmse_sp, 6),
        "rmse_smooth_cand": round(rmse_ca, 6),
        "real_gradation_back": round(real_grad_back, 6),
        "grad_smoothness_recovery": round(grad_smooth_rec, 6),
    }


def build_banding_contact_sheet(
    *,
    spoiled_yu: Tuple[torch.Tensor, torch.Tensor],
    cand_yu: Tuple[torch.Tensor, torch.Tensor],
    orig_yu: Tuple[torch.Tensor, torch.Tensor],
    out_path: str,
    title: str,
    contrast_gain: float = 8.0,
    source_bits: int = 10,
    crop_box: Optional[Tuple[int, int, int, int]] = None,
    hdr: bool = False,
    deband_note: str = DEBANDER_PREPARED_STATUS,
    colour_note: str = COLOUR_NOT_PROCESSED_TEXT,
    panel_h: int = 240,
) -> Dict[str, Any]:
    """Render an Entry #19 banding eye-check sheet (`<= 1800 px` wide) with 2 rows x 3 columns:
      - Columns: `spoiled (8-bit poor)` | `TD alone` | `original (10/12-bit clean)`
      - Row 1: ENLARGED NORMAL VIEW
      - Row 2: CONTRAST-RAISED VIEW (gain={contrast_gain:.1f}x) centered on crop mean so 8-bit
        contour steps are unmistakable to the eye while unquantized 10/12-bit original stays smooth.
    """
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    bits = int(source_bits)
    peak = float((1 << bits) - 1)
    scale_to_10 = 1023.0 / peak

    metrics = measure_banding_metrics(cand_yu[0], spoiled_yu[0], orig_yu[0], source_bits=bits)

    H4, W4 = orig_yu[0].shape[-2:]
    if crop_box is None:
        cw = max(16, (W4 // 2 // 2) * 2)
        ch = max(16, (H4 // 2 // 2) * 2)
        x0 = ((W4 - cw) // 2 // 2) * 2
        y0 = ((H4 - ch) // 2 // 2) * 2
        eff_box = (int(x0), int(y0), int(cw), int(ch))
    else:
        bx, by, bw, bh = (int(v) for v in crop_box)
        bx = max(0, min(W4 - 2, (bx // 2) * 2))
        by = max(0, min(H4 - 2, (by // 2) * 2))
        bw = max(2, min(W4 - bx, (bw // 2) * 2))
        bh = max(2, min(H4 - by, (bh // 2) * 2))
        eff_box = (bx, by, bw, bh)

    bx, by, bw, bh = eff_box
    col_titles = [
        "spoiled (8-bit poor)",
        "TD alone",
        f"original ({bits}-bit clean)",
    ]

    def _to_bgr_10(yu: Tuple[torch.Tensor, torch.Tensor]) -> np.ndarray:
        y10 = (yu[0].detach().cpu().float() * scale_to_10).clamp(0.0, 1023.0)
        uv10 = (yu[1].detach().cpu().float() * scale_to_10).clamp(0.0, 1023.0)
        return yuv_to_bgr8(y10, uv10, hdr=hdr)

    bgr_list = [_to_bgr_10(spoiled_yu), _to_bgr_10(cand_yu), _to_bgr_10(orig_yu)]

    # Float luma crops in [0, 255] BEFORE 8-bit rounding so 10/12-bit original keeps smooth shading under contrast boost!
    y_crops_255 = [
        (yu[0].detach().cpu().float()[by : by + bh, bx : bx + bw].numpy() * (255.0 / peak))
        for yu in (spoiled_yu, cand_yu, orig_yu)
    ]
    crop_mean = float(y_crops_255[2].mean())
    gain = float(contrast_gain)

    def _panel_with_header(patch_bgr: np.ndarray, lbl: str, sub: str) -> np.ndarray:
        p = cv2.resize(patch_bgr, (BAND_PANEL_W, panel_h), interpolation=cv2.INTER_NEAREST)
        bar_h = 34 if sub else 22
        p[:bar_h, :] = (p[:bar_h, :].astype(np.float32) * 0.25).astype(np.uint8)
        cv2.putText(p, lbl[:52], (8, 15), cv2.FONT_HERSHEY_SIMPLEX, 0.45, (255, 255, 255), 1, cv2.LINE_AA)
        if sub:
            cv2.putText(p, sub[:62], (8, 30), cv2.FONT_HERSHEY_SIMPLEX, 0.36, (195, 235, 255), 1, cv2.LINE_AA)
        return p

    canvas: List[np.ndarray] = []
    # Top banner (Entry #23: visibly stamp `colour_note` when non-empty)
    cn_str = str(colour_note or "").strip()
    hdr_h = 78 + (22 if cn_str else 0)
    hdr_bar = np.full((hdr_h, BAND_SHEET_W, 3), 22, dtype=np.uint8)
    cv2.putText(hdr_bar, title[:145], (10, 22), cv2.FONT_HERSHEY_SIMPLEX, 0.54, (255, 240, 180), 1, cv2.LINE_AA)
    metrics_line = (
        f"gain={gain:.1f}x | wrong_steps_left={metrics['wrong_steps_left_pct']:.2f}% "
        f"(spoiled={metrics['wrong_steps_spoiled_pct']:.2f}%) | "
        f"false_structure/steps_not_in_source={metrics['steps_not_in_source_pct']:.2f}% | "
        f"real_gradation_back={metrics['real_gradation_back']:.3f}"
    )
    cv2.putText(hdr_bar, metrics_line[:160], (10, 45), cv2.FONT_HERSHEY_SIMPLEX, 0.44, (170, 240, 255), 1, cv2.LINE_AA)
    cv2.putText(hdr_bar, f"Debander: {deband_note}"[:160], (10, 67), cv2.FONT_HERSHEY_SIMPLEX, 0.42, (215, 225, 195), 1, cv2.LINE_AA)
    if cn_str:
        cv2.putText(
            hdr_bar,
            f"COLOUR NOTE: {cn_str}"[:160],
            (10, 91),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.48,
            (255, 225, 120),
            1,
            cv2.LINE_AA,
        )
    canvas.append(hdr_bar)

    gap_c = np.full((panel_h, BAND_GAP, 3), 16, dtype=np.uint8)

    # Row 1: ENLARGED NORMAL VIEW
    rhdr1 = np.full((26, BAND_SHEET_W, 3), 40, dtype=np.uint8)
    cv2.putText(rhdr1, f"ROW 1: ENLARGED NORMAL VIEW  crop={eff_box}", (10, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.48, (240, 245, 240), 1, cv2.LINE_AA)
    canvas.append(rhdr1)
    row1_panels = [
        _panel_with_header(bgr[by : by + bh, bx : bx + bw], c_lbl, "enlarged normal")
        for bgr, c_lbl in zip(bgr_list, col_titles)
    ]
    strip1 = np.hstack([gap_c, row1_panels[0], gap_c, row1_panels[1], gap_c, row1_panels[2], gap_c])
    assert strip1.shape[1] == BAND_SHEET_W <= TD_SHEET_MAX_W
    canvas.append(strip1)
    canvas.append(np.full((BAND_GAP, BAND_SHEET_W, 3), 16, dtype=np.uint8))

    # Row 2: CONTRAST-RAISED VIEW
    rhdr2 = np.full((26, BAND_SHEET_W, 3), 40, dtype=np.uint8)
    cv2.putText(
        rhdr2,
        f"ROW 2: CONTRAST-RAISED VIEW (gain={gain:.1f}x, centered around crop mean={crop_mean:.1f}/255)",
        (10, 18),
        cv2.FONT_HERSHEY_SIMPLEX,
        0.48,
        (255, 230, 165),
        1,
        cv2.LINE_AA,
    )
    canvas.append(rhdr2)
    row2_panels: List[np.ndarray] = []
    for y_crop, c_lbl in zip(y_crops_255, col_titles):
        boosted = np.clip(128.0 + (y_crop - crop_mean) * gain, 0.0, 255.0).astype(np.uint8)
        boosted_bgr = cv2.cvtColor(boosted, cv2.COLOR_GRAY2BGR)
        row2_panels.append(_panel_with_header(boosted_bgr, c_lbl, f"contrast-raised {gain:.1f}x"))
    strip2 = np.hstack([gap_c, row2_panels[0], gap_c, row2_panels[1], gap_c, row2_panels[2], gap_c])
    assert strip2.shape[1] == BAND_SHEET_W <= TD_SHEET_MAX_W
    canvas.append(strip2)
    canvas.append(np.full((BAND_GAP, BAND_SHEET_W, 3), 16, dtype=np.uint8))

    sheet = np.vstack(canvas)
    assert sheet.shape[1] <= TD_SHEET_MAX_W, f"Banding sheet width {sheet.shape[1]} > {TD_SHEET_MAX_W}"
    cv2.imwrite(out_path, sheet)
    return {
        "path": out_path,
        "shape": tuple(int(v) for v in sheet.shape),
        "contrast_gain": gain,
        "source_bits": bits,
        "crop_box": eff_box,
        "columns": col_titles,
        "views": ["enlarged_normal", "contrast_raised"],
        "metrics": metrics,
        "deband_note": str(deband_note),
        "colour_note": str(colour_note),
    }


def build_prepared_debander_comparison_schema(
    td_alone_rows: Sequence[Dict[str, Any]],
) -> Dict[str, Any]:
    """Build the Entry #19 prepared debander comparison schema (`td_alone` | `debander_alone` | `td_then_debander`).

    `td_alone` is always populated beside the two debander columns, while `debander_alone` and
    `td_then_debander` (strictly on the clean picture BEFORE grain goes back) remain visibly marked
    `DEBANDER_PREPARED_STATUS` and reference `repair/deband/VpDebander.h`.
    """
    schema_rows: List[Dict[str, Any]] = []
    for r in td_alone_rows:
        schema_rows.append(
            {
                "scene_id": str(r.get("scene_id", "")),
                "category": str(r.get("category", "")),
                "split": str(r.get("split", "")),
                "source_bits": int(r.get("source_bits", 10)),
                "td_alone": {
                    "status": "measured",
                    "wrong_steps_spoiled": r.get("wrong_steps_spoiled"),
                    "wrong_steps_left": r.get("wrong_steps_left"),
                    "wrong_steps_left_pct": r.get("wrong_steps_left_pct"),
                    "false_structure": r.get("false_structure"),
                    "steps_not_in_source_pct": r.get("steps_not_in_source_pct"),
                    "real_gradation_back": r.get("real_gradation_back"),
                },
                "debander_alone": {
                    "status": DEBANDER_PREPARED_STATUS,
                    "owner": "repair/deband/VpDebander.h",
                    "wrong_steps_left": None,
                    "false_structure": None,
                    "steps_not_in_source_pct": None,
                    "real_gradation_back": None,
                },
                "td_then_debander": {
                    "status": DEBANDER_PREPARED_STATUS,
                    "owner": "repair/deband/VpDebander.h",
                    "placement": "clean picture before present frame own grain goes back",
                    "wrong_steps_left": None,
                    "false_structure": None,
                    "steps_not_in_source_pct": None,
                    "real_gradation_back": None,
                },
            }
        )
    return {
        "status": DEBANDER_PREPARED_STATUS,
        "debander_owner": "repair/deband/VpDebander.h",
        "slot_position": "after (behind T4 clean picture, BEFORE present frame's own grain goes back)",
        "columns": ["td_alone", "debander_alone", "td_then_debander"],
        "metrics_tracked": [
            "wrong_steps_left",
            "wrong_steps_left_pct",
            "false_structure",
            "steps_not_in_source_pct",
            "real_gradation_back",
        ],
        "rows": schema_rows,
    }


# ==============================================================================
# Explicit Worst-Place Selector & Contact Sheet Builders (<= 1800 px Wide)
# ==============================================================================
def select_worst_places(
    core_y: torch.Tensor,
    orig_y: Optional[torch.Tensor],
    spoiled_y: torch.Tensor,
    *,
    tile_px: int = 32,
    top_k: int = 2,
    margin: int = 16,
) -> List[Dict[str, Any]]:
    """Deterministic implementation of `WORST_PLACE_RULE_TEXT`:
    non-overlapping `tile_px x tile_px` tiles inside active margin ranked by mean `|CORE - ref|`."""
    ref = orig_y.float() if orig_y is not None else spoiled_y.float()
    err = (core_y.float() - ref).abs().detach().cpu().numpy()
    H4, W4 = err.shape
    t = min(int(tile_px), H4, W4)
    m_y = min(int(margin), max(0, (H4 - t) // 2))
    m_x = min(int(margin), max(0, (W4 - t) // 2))

    scored: List[Tuple[float, int, int]] = []
    for ty in range(m_y, H4 - m_y - t + 1, t):
        for tx in range(m_x, W4 - m_x - t + 1, t):
            val = float(err[ty : ty + t, tx : tx + t].mean())
            scored.append((val, tx, ty))
    if not scored:
        scored.append((float(err.mean()), 0, 0))
    scored.sort(key=lambda item: (-item[0], item[2], item[1]))
    chosen: List[Dict[str, Any]] = []
    for rank_i, (val, tx, ty) in enumerate(scored[: max(1, int(top_k))], start=1):
        chosen.append(
            {
                "name": f"WORST #{rank_i} (mean_err={val:.2f})",
                "box": (tx, ty, t, t),
                "score": round(val, 4),
                "rule": WORST_PLACE_RULE_TEXT,
            }
        )
    return chosen


def _crop_bgr_zoom(
    bgr: Optional[np.ndarray],
    box: Tuple[int, int, int, int],
    panel_w: int,
    panel_h: int,
    label: str,
    sub: str = "",
    *,
    preserve_box_full: bool = False,
) -> Tuple[np.ndarray, float]:
    bar_h = 34 if sub else 20
    zoom_used = 1.0
    if bgr is None:
        p = np.full((panel_h, panel_w, 3), 36, dtype=np.uint8)
        cv2.putText(p, "N/A", (12, panel_h // 2), cv2.FONT_HERSHEY_SIMPLEX, 0.5, (200, 200, 200), 1, cv2.LINE_AA)
    elif preserve_box_full:
        # Render the ENTIRE `box` (e.g. full 32x32 WORST tile) at exact aspect-ratio-preserving >=2x zoom
        # inside the panel area below the header bar (Should-Fix #6: zero vertical cropping of worst tiles!).
        H, W = bgr.shape[:2]
        x0, y0, cw, ch = box
        sx0 = max(0, min(W - 1, int(x0)))
        sy0 = max(0, min(H - 1, int(y0)))
        sx1 = max(sx0 + 1, min(W, sx0 + int(cw)))
        sy1 = max(sy0 + 1, min(H, sy0 + int(ch)))
        patch = bgr[sy0:sy1, sx0:sx1]
        ph, pw = patch.shape[:2]
        avail_h = max(16, panel_h - bar_h - 4)
        avail_w = max(16, panel_w - 4)
        scale = min(avail_w / float(pw), avail_h / float(ph))
        int_zoom = max(1, int(math.floor(scale)))
        zoom_used = float(int_zoom) if int_zoom >= 2 else float(scale)
        dst_w = max(1, min(avail_w, int(round(pw * zoom_used))))
        dst_h = max(1, min(avail_h, int(round(ph * zoom_used))))
        zoomed = cv2.resize(patch, (dst_w, dst_h), interpolation=cv2.INTER_NEAREST)
        p = np.full((panel_h, panel_w, 3), 24, dtype=np.uint8)
        ox = (panel_w - dst_w) // 2
        oy = bar_h + (panel_h - bar_h - dst_h) // 2
        p[oy : oy + dst_h, ox : ox + dst_w] = zoomed
        cv2.rectangle(p, (max(0, ox - 1), max(bar_h, oy - 1)), (min(panel_w - 1, ox + dst_w), min(panel_h - 1, oy + dst_h)), (180, 180, 180), 1)
    else:
        H, W = bgr.shape[:2]
        x0, y0, cw, ch = box
        # Center crop around box center with aspect ratio matching panel
        cx = x0 + cw // 2
        cy = y0 + ch // 2
        src_w = min(W, max(16, min(cw, panel_w // 2)))
        src_h = min(H, max(16, int(round(src_w * (panel_h / float(panel_w))))))
        sx0 = max(0, min(W - src_w, cx - src_w // 2))
        sy0 = max(0, min(H - src_h, cy - src_h // 2))
        patch = bgr[sy0 : sy0 + src_h, sx0 : sx0 + src_w]
        zoom_used = panel_w / float(max(1, patch.shape[1]))
        p = cv2.resize(patch, (panel_w, panel_h), interpolation=cv2.INTER_NEAREST)
    p[:bar_h, :] = (p[:bar_h, :].astype(np.float32) * 0.28).astype(np.uint8)
    cv2.putText(p, label[:40], (6, 14), cv2.FONT_HERSHEY_SIMPLEX, 0.42, (255, 255, 255), 1, cv2.LINE_AA)
    if sub:
        cv2.putText(p, sub[:48], (6, 29), cv2.FONT_HERSHEY_SIMPLEX, 0.35, (205, 235, 255), 1, cv2.LINE_AA)
    return p, zoom_used


def build_td_contact_sheet(
    *,
    spoiled_yu: Tuple[torch.Tensor, torch.Tensor],
    off_yu: Tuple[torch.Tensor, torch.Tensor],
    core_yu: Tuple[torch.Tensor, torch.Tensor],
    plain_sharp_yu: Tuple[torch.Tensor, torch.Tensor],
    orig_yu: Optional[Tuple[torch.Tensor, torch.Tensor]],
    regions: Dict[str, Tuple[int, int, int, int]],
    out_path: str,
    title: str,
    sharp_alpha: float = 0.0,
    hdr: bool = False,
    panel_h: int = 180,
    cand_label: str = "CORE (T1..T4)",
    colour_note: str = COLOUR_NOT_PROCESSED_TEXT,
) -> Dict[str, Any]:
    """Render eye-first TD contact sheet (`<= 1800 px` wide):
    columns `spoiled / OFF / CORE / plain sharpen (matched) / original`,
    rows for `skin`, `hair`, `cloth`, `lettering`, `edge of a moving thing`, `plain wall`
    PLUS WORST places chosen by `WORST_PLACE_RULE_TEXT` printed in FULL right on the sheet!"""
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)

    bgr_sp = yuv_to_bgr8(spoiled_yu[0].cpu(), spoiled_yu[1].cpu(), hdr=hdr)
    bgr_off = yuv_to_bgr8(off_yu[0].cpu(), off_yu[1].cpu(), hdr=hdr)
    bgr_core = yuv_to_bgr8(core_yu[0].cpu(), core_yu[1].cpu(), hdr=hdr)
    bgr_sh = yuv_to_bgr8(plain_sharp_yu[0].cpu(), plain_sharp_yu[1].cpu(), hdr=hdr)
    bgr_orig = yuv_to_bgr8(orig_yu[0].cpu(), orig_yu[1].cpu(), hdr=hdr) if orig_yu is not None else None

    worst_items = select_worst_places(
        core_yu[0],
        orig_yu[0] if orig_yu is not None else None,
        spoiled_yu[0],
        top_k=2,
    )

    canvas: List[np.ndarray] = []

    # Top banner with title, FULL wrapped WORST_PLACE_RULE_TEXT, and Entry #23 colour note stamp
    rule_lines = textwrap.wrap(WORST_PLACE_RULE_TEXT, width=128)
    cn_str = str(colour_note or "").strip()
    hdr_h = 34 + 19 * len(rule_lines) + (22 if cn_str else 0)
    hdr_bar = np.full((hdr_h, TD_SHEET_W, 3), 22, dtype=np.uint8)
    cv2.putText(hdr_bar, title[:145], (10, 22), cv2.FONT_HERSHEY_SIMPLEX, 0.54, (255, 240, 180), 1, cv2.LINE_AA)
    for rli, rline in enumerate(rule_lines):
        cv2.putText(
            hdr_bar,
            rline,
            (10, 44 + 19 * rli),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.42,
            (170, 235, 255),
            1,
            cv2.LINE_AA,
        )
    if cn_str:
        cv2.putText(
            hdr_bar,
            f"COLOUR NOTE: {cn_str}"[:160],
            (10, 44 + 19 * len(rule_lines) + 4),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.48,
            (255, 225, 120),
            1,
            cv2.LINE_AA,
        )
    canvas.append(hdr_bar)

    ordered_regions = [
        ("skin", "skin"),
        ("hair", "hair"),
        ("cloth", "cloth"),
        ("lettering", "lettering"),
        ("moving_edge", "edge of a moving thing"),
        ("plain_wall", "plain wall"),
    ]
    rows_meta: List[Tuple[str, Tuple[int, int, int, int], bool]] = []
    for key, disp in ordered_regions:
        if key in regions:
            rows_meta.append((disp, regions[key], False))
    for wi in worst_items:
        rows_meta.append((wi["name"], wi["box"], True))

    gap_c = np.full((panel_h, TD_GAP, 3), 16, dtype=np.uint8)
    col_labels = [
        ("spoiled", ""),
        ("OFF (film bit-exact)", ""),
        (str(cand_label), ""),
        ("plain sharpen (matched)", f"alpha={sharp_alpha:.3f}"),
        ("original (truth)", ""),
    ]

    worst_zooms: List[float] = []
    for row_title, box, is_worst in rows_meta:
        rhdr = np.full((24, TD_SHEET_W, 3), 40, dtype=np.uint8)
        cv2.putText(
            rhdr,
            f"CROP: {row_title}  box={box}",
            (10, 17),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.46,
            (240, 245, 240),
            1,
            cv2.LINE_AA,
        )
        canvas.append(rhdr)
        imgs = (bgr_sp, bgr_off, bgr_core, bgr_sh, bgr_orig)
        panels: List[np.ndarray] = []
        row_zoom = 1.0
        for im, (lbl, sub) in zip(imgs, col_labels):
            p_im, zm = _crop_bgr_zoom(im, box, TD_PANEL_W, panel_h, lbl, sub, preserve_box_full=is_worst)
            panels.append(p_im)
            row_zoom = zm
        if is_worst:
            worst_zooms.append(row_zoom)
        strip = np.hstack(
            [gap_c, panels[0], gap_c, panels[1], gap_c, panels[2], gap_c, panels[3], gap_c, panels[4], gap_c]
        )
        assert strip.shape[1] == TD_SHEET_W <= TD_SHEET_MAX_W
        canvas.append(strip)
        canvas.append(np.full((TD_GAP, TD_SHEET_W, 3), 16, dtype=np.uint8))

    sheet = np.vstack(canvas)
    assert sheet.shape[1] <= TD_SHEET_MAX_W, f"Sheet width {sheet.shape[1]} > {TD_SHEET_MAX_W}"
    cv2.imwrite(out_path, sheet)
    return {
        "path": out_path,
        "shape": tuple(int(v) for v in sheet.shape),
        "columns": [c[0] for c in col_labels],
        "rows": [r[0] for r in rows_meta],
        "worst_rule_text": WORST_PLACE_RULE_TEXT,
        "worst_rule_lines": rule_lines,
        "worst_tile_zoom_factors": worst_zooms,
        "worst_places": worst_items,
        "colour_note": str(colour_note),
    }


def build_ten_frame_row_sheet(
    rows_by_label: Sequence[Tuple[str, Sequence[ShownPictureSample]]],
    crop_box: Tuple[int, int, int, int],
    out_path: str,
    title: str,
    *,
    tile_h: int = 128,
    hdr: bool = False,
    source_bits: int = 10,
    colour_note: str = COLOUR_NOT_PROCESSED_TEXT,
) -> Dict[str, Any]:
    """Render a `<= 1800 px` wide 10-shown-picture steadiness sheet (Change #13: film + drawn interleaved).

    Tracks `crop_box` along each picture's `thing_offset_xy`, renders in full color when `smp.chroma` is
    provided (Should-Fix #7), annotates every tile with `FILM` or `DRAWN`, its `moment`, and its patch
    `HF_rms`, stamps `colour_note` (L5), and writes `sharpness_pulse_pct` + `min_detail_corr` on the row header.
    """
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    canvas: List[np.ndarray] = []

    cn_str = str(colour_note or "").strip()
    hdr_h = 38 + (20 if cn_str else 0)
    hdr_bar = np.full((hdr_h, ROW10_SHEET_W, 3), 22, dtype=np.uint8)
    cv2.putText(hdr_bar, title[:140], (10, 25), cv2.FONT_HERSHEY_SIMPLEX, 0.54, (255, 240, 180), 1, cv2.LINE_AA)
    if cn_str:
        cv2.putText(
            hdr_bar,
            f"COLOUR NOTE: {cn_str}"[:145],
            (10, 48),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.46,
            (255, 225, 120),
            1,
            cv2.LINE_AA,
        )
    canvas.append(hdr_bar)

    gap_c = np.full((tile_h, ROW10_GAP, 3), 16, dtype=np.uint8)
    stats_by_row: Dict[str, Dict[str, Any]] = {}
    rendered_color = False

    x0, y0, cw, ch = crop_box
    even_cw = max(2, (int(cw) // 2) * 2)
    even_ch = max(2, (int(ch) // 2) * 2)
    even_box = (int(x0), int(y0), even_cw, even_ch)
    uv_x0 = int(x0) // 2
    uv_y0 = int(y0) // 2
    # Preserve exact chroma alignment when x0 or y0 is odd by adding half-res residual (+0.5 * (x0 % 2))
    uv_rem_x = 0.5 * float(int(x0) - 2 * uv_x0)
    uv_rem_y = 0.5 * float(int(y0) - 2 * uv_y0)
    uv_box = (uv_x0, uv_y0, even_cw // 2, even_ch // 2)

    for row_label, samples in rows_by_label:
        s10 = list(samples[:10])
        st = measure_shown_row_steadiness(s10, crop_box, source_bits=source_bits) if len(s10) >= 2 else {}
        stats_by_row[row_label] = st

        rhdr = np.full((24, ROW10_SHEET_W, 3), 42, dtype=np.uint8)
        p_pct = st.get("sharpness_pulse_pct")
        p_str = f"{p_pct:.2f}%" if p_pct is not None else str(st.get("pulse_status", "N/A (0 drawn)"))
        hf_f = st.get("mean_hf_film")
        hf_d = st.get("mean_hf_drawn")
        hf_f_str = f"{hf_f:.2f}" if hf_f is not None else "N/A"
        hf_d_str = f"{hf_d:.2f}" if hf_d is not None else "N/A"
        summary = (
            f"ROW: {row_label} | pulse={p_str} "
            f"(film_hf={hf_f_str} drawn_hf={hf_d_str}) "
            f"| min_detail_corr={st.get('min_detail_corr', 0.0):.4f} drift={st.get('detail_drift_rms', 0.0):.2f}"
        )
        cv2.putText(rhdr, summary[:150], (10, 17), cv2.FONT_HERSHEY_SIMPLEX, 0.43, (235, 245, 235), 1, cv2.LINE_AA)
        canvas.append(rhdr)

        tiles: List[np.ndarray] = []
        for idx_slot in range(10):
            if idx_slot < len(s10):
                smp = s10[idx_slot]
                patch_y = _extract_tracked_patch(smp.luma, even_box, smp.thing_offset_xy)
                if smp.chroma is not None and smp.chroma.shape[0] == 2:
                    dx_h = float(smp.thing_offset_xy[0]) * 0.5 + uv_rem_x
                    dy_h = float(smp.thing_offset_xy[1]) * 0.5 + uv_rem_y
                    pu = _extract_tracked_patch(smp.chroma[0], uv_box, (dx_h, dy_h))
                    pv = _extract_tracked_patch(smp.chroma[1], uv_box, (dx_h, dy_h))
                    patch_uv = torch.stack([pu, pv], dim=0)
                    bgr_p = yuv_to_bgr8(patch_y.cpu(), patch_uv.cpu(), hdr=hdr)
                    rendered_color = True
                else:
                    y8 = np.clip((patch_y.detach().cpu().numpy() * (255.0 / float((1 << int(source_bits)) - 1))), 0, 255).astype(np.uint8)
                    bgr_p = cv2.cvtColor(y8, cv2.COLOR_GRAY2BGR)
                tile = cv2.resize(bgr_p, (ROW10_TILE_W, tile_h), interpolation=cv2.INTER_NEAREST)
                tag = "FILM" if smp.is_film_frame else f"DRW {smp.moment:.1f}"
                hf_v = st.get("hf_rms_per_shown", [0.0] * 10)[idx_slot] if st else 0.0
                badge_col = (130, 255, 160) if smp.is_film_frame else (140, 215, 255)
                tile[:20, :] = (tile[:20, :].astype(np.float32) * 0.25).astype(np.uint8)
                cv2.putText(
                    tile,
                    f"#{idx_slot} {tag} hf={hf_v:.1f}",
                    (4, 14),
                    cv2.FONT_HERSHEY_SIMPLEX,
                    0.34,
                    badge_col,
                    1,
                    cv2.LINE_AA,
                )
            else:
                tile = np.full((tile_h, ROW10_TILE_W, 3), 32, dtype=np.uint8)
            tiles.append(tile)

        parts: List[np.ndarray] = [gap_c]
        for t_im in tiles:
            parts.append(t_im)
            parts.append(gap_c)
        strip = np.hstack(parts)
        assert strip.shape[1] == ROW10_SHEET_W <= TD_SHEET_MAX_W
        canvas.append(strip)
        canvas.append(np.full((ROW10_GAP, ROW10_SHEET_W, 3), 16, dtype=np.uint8))

    sheet = np.vstack(canvas)
    assert sheet.shape[1] <= TD_SHEET_MAX_W
    cv2.imwrite(out_path, sheet)
    return {
        "path": out_path,
        "shape": tuple(int(v) for v in sheet.shape),
        "rows": stats_by_row,
        "rendered_color": rendered_color,
        "colour_note": str(colour_note),
    }


def write_td_report(
    rows: List[Dict[str, Any]],
    out_dir: str,
    run_tag: str,
    *,
    separator_provenance: Optional[Dict[str, Any]] = None,
    motion_error_curve: Optional[Any] = None,
    prepared_debander_schema: Optional[Dict[str, Any]] = None,
    prepared_pulse_schema: Optional[Dict[str, Any]] = None,
) -> Dict[str, str]:
    """Write unified TD Markdown + CSV + JSON summary tables (backward compatible with optional
    separator provenance, per-band H/M/L columns, motion-error tolerance curves, prepared
    debander comparison schema, and Entry #38 prepared pulse / keyframe-pulsing schema)."""
    os.makedirs(out_dir, exist_ok=True)
    json_path = os.path.join(out_dir, f"{run_tag}_td_table.json")
    csv_path = os.path.join(out_dir, f"{run_tag}_td_table.csv")
    md_path = os.path.join(out_dir, f"{run_tag}_td_table.md")

    payload: Dict[str, Any] = {"run_tag": run_tag, "rows": rows}
    if separator_provenance is not None:
        payload["separator_provenance"] = separator_provenance
    if motion_error_curve is not None:
        payload["motion_error_curve"] = motion_error_curve
    if prepared_debander_schema is not None:
        payload["prepared_debander_schema"] = prepared_debander_schema
    if prepared_pulse_schema is not None:
        payload["prepared_pulse_schema"] = prepared_pulse_schema

    with open(json_path, "w", encoding="utf-8") as fh:
        json.dump(payload, fh, indent=2)

    base_cols = [
        "label",
        "part",
        "preset",
        "motion_source",
        "motion_source_actual",
        "weight_mode",
        "scene_id",
        "split",
        "real_recovered_share",
        "real_share_of_added",
        "invented_share_of_added",
        "grain_proj_pct",
        "flicker_d1",
        "edge_harm_delta",
        "occ_harm_delta",
        "chroma_U_mae",
        "chroma_V_mae",
        "total_ms",
    ]
    ext_cols = [
        "grain_column",
        "separator_name",
        "separator_tag",
        "separator_commit",
        "separator_mode",
        "neighbours_used",
        "frames_used",
        "frames_used_indices",
        "chosen_donors",
        "real_rec_H",
        "real_rec_M",
        "real_rec_L",
        "inv_H",
        "inv_M",
        "inv_L",
        "flicker_H",
        "flicker_M",
        "flicker_L",
        "flicker_full_d1",
        "kf_pulsing_status",
        "kf_jump_H_pct",
        "kf_jump_M_pct",
        "kf_jump_L_pct",
        "kf_abs_jump_H_pct",
        "kf_abs_jump_M_pct",
        "kf_abs_jump_L_pct",
        "kf_slope_H_pct",
        "kf_slope_M_pct",
        "kf_slope_L_pct",
        "slot_time_ms",
    ]
    present_ext = [c for c in ext_cols if any(c in r for r in rows)]
    cols = base_cols + present_ext

    with open(csv_path, "w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            flat_r = dict(r)
            for k_ser in ("frames_used_indices", "chosen_donors", "slot_time_ms"):
                if k_ser in flat_r and not isinstance(flat_r[k_ser], str):
                    flat_r[k_ser] = json.dumps(flat_r[k_ser])
            w.writerow(flat_r)

    lines = [f"# TD Skeleton Results Table — `{run_tag}`", ""]

    # Provenance header (Entry #18: separator name + commit 985feb71c when present)
    if separator_provenance is not None:
        sep_nm = separator_provenance.get("main_column_separator") or separator_provenance.get("separator_name", "")
        sep_cm = separator_provenance.get("main_column_commit") or separator_provenance.get("separator_commit", "")
        if sep_nm or sep_cm:
            lines.append(f"- **Grain Separator Provenance:** {sep_nm} (commit `{sep_cm}`)")
        if "grain_columns_present" in separator_provenance:
            lines.append(f"- **Grain Columns:** {', '.join(str(x) for x in separator_provenance['grain_columns_present'])}")
        lines.append("")
    else:
        commits = sorted({str(r.get("separator_commit", "")) for r in rows if r.get("separator_commit")})
        sep_names = sorted({str(r.get("separator_name", "")) for r in rows if r.get("separator_name")})
        if commits or sep_names:
            lines.append(
                f"- **Grain Separator Provenance:** {', '.join(sep_names) or 'external shared separator'} "
                f"(commit `{', '.join(commits) or 'n/a'}`)"
            )
            lines.append("")

    has_per_band = any(
        k in r for r in rows for k in ("real_rec_H", "real_rec_M", "real_rec_L", "frames_used", "grain_column")
    )
    has_sep_nb = any("neighbours_used" in r for r in rows)
    has_kf_pulse = any("kf_jump_H_pct" in r or "kf_slope_H_pct" in r or "kf_abs_jump_H_pct" in r for r in rows)
    if has_per_band:
        extra_hdr = (
            (" Sep Nb |" if has_sep_nb else "")
            + (" KF Jump H/M/L | KF Abs Jump H/M/L | KF Slope H/M/L |" if has_kf_pulse else "")
        )
        extra_sep = ("---:|" if has_sep_nb else "") + ("---|---|---|" if has_kf_pulse else "")
        lines.append(
            "| Label | Grain Col | Part | Motion (actual) | Weights | Scene | Split | Frames Used | Chosen Donors | "
            "Real rec (H/M/L) | Inv/Add (H/M/L) | Flicker d1 (H/M/L) | Grain kept % | Edge harm | Occ harm | U MAE | V MAE |"
            f"{extra_hdr} ms |"
        )
        lines.append(
            "|---|---|---|---|---|---|---|---:|---|---|---|---|---:|---:|---:|---:|---:|"
            f"{extra_sep}---:|"
        )
        for r in rows:
            ms_req = r.get("motion_source", "-")
            ms_act = r.get("motion_source_actual", ms_req)
            ms_disp = ms_req if ms_act == ms_req else f"{ms_req} ({ms_act})"
            fu_disp = r.get("frames_used", "-")
            cd_val = r.get("chosen_donors", [])
            if isinstance(cd_val, list) and cd_val:
                cd_parts: List[str] = []
                for d in cd_val:
                    if isinstance(d, dict):
                        fidx = d.get("frame_idx", d.get("donor_idx", "?"))
                        kind = d.get("kind", "?")
                        span = d.get("span", "?")
                        cd_parts.append(f"f{fidx}({kind},span={span})")
                    else:
                        cd_parts.append(str(d))
                cd_disp = ", ".join(cd_parts)
            else:
                cd_disp = "-"
            rr_disp = (
                f"{r.get('real_recovered_share','-')} "
                f"({r.get('real_rec_H','-')}/{r.get('real_rec_M','-')}/{r.get('real_rec_L','-')})"
            )
            iv_disp = (
                f"{r.get('invented_share_of_added','-')} "
                f"({r.get('inv_H','-')}/{r.get('inv_M','-')}/{r.get('inv_L','-')})"
            )
            fl_disp = (
                f"{r.get('flicker_d1','-')} "
                f"({r.get('flicker_H','-')}/{r.get('flicker_M','-')}/{r.get('flicker_L','-')})"
            )
            extra_cells = ""
            if has_sep_nb:
                extra_cells += f" {r.get('neighbours_used', '-')} |"
            if has_kf_pulse:
                st_kf = r.get("kf_pulsing_status")
                if st_kf and str(st_kf).startswith("N/A"):
                    kf_j_disp = str(st_kf)
                    kf_aj_disp = str(st_kf)
                    kf_s_disp = str(st_kf)
                else:
                    def _kf_cell(k: str) -> str:
                        val = r.get(k)
                        return "-" if val is None else str(val)
                    kf_j_disp = f"{_kf_cell('kf_jump_H_pct')}/{_kf_cell('kf_jump_M_pct')}/{_kf_cell('kf_jump_L_pct')}"
                    kf_aj_disp = f"{_kf_cell('kf_abs_jump_H_pct')}/{_kf_cell('kf_abs_jump_M_pct')}/{_kf_cell('kf_abs_jump_L_pct')}"
                    kf_s_disp = f"{_kf_cell('kf_slope_H_pct')}/{_kf_cell('kf_slope_M_pct')}/{_kf_cell('kf_slope_L_pct')}"
                extra_cells += f" {kf_j_disp} | {kf_aj_disp} | {kf_s_disp} |"
            lines.append(
                f"| {r.get('label','')} | {r.get('grain_column','-')} | {r.get('part','2a')} | {ms_disp} | "
                f"{r.get('weight_mode','')} | {r.get('scene_id','')} | {r.get('split','')} | {fu_disp} | {cd_disp} | "
                f"{rr_disp} | {iv_disp} | {fl_disp} | {r.get('grain_proj_pct','-')} | "
                f"{r.get('edge_harm_delta','-')} | {r.get('occ_harm_delta','-')} | "
                f"{r.get('chroma_U_mae','-')} | {r.get('chroma_V_mae','-')} |{extra_cells} {r.get('total_ms','-')} |"
            )
    else:
        lines.append(
            "| Label | Part | Motion (actual) | Weights | Scene | Split | Real rec | Real/Added | Invented/Added | Grain kept % | Flicker d1 | Edge harm | Occ harm | U MAE | V MAE | ms |"
        )
        lines.append(
            "|---|---|---|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|"
        )
        for r in rows:
            ms_req = r.get("motion_source", "-")
            ms_act = r.get("motion_source_actual", ms_req)
            ms_disp = ms_req if ms_act == ms_req else f"{ms_req} ({ms_act})"
            lines.append(
                f"| {r.get('label','')} | {r.get('part','2a')} | {ms_disp} | {r.get('weight_mode','')} | "
                f"{r.get('scene_id','')} | {r.get('split','')} | "
                f"{r.get('real_recovered_share','-')} | {r.get('real_share_of_added','-')} | "
                f"{r.get('invented_share_of_added','-')} | {r.get('grain_proj_pct','-')} | "
                f"{r.get('flicker_d1','-')} | {r.get('edge_harm_delta','-')} | {r.get('occ_harm_delta','-')} | "
                f"{r.get('chroma_U_mae','-')} | {r.get('chroma_V_mae','-')} | {r.get('total_ms','-')} |"
            )

    # Optional Motion-Error Tolerance Curve section (Entry #19)
    if motion_error_curve is not None:
        curves = motion_error_curve if isinstance(motion_error_curve, list) else [motion_error_curve]
        lines.extend(["", "## Motion-Error Tolerance Curve (Per-Band H / M / L)", ""])
        for mc in curves:
            if not isinstance(mc, dict) or "points" not in mc:
                continue
            sid = mc.get("scene_id", "scene")
            thr = mc.get("band_loss_threshold_px", {})
            lines.append(
                f"### Scene `{sid}` (loss threshold px: H={thr.get('H')}, M={thr.get('M')}, L={thr.get('L')})"
            )
            lines.append("")
            lines.append("| Shift (4K px) | Motion actual | H real / inv / gain | M real / inv / gain | L real / inv / gain |")
            lines.append("|---:|---|---|---|---|")
            for pt in mc.get("points", []):
                bd = pt.get("bands", {})
                def _fmt_b(bn: str) -> str:
                    b = bd.get(bn, {})
                    return f"{b.get('real_recovered_share','-')} / {b.get('invented_share_of_added','-')} / {b.get('net_mae_gain_vs_spoiled','-')}"
                lines.append(
                    f"| {pt.get('shift_px','-')} | {pt.get('motion_source_actual','-')} | "
                    f"{_fmt_b('H')} | {_fmt_b('M')} | {_fmt_b('L')} |"
                )
            lines.append("")

    # Optional Prepared Debander Comparison Schema section (Entry #19)
    if prepared_debander_schema is not None:
        lines.extend(
            [
                "",
                "## Debander Comparison (Prepared Schema — Not Run Yet)",
                "",
                f"- **Status:** {prepared_debander_schema.get('status', DEBANDER_PREPARED_STATUS)}",
                f"- **Debander Owner:** `{prepared_debander_schema.get('debander_owner', 'repair/deband/VpDebander.h')}`",
                f"- **Placement:** {prepared_debander_schema.get('slot_position', 'clean picture before grain back')}",
                "",
                "| Scene | Category | Bits | TD alone (wrong_steps_left% / steps_not_in_source% / grad_back) | Debander alone | TD then Debander (pre-grain) |",
                "|---|---|---:|---|---|---|",
            ]
        )
        for sr in prepared_debander_schema.get("rows", []):
            ta = sr.get("td_alone", {})
            da = sr.get("debander_alone", {})
            td_d = sr.get("td_then_debander", {})
            ta_str = (
                f"{ta.get('wrong_steps_left_pct','-')} / "
                f"{ta.get('steps_not_in_source_pct','-')} / "
                f"{ta.get('real_gradation_back','-')}"
            )
            lines.append(
                f"| {sr.get('scene_id','')} | {sr.get('category','')} | {sr.get('source_bits',10)} | "
                f"{ta_str} | {da.get('status', DEBANDER_PREPARED_STATUS)} | {td_d.get('status', DEBANDER_PREPARED_STATUS)} |"
            )
        lines.append("")

    # Optional Entry #38 Prepared Pulse Comparison Schema section
    if prepared_pulse_schema is not None:
        cb = prepared_pulse_schema.get("cost_basis_rtx_3050_ti_ms", {})
        lines.extend(
            [
                "",
                "## Keyframe Pulsing Comparison (Prepared Schema — Not Run Yet)",
                "",
                f"- **Status:** {prepared_pulse_schema.get('status', PULSE_PREPARED_STATUS)}",
                f"- **Arms:** {', '.join(str(a) for a in prepared_pulse_schema.get('arms', ['spoiled', 'td_alone', 'pulse_alone', 'td_then_pulse']))}",
                f"- **Product Order Citation:** {prepared_pulse_schema.get('product_order_citation', 'PipelineSlots.h / DetailPulse.h')}",
                f"- **Cost Basis:** `{prepared_pulse_schema.get('cost_basis_doc', 'docs/agent-reports/detail-pulse-perf.md')}` "
                f"(RTX 3050 Ti: 4K={cb.get('4k', 1.14)} ms, 2560x1600={cb.get('2560x1600', 0.70)} ms, 1080p={cb.get('1080p', 0.39)} ms)",
                "",
                "| Scene | Split | spoiled | td_alone | pulse_alone | td_then_pulse (pre-grain) |",
                "|---|---|---|---|---|---|",
            ]
        )
        for pr in prepared_pulse_schema.get("rows", []):
            sp_s = pr.get("spoiled", {}).get("status", PULSE_PREPARED_STATUS)
            td_s = pr.get("td_alone", {}).get("status", PULSE_PREPARED_STATUS)
            pl_s = pr.get("pulse_alone", {}).get("status", PULSE_PREPARED_STATUS)
            tp_s = pr.get("td_then_pulse", {}).get("status", PULSE_PREPARED_STATUS)
            lines.append(
                f"| {pr.get('scene_id', '')} | {pr.get('split', '')} | {sp_s} | {td_s} | {pl_s} | {tp_s} |"
            )
        lines.append("")

    with open(md_path, "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines) + "\n")

    return {"json": json_path, "csv": csv_path, "md": md_path}
