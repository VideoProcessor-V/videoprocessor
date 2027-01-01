"""Independent Red Team pure-CPU test suite for Change Log #54 & #55 Stage 2
(`stations/step1_depth.py` + `depth_first` switch in `D:\\codex\\reviews-scratch\\dj-base-wire`).

Strictly pure CPU (`CUDA_VISIBLE_DEVICES="-1"`, `torch.device("cpu")`, zero GPU/CUDA touch).
Zero mocks or stubs of `step1_depth`; tests real production seams directly:
  - `stations.step1_depth.run_step1_depth_frame`
  - `stations.step1_depth.Step1DepthTemporalState`
  - `stations.step1_depth.Step1SilenceReason`
  - `stations.step1_depth.measure_stretch_steadiness_over_time`
  - `settings.load_registry` (`depth_first` switch invariants)
  - `stations.pipeline.DejudderPipeline` (0.0 ULP pass-through parity with `depth_first=False/True`)
  - Real-frame pure-CPU read-only checks on `Jockey_247` frame 0 and `O16` frames 4 & 5

Coverage:
  1. All 7 synthetic cases x 3 grain strengths (0.5, 2.0, 5.0 in 10-bit [0, 1023] codes):
       - Case 1: Sharp before soft
       - Case 2: Soft before sharp (physically accurate Gaussian-feathered alpha)
       - Case 3: Smeared by motion (1D horizontal boxcar L=11) before still
       - Case 4: Still before smeared (1D horizontal boxcar L=11)
       - Case 5: Slanted bar through focal plane (ONE piece, hyperbolic defocus + negative control)
       - Case 6: Same slanted bar crossing itself (step only at crossing)
       - Case 7: All sharp (100% silent)
     Prints clean right / wrong / silent summary table per case x grain.
  2. True-edge sub-pixel localization (rough edges displaced +-6..12 full-px + search_radius=0 negative control).
  3. Cuts & still scenes (still bit-equality + multi-grain consistency; cut_before=True & None
     0.0 ULP reset parity; poisoned prior never votes; dissolve silence; fade-to-black silence, never "blurred").
  4. `depth_first` registry switch & 0.0 ULP `DejudderPipeline` invariants (False and True).
  5. Cost invariance (1 vs 10 vs 50 objects on same 320x320 frame) & bit-exact repeatability.
  6. Real-frame picture-native seam check (`Jockey_247` frame 0 patch [2130..2220, 740..850] & `O16` frames 4/5).
"""
from __future__ import annotations

import os

# Enforce pure CPU strictly before importing torch.
os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["ME_DEV"] = "cpu"
os.environ["CAM"] = "0"

import math
import sys
import time
import unittest
from typing import Any, Callable, Dict, List, Optional, Tuple

import cv2
import numpy as np
import torch

# Save/restore module-level CUDA guards cleanly in tearDownModule.
_ORIG_CUDA_IS_AVAILABLE = torch.cuda.is_available
_ORIG_CUDA_EMPTY_CACHE = torch.cuda.empty_cache
_ORIG_GRAD_ENABLED = torch.is_grad_enabled()
torch.cuda.is_available = lambda: False
torch.cuda.empty_cache = lambda: None
torch.set_grad_enabled(False)


def tearDownModule() -> None:
    torch.cuda.is_available = _ORIG_CUDA_IS_AVAILABLE
    torch.cuda.empty_cache = _ORIG_CUDA_EMPTY_CACHE
    torch.set_grad_enabled(_ORIG_GRAD_ENABLED)


_DJ_ROOT = r"D:\codex\reviews-scratch\dj-base-wire"
if _DJ_ROOT not in sys.path:
    sys.path.insert(0, _DJ_ROOT)

from cache import StageCache  # noqa: E402
from datasets import FilmPlaceSource, RaceCutoutSource, load_manifest  # noqa: E402
import ops  # noqa: E402
from settings import load_registry  # noqa: E402
from stations.pipeline import DejudderPipeline  # noqa: E402
from stations.step1_depth import (  # noqa: E402
    STEP1_MAX_SINGLE_VOTE_ERROR,
    STEP1_MIN_SINGLE_VOTE_ERROR,
    Step1CertaintyResult,
    Step1DepthResult,
    Step1DepthTemporalState,
    Step1EdgeStretch,
    Step1ProposalState,
    Step1SilenceReason,
    check_temporal_order_dispute,
    classify_blur_grain_regime,
    compute_order_certainty,
    estimate_vote_correlation_length,
    lookup_single_vote_error,
    measure_stretch_steadiness_over_time,
    render_step1_depth_sheet,
    run_step1_depth_frame,
)

CPU = torch.device("cpu")
GRAIN_LEVELS: Tuple[float, ...] = (0.5, 2.0, 5.0)


# ---------------------------------------------------------------------------
# Self-Contained Pure-CPU Physics & Array Helpers
# ---------------------------------------------------------------------------

def _arrays_bit_equal(a: np.ndarray, b: np.ndarray) -> bool:
    if a.shape != b.shape or a.dtype != b.dtype:
        return False
    if np.issubdtype(a.dtype, np.floating):
        return bool(np.array_equal(a, b, equal_nan=True))
    return bool(np.array_equal(a, b))


def _assert_results_bit_equal(tc: unittest.TestCase, r1: Step1DepthResult, r2: Step1DepthResult, label: str = "") -> None:
    fields = (
        "y",
        "x",
        "y_int",
        "x_int",
        "ny",
        "nx",
        "sigma_side0",
        "sigma_side1",
        "spread_side0",
        "spread_side1",
        "sigma_edge",
        "is_sudden_step",
        "is_gradual",
        "proposal_state",
        "delta_sudden",
        "step_z",
        "vote",
        "stretch_vote",
        "stretch_id",
        "confidence",
        "silence_reason",
    )
    prefix = f"[{label}] " if label else ""
    for fn in fields:
        a1 = getattr(r1, fn)
        a2 = getattr(r2, fn)
        tc.assertTrue(_arrays_bit_equal(a1, a2), f"{prefix}Field {fn!r} is not bit-equal (shape {a1.shape} vs {a2.shape})")


def _erf_np(x: np.ndarray) -> np.ndarray:
    x64 = np.asarray(x, dtype=np.float64)
    sign = np.sign(x64)
    ax = np.abs(x64)
    t = 1.0 / (1.0 + 0.3275911 * ax)
    poly = (
        ((((1.061405429 * t - 1.453152027) * t + 1.421413741) * t - 0.284496736) * t + 0.254829592)
        * t
    )
    return sign * (1.0 - poly * np.exp(-ax * ax))


def _gauss_blur_2d(img: np.ndarray, sigma: float) -> np.ndarray:
    if sigma <= 0.0:
        return img.astype(np.float32, copy=True)
    k = max(3, int(2 * math.ceil(3.5 * sigma) + 1))
    return cv2.GaussianBlur(img.astype(np.float32), (k, k), float(sigma), borderType=cv2.BORDER_REPLICATE)


def _boxcar_blur_h(img: np.ndarray, length_px: int) -> np.ndarray:
    """Exact normalized 1D horizontal boxcar PSF (motion smear along X)."""
    L = max(1, int(length_px))
    ker = np.full((1, L), 1.0 / float(L), dtype=np.float32)
    return cv2.filter2D(img.astype(np.float32), cv2.CV_32F, ker, borderType=cv2.BORDER_REPLICATE)


def _boxcar_blur_angle(img: np.ndarray, angle_deg: float, length_px: int = 11) -> np.ndarray:
    """Exact normalized odd-symmetric 1D line PSF along 0, 90, +45, or -45 deg (image coords: x right, y down)."""
    ang = float(angle_deg)
    if abs(ang) < 1e-3:
        return _boxcar_blur_h(img, length_px)
    if abs(ang - 90.0) < 1e-3 or abs(ang + 90.0) < 1e-3:
        L = max(1, int(length_px))
        ker = np.full((L, 1), 1.0 / float(L), dtype=np.float32)
        return cv2.filter2D(img.astype(np.float32), cv2.CV_32F, ker, borderType=cv2.BORDER_REPLICATE)
    # Diagonal line kernel: odd size 9 -> Euclidean length 8*sqrt(2) ~= 11.3 px with zero center shift
    L_d = 9
    if abs(ang - 45.0) < 1e-3:
        ker = np.eye(L_d, dtype=np.float32) / float(L_d)
        return cv2.filter2D(img.astype(np.float32), cv2.CV_32F, ker, borderType=cv2.BORDER_REPLICATE)
    if abs(ang + 45.0) < 1e-3:
        ker = np.fliplr(np.eye(L_d, dtype=np.float32)) / float(L_d)
        return cv2.filter2D(img.astype(np.float32), cv2.CV_32F, ker, borderType=cv2.BORDER_REPLICATE)
    raise ValueError(f"Unsupported boxcar angle: {angle_deg}")


def _render_rotated_motion_case(
    *,
    angle_deg: float,
    fg_smeared: bool,
    sigma_grain: float,
    seed: int,
    H: int = 400,
    W: int = 400,
    half_side: float = 76.0,
    period_px: float = 36.0,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """4-axis motion-smear case (0, 90, +45, -45 deg).

    Returns `(y10, fg_mask, perp_boundary_mask, para_boundary_mask)` where `perp` edges have
    `|v_mot . n| == 1` (MUST fire) and `para` edges have `v_mot . n == 0` (MUST stay silent).
    """
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float64)
    cy, cx = 0.5 * H, 0.5 * W
    th = math.radians(angle_deg)
    ca, sa = math.cos(th), math.sin(th)
    u = (xx - cx) * ca + (yy - cy) * sa
    v = -(xx - cx) * sa + (yy - cy) * ca

    def _rot_checker(lo: float, hi: float, pu: float, pv: float) -> np.ndarray:
        cu = ((u + 2000.0 + pu) % period_px) < (0.5 * period_px)
        cv = ((v + 2000.0 + pv) % period_px) < (0.5 * period_px)
        return np.where(np.logical_xor(cu, cv), lo, hi).astype(np.float32)

    bg_raw = _gauss_blur_2d(_rot_checker(240.0, 440.0, 2.0, 4.0), 0.7)
    fg_raw = _gauss_blur_2d(_rot_checker(620.0, 820.0, 9.0, 13.0), 0.7)
    alpha_crisp = ((np.abs(u) <= half_side) & (np.abs(v) <= half_side)).astype(np.float32)

    if fg_smeared:
        fg = _boxcar_blur_angle(fg_raw, angle_deg, 11)
        bg = bg_raw
        alpha = _boxcar_blur_angle(alpha_crisp, angle_deg, 11)
    else:
        fg = fg_raw
        bg = _boxcar_blur_angle(bg_raw, angle_deg, 11)
        alpha = alpha_crisp

    y10 = _add_grain(alpha * fg + (1.0 - alpha) * bg, sigma_grain, seed)
    fg_mask = (np.abs(u) <= half_side) & (np.abs(v) <= half_side)
    band = 5.5 if fg_smeared else 3.5
    excl = half_side - 24.0
    perp_bnd = (np.abs(np.abs(u) - half_side) <= band) & (np.abs(v) <= excl)
    para_bnd = (np.abs(np.abs(v) - half_side) <= band) & (np.abs(u) <= excl)
    return y10, fg_mask, perp_bnd, para_bnd


def _apply_spatial_gauss_bank(tex: np.ndarray, sig_map: np.ndarray, sig_levels: np.ndarray) -> np.ndarray:
    """Linearly interpolate a precomputed Gaussian blur bank to realize smooth spatially varying sigma(y, x)."""
    H, W = tex.shape
    bank = [_gauss_blur_2d(tex, float(sv)) for sv in sig_levels]
    sig_clip = np.clip(sig_map, sig_levels[0], sig_levels[-1])
    idx_hi = np.clip(np.searchsorted(sig_levels, sig_clip, side="right"), 1, len(sig_levels) - 1)
    idx_lo = idx_hi - 1
    s_lo = sig_levels[idx_lo]
    s_hi = sig_levels[idx_hi]
    frac = ((sig_clip - s_lo) / np.maximum(s_hi - s_lo, 1e-6)).astype(np.float32)
    out = np.empty((H, W), dtype=np.float32)
    for k in range(len(sig_levels) - 1):
        mk = idx_lo == k
        if np.any(mk):
            out[mk] = (1.0 - frac[mk]) * bank[k][mk] + frac[mk] * bank[k + 1][mk]
    return out


def _render_crossing_ramping_bars(
    *,
    sigma_grain: float = 1.0,
    seed: int = 9310,
    H: int = 400,
    W: int = 400,
    half_width: float = 50.0,
    angle_deg: float = 30.0,
    period_px: float = 32.0,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Case 6b: Two crossing bars that BOTH ramp smoothly through the focal plane.

    Front bar (+30 deg) has focal vertex at center (sharp 0.7..1.3 inside crossing, ramps to ~3.4 at ends).
    Back bar (-30 deg) has focal vertex shifted off-center (soft 2.3..4.5 inside crossing, sharp at u2=-150).
    """
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float64)
    cy, cx = 0.5 * H, 0.5 * W
    th = math.radians(angle_deg)
    c1, s1 = math.cos(th), math.sin(th)
    c2, s2 = math.cos(-th), math.sin(-th)

    u1 = (xx - cx) * c1 + (yy - cy) * s1
    v1 = -(xx - cx) * s1 + (yy - cy) * c1
    u2 = (xx - cx) * c2 + (yy - cy) * s2
    v2 = -(xx - cx) * s2 + (yy - cy) * c2

    tex_back = np.where(
        np.logical_xor(((u2 + 2000.0) % period_px) < (0.5 * period_px), ((v2 + 2000.0) % period_px) < (0.5 * period_px)),
        240.0,
        440.0,
    ).astype(np.float32)
    # Shift v1 phase by +8.0 px so checkerboard transitions stay >=6.0 px inside half_width=50.0
    # (prevents the phase collision at (2000+48)%32==0 that merged a 2.0-px sliver into the silhouette).
    tex_front = np.where(
        np.logical_xor(((u1 + 2000.0) % period_px) < (0.5 * period_px), ((v1 + 2000.0 + 8.0) % period_px) < (0.5 * period_px)),
        600.0,
        840.0,
    ).astype(np.float32)

    sig_levels = np.array([0.7, 1.0, 1.4, 1.8, 2.2, 2.6, 3.0, 3.5, 4.0, 4.6, 5.2, 5.8], dtype=np.float64)
    sig_front_map = np.sqrt(0.7 * 0.7 + (0.024 * u1) ** 2)
    sig_back_map = np.sqrt(0.7 * 0.7 + (0.022 * (u2 + 150.0)) ** 2)

    arm_back_img = _apply_spatial_gauss_bank(tex_back, sig_back_map, sig_levels)
    arm_front_img = _apply_spatial_gauss_bank(tex_front, sig_front_map, sig_levels)

    dist_back = half_width - np.abs(v2)
    dist_front = half_width - np.abs(v1)
    alpha_back = np.clip(0.5 * (1.0 + _erf_np(dist_back / (math.sqrt(2.0) * np.maximum(sig_back_map, 0.5)))), 0.0, 1.0).astype(np.float32)
    alpha_front = np.clip(0.5 * (1.0 + _erf_np(dist_front / (math.sqrt(2.0) * np.maximum(sig_front_map, 0.5)))), 0.0, 1.0).astype(np.float32)

    plain_bg = np.full((H, W), 150.0, dtype=np.float32)
    clean = alpha_front * arm_front_img + (1.0 - alpha_front) * (alpha_back * arm_back_img + (1.0 - alpha_back) * plain_bg)
    y10 = _add_grain(clean, sigma_grain, seed)

    front_mask = dist_front >= 0.0
    back_mask = dist_back >= 0.0
    cross_bnd = (np.abs(dist_front) <= 3.5) & (dist_back >= 16.0)
    return y10, front_mask, back_mask, cross_bnd


def _make_synthetic_step1_result(
    H: int,
    W: int,
    stretches_spec: List[Tuple[np.ndarray, np.ndarray, float, float, int, int]],
) -> Step1DepthResult:
    """Build a minimal deterministic `Step1DepthResult` for unit-testing `measure_stretch_steadiness_over_time`.

    Each item in `stretches_spec`: `(ys, xs, ny, nx, stretch_id, stretch_vote)`.
    """
    all_y = np.concatenate([s[0] for s in stretches_spec]).astype(np.float32)
    all_x = np.concatenate([s[1] for s in stretches_spec]).astype(np.float32)
    all_ny = np.concatenate([np.full(s[0].shape, s[2], dtype=np.float32) for s in stretches_spec])
    all_nx = np.concatenate([np.full(s[0].shape, s[3], dtype=np.float32) for s in stretches_spec])
    all_sid = np.concatenate([np.full(s[0].shape, s[4], dtype=np.int32) for s in stretches_spec])
    all_sv = np.concatenate([np.full(s[0].shape, s[5], dtype=np.int8) for s in stretches_spec])
    N = int(all_y.size)
    st_objs: List[Step1EdgeStretch] = []
    for ys, xs, ny_v, nx_v, sid, sv in stretches_spec:
        np_i = int(ys.size)
        st_objs.append(
            Step1EdgeStretch(
                stretch_id=int(sid),
                n_points=np_i,
                centroid_y=float(np.mean(ys)),
                centroid_x=float(np.mean(xs)),
                mean_ny=float(ny_v),
                mean_nx=float(nx_v),
                pos_votes=np_i if sv > 0 else 0,
                neg_votes=np_i if sv < 0 else 0,
                silent_votes=np_i if sv == 0 else 0,
                vote=int(sv),
                confidence=1.0 if sv != 0 else 0.0,
                silence_reason=0,
                sigma_side0=0.7,
                sigma_side1=3.5,
                spread_side0=0.2,
                spread_side1=0.2,
                sigma_edge=0.7,
                answer_share=1.0 if sv != 0 else 0.0,
                corr_len_px=16.0,
                n_eff=float(np_i) / 16.0,
                single_vote_error=0.08,
                prob_right=0.98 if sv != 0 else 0.0,
                prob_chance=0.02 if sv != 0 else 1.0,
            )
        )
    return Step1DepthResult(
        y=all_y,
        x=all_x,
        y_int=np.clip(np.rint(all_y).astype(np.int32), 0, H - 1),
        x_int=np.clip(np.rint(all_x).astype(np.int32), 0, W - 1),
        ny=all_ny,
        nx=all_nx,
        sigma_side0=np.full(N, 0.7, dtype=np.float32),
        sigma_side1=np.full(N, 3.5, dtype=np.float32),
        spread_side0=np.full(N, 0.2, dtype=np.float32),
        spread_side1=np.full(N, 0.2, dtype=np.float32),
        sigma_edge=np.full(N, 0.7, dtype=np.float32),
        is_sudden_step=np.ones(N, dtype=bool),
        is_gradual=np.zeros(N, dtype=bool),
        proposal_state=np.full(N, int(Step1ProposalState.CONFIRMED), dtype=np.int8),
        delta_sudden=np.full(N, 2.8, dtype=np.float32),
        step_z=np.full(N, 5.0, dtype=np.float32),
        vote=all_sv.copy(),
        stretch_vote=all_sv.copy(),
        stretch_id=all_sid,
        confidence=np.ones(N, dtype=np.float32),
        silence_reason=np.zeros(N, dtype=np.int8),
        stretches=st_objs,
        height=int(H),
        width=int(W),
        grain_sigma_median_10bit=1.0,
        frame_silence_reason=Step1SilenceReason.NONE,
        silence_counts={r.name: 0 for r in Step1SilenceReason},
        diagnostics={},
    )


def _make_checker(
    h: int,
    w: int,
    lo: float,
    hi: float,
    period_px: float = 32.0,
    phase_x: float = 0.0,
    phase_y: float = 0.0,
) -> np.ndarray:
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    cx = ((xx + phase_x) % period_px) < (period_px * 0.5)
    cy = ((yy + phase_y) % period_px) < (period_px * 0.5)
    pat = np.logical_xor(cx, cy).astype(np.float64)
    return (lo + (hi - lo) * pat).astype(np.float32)


def _add_grain(img: np.ndarray, sigma_grain: float, seed: int) -> np.ndarray:
    rng = np.random.default_rng(seed)
    noise = rng.normal(0.0, float(sigma_grain), size=img.shape)
    return np.clip(img.astype(np.float64) + noise, 0.0, 1023.0).astype(np.float32)


def _eval_front_votes_vs_mask(
    res: Step1DepthResult,
    mask_eval: np.ndarray,
    front_mask: np.ndarray,
    step_probe_px: float = 4.0,
) -> Tuple[int, int, int, int]:
    """Count (n_sudden, right, wrong, silent) among points selected by `mask_eval`.

    Uses `step1_depth` front-side convention: `f = -vote * (nx, ny)` points INTO the front side.
    A vote is RIGHT iff `(p + step*f)` lands inside `front_mask` and `(p - step*f)` lands outside.
    """
    H, W = front_mask.shape
    sel = mask_eval
    n_sud = int(np.sum(sel & res.is_sudden_step))
    idx = np.flatnonzero(sel & res.is_sudden_step)
    right = 0
    wrong = 0
    silent = 0
    for i in idx:
        v = int(res.vote[i])
        if v == 0:
            silent += 1
            continue
        fy = -float(v) * float(res.ny[i])
        fx = -float(v) * float(res.nx[i])
        py = float(res.y[i])
        px = float(res.x[i])
        y_f = int(np.clip(round(py + step_probe_px * fy), 0, H - 1))
        x_f = int(np.clip(round(px + step_probe_px * fx), 0, W - 1))
        y_b = int(np.clip(round(py - step_probe_px * fy), 0, H - 1))
        x_b = int(np.clip(round(px - step_probe_px * fx), 0, W - 1))
        in_f = bool(front_mask[y_f, x_f])
        in_b = bool(front_mask[y_b, x_b])
        if in_f and (not in_b):
            right += 1
        elif (not in_f) and in_b:
            wrong += 1
        else:
            silent += 1
    return n_sud, right, wrong, silent


def _box_boundary_masks(
    res: Step1DepthResult,
    x0: float,
    y0: float,
    x1: float,
    y1: float,
    band_px: float = 3.5,
    corner_excl_px: float = 20.0,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Return `(all_boundary, vertical_interior, horizontal_interior)` boolean point masks."""
    y = res.y.astype(np.float64)
    x = res.x.astype(np.float64)
    on_left = (np.abs(x - x0) <= band_px) & (y >= y0 - band_px) & (y <= y1 + band_px)
    on_right = (np.abs(x - x1) <= band_px) & (y >= y0 - band_px) & (y <= y1 + band_px)
    on_top = (np.abs(y - y0) <= band_px) & (x >= x0 - band_px) & (x <= x1 + band_px)
    on_bot = (np.abs(y - y1) <= band_px) & (x >= x0 - band_px) & (x <= x1 + band_px)
    all_b = on_left | on_right | on_top | on_bot
    vert_int = (on_left | on_right) & (y >= y0 + corner_excl_px) & (y <= y1 - corner_excl_px)
    horiz_int = (on_top | on_bot) & (x >= x0 + corner_excl_px) & (x <= x1 - corner_excl_px)
    return all_b, vert_int, horiz_int


# ---------------------------------------------------------------------------
# Synthetic Generators for All 7 Cases
# ---------------------------------------------------------------------------

def _render_box_defocus_case(
    *,
    sigma_fg: float,
    sigma_bg: float,
    alpha_sigma: float,
    sigma_grain: float,
    seed: int,
    H: int = 360,
    W: int = 360,
    box_xyxy: Tuple[float, float, float, float] = (108.0, 108.0, 252.0, 252.0),
    period_px: float = 32.0,
) -> Tuple[np.ndarray, np.ndarray, Tuple[float, float, float, float]]:
    """Cases 1 (sharp-before-soft), 2 (soft-before-sharp), 7 (all-sharp)."""
    x0, y0, x1, y1 = box_xyxy
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float64)
    # Distinct mean luma + multi-orientation checkerboard texture (amplitude 200 in 10-bit codes)
    bg_raw = _make_checker(H, W, 240.0, 440.0, period_px=period_px, phase_x=3.0, phase_y=5.0)
    fg_raw = _make_checker(H, W, 620.0, 820.0, period_px=period_px, phase_x=11.0, phase_y=7.0)
    bg = _gauss_blur_2d(bg_raw, sigma_bg)
    fg = _gauss_blur_2d(fg_raw, sigma_fg)
    # Physically accurate Gaussian-feathered matte I = alpha_blur * fg_blur + (1 - alpha_blur) * bg
    dist_in = np.minimum(np.minimum(xx - x0, x1 - xx), np.minimum(yy - y0, y1 - yy))
    alpha_sharp = (dist_in >= 0.0).astype(np.float32)
    alpha_blur = _gauss_blur_2d(alpha_sharp, alpha_sigma) if alpha_sigma > 0.0 else alpha_sharp
    clean = alpha_blur * fg + (1.0 - alpha_blur) * bg
    y10 = _add_grain(clean, sigma_grain, seed)
    return y10, (dist_in >= 0.0), box_xyxy


def _render_box_motion_case(
    *,
    fg_smeared: bool,
    sigma_grain: float,
    seed: int,
    smear_len_px: int = 11,
    H: int = 360,
    W: int = 360,
    box_xyxy: Tuple[float, float, float, float] = (108.0, 108.0, 252.0, 252.0),
    period_px: float = 32.0,
) -> Tuple[np.ndarray, np.ndarray, Tuple[float, float, float, float]]:
    """Cases 3 (motion-smeared before still) and 4 (still before motion-smeared)."""
    x0, y0, x1, y1 = box_xyxy
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float64)
    bg_raw = _make_checker(H, W, 240.0, 440.0, period_px=period_px, phase_x=2.0, phase_y=4.0)
    fg_raw = _make_checker(H, W, 620.0, 820.0, period_px=period_px, phase_x=9.0, phase_y=13.0)
    dist_in = np.minimum(np.minimum(xx - x0, x1 - xx), np.minimum(yy - y0, y1 - yy))
    alpha_crisp = (dist_in >= 0.0).astype(np.float32)
    if fg_smeared:
        # Case 3: moving object smeared horizontally (both texture and silhouette) over sharp still bg
        fg = _boxcar_blur_h(_gauss_blur_2d(fg_raw, 0.7), smear_len_px)
        bg = _gauss_blur_2d(bg_raw, 0.7)
        alpha = _boxcar_blur_h(alpha_crisp, smear_len_px)
    else:
        # Case 4: sharp still object with crisp matte over horizontally motion-smeared bg
        fg = _gauss_blur_2d(fg_raw, 0.7)
        bg = _boxcar_blur_h(_gauss_blur_2d(bg_raw, 0.7), smear_len_px)
        alpha = alpha_crisp
    clean = alpha * fg + (1.0 - alpha) * bg
    y10 = _add_grain(clean, sigma_grain, seed)
    return y10, (dist_in >= 0.0), box_xyxy


def _render_slanted_bar_focal_ramp(
    *,
    sigma_grain: float,
    seed: int,
    H: int = 260,
    W: int = 340,
    angle_deg: float = 15.0,
    half_width: float = 54.0,
    sigma_min: float = 0.7,
    g_slope: float = 0.036,
    period_s: float = 32.0,
) -> Tuple[np.ndarray, np.ndarray]:
    """Case 5: Single slanted textured bar spanning the frame with hyperbolic defocus
    `sigma(s) = sqrt(sigma_min^2 + (g_slope * s)^2)` from ~3.5..5 through 0.7 to ~3.5..5.
    """
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float64)
    cy, cx = 0.5 * H, 0.5 * W
    th = math.radians(angle_deg)
    ca, sa = math.cos(th), math.sin(th)
    s_coord = (xx - cx) * ca + (yy - cy) * sa
    t_coord = -(xx - cx) * sa + (yy - cy) * ca

    # Stripes strictly perpendicular to bar axis so interior edge normals point along the ramp axis s
    bar_tex = np.where(((s_coord + 1000.0) % period_s) < (0.5 * period_s), 520.0, 820.0).astype(np.float32)

    # Smoothly interpolate across a dense Gaussian blur bank to realize exact hyperbolic sigma(s)
    sig_levels = np.array([0.7, 1.0, 1.4, 1.8, 2.2, 2.6, 3.0, 3.5, 4.0, 4.6, 5.2, 5.8, 6.5], dtype=np.float64)
    bank = [_gauss_blur_2d(bar_tex, float(sv)) for sv in sig_levels]
    sig_map = np.sqrt(sigma_min * sigma_min + (g_slope * s_coord) ** 2)
    sig_clip = np.clip(sig_map, sig_levels[0], sig_levels[-1])

    idx_hi = np.searchsorted(sig_levels, sig_clip, side="right")
    idx_hi = np.clip(idx_hi, 1, len(sig_levels) - 1)
    idx_lo = idx_hi - 1
    s_lo = sig_levels[idx_lo]
    s_hi = sig_levels[idx_hi]
    frac = ((sig_clip - s_lo) / np.maximum(s_hi - s_lo, 1e-6)).astype(np.float32)

    bar_blurred = np.empty((H, W), dtype=np.float32)
    for k in range(len(sig_levels) - 1):
        mk = idx_lo == k
        if np.any(mk):
            bar_blurred[mk] = (1.0 - frac[mk]) * bank[k][mk] + frac[mk] * bank[k + 1][mk]

    # Plain background outside bar -> outer edges are PLAIN_SIDE (silent), interior tests course subtraction
    bg_plain = np.full((H, W), 300.0, dtype=np.float32)
    dist_bar = half_width - np.abs(t_coord)
    alpha_bar = np.clip(0.5 * (1.0 + _erf_np(dist_bar / (math.sqrt(2.0) * np.maximum(sig_map, 0.5)))), 0.0, 1.0).astype(
        np.float32
    )
    clean = alpha_bar * bar_blurred + (1.0 - alpha_bar) * bg_plain
    y10 = _add_grain(clean, sigma_grain, seed)
    return y10, (np.abs(t_coord) <= half_width)


def _render_crossing_slanted_bars(
    *,
    sigma_grain: float,
    seed: int,
    H: int = 380,
    W: int = 380,
    half_width: float = 48.0,
    angle_deg: float = 30.0,
    sigma_front: float = 0.75,
    sigma_back: float = 3.5,
    period_px: float = 32.0,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Case 6: Same slanted bar crossing itself (sharp arm in front of soft arm over plain bg).

    Returns `(y10, front_arm_mask, back_arm_mask, cross_boundary_mask)`.
    """
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float64)
    cy, cx = 0.5 * H, 0.5 * W
    th = math.radians(angle_deg)
    c1, s1 = math.cos(th), math.sin(th)
    c2, s2 = math.cos(-th), math.sin(-th)

    # Front sharp arm (+angle_deg) and back soft arm (-angle_deg)
    u1 = (xx - cx) * c1 + (yy - cy) * s1
    v1 = -(xx - cx) * s1 + (yy - cy) * c1
    u2 = (xx - cx) * c2 + (yy - cy) * s2
    v2 = -(xx - cx) * s2 + (yy - cy) * c2

    # Multi-orientation checkerboards in each arm's own frame for strong aligned texture edges
    tex_back = np.where(
        np.logical_xor(((u2 + 1000.0) % period_px) < (0.5 * period_px), ((v2 + 1000.0) % period_px) < (0.5 * period_px)),
        240.0,
        440.0,
    ).astype(np.float32)
    tex_front = np.where(
        np.logical_xor(((u1 + 1000.0) % period_px) < (0.5 * period_px), ((v1 + 1000.0) % period_px) < (0.5 * period_px)),
        600.0,
        840.0,
    ).astype(np.float32)

    arm_back_img = _gauss_blur_2d(tex_back, sigma_back)
    arm_front_img = _gauss_blur_2d(tex_front, sigma_front)

    dist_back = half_width - np.abs(v2)
    dist_front = half_width - np.abs(v1)
    alpha_back = _gauss_blur_2d((dist_back >= 0.0).astype(np.float32), sigma_back)
    alpha_front = _gauss_blur_2d((dist_front >= 0.0).astype(np.float32), sigma_front)

    # Composite back arm over plain background, then sharp front arm on top
    plain_bg = np.full((H, W), 150.0, dtype=np.float32)
    with_back = alpha_back * arm_back_img + (1.0 - alpha_back) * plain_bg
    clean = alpha_front * arm_front_img + (1.0 - alpha_front) * with_back
    y10 = _add_grain(clean, sigma_grain, seed)

    front_mask = dist_front >= 0.0
    back_mask = dist_back >= 0.0
    # True crossing boundary: edges of front arm that lie inside back arm (away from 4 diamond tips)
    cross_bnd = (np.abs(dist_front) <= 3.5) & (dist_back >= 16.0)
    return y10, front_mask, back_mask, cross_bnd


# ---------------------------------------------------------------------------
# Minimal Synthetic FrameSource for DejudderPipeline `depth_first` Tests
# ---------------------------------------------------------------------------

def _build_owner_dict(
    H: int,
    W: int,
    I_h: torch.Tensor,
    va: torch.Tensor,
    vb: torch.Tensor,
    q_cell: torch.Tensor,
    wa_cell: torch.Tensor,
    wb_cell: torch.Tensor,
    sc: float = 4.0,
) -> Dict[str, Any]:
    HC, WC = H // 4, W // 4
    S4 = ops.u2(torch.arange(H * W, dtype=torch.long).reshape(H, W))
    return {
        "a": torch.zeros((2, 2, HC, WC), dtype=torch.float32),
        "b": torch.zeros((2, 2, HC, WC), dtype=torch.float32),
        "va": va.clone().float(),
        "vb": vb.clone().float(),
        "trust": torch.full((H, W), 2.0, dtype=torch.float32),
        "ej": torch.full((H, W), 0.25 * sc, dtype=torch.float32),
        "ek": torch.full((H, W), 0.25 * sc, dtype=torch.float32),
        "s": float(sc),
        "D": torch.zeros((2, 2, HC, WC), dtype=torch.float32),
        "n": 2,
        "q": q_cell.clone().float(),
        "wa": wa_cell.clone().float(),
        "wb": wb_cell.clone().float(),
        "S4": S4.clone(),
        "bad4": None,
        "done": 1,
        "I": I_h.clone().float(),
    }


class _SyntheticPipelineSource:
    """Minimal pure-CPU FrameSource (128x128 4K / 64x64 half) matching contracts.FrameSource."""

    def __init__(self, frames_yu: List[Tuple[torch.Tensor, torch.Tensor]], source_id: str = "syn_depth_first_128"):
        self.lo = 0
        self.hi = len(frames_yu) - 1
        self.source_id = source_id
        self.hdr = False
        self.crop = None
        self.bits = 10
        self._frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
        self._owners: Dict[int, Dict[str, Any]] = {}
        self._raw: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        self._cam: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]] = {}
        for i, (Y, UV) in enumerate(frames_yu):
            Yf = Y.float()
            UVf = UV.float()
            I_h = ops.half_frame(Yf, UVf)
            self._frames[i] = (Yf, UVf, I_h)
            H, W = I_h.shape[-2], I_h.shape[-1]
            HC, WC = H // 4, W // 4
            va = torch.zeros((2, H, W), dtype=torch.float32)
            vb = torch.zeros((2, H, W), dtype=torch.float32)
            q_cell = torch.zeros((HC, WC), dtype=torch.float32)
            wa = torch.zeros((2, HC, WC), dtype=torch.float32)
            wb = torch.zeros((2, HC, WC), dtype=torch.float32)
            self._owners[i] = _build_owner_dict(H, W, I_h, va, vb, q_cell, wa, wb, sc=4.0)
        for k in range(self.hi):
            H, W = self._frames[k][2].shape[-2], self._frames[k][2].shape[-1]
            HC, WC = H // 4, W // 4
            F = torch.zeros((3, HC, WC), dtype=torch.float32)
            G = torch.zeros((3, HC, WC), dtype=torch.float32)
            F[2] = 0.5
            G[2] = 0.5
            self._raw[k] = (F, G)
            self._cam[k] = (torch.zeros((2, HC, WC)), torch.zeros((2, HC, WC)))

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        return self._frames[i]

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False):
        return self._raw.get(k)

    def matcher_trust(self, k: int):
        return None

    def camera_pair(self, k: int, hc: int, wc: int, device: torch.device):
        return self._cam.get(k)

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0):
        return self._owners.get(i)

    def stored_repaired_motion(self, k: int):
        return None

    def stored_thing_labels(self, i: int):
        return None


# ---------------------------------------------------------------------------
# Test Suite
# ---------------------------------------------------------------------------

class TestStep1DepthCPU(unittest.TestCase):
    """Independent Red Team pure-CPU verification for Change Log #54 & #55 Stage 2."""

    def setUp(self) -> None:
        self._t0 = time.perf_counter()

    def tearDown(self) -> None:
        dt = time.perf_counter() - self._t0
        print(f"  [time] {self.id().split('.')[-1]}: {dt:.2f}s", flush=True)

    # ------------------------------------------------------------------
    # 1. All 7 Synthetic Cases x 3 Grain Strengths (0.5, 2.0, 5.0)
    # ------------------------------------------------------------------
    def test_1_seven_synthetic_cases_three_grains(self) -> None:
        rows: List[Tuple[str, float, int, int, int, int, int, int, str]] = []
        print("\n=== TEST 1: 7 SYNTHETIC CASES x 3 GRAIN STRENGTHS (10-bit [0, 1023]) ===")

        for g_idx, grain in enumerate(GRAIN_LEVELS):
            base_seed = 4100 + g_idx * 100

            # Case 1: Sharp before soft
            y1, fg1, box1 = _render_box_defocus_case(
                sigma_fg=0.7, sigma_bg=3.5, alpha_sigma=0.7, sigma_grain=grain, seed=base_seed + 1
            )
            r1 = run_step1_depth_frame(y1, sigma_grain=grain)
            b1_all, _, _ = _box_boundary_masks(r1, *box1)
            n_sud1, ok1, bad1, sil1 = _eval_front_votes_vs_mask(r1, b1_all, fg1)
            n_dec1 = ok1 + bad1
            rows.append(("1_sharp_before_soft", grain, int(r1.diagnostics["n_points"]), n_sud1, int(r1.diagnostics["n_gradual"]), ok1, bad1, sil1, r1.frame_silence_reason.name))
            self.assertGreater(n_sud1, 20, f"Case 1 grain={grain}: expected sudden steps at boundary, got {n_sud1}")
            self.assertGreater(n_dec1, 15, f"Case 1 grain={grain}: expected decided votes, got {n_dec1}")
            self.assertGreaterEqual(ok1 / max(n_dec1, 1), 0.85, f"Case 1 grain={grain}: low right rate {ok1}/{n_dec1}")
            self.assertLessEqual(bad1 / max(n_dec1, 1), 0.15, f"Case 1 grain={grain}: high wrong rate {bad1}/{n_dec1}")

            # Case 2: Soft before sharp (physically accurate Gaussian-feathered alpha)
            y2, fg2, box2 = _render_box_defocus_case(
                sigma_fg=3.5, sigma_bg=0.7, alpha_sigma=3.5, sigma_grain=grain, seed=base_seed + 2
            )
            r2 = run_step1_depth_frame(y2, sigma_grain=grain)
            b2_all, _, _ = _box_boundary_masks(r2, *box2, band_px=4.5)
            n_sud2, ok2, bad2, sil2 = _eval_front_votes_vs_mask(r2, b2_all, fg2, step_probe_px=5.0)
            n_dec2 = ok2 + bad2
            rows.append(("2_soft_before_sharp", grain, int(r2.diagnostics["n_points"]), n_sud2, int(r2.diagnostics["n_gradual"]), ok2, bad2, sil2, r2.frame_silence_reason.name))
            self.assertGreater(n_sud2, 20, f"Case 2 grain={grain}: expected sudden steps at soft-front boundary, got {n_sud2}")
            self.assertGreater(n_dec2, 15, f"Case 2 grain={grain}: expected decided votes, got {n_dec2}")
            self.assertGreaterEqual(ok2 / max(n_dec2, 1), 0.85, f"Case 2 grain={grain}: low right rate {ok2}/{n_dec2}")
            self.assertLessEqual(bad2 / max(n_dec2, 1), 0.15, f"Case 2 grain={grain}: high wrong rate {bad2}/{n_dec2}")

            # Case 3: Smeared by motion (1D horizontal boxcar L=11) before still
            y3, fg3, box3 = _render_box_motion_case(
                fg_smeared=True, sigma_grain=grain, seed=base_seed + 3, smear_len_px=11
            )
            r3 = run_step1_depth_frame(y3, sigma_grain=grain)
            _, v3, h3 = _box_boundary_masks(r3, *box3, band_px=5.0, corner_excl_px=24.0)
            n_sud3v, ok3, bad3, sil3 = _eval_front_votes_vs_mask(r3, v3, fg3, step_probe_px=6.0)
            n_sud3h = int(np.sum(h3 & r3.is_sudden_step))
            n_h3_tot = int(np.sum(h3))
            n_dec3 = ok3 + bad3
            rows.append(("3_smeared_before_still_V", grain, int(r3.diagnostics["n_points"]), n_sud3v, int(r3.diagnostics["n_gradual"]), ok3, bad3, sil3, f"h_sud={n_sud3h}/{n_h3_tot}"))
            self.assertGreater(n_sud3v, 10, f"Case 3 grain={grain}: expected vertical sudden steps, got {n_sud3v}")
            self.assertGreater(n_dec3, 8, f"Case 3 grain={grain}: expected vertical decided votes, got {n_dec3}")
            self.assertGreaterEqual(ok3 / max(n_dec3, 1), 0.80, f"Case 3 grain={grain}: low vertical right rate {ok3}/{n_dec3}")
            self.assertLessEqual(
                n_sud3h, max(2, int(0.05 * max(n_h3_tot, 1))),
                f"Case 3 grain={grain}: horizontal v.n=0 edges should stay silent, got {n_sud3h}/{n_h3_tot}",
            )

            # Case 4: Still before smeared (1D horizontal boxcar L=11)
            y4, fg4, box4 = _render_box_motion_case(
                fg_smeared=False, sigma_grain=grain, seed=base_seed + 4, smear_len_px=11
            )
            r4 = run_step1_depth_frame(y4, sigma_grain=grain)
            _, v4, h4 = _box_boundary_masks(r4, *box4, band_px=3.5, corner_excl_px=24.0)
            n_sud4v, ok4, bad4, sil4 = _eval_front_votes_vs_mask(r4, v4, fg4, step_probe_px=4.0)
            n_sud4h = int(np.sum(h4 & r4.is_sudden_step))
            n_h4_tot = int(np.sum(h4))
            n_dec4 = ok4 + bad4
            rows.append(("4_still_before_smeared_V", grain, int(r4.diagnostics["n_points"]), n_sud4v, int(r4.diagnostics["n_gradual"]), ok4, bad4, sil4, f"h_sud={n_sud4h}/{n_h4_tot}"))
            self.assertGreater(n_sud4v, 10, f"Case 4 grain={grain}: expected vertical sudden steps, got {n_sud4v}")
            self.assertGreater(n_dec4, 8, f"Case 4 grain={grain}: expected vertical decided votes, got {n_dec4}")
            self.assertGreaterEqual(ok4 / max(n_dec4, 1), 0.80, f"Case 4 grain={grain}: low vertical right rate {ok4}/{n_dec4}")
            self.assertLessEqual(
                n_sud4h, max(2, int(0.05 * max(n_h4_tot, 1))),
                f"Case 4 grain={grain}: horizontal v.n=0 edges should stay silent, got {n_sud4h}/{n_h4_tot}",
            )

            # Case 5: Slanted bar through focal plane (ONE piece) + negative control
            y5, _ = _render_slanted_bar_focal_ramp(sigma_grain=grain, seed=base_seed + 5)
            r5 = run_step1_depth_frame(y5, sigma_grain=grain)
            n_pts5 = int(r5.diagnostics["n_points"])
            n_sud5 = int(r5.diagnostics["n_sudden_steps"])
            n_grad5 = int(r5.diagnostics["n_gradual"])
            # In-test negative control: naive |sigma_side1 - sigma_side0| >= 0.5 WITHOUT course subtraction
            both_fin5 = np.isfinite(r5.sigma_side0) & np.isfinite(r5.sigma_side1)
            naive_sud5 = int(np.sum(both_fin5 & (np.abs(r5.sigma_side1 - r5.sigma_side0) >= 0.5)))
            rows.append(("5_slanted_bar_one_piece", grain, n_pts5, n_sud5, n_grad5, 0, 0, int(r5.diagnostics["n_silent"]), f"naive={naive_sud5}"))
            self.assertGreater(n_grad5, 0, f"Case 5 grain={grain}: expected GRADUAL_COURSE edges > 0")
            self.assertLessEqual(
                n_sud5, max(0, int(0.02 * max(n_pts5, 1))),
                f"Case 5 grain={grain}: false split on one-piece focal ramp ({n_sud5}/{n_pts5} sudden)",
            )
            self.assertGreaterEqual(
                naive_sud5, 20,
                f"Case 5 grain={grain}: negative control did not fire strongly ({naive_sud5} naive jumps >= 0.5 px)",
            )
            self.assertGreater(
                naive_sud5, 5 * max(n_sud5, 1),
                f"Case 5 grain={grain}: course subtraction did not strongly suppress naive jumps (naive={naive_sud5}, sudden={n_sud5})",
            )

            # Case 6: Same slanted bar crossing itself (sudden steps ONLY at crossing)
            y6, front6, back6, cross_bnd6 = _render_crossing_slanted_bars(sigma_grain=grain, seed=base_seed + 6)
            r6 = run_step1_depth_frame(y6, sigma_grain=grain)
            in_cross = cross_bnd6[r6.y_int, r6.x_int]
            # Distance to the crossing diamond `front6 & back6` to test clean non-crossing arms
            diamond_u8 = (front6 & back6).astype(np.uint8)
            dist_from_diamond = cv2.distanceTransform((1 - diamond_u8).astype(np.uint8), cv2.DIST_L2, 5)
            outside_20 = dist_from_diamond[r6.y_int, r6.x_int] > 20.0
            n_sud6_cross, ok6, bad6, sil6 = _eval_front_votes_vs_mask(r6, in_cross, front6, step_probe_px=4.0)
            n_out6_edges = int(np.sum(outside_20))
            n_out6_sud = int(np.sum(outside_20 & r6.is_sudden_step))
            n_dec6 = ok6 + bad6
            rows.append(("6_slanted_bar_crossing", grain, int(r6.diagnostics["n_points"]), n_sud6_cross, int(r6.diagnostics["n_gradual"]), ok6, bad6, sil6, f"out20={n_out6_sud}/{n_out6_edges}"))
            self.assertGreater(n_sud6_cross, 10, f"Case 6 grain={grain}: expected sudden steps inside crossing, got {n_sud6_cross}")
            self.assertGreater(n_dec6, 8, f"Case 6 grain={grain}: expected decided votes inside crossing, got {n_dec6}")
            self.assertGreaterEqual(ok6 / max(n_dec6, 1), 0.80, f"Case 6 grain={grain}: front arm should win inside crossing ({ok6}/{n_dec6})")
            self.assertLessEqual(
                n_out6_sud, max(2, int(0.02 * max(n_out6_edges, 1))),
                f"Case 6 grain={grain}: non-crossing arms should have zero/near-zero false steps, got {n_out6_sud}/{n_out6_edges}",
            )

            # Case 7: All sharp (100% silent at all 3 grain strengths)
            y7, _, _ = _render_box_defocus_case(
                sigma_fg=0.7, sigma_bg=0.7, alpha_sigma=0.7, sigma_grain=grain, seed=base_seed + 7
            )
            r7 = run_step1_depth_frame(y7, sigma_grain=grain)
            n_sud7 = int(r7.diagnostics["n_sudden_steps"])
            rows.append(("7_all_sharp_silent", grain, int(r7.diagnostics["n_points"]), n_sud7, int(r7.diagnostics["n_gradual"]), 0, 0, int(r7.diagnostics["n_silent"]), r7.frame_silence_reason.name))
            self.assertEqual(n_sud7, 0, f"Case 7 grain={grain}: all-sharp frame must have 0 sudden steps, got {n_sud7}")
            self.assertEqual(r7.frame_silence_reason, Step1SilenceReason.EQUAL_SHARPNESS)

        print(f"  {'Case':26s} | {'Grain':>5s} | {'Edges':>5s} | {'Sudden':>6s} | {'Grad':>4s} | {'Right':>5s} | {'Wrong':>5s} | {'Silent':>6s} | Note")
        print("  " + "-" * 102)
        for cname, g, ne, ns, ng, ok, bad, sil, note in rows:
            print(f"  {cname:26s} | {g:5.1f} | {ne:5d} | {ns:6d} | {ng:4d} | {ok:5d} | {bad:5d} | {sil:6d} | {note}")

    # ------------------------------------------------------------------
    # 1b. Auto Grain Estimation (sigma_grain=None, zero oracle bypass!)
    # ------------------------------------------------------------------
    def test_1b_auto_grain_estimation_no_oracle(self) -> None:
        print("\n=== TEST 1b: AUTO GRAIN ESTIMATION (sigma_grain=None) ===")
        est_grains: List[float] = []
        for g_idx, grain in enumerate(GRAIN_LEVELS):
            base_seed = 4600 + g_idx * 50

            y1, fg1, box1 = _render_box_defocus_case(
                sigma_fg=0.7, sigma_bg=3.5, alpha_sigma=0.7, sigma_grain=grain, seed=base_seed + 1
            )
            r1 = run_step1_depth_frame(y1, sigma_grain=None)
            est_grains.append(float(r1.grain_sigma_median_10bit))
            b1_all, _, _ = _box_boundary_masks(r1, *box1)
            _, ok1, bad1, sil1 = _eval_front_votes_vs_mask(r1, b1_all, fg1)
            self.assertTrue(math.isfinite(r1.grain_sigma_median_10bit) and r1.grain_sigma_median_10bit > 0.0)
            self.assertGreater(ok1 + bad1, 15, f"auto-grain sharp-front g={grain}: too few decided {ok1 + bad1}")
            self.assertGreaterEqual(ok1 / max(ok1 + bad1, 1), 0.85, f"auto-grain sharp-front g={grain}: {ok1}/{ok1 + bad1}")

            y2, fg2, box2 = _render_box_defocus_case(
                sigma_fg=3.5, sigma_bg=0.7, alpha_sigma=3.5, sigma_grain=grain, seed=base_seed + 2
            )
            r2 = run_step1_depth_frame(y2, sigma_grain=None)
            b2_all, _, _ = _box_boundary_masks(r2, *box2, band_px=4.5)
            _, ok2, bad2, sil2 = _eval_front_votes_vs_mask(r2, b2_all, fg2, step_probe_px=5.0)
            self.assertGreater(ok2 + bad2, 15, f"auto-grain soft-front g={grain}: too few decided {ok2 + bad2}")
            self.assertGreaterEqual(ok2 / max(ok2 + bad2, 1), 0.85, f"auto-grain soft-front g={grain}: {ok2}/{ok2 + bad2}")

            y7, _, _ = _render_box_defocus_case(
                sigma_fg=0.7, sigma_bg=0.7, alpha_sigma=0.7, sigma_grain=grain, seed=base_seed + 7
            )
            r7 = run_step1_depth_frame(y7, sigma_grain=None)
            print(
                f"  grain={grain:3.1f} (est={r1.grain_sigma_median_10bit:.2f}) | "
                f"sharp_fg=+{ok1}/-{bad1}/s{sil1} | soft_fg=+{ok2}/-{bad2}/s{sil2} | "
                f"all_sharp_sudden={r7.diagnostics['n_sudden_steps']}"
            )
            self.assertEqual(int(r7.diagnostics["n_sudden_steps"]), 0, f"auto-grain all-sharp g={grain}: expected 0 sudden")
            self.assertEqual(r7.frame_silence_reason, Step1SilenceReason.EQUAL_SHARPNESS)

        self.assertGreater(est_grains[2], est_grains[0], f"Auto grain estimate must grow with true grain: {est_grains}")

    # ------------------------------------------------------------------
    # 1c. 4-Axis Motion Smear (0, 90, +45, -45 deg; front & back)
    # ------------------------------------------------------------------
    def test_1c_four_axis_motion_smear(self) -> None:
        print("\n=== TEST 1c: 4-AXIS MOTION SMEAR (0, 90, +45, -45 deg) ===")
        for a_idx, angle in enumerate((0.0, 90.0, 45.0, -45.0)):
            for fg_sm in (True, False):
                seed = 4800 + a_idx * 20 + (0 if fg_sm else 10)
                img, fg_m, perp_m, para_m = _render_rotated_motion_case(
                    angle_deg=angle, fg_smeared=fg_sm, sigma_grain=1.5, seed=seed
                )
                res = run_step1_depth_frame(img, sigma_grain=1.5)
                in_perp = perp_m[res.y_int, res.x_int]
                in_para = para_m[res.y_int, res.x_int]
                probe = 6.0 if fg_sm else 4.0
                n_sud_p, ok_p, bad_p, sil_p = _eval_front_votes_vs_mask(res, in_perp, fg_m, step_probe_px=probe)
                n_para_sud = int(np.sum(in_para & res.is_sudden_step))
                n_para_tot = int(np.sum(in_para))
                tag = f"ang={angle:+5.0f} {'fg_sm' if fg_sm else 'bg_sm'}"
                print(
                    f"  {tag} | perp_sud={n_sud_p:4d} (+{ok_p}/-{bad_p}/s{sil_p}) | para_sud={n_para_sud}/{n_para_tot}"
                )
                self.assertGreater(n_sud_p, 10, f"{tag}: expected perpendicular sudden steps, got {n_sud_p}")
                self.assertGreater(ok_p + bad_p, 8, f"{tag}: expected perpendicular decided votes, got {ok_p + bad_p}")
                self.assertGreaterEqual(
                    ok_p / max(ok_p + bad_p, 1), 0.75, f"{tag}: low perpendicular right rate {ok_p}/{ok_p + bad_p}"
                )
                self.assertLessEqual(
                    n_para_sud,
                    max(2, int(0.05 * max(n_para_tot, 1))),
                    f"{tag}: parallel v.n=0 edges must stay silent, got {n_para_sud}/{n_para_tot}",
                )

    # ------------------------------------------------------------------
    # 2. True-Edge Sub-Pixel Localization + Search-Radius=0 Neg Control
    # ------------------------------------------------------------------
    def test_2_true_edge_subpixel_localization_and_neg_control(self) -> None:
        H, W = 320, 320
        x_true = 160.35
        yy, xx = np.mgrid[0:H, 0:W].astype(np.float64)
        # Side 0 (-n = left, x < x_true): sharp FG; Side 1 (+n = right, x > x_true): soft BG
        fg = _gauss_blur_2d(_make_checker(H, W, 620.0, 820.0, period_px=32.0, phase_x=5.0, phase_y=7.0), 0.7)
        bg = _gauss_blur_2d(_make_checker(H, W, 240.0, 440.0, period_px=32.0, phase_x=13.0, phase_y=3.0), 3.5)
        alpha = 0.5 * (1.0 + _erf_np((x_true - xx) / (math.sqrt(2.0) * 0.7)))
        y10 = _add_grain(alpha * fg + (1.0 - alpha) * bg, 1.5, seed=5201)

        ys = np.arange(80, 240, 2, dtype=np.float64)
        offsets = np.array([-12.0, -9.0, -6.0, 6.0, 9.0, 12.0], dtype=np.float64)
        xs_disp = x_true + offsets[np.arange(ys.size) % offsets.size]
        ny_in = np.zeros_like(ys)
        nx_in = np.ones_like(ys)  # points from Side 0 (sharp FG left) -> Side 1 (soft BG right)

        res_snap = run_step1_depth_frame(
            y10,
            sigma_grain=1.5,
            rough_edges_yx=(ys, xs_disp),
            rough_normals_nyx=(ny_in, nx_in),
            search_radius_full_px=16,
        )
        res_neg = run_step1_depth_frame(
            y10,
            sigma_grain=1.5,
            rough_edges_yx=(ys, xs_disp),
            rough_normals_nyx=(ny_in, nx_in),
            search_radius_full_px=0,
        )

        err_snap = np.abs(res_snap.x.astype(np.float64) - x_true)
        err_neg = np.abs(res_neg.x.astype(np.float64) - x_true)
        med_err_snap = float(np.median(err_snap))
        med_err_neg = float(np.median(err_neg))

        right_snap = int(np.sum(res_snap.is_sudden_step & (res_snap.vote == 1)))
        wrong_snap = int(np.sum(res_snap.is_sudden_step & (res_snap.vote == -1)))
        right_neg = int(np.sum(res_neg.is_sudden_step & (res_neg.vote == 1)))

        # Picture-native (rough_edges_yx=None) vertical fractional edge check
        res_nat_v = run_step1_depth_frame(y10, sigma_grain=1.5)
        nat_v_mask = (np.abs(res_nat_v.x.astype(np.float64) - x_true) <= 2.5) & (res_nat_v.y >= 80.0) & (res_nat_v.y <= 240.0) & res_nat_v.is_sudden_step
        err_nat_v = np.abs(res_nat_v.x[nat_v_mask].astype(np.float64) - x_true)
        err_nat_v_int = np.abs(res_nat_v.x_int[nat_v_mask].astype(np.float64) - x_true)
        med_nat_v = float(np.median(err_nat_v)) if err_nat_v.size > 0 else float("inf")
        med_nat_v_int = float(np.median(err_nat_v_int)) if err_nat_v_int.size > 0 else 0.0

        # Picture-native diagonal (30 deg) fractional edge check (catches nearest-neighbor diagonal bias)
        th_d = math.radians(30.0)
        ca_d, sa_d = math.cos(th_d), math.sin(th_d)
        cx_d, cy_d = 160.35, 160.20
        signed_d = (xx - cx_d) * ca_d + (yy - cy_d) * sa_d
        alpha_d = 0.5 * (1.0 + _erf_np((-signed_d) / (math.sqrt(2.0) * 0.7)))
        y10_d = _add_grain(alpha_d * fg + (1.0 - alpha_d) * bg, 1.5, seed=5202)
        res_nat_d = run_step1_depth_frame(y10_d, sigma_grain=1.5)
        d_sub = np.abs((res_nat_d.x.astype(np.float64) - cx_d) * ca_d + (res_nat_d.y.astype(np.float64) - cy_d) * sa_d)
        d_int = np.abs((res_nat_d.x_int.astype(np.float64) - cx_d) * ca_d + (res_nat_d.y_int.astype(np.float64) - cy_d) * sa_d)
        nat_d_mask = (d_sub <= 2.5) & (res_nat_d.y >= 60.0) & (res_nat_d.y <= 260.0) & (res_nat_d.x >= 60.0) & (res_nat_d.x <= 260.0) & res_nat_d.is_sudden_step
        med_nat_d = float(np.median(d_sub[nat_d_mask])) if np.any(nat_d_mask) else float("inf")
        med_nat_d_int = float(np.median(d_int[nat_d_mask])) if np.any(nat_d_mask) else 0.0

        print(
            f"\n=== TEST 2: SUB-PIXEL LOCALIZATION ===\n"
            f"  searched (r=16)   : median |x - x_true| = {med_err_snap:.3f} px, right={right_snap}, wrong={wrong_snap}\n"
            f"  neg ctrl (r=0)    : median |x - x_true| = {med_err_neg:.3f} px, right={right_neg}\n"
            f"  native vert       : n={int(err_nat_v.size)}, sub={med_nat_v:.3f} px vs int={med_nat_v_int:.3f} px\n"
            f"  native diag 30deg : n={int(np.sum(nat_d_mask))}, sub={med_nat_d:.3f} px vs int={med_nat_d_int:.3f} px"
        )

        # Tighten to < 0.25 px so naive integer rounding (0.35 px on x_true=160.35) FAILS!
        self.assertLess(med_err_snap, 0.25, f"Expected sub-pixel snap < 0.25 px, got {med_err_snap:.3f} px")
        self.assertGreater(right_snap, int(0.8 * ys.size), f"Expected most snapped edges right (+1), got {right_snap}/{ys.size}")
        self.assertEqual(wrong_snap, 0, f"Expected 0 wrong votes after true-edge snap, got {wrong_snap}")
        # Negative control MUST degrade badly
        self.assertGreaterEqual(med_err_neg, 5.5, f"Negative control (r=0) should stay offset >= 5.5 px, got {med_err_neg:.3f}")
        self.assertLess(right_neg, right_snap // 2, f"Negative control (r=0) should degrade votes sharply ({right_neg} vs {right_snap})")

        # Picture-native vertical and diagonal fractional edges
        self.assertGreater(err_nat_v.size, 30, "Expected picture-native vertical edge points")
        self.assertLess(med_nat_v, 0.25, f"Native vertical sub-pixel error must be < 0.25 px, got {med_nat_v:.3f} px")
        self.assertLess(med_nat_v, med_nat_v_int, "Sub-pixel native vertical edge must beat integer rounding")
        self.assertGreater(int(np.sum(nat_d_mask)), 30, "Expected picture-native diagonal 30deg edge points")
        self.assertLess(med_nat_d, 0.25, f"Native diagonal 30deg sub-pixel error must be < 0.25 px, got {med_nat_d:.3f} px")
        self.assertLess(med_nat_d, med_nat_d_int, "Sub-pixel native diagonal edge must beat integer rounding")

    # ------------------------------------------------------------------
    # 3. Cuts & Still Scenes (Change Log #54 Addition, Points 30-31)
    # ------------------------------------------------------------------
    def test_3_still_scene_cuts_dissolve_and_fade_to_black(self) -> None:
        print("\n=== TEST 3: STILL SCENE, CUTS, DISSOLVE & FADE TO BLACK ===")
        shot_a, fg_a, box_a = _render_box_defocus_case(
            sigma_fg=0.7, sigma_bg=3.5, alpha_sigma=0.7, sigma_grain=1.5, seed=6101
        )
        shot_b, _, _ = _render_box_defocus_case(
            sigma_fg=3.5,
            sigma_bg=0.7,
            alpha_sigma=3.5,
            sigma_grain=1.5,
            seed=6202,
            box_xyxy=(96.0, 120.0, 240.0, 264.0),
        )

        # (a) Still scene: 3 identical frames with cut_before=False -> bit-equal outputs
        st_still = Step1DepthTemporalState()
        rs0 = run_step1_depth_frame(shot_a, sigma_grain=1.5, cut_before=False, temporal_state=st_still)
        rs1 = run_step1_depth_frame(shot_a, sigma_grain=1.5, cut_before=False, temporal_state=st_still)
        rs2 = run_step1_depth_frame(shot_a, sigma_grain=1.5, cut_before=False, temporal_state=st_still)
        _assert_results_bit_equal(self, rs0, rs1, "still f0 vs f1")
        _assert_results_bit_equal(self, rs0, rs2, "still f0 vs f2")
        self.assertEqual(st_still.frames_since_reset, 3)

        # Still scene across 3 independent grain realizations WITH active temporal_state (cut_before=False)
        st_noisy = Step1DepthTemporalState()
        sud_counts = []
        right_rates = []
        for g_seed in (6110, 6111, 6112):
            yg, fg_g, bx_g = _render_box_defocus_case(
                sigma_fg=0.7, sigma_bg=3.5, alpha_sigma=0.7, sigma_grain=1.5, seed=g_seed
            )
            rg = run_step1_depth_frame(yg, sigma_grain=1.5, cut_before=False, temporal_state=st_noisy)
            bg_all, _, _ = _box_boundary_masks(rg, *bx_g)
            ns, ok, bad, _ = _eval_front_votes_vs_mask(rg, bg_all, fg_g)
            sud_counts.append(ns)
            right_rates.append(ok / max(ok + bad, 1))
        print(f"  still multi-grain sudden={sud_counts}, right_rates={[round(v, 3) for v in right_rates]}")
        self.assertEqual(st_noisy.frames_since_reset, 3)
        self.assertGreater(min(sud_counts), 20)
        self.assertLessEqual(max(sud_counts) - min(sud_counts), int(0.15 * max(sud_counts)) + 5)
        self.assertGreaterEqual(min(right_rates), 0.85)

        # (b) Cut between two shots: cut_before=True AND cut_before=None == 0.0 ULP alone
        rb_alone = run_step1_depth_frame(shot_b, sigma_grain=1.5, temporal_state=None)

        st_cut = Step1DepthTemporalState()
        run_step1_depth_frame(shot_a, sigma_grain=1.5, cut_before=False, temporal_state=st_cut)
        self.assertEqual(st_cut.frames_since_reset, 1)
        self.assertIsNotNone(st_cut.prior_step_y)
        # Poison prior vote to prove prior is ALWAYS cleared on cut & NEVER acts as a vote
        st_cut.prior_step_vote = np.full_like(st_cut.prior_step_vote, -1)
        rb_cut = run_step1_depth_frame(shot_b, sigma_grain=1.5, cut_before=True, temporal_state=st_cut)
        self.assertTrue(rb_cut.diagnostics["cut_reset_applied"])
        self.assertEqual(rb_cut.diagnostics["temporal_frames_since_reset"], 1)
        _assert_results_bit_equal(self, rb_alone, rb_cut, "cut_before=True vs alone")

        st_unk = Step1DepthTemporalState()
        run_step1_depth_frame(shot_a, sigma_grain=1.5, cut_before=False, temporal_state=st_unk)
        st_unk.prior_step_vote = np.full_like(st_unk.prior_step_vote, 1)
        rb_unk = run_step1_depth_frame(shot_b, sigma_grain=1.5, cut_before=None, temporal_state=st_unk)
        self.assertTrue(rb_unk.diagnostics["cut_reset_applied"])
        self.assertEqual(rb_unk.diagnostics["temporal_frames_since_reset"], 1)
        _assert_results_bit_equal(self, rb_alone, rb_unk, "cut_before=None vs alone")

        # (b2) Poisoned temporal_state under cut_before=False (same shot AND flipped polarity shot_b)
        st_poison = Step1DepthTemporalState()
        run_step1_depth_frame(shot_a, sigma_grain=1.5, cut_before=False, temporal_state=st_poison)
        st_poison.prior_step_vote = -st_poison.prior_step_vote.copy()
        st_poison.prior_focal_sigma_px = 7.5
        ra_poison = run_step1_depth_frame(shot_a, sigma_grain=1.5, cut_before=False, temporal_state=st_poison)
        _assert_results_bit_equal(self, rs0, ra_poison, "poisoned cut_before=False same shot")

        st_poison.prior_step_vote = -st_poison.prior_step_vote.copy()
        st_poison.prior_focal_sigma_px = 0.5
        rb_poison_nocut = run_step1_depth_frame(shot_b, sigma_grain=1.5, cut_before=False, temporal_state=st_poison)
        _assert_results_bit_equal(self, rb_alone, rb_poison_nocut, "poisoned cut_before=False flipped polarity")

        # (c) Dissolve: 50/50 ShotA + opposite-polarity ShotA_flip
        shot_a_flip, _, _ = _render_box_defocus_case(
            sigma_fg=3.5, sigma_bg=0.7, alpha_sigma=3.5, sigma_grain=1.5, seed=6303
        )
        diss = (0.5 * shot_a + 0.5 * shot_a_flip).astype(np.float32)
        st_diss = Step1DepthTemporalState()
        run_step1_depth_frame(shot_a, sigma_grain=1.5, cut_before=False, temporal_state=st_diss)
        r_diss_flag = run_step1_depth_frame(diss, sigma_grain=1.5, dissolve_active=True, temporal_state=st_diss)
        self.assertEqual(r_diss_flag.frame_silence_reason, Step1SilenceReason.DISSOLVE)
        self.assertEqual(int(np.sum(r_diss_flag.is_sudden_step)), 0)
        self.assertEqual(st_diss.frames_since_reset, 0)

        # Unflagged 50/50 dissolve of opposite-depth shots: quantitative degradation vs crisp single shot
        r_diss_noflag = run_step1_depth_frame(diss, sigma_grain=1.5, dissolve_active=False)
        ba_all, _, _ = _box_boundary_masks(rs0, *box_a)
        _, ok_a, bad_a, _ = _eval_front_votes_vs_mask(rs0, ba_all, fg_a)
        bd_all, _, _ = _box_boundary_masks(r_diss_noflag, *box_a, band_px=4.5)
        n_sud_d, ok_d, bad_d, _ = _eval_front_votes_vs_mask(r_diss_noflag, bd_all, fg_a, step_probe_px=5.0)
        n_dec_a = ok_a + bad_a
        n_dec_d = ok_d + bad_d
        dom_share_d = max(ok_d, bad_d) / max(n_dec_d, 1)
        print(
            f"  dissolve (no flag): n_pts={r_diss_noflag.diagnostics['n_points']}, "
            f"sudden={r_diss_noflag.diagnostics['n_sudden_steps']}, bnd_dec={n_dec_d} (vs crisp {n_dec_a}), "
            f"dom_share={dom_share_d:.3f}, high_spread={r_diss_noflag.silence_counts[Step1SilenceReason.HIGH_SPREAD.name]}, "
            f"reason={r_diss_noflag.frame_silence_reason.name}"
        )
        self.assertTrue(
            (n_dec_d < int(0.75 * max(n_dec_a, 1))) or (dom_share_d < 0.85),
            f"Unflagged 50/50 opposite-depth dissolve must NOT report crisp one-sided order (dec={n_dec_d}/{n_dec_a}, dom={dom_share_d:.3f})",
        )

        # (d) Fade to black: contrast strictly below 6 * sigma_grain (amplitude=6.0, sigma_grain=3.0)
        # Keep mean at 32.0 so _normalize_to_10bit treats it as 10-bit [0, 1023], never stretching as [0, 1].
        norm_a = (shot_a - float(np.mean(shot_a))) / max(float(np.ptp(shot_a)), 1.0)
        fade_clean = 32.0 + 6.0 * norm_a  # signal peak-to-peak strictly 6.0 10-bit codes << 18.0 = 6*3.0
        fade_img = _add_grain(fade_clean, 3.0, seed=6401)
        st_fade = Step1DepthTemporalState()
        run_step1_depth_frame(shot_a, sigma_grain=1.5, cut_before=False, temporal_state=st_fade)
        r_fade = run_step1_depth_frame(fade_img, sigma_grain=3.0, cut_before=False, temporal_state=st_fade)
        print(
            f"  fade_to_black: p99-p01={r_fade.diagnostics.get('frame_span_10bit', 0.0):.2f} "
            f"vs gate={r_fade.diagnostics.get('fade_gate_10bit', 0.0):.2f}, "
            f"reason={r_fade.frame_silence_reason.name}"
        )
        self.assertEqual(r_fade.y.size, 0)
        self.assertEqual(int(np.sum(r_fade.is_sudden_step)), 0)
        self.assertEqual(r_fade.frame_silence_reason, Step1SilenceReason.FADE_BELOW_GRAIN)
        self.assertNotIn("blurred", r_fade.frame_silence_reason.name.lower())
        self.assertNotIn("blurred", str(r_fade.diagnostics).lower())
        self.assertIsNone(st_fade.prior_step_y, "fade-to-black must clear prior_step_y")
        self.assertIsNone(st_fade.prior_step_vote, "fade-to-black must clear prior_step_vote")

        # Pure constant-black with grain=3.0 + state reset check
        st_blk = Step1DepthTemporalState()
        run_step1_depth_frame(shot_a, sigma_grain=1.5, cut_before=False, temporal_state=st_blk)
        black_img = _add_grain(np.full((128, 128), 16.0, dtype=np.float32), 3.0, seed=6402)
        r_blk = run_step1_depth_frame(black_img, sigma_grain=3.0, cut_before=False, temporal_state=st_blk)
        self.assertEqual(r_blk.y.size, 0)
        self.assertEqual(r_blk.frame_silence_reason, Step1SilenceReason.FADE_BELOW_GRAIN)
        self.assertIsNone(st_blk.prior_step_y, "pure black must clear prior_step_y")

        # Dark 10-bit float fade ([0.0, 1.4], sigma_grain=0.2 in 10-bit codes): must NOT auto-stretch 1023x!
        rng_dk = np.random.default_rng(6403)
        yy_dk, xx_dk = np.mgrid[0:256, 0:256].astype(np.float64)
        sig_dk = np.where((xx_dk >= 80) & (xx_dk <= 176) & (yy_dk >= 80) & (yy_dk <= 176), 1.0, 0.4)
        dark_fade = np.clip(sig_dk + rng_dk.normal(0.0, 0.2, size=(256, 256)), 0.0, 1.4).astype(np.float32)
        r_dark = run_step1_depth_frame(dark_fade, sigma_grain=0.2)
        print(
            f"  dark_10bit_fade: bucket={r_dark.diagnostics.get('scale_bucket')}, "
            f"reason={r_dark.frame_silence_reason.name}, n_pts={r_dark.y.size}"
        )
        self.assertEqual(r_dark.y.size, 0)
        self.assertEqual(int(np.sum(r_dark.is_sudden_step)), 0)
        self.assertEqual(r_dark.frame_silence_reason, Step1SilenceReason.FADE_BELOW_GRAIN)
        self.assertNotEqual(r_dark.diagnostics.get("scale_bucket"), "float_unit_0_1")

        # Companion explicit intensity_range=1023.0 check
        r_dark_exp = run_step1_depth_frame(dark_fade, sigma_grain=0.2, intensity_range=1023.0)
        self.assertEqual(r_dark_exp.frame_silence_reason, Step1SilenceReason.FADE_BELOW_GRAIN)

        # (e) Temporal state reset checks: shape change & empty-edge frame (P2-10)
        st_shp = Step1DepthTemporalState()
        run_step1_depth_frame(shot_a, sigma_grain=1.5, cut_before=False, temporal_state=st_shp)
        shot_small, _, _ = _render_box_defocus_case(
            sigma_fg=0.7, sigma_bg=3.5, alpha_sigma=0.7, sigma_grain=1.5, seed=6404,
            H=256, W=256, box_xyxy=(72.0, 72.0, 184.0, 184.0),
        )
        r_shp = run_step1_depth_frame(shot_small, sigma_grain=1.5, cut_before=False, temporal_state=st_shp)
        self.assertTrue(r_shp.diagnostics["cut_reset_applied"], "Shape change must reset temporal_state")
        self.assertEqual(r_shp.diagnostics["temporal_frames_since_reset"], 1)

        # Empty-edge frame: smooth linear luminance ramp (large span > fade gate, zero sharp edges)
        st_emp = Step1DepthTemporalState()
        run_step1_depth_frame(shot_a, sigma_grain=1.5, cut_before=False, temporal_state=st_emp)
        ramp_img = np.tile(np.linspace(100.0, 400.0, 256, dtype=np.float32), (256, 1))
        r_emp = run_step1_depth_frame(ramp_img, sigma_grain=1.5, cut_before=False, temporal_state=st_emp)
        self.assertEqual(r_emp.y.size, 0, "Smooth linear ramp should produce 0 edges")
        self.assertIsNone(st_emp.prior_step_y, "Empty-edge frame must clear prior_step_y")
        self.assertIsNone(st_emp.prior_step_vote, "Empty-edge frame must clear prior_step_vote")

    # ------------------------------------------------------------------
    # 4. `depth_first` Switch & 0.0 ULP Pipeline Invariants
    # ------------------------------------------------------------------
    def test_4_depth_first_switch_and_pipeline_bit_exact(self) -> None:
        reg = load_registry()
        self.assertIn("depth_first", reg.rules, "depth_first must be registered in settings.json")
        spec = reg.rules["depth_first"]
        self.assertEqual(spec.type, "bool")
        self.assertIs(spec.default, False)
        self.assertIs(spec.off_value, False)
        self.assertIs(spec.ablate_in_best, False)

        _, sw_f = reg.resolve_preset("F")
        _, sw_l12 = reg.resolve_preset("L12")
        _, sw_best = reg.resolve_preset("BEST")
        self.assertIs(sw_f["depth_first"], False)
        self.assertIs(sw_l12["depth_first"], False)
        self.assertIs(sw_best["depth_first"], False)

        # Build small 128x128 4K / 64x64 half synthetic FrameSource with sharp-before-soft texture
        H4, W4 = 128, 128
        frames_yu = []
        for fi in range(3):
            y10, _, _ = _render_box_defocus_case(
                sigma_fg=0.7,
                sigma_bg=3.5,
                alpha_sigma=0.7,
                sigma_grain=1.0,
                seed=7100 + fi,
                H=H4,
                W=W4,
                box_xyxy=(36.0, 36.0, 92.0, 92.0),
                period_px=24.0,
            )
            uv = np.full((2, H4 // 2, W4 // 2), 512.0, dtype=np.float32)
            frames_yu.append((torch.from_numpy(y10), torch.from_numpy(uv)))

        src = _SyntheticPipelineSource(frames_yu)
        cache = StageCache(registry=reg, enable_disk=False)
        pipe = DejudderPipeline(registry=reg, cache=cache, device=CPU)

        out_base = pipe.run(src, pair_k=0, s=0.4, preset="L12", case_key="df_base")
        out_off = pipe.run(src, pair_k=0, s=0.4, preset="L12", overrides={"depth_first": False}, case_key="df_off")
        out_on = pipe.run(src, pair_k=0, s=0.4, preset="L12", overrides={"depth_first": True}, case_key="df_on")
        out_on_cached = pipe.run(src, pair_k=0, s=0.4, preset="L12", overrides={"depth_first": True}, case_key="df_on")

        # depth_first=False vs L12: 0.0 ULP bit-identical and no step1_depth diagnostic
        for name in ("O", "C", "fr", "idx"):
            self.assertTrue(torch.equal(getattr(out_base, name), getattr(out_off, name)), f"depth_first=False changed {name}")
        self.assertNotIn("step1_depth", out_off.diagnostics)

        # depth_first=True vs L12: Stage 2 makes NO drawing decision -> 0.0 ULP bit-identical!
        for name in ("O", "C", "fr", "idx"):
            self.assertTrue(torch.equal(getattr(out_base, name), getattr(out_on, name)), f"depth_first=True changed {name}")
            self.assertTrue(torch.equal(getattr(out_base, name), getattr(out_on_cached, name)), f"cached depth_first=True changed {name}")
        self.assertIn("step1_depth", out_on.diagnostics)
        self.assertIn("step1_depth", out_on_cached.diagnostics)
        self.assertGreater(cache.stats["mem_hits"], 0, "Expected StageCache memory hit on repeated depth_first=True run")
        s1 = out_on.diagnostics["step1_depth"]
        self.assertIsInstance(s1, Step1DepthResult)
        self.assertEqual((s1.height, s1.width), (H4, W4))
        self.assertGreater(int(s1.diagnostics["n_sudden_steps"]), 0, "Expected step1_depth inside pipeline to detect sudden steps")
        print(
            f"\n=== TEST 4: PIPELINE depth_first ===\n"
            f"  O/C/fr/idx bit-exact: True (False, True, cached True vs L12; mem_hits={cache.stats['mem_hits']})\n"
            f"  step1_depth attached: pts={s1.diagnostics['n_points']}, sudden={s1.diagnostics['n_sudden_steps']}"
        )

    # ------------------------------------------------------------------
    # 5. Cost Invariance (1 vs 10 vs 50 Objects) & Bit-Exact Repeatability
    # ------------------------------------------------------------------
    def test_5_cost_invariance_and_bit_exact_repeatability(self) -> None:
        H, W = 320, 320
        bg_sharp = _gauss_blur_2d(_make_checker(H, W, 220.0, 420.0, period_px=16.0), 0.7)
        fg_soft = _gauss_blur_2d(_make_checker(H, W, 620.0, 820.0, period_px=16.0), 3.5)

        def _make_n_boxes_image(n_obj: int) -> np.ndarray:
            img = bg_sharp.copy()
            cols, cell, box_w = 8, 40, 28
            for idx in range(n_obj):
                r = idx // cols
                c = idx % cols
                y0 = r * cell + (cell - box_w) // 2
                x0 = c * cell + (cell - box_w) // 2
                img[y0 : y0 + box_w, x0 : x0 + box_w] = fg_soft[y0 : y0 + box_w, x0 : x0 + box_w]
            return _add_grain(img, 1.0, seed=8100 + n_obj)

        img_1 = _make_n_boxes_image(1)
        img_10 = _make_n_boxes_image(10)
        img_50 = _make_n_boxes_image(50)

        # Warm-up (discard)
        _ = run_step1_depth_frame(img_1, sigma_grain=1.0)

        med_ms: Dict[int, float] = {}
        for n_obj, img in ((1, img_1), (10, img_10), (50, img_50)):
            times = []
            for _ in range(3):
                res = run_step1_depth_frame(img, sigma_grain=1.0)
                times.append(float(res.diagnostics["elapsed_ms"]))
            med_ms[n_obj] = float(np.median(times))

        ratio = med_ms[50] / max(med_ms[1], 1e-6)
        print(
            f"\n=== TEST 5: COST INVARIANCE (320x320) & REPEATABILITY ===\n"
            f"  1 obj={med_ms[1]:.2f} ms | 10 obj={med_ms[10]:.2f} ms | 50 obj={med_ms[50]:.2f} ms | ratio 50/1={ratio:.2f}x"
        )
        self.assertLess(ratio, 2.5, f"Expected cost invariance (50/1 < 2.5x), got {ratio:.2f}x")

        # Bit-exact repeatability on exact same input
        rep1 = run_step1_depth_frame(img_50, sigma_grain=1.0)
        rep2 = run_step1_depth_frame(img_50, sigma_grain=1.0)
        _assert_results_bit_equal(self, rep1, rep2, "repeatability")
        self.assertEqual(rep1.stretches, rep2.stretches)
        self.assertEqual(rep1.grain_sigma_median_10bit, rep2.grain_sigma_median_10bit)
        self.assertEqual(rep1.frame_silence_reason, rep2.frame_silence_reason)
        self.assertEqual(rep1.silence_counts, rep2.silence_counts)

    # ------------------------------------------------------------------
    # 6. Real-Frame Picture-Native Seam Check (Jockey_247 f0 & O16 f4/f5)
    # ------------------------------------------------------------------
    def test_6_real_frames_jockey247_and_o16(self) -> None:
        print("\n=== TEST 6: REAL-FRAME PICTURE-NATIVE SEAM CHECK (PURE CPU) ===")
        try:
            manifest = load_manifest()
        except (FileNotFoundError, OSError, KeyError) as exc:
            self.skipTest(f"Manifest unavailable: {exc}")

        ran_any = False

        # (a) Jockey_247 frames 0 & 1: joined patch x in [2130, 2220], y in [740, 850] (Change Log #55 #1)
        j_spec = next((r for r in manifest.get("full", {}).get("races", []) if r.get("id") == "Jockey_247"), None)
        if j_spec is not None:
            try:
                j_src = RaceCutoutSource(j_spec, manifest, CPU)
                Y_j0 = j_src.frame(0)[0]
                Y_j1 = j_src.frame(1)[0]
            except (FileNotFoundError, OSError, EOFError, ImportError, KeyError) as exc:
                print(f"  [skip] Jockey_247 frames 0/1 unavailable: {exc}")
            else:
                ran_any = True
                for fi_j, Y_j in ((0, Y_j0), (1, Y_j1)):
                    res_j = run_step1_depth_frame(Y_j)
                    in_patch = (
                        (res_j.x_int >= 2130)
                        & (res_j.x_int <= 2220)
                        & (res_j.y_int >= 740)
                        & (res_j.y_int <= 850)
                    )
                    n_patch_sud = int(np.sum(in_patch & res_j.is_sudden_step))
                    n_patch_pos = int(np.sum(in_patch & res_j.is_sudden_step & (res_j.vote > 0)))
                    n_patch_neg = int(np.sum(in_patch & res_j.is_sudden_step & (res_j.vote < 0)))
                    print(
                        f"  Jockey_247 f{fi_j}: total_sudden={res_j.diagnostics['n_sudden_steps']}, "
                        f"patch[2130..2220,740..850]={n_patch_sud} (+{n_patch_pos}/-{n_patch_neg}), "
                        f"elapsed={res_j.diagnostics['elapsed_ms']:.1f} ms"
                    )
                    self.assertGreater(
                        n_patch_sud,
                        0,
                        f"Jockey_247 f{fi_j}: expected picture-native sudden depth steps inside joined patch [2130..2220, 740..850]",
                    )

        # (b) O16 & O05 frames 4 & 5 + measure_stretch_steadiness_over_time
        for place_id in ("O16", "O05"):
            p_spec = next((p for p in manifest.get("full", {}).get("film_places", []) if p.get("id") == place_id), None)
            if p_spec is None:
                continue
            p_yuv = os.path.join(manifest["paths"]["owner_faces_dir"], f"{place_id}.yuv")
            if not os.path.isfile(p_yuv):
                print(f"  [skip] {place_id}.yuv missing: {p_yuv}")
                continue
            try:
                p_src = FilmPlaceSource(p_spec, manifest, CPU)
                Y_p4 = p_src.frame(4)[0]
                Y_p5 = p_src.frame(5)[0]
            except (FileNotFoundError, OSError, EOFError, ImportError, KeyError, IndexError) as exc:
                print(f"  [skip] {place_id} frames 4/5 unavailable: {exc}")
                continue

            ran_any = True
            res_p4 = run_step1_depth_frame(Y_p4)
            res_p5 = run_step1_depth_frame(Y_p5)
            self.assertGreater(res_p4.diagnostics["n_sudden_steps"], 0, f"{place_id} f4: expected sudden depth steps > 0")
            self.assertGreater(len(res_p4.stretches), 0, f"{place_id} f4: expected stretches > 0")

            # Do NOT swallow raw_motion exceptions silently!
            flow_src = "zero_fallback_no_motion"
            flow_45 = np.zeros((2, Y_p4.shape[0] // 8, Y_p4.shape[1] // 8), dtype=np.float32)
            if p_src.lo <= 4 < p_src.hi:
                rm = p_src.raw_motion(4)
                if rm is not None:
                    flow_45 = rm[0][:2]
                    flow_src = "raw_motion"

            stead = measure_stretch_steadiness_over_time(res_p4, res_p5, flow_45, flow_unit="half_px")
            for req_k in (
                "n_decided_stretches_k",
                "n_decided_stretches_k1",
                "n_matched_any",
                "n_matched_decided",
                "n_same_side",
                "n_opposite_side",
                "same_side_share_of_matched_decided",
            ):
                self.assertIn(req_k, stead)
            print(
                f"  {place_id} f4/f5: f4_sudden={res_p4.diagnostics['n_sudden_steps']}, "
                f"stretches={len(res_p4.stretches)}, flow={flow_src}, "
                f"steadiness_same={stead['n_same_side']}/{stead['n_matched_decided']} "
                f"(opp={stead['n_opposite_side']}, share={stead['same_side_share_of_matched_decided']:.3f})"
            )

        if not ran_any:
            self.skipTest("Neither Jockey_247 nor O16 real-frame files were available on disk.")

    # ------------------------------------------------------------------
    # 7. Change Log #55 Point 6(a)/(b)/(c): Order Certainty & Disputes
    # ------------------------------------------------------------------
    def test_7_order_certainty_and_temporal_dispute(self) -> None:
        print("\n=== TEST 7: POINT 6 ORDER CERTAINTY, AUTOCORR & TEMPORAL DISPUTE ===")

        # (a) Sparse low-coverage giant-piece traps (B20 f2, B21 f2, B21 f3) -> SILENT!
        sparse_cases = [
            ("B20_f2_0_to_7_of_5000", 5000, 0, 7),
            ("B21_f2_8_to_32_of_3500", 3500, 8, 32),
            ("B21_f3_51_to_6_of_3500", 3500, 51, 6),
        ]
        for label, n_tot, n_pos, n_neg in sparse_cases:
            cert = compute_order_certainty(n_tot, n_pos, n_neg, blur_gap_px=2.0, grain_sigma_10bit=2.0)
            self.assertIsInstance(cert, Step1CertaintyResult)
            print(
                f"  {label:26s} | ans_share={cert.answer_share:.4f} | n_eff={cert.n_eff:.2f} | "
                f"prob_right={cert.prob_right:.4f} | prob_chance={cert.prob_chance:.4f} | decided={cert.decided_vote}"
            )
            self.assertLess(cert.prob_right, 0.25, f"{label}: expected low prob_right < 0.25, got {cert.prob_right:.4f}")
            self.assertEqual(cert.decided_vote, 0, f"{label}: expected SILENT (0), got {cert.decided_vote}")

        # (b) Strong high-coverage contour (mirroring O16 hand: 300 to 20 on 900-px outline)
        cert_strong_pos = compute_order_certainty(900, 300, 20, blur_gap_px=2.0, grain_sigma_10bit=2.0)
        print(
            f"  {'O16_hand_300_to_20_of_900':26s} | ans_share={cert_strong_pos.answer_share:.4f} | "
            f"n_eff={cert_strong_pos.n_eff:.2f} | prob_right={cert_strong_pos.prob_right:.4f} | "
            f"prob_chance={cert_strong_pos.prob_chance:.4f} | decided={cert_strong_pos.decided_vote:+d}"
        )
        self.assertGreaterEqual(cert_strong_pos.prob_right, 0.95, f"Strong contour should have prob_right >= 0.95, got {cert_strong_pos.prob_right:.4f}")
        self.assertEqual(cert_strong_pos.decided_vote, 1)

        # (b2) Real O16 hand moderate-agreement case (180 vs 92 of 600, corr_len=16, gap=1.5, grain=2.0)
        cert_o16_mod = compute_order_certainty(600, 180, 92, corr_len_px=16.0, blur_gap_px=1.5, grain_sigma_10bit=2.0)
        print(
            f"  {'O16_mod_180_to_92_of_600':26s} | ans_share={cert_o16_mod.answer_share:.4f} | "
            f"n_eff={cert_o16_mod.n_eff:.2f} | prob_right={cert_o16_mod.prob_right:.4f} | "
            f"prob_chance={cert_o16_mod.prob_chance:.4f} | decided={cert_o16_mod.decided_vote:+d}"
        )
        self.assertGreater(
            cert_o16_mod.prob_right,
            0.50,
            f"O16 moderate-agreement (180 vs 92 of 600) must rise cleanly above chance (>0.50), got {cert_o16_mod.prob_right:.4f}",
        )

        # Monotonic growth toward 1.0 as n_eff increases at 70%/30% agreement (fixed ans_share=0.5)
        probs_70_30 = []
        for n_tot_m in (400, 1200, 3200, 8000):
            n_ans_m = n_tot_m // 2
            n_p_m = int(round(0.7 * n_ans_m))
            n_n_m = n_ans_m - n_p_m
            cm = compute_order_certainty(n_tot_m, n_p_m, n_n_m, corr_len_px=16.0, blur_gap_px=2.0, grain_sigma_10bit=2.0)
            probs_70_30.append(cm.prob_right)
        print(f"  70/30 monotonic prob_right={[round(p, 4) for p in probs_70_30]}")
        for i_m in range(len(probs_70_30) - 1):
            self.assertGreaterEqual(probs_70_30[i_m + 1], probs_70_30[i_m], f"70/30 prob_right must grow with n_eff: {probs_70_30}")
        self.assertGreater(probs_70_30[-1], 0.90, f"70/30 large n_eff should approach 1.0, got {probs_70_30[-1]:.4f}")

        # (b3) classify_blur_grain_regime & lookup_single_vote_error sanity + monotonicity
        b_low_w, g_low_w = classify_blur_grain_regime(3.0, 0.5)
        b_high_m, g_high_m = classify_blur_grain_regime(1.0, 5.0)
        self.assertIsInstance(b_low_w, str)
        self.assertIsInstance(g_low_w, str)
        e_lw, _, _ = lookup_single_vote_error(3.0, 0.5)
        e_lm, _, _ = lookup_single_vote_error(1.0, 0.5)
        e_hw, _, _ = lookup_single_vote_error(3.0, 5.0)
        e_hm, _, _ = lookup_single_vote_error(1.0, 5.0)
        for ev in (e_lw, e_lm, e_hw, e_hm):
            self.assertGreaterEqual(ev, STEP1_MIN_SINGLE_VOTE_ERROR)
            self.assertLessEqual(ev, STEP1_MAX_SINGLE_VOTE_ERROR)
        self.assertGreaterEqual(e_lm, e_lw)
        self.assertGreaterEqual(e_hw, e_lw)
        self.assertGreaterEqual(e_hm, e_lm)
        self.assertNotEqual((b_low_w, g_low_w), (b_high_m, g_high_m))

        # (c) Spatial autocorrelation: floor >= 16.0, grows on long correlated runs, and handles edge cases
        alt_votes = np.tile(np.array([1, -1], dtype=np.int8), 240)
        long_runs = np.repeat(np.array([1, -1, 1, -1, 1, -1, 1, -1], dtype=np.int8), 60)
        tau_alt_floor = estimate_vote_correlation_length(alt_votes, physical_floor_px=16.0)
        tau_long_floor = estimate_vote_correlation_length(long_runs, physical_floor_px=16.0)
        tau_alt_raw = estimate_vote_correlation_length(alt_votes, physical_floor_px=1.0)
        tau_long_raw = estimate_vote_correlation_length(long_runs, physical_floor_px=1.0)
        print(
            f"  corr_len(floor=16): alt={tau_alt_floor:.2f} px, long_runs={tau_long_floor:.2f} px | "
            f"raw(floor=1): alt={tau_alt_raw:.2f}, long_runs={tau_long_raw:.2f}"
        )
        self.assertGreaterEqual(tau_alt_floor, 16.0)
        self.assertGreaterEqual(tau_long_floor, 16.0)
        self.assertGreater(tau_long_floor, tau_alt_floor, "Long correlated runs must yield larger correlation length than alternating votes")
        self.assertGreater(tau_long_raw, tau_alt_raw)

        # Edge cases: silent (0) gaps, unanimous run, empty array, NaN-containing array
        silent_gapped = np.array([1, 0, 0, 0, -1, 0, 0, 1, 0, -1], dtype=np.int8)
        tau_gap = estimate_vote_correlation_length(silent_gapped, physical_floor_px=16.0)
        self.assertTrue(math.isfinite(tau_gap) and tau_gap >= 16.0)
        tau_unan = estimate_vote_correlation_length(np.ones(200, dtype=np.int8), physical_floor_px=16.0)
        self.assertEqual(tau_unan, 16.0)
        tau_empty = estimate_vote_correlation_length(np.array([], dtype=np.int8), physical_floor_px=16.0)
        self.assertEqual(tau_empty, 16.0)
        nan_votes = np.array([1.0, float("nan"), -1.0, float("nan"), 1.0, -1.0], dtype=np.float64)
        tau_nan = estimate_vote_correlation_length(nan_votes, physical_floor_px=16.0)
        self.assertTrue(math.isfinite(tau_nan) and tau_nan >= 16.0)

        # compute_order_certainty(..., ordered_votes=...) passthrough lowers n_eff on correlated runs
        cert_pass = compute_order_certainty(
            600, int(np.sum(long_runs > 0)), int(np.sum(long_runs < 0)), ordered_votes=long_runs, blur_gap_px=2.0, grain_sigma_10bit=2.0
        )
        self.assertGreater(cert_pass.corr_len_px, 16.0)
        self.assertLess(cert_pass.n_eff, float(long_runs.size) / 16.0)

        # (d) Point 6(c): Opposite decided answers in neighbouring frames = DISPUTE (no cut)
        cert_strong_neg = compute_order_certainty(900, 20, 300, blur_gap_px=2.0, grain_sigma_10bit=2.0)
        self.assertEqual(cert_strong_neg.decided_vote, -1)
        disp = check_temporal_order_dispute(cert_strong_pos, cert_strong_neg)
        self.assertTrue(disp["dispute"], f"Opposite decided votes (+1 vs -1) must set dispute=True: {disp}")
        self.assertEqual(disp["resolved_vote"], 0)
        self.assertEqual(disp["reason"], "TEMPORAL_DISPUTE")

        # Sanity: matching decided votes agree cleanly
        agree = check_temporal_order_dispute(cert_strong_pos, cert_strong_pos)
        self.assertFalse(agree["dispute"])
        self.assertEqual(agree["resolved_vote"], 1)
        self.assertEqual(agree["reason"], "AGREE")

        # Sanity: one decided + one silent stays one-sided (no dispute)
        cert_sil = compute_order_certainty(3500, 8, 32, blur_gap_px=2.0, grain_sigma_10bit=2.0)
        one_sided = check_temporal_order_dispute(cert_strong_pos, cert_sil)
        self.assertFalse(one_sided["dispute"])
        self.assertEqual(one_sided["resolved_vote"], 1)
        self.assertEqual(one_sided["reason"], "ONE_SIDED")

        # (e) Every Step1EdgeStretch returned by run_step1_depth_frame carries valid certainty bounds
        y_box, _, _ = _render_box_defocus_case(
            sigma_fg=0.7, sigma_bg=3.5, alpha_sigma=0.7, sigma_grain=1.5, seed=9101
        )
        res_box = run_step1_depth_frame(y_box, sigma_grain=1.5)
        self.assertGreater(len(res_box.stretches), 0, "Expected non-empty stretches on sharp-before-soft scene")
        for st in res_box.stretches:
            self.assertTrue(math.isfinite(st.prob_right) and 0.0 <= st.prob_right <= 1.0, f"Invalid prob_right: {st}")
            self.assertTrue(math.isfinite(st.prob_chance) and 0.0 <= st.prob_chance <= 1.0, f"Invalid prob_chance: {st}")
            self.assertTrue(math.isfinite(st.answer_share) and 0.0 <= st.answer_share <= 1.0, f"Invalid answer_share: {st}")
            self.assertTrue(math.isfinite(st.corr_len_px) and st.corr_len_px >= 16.0, f"Invalid corr_len_px: {st}")
            self.assertTrue(math.isfinite(st.n_eff) and st.n_eff >= 0.0, f"Invalid n_eff: {st}")
        print(f"  verified {len(res_box.stretches)} stretches carry valid certainty metrics")

    # ------------------------------------------------------------------
    # 8. Change Log #54 Addition: Edges Propose, Steps Confirm
    # ------------------------------------------------------------------
    def _assert_proposal_invariants(self, res: Step1DepthResult, label: str) -> Tuple[int, int, int]:
        n_prop = int(res.diagnostics["n_proposed"])
        n_conf = int(res.diagnostics["n_confirmed"])
        n_open = int(res.diagnostics["n_open"])
        self.assertEqual(
            n_prop,
            n_conf + n_open,
            f"{label}: invariant n_proposed == n_confirmed + n_open violated ({n_prop} != {n_conf} + {n_open})",
        )
        self.assertEqual(int(np.sum(res.proposal_state == int(Step1ProposalState.CONFIRMED))), n_conf, f"{label}: CONFIRMED count mismatch")
        self.assertEqual(int(np.sum(res.proposal_state == int(Step1ProposalState.OPEN))), n_open, f"{label}: OPEN count mismatch")
        self.assertEqual(int(np.sum(res.proposal_state != int(Step1ProposalState.NONE))), n_prop, f"{label}: PROPOSED count mismatch")
        # Confirmed implies sudden step
        self.assertTrue(
            np.array_equal(res.proposal_state == int(Step1ProposalState.CONFIRMED), res.is_sudden_step),
            f"{label}: CONFIRMED mask must match is_sudden_step",
        )
        return n_prop, n_conf, n_open

    def test_8_edges_propose_steps_confirm(self) -> None:
        print("\n=== TEST 8: EDGES PROPOSE, STEPS CONFIRM (PROPOSED / CONFIRMED / OPEN) ===")

        # (a) Striped shirt: uniform-depth sharp striped pattern -> proposed, NOT confirmed (all OPEN)
        H, W = 256, 256
        _, xx = np.mgrid[0:H, 0:W].astype(np.float64)
        stripes = np.where((xx % 24.0) < 12.0, 300.0, 720.0).astype(np.float32)
        shirt = _add_grain(_gauss_blur_2d(stripes, 0.7), 1.0, seed=9201)
        r_shirt = run_step1_depth_frame(shirt, sigma_grain=1.0)
        p_sh, c_sh, o_sh = self._assert_proposal_invariants(r_shirt, "striped_shirt")
        print(f"  striped_shirt      : proposed={p_sh:5d}, confirmed={c_sh:4d}, open={o_sh:5d}")
        self.assertGreater(p_sh, 0, "Striped shirt must propose picture edges")
        self.assertEqual(c_sh, 0, f"Striped shirt has uniform depth; expected 0 confirmed, got {c_sh}")
        self.assertEqual(o_sh, p_sh, "All proposed striped-shirt edges must stay OPEN")
        self.assertTrue(
            np.all(r_shirt.proposal_state[r_shirt.proposal_state != int(Step1ProposalState.NONE)] == int(Step1ProposalState.OPEN)),
            "Every proposed edge on striped shirt must have proposal_state == OPEN",
        )

        # (b) Shadow edge: soft illumination shadow (sigma=4.0) cast across a sharp textured surface (sigma=0.7)
        Hs, Ws = 320, 320
        _, xxs = np.mgrid[0:Hs, 0:Ws].astype(np.float64)
        tex_sharp = _gauss_blur_2d(_make_checker(Hs, Ws, 400.0, 800.0, period_px=32.0, phase_x=3.0, phase_y=5.0), 0.7)
        # Multiplicative shadow keeps texture sharpness sigma=0.7 identical on both sides of x=160
        shadow_alpha = 0.5 * (1.0 + _erf_np((xxs - 160.0) / (math.sqrt(2.0) * 4.0)))
        shadow_mult = 1.0 - 0.45 * shadow_alpha  # lit=1.0, shadow=0.55
        shadow_img = _add_grain((tex_sharp * shadow_mult).astype(np.float32), 1.0, seed=9202)
        r_shad = run_step1_depth_frame(shadow_img, sigma_grain=1.0)
        p_sd, c_sd, o_sd = self._assert_proposal_invariants(r_shad, "shadow_edge")
        on_shad_line = np.abs(r_shad.x.astype(np.float64) - 160.0) <= 6.0
        n_shad_conf = int(np.sum(on_shad_line & (r_shad.proposal_state == int(Step1ProposalState.CONFIRMED))))
        n_shad_prop = int(np.sum(on_shad_line & (r_shad.proposal_state != int(Step1ProposalState.NONE))))
        print(
            f"  shadow_edge        : proposed={p_sd:5d}, confirmed={c_sd:4d}, open={o_sd:5d} "
            f"(along shadow x=160: confirmed={n_shad_conf}/{n_shad_prop})"
        )
        self.assertGreater(p_sd, 0, "Shadow scene must propose picture edges")
        self.assertLessEqual(
            c_sd, max(0, int(0.02 * p_sd)),
            f"Shadow edge has equal surface blur on both sides; expected 0/negligible confirmed, got {c_sd}/{p_sd}",
        )
        self.assertLessEqual(
            n_shad_conf, max(0, int(0.02 * max(n_shad_prop, 1))),
            f"Shadow boundary at x=160 must stay OPEN, got {n_shad_conf}/{n_shad_prop} confirmed",
        )

        # (c) Sleeve before a smeared post: sharp sleeve in front of horizontally motion-smeared post
        Hp, Wp = 360, 360
        yyp, xxp = np.mgrid[0:Hp, 0:Wp].astype(np.float64)
        plain_bg = np.full((Hp, Wp), 140.0, dtype=np.float32)
        post_tex = _boxcar_blur_h(
            _gauss_blur_2d(_make_checker(Hp, Wp, 240.0, 440.0, period_px=32.0, phase_x=2.0, phase_y=4.0), 0.7),
            11,
        )
        sleeve_tex = _gauss_blur_2d(_make_checker(Hp, Wp, 620.0, 820.0, period_px=32.0, phase_x=9.0, phase_y=11.0), 0.7)
        # Smeared post spans x in [140, 300], y in [40, 320]; sharp sleeve overlaps left half x in [60, 180]
        post_mask = (xxp >= 140.0) & (xxp <= 300.0) & (yyp >= 40.0) & (yyp <= 320.0)
        sleeve_mask = (xxp >= 60.0) & (xxp <= 180.0) & (yyp >= 40.0) & (yyp <= 320.0)
        post_alpha = _boxcar_blur_h(post_mask.astype(np.float32), 11)
        with_post = post_alpha * post_tex + (1.0 - post_alpha) * plain_bg
        sleeve_alpha = sleeve_mask.astype(np.float32)
        scene_sp = _add_grain(sleeve_alpha * sleeve_tex + (1.0 - sleeve_alpha) * with_post, 1.0, seed=9203)
        r_sp = run_step1_depth_frame(scene_sp, sigma_grain=1.0)
        p_sp, c_sp, o_sp = self._assert_proposal_invariants(r_sp, "sleeve_before_post")

        # Shared vertical boundary x = 180, interior y in [64, 296]
        bnd_sp = (np.abs(r_sp.x.astype(np.float64) - 180.0) <= 3.5) & (r_sp.y >= 64.0) & (r_sp.y <= 296.0)
        n_bnd_conf = int(np.sum(bnd_sp & (r_sp.proposal_state == int(Step1ProposalState.CONFIRMED))))
        n_bnd_sud, ok_sp, bad_sp, sil_sp = _eval_front_votes_vs_mask(r_sp, bnd_sp, sleeve_mask, step_probe_px=4.0)
        print(
            f"  sleeve_before_post : proposed={p_sp:5d}, confirmed={c_sp:4d}, open={o_sp:5d} "
            f"(boundary x=180: confirmed={n_bnd_conf}, right={ok_sp}, wrong={bad_sp}, silent={sil_sp})"
        )
        self.assertGreater(n_bnd_conf, 15, f"Sleeve/smeared-post boundary must be CONFIRMED, got {n_bnd_conf}")
        self.assertEqual(n_bnd_conf, n_bnd_sud, "Boundary CONFIRMED count must equal sudden step count")
        self.assertGreater(ok_sp + bad_sp, 10, f"Expected decided votes along sleeve/post boundary, got {ok_sp + bad_sp}")
        self.assertGreaterEqual(ok_sp / max(ok_sp + bad_sp, 1), 0.85, f"Sleeve must win as front ({ok_sp}/{ok_sp + bad_sp})")

    # ------------------------------------------------------------------
    # 9. Synthetic Ground-Truth Tests for measure_stretch_steadiness_over_time
    # ------------------------------------------------------------------
    def test_9_measure_stretch_steadiness_synthetic(self) -> None:
        print("\n=== TEST 9: SYNTHETIC measure_stretch_steadiness_over_time ===")
        H, W = 128, 128
        ys = np.arange(30.0, 70.0, 1.0, dtype=np.float32)
        xs = np.full_like(ys, 40.0)
        res_k = _make_synthetic_step1_result(H, W, [(ys, xs, 0.0, 1.0, 1, +1)])
        res_k1_same = _make_synthetic_step1_result(H, W, [(ys, xs + 10.0, 0.0, 1.0, 1, +1)])
        res_k1_opp = _make_synthetic_step1_result(H, W, [(ys, xs + 10.0, 0.0, 1.0, 1, -1)])

        # Snapshot arrays for read-only immutability check
        snap_k = {fn: getattr(res_k, fn).copy() for fn in ("y", "x", "ny", "nx", "vote", "stretch_vote", "stretch_id")}
        snap_k1 = {fn: getattr(res_k1_same, fn).copy() for fn in ("y", "x", "ny", "nx", "vote", "stretch_vote", "stretch_id")}

        # Exact dx_full = +10.0 px == +5.0 half-px
        fl_half = np.zeros((2, H // 2, W // 2), dtype=np.float32)
        fl_half[0] = 5.0
        fl_full = np.zeros((2, H, W), dtype=np.float32)
        fl_full[0] = 10.0

        st_half = measure_stretch_steadiness_over_time(res_k, res_k1_same, fl_half, flow_unit="half_px")
        st_full = measure_stretch_steadiness_over_time(res_k, res_k1_same, fl_full, flow_unit="full_px")
        self.assertEqual(st_half["n_same_side"], 1)
        self.assertEqual(st_half["n_opposite_side"], 0)
        self.assertEqual(st_half["same_side_share_of_matched_decided"], 1.0)
        self.assertEqual(st_full["n_same_side"], 1)
        self.assertEqual(st_full["n_opposite_side"], 0)
        self.assertEqual(st_full["same_side_share_of_matched_decided"], 1.0)

        # Negative control: wrong unit (10.0 passed as half_px -> shifts 20 px -> misses target!)
        st_miss = measure_stretch_steadiness_over_time(res_k, res_k1_same, fl_full, flow_unit="half_px")
        self.assertEqual(st_miss["n_same_side"], 0)
        self.assertEqual(st_miss["n_unmatched"], 1)

        # Opposite vote detection
        st_opp = measure_stretch_steadiness_over_time(res_k, res_k1_opp, fl_half, flow_unit="half_px")
        self.assertEqual(st_opp["n_same_side"], 0)
        self.assertEqual(st_opp["n_opposite_side"], 1)
        self.assertEqual(st_opp["same_side_share_of_matched_decided"], 0.0)

        # Fail-closed ValueError on invalid flow_unit & wrong flow shape
        with self.assertRaises(ValueError):
            measure_stretch_steadiness_over_time(res_k, res_k1_same, fl_half, flow_unit="bogus_unit")
        with self.assertRaises(ValueError):
            measure_stretch_steadiness_over_time(res_k, res_k1_same, np.zeros((3, H, W), dtype=np.float32), flow_unit="full_px")

        # Deterministic tie-breaking on colliding destinations
        res_collide = _make_synthetic_step1_result(
            H, W, [(ys, xs + 10.0, 0.0, 1.0, 1, +1), (ys, xs + 10.0, 0.0, 1.0, 2, -1)]
        )
        t1 = measure_stretch_steadiness_over_time(res_k, res_collide, fl_half, flow_unit="half_px")
        t2 = measure_stretch_steadiness_over_time(res_k, res_collide, fl_half, flow_unit="half_px")
        self.assertEqual(t1, t2, "Colliding destination tie-breaking must be deterministic")

        # Read-only immutability
        for fn, old_arr in snap_k.items():
            self.assertTrue(_arrays_bit_equal(getattr(res_k, fn), old_arr), f"res_k.{fn} was mutated")
        for fn, old_arr in snap_k1.items():
            self.assertTrue(_arrays_bit_equal(getattr(res_k1_same, fn), old_arr), f"res_k1_same.{fn} was mutated")
        print("  verified half_px/full_px, miss neg ctrl, opp vote, ValueError, determinism, immutability")

    # ------------------------------------------------------------------
    # 10. Perturbations, Edge Regimes, Case 6b & API Smoke Tests
    # ------------------------------------------------------------------
    def test_10_perturbations_edge_regimes_and_api_smoke(self) -> None:
        print("\n=== TEST 10: PERTURBATIONS, EDGE REGIMES, CASE 6b & API SMOKE ===")

        # (a) Fine texture (period=16 & 24):
        # Note exact Fourier eigenfunction physics of untouched Stage 1 `blur_width.py` at (s1=1, s2=2):
        #   - On a 2D checkerboard with period=16 (kx=ky=2*pi/16, k^2=0.3084), sigma_bg=3.5 kills the 3rd
        #     harmonic, leaving a pure 2D sinusoid locked at R^2=exp(3*k^2)=2.523 -> w_bg_app=0.985 px
        #     while tangent smoothing pushes w_fg->0.00 px, making isolated sigma_edge=0.70 closer to w_bg.
        #   - Therefore we test: (i) period=16 2D checkerboard sudden-step survival (n_sf > 15; cures old 9x9
        #     blindness), (ii) period=16 1D vertical stripes (ky=0 -> true w_fg=0.70, w_bg_app=2.03) with full
        #     >=80% side-vote accuracy, and (iii) period=24 2D checkerboard (w_bg_app=2.21) with >=80% accuracy.
        y_fine, fg_fine, box_fine = _render_box_defocus_case(
            sigma_fg=0.7, sigma_bg=3.5, alpha_sigma=0.7, sigma_grain=1.0, seed=9401, period_px=16.0
        )
        r_fine = run_step1_depth_frame(y_fine, sigma_grain=1.0)
        bf_all, _, _ = _box_boundary_masks(r_fine, *box_fine)
        n_sf, ok_f, bad_f, _ = _eval_front_votes_vs_mask(r_fine, bf_all, fg_fine)
        print(f"  fine_tex2d(p=16)   : sud={n_sf}, +{ok_f}/-{bad_f} (survival check; eigenfunction w_bg_app=0.985)")
        self.assertGreater(n_sf, 15, f"Fine 2D texture p=16 expected sudden steps > 15, got {n_sf}")

        # (a-ii) Fine 1D vertical stripes (period=16, ky=0 -> no orthogonal aliasing)
        Hs16, Ws16 = 360, 360
        yys16, xxs16 = np.mgrid[0:Hs16, 0:Ws16].astype(np.float64)
        box_s16 = (108.0, 108.0, 252.0, 252.0)
        dist_s16 = np.minimum(
            np.minimum(xxs16 - box_s16[0], box_s16[2] - xxs16),
            np.minimum(yys16 - box_s16[1], box_s16[3] - yys16),
        )
        fg_s16_m = dist_s16 >= 0.0
        bg_str = _gauss_blur_2d(np.where(((xxs16 + 3.0) % 16.0) < 8.0, 240.0, 440.0).astype(np.float32), 3.5)
        fg_str = _gauss_blur_2d(np.where(((xxs16 + 9.0) % 16.0) < 8.0, 620.0, 820.0).astype(np.float32), 0.7)
        a_str = _gauss_blur_2d(fg_s16_m.astype(np.float32), 0.7)
        y_s16 = _add_grain(a_str * fg_str + (1.0 - a_str) * bg_str, 1.0, seed=9411)
        r_s16 = run_step1_depth_frame(y_s16, sigma_grain=1.0)
        _, v_s16, _ = _box_boundary_masks(r_s16, *box_s16)
        n_ss16, ok_s16, bad_s16, _ = _eval_front_votes_vs_mask(r_s16, v_s16, fg_s16_m)
        print(f"  fine_str1d(p=16)   : sud={n_ss16}, +{ok_s16}/-{bad_s16}")
        self.assertGreater(n_ss16, 15, f"Fine 1D stripes p=16 expected vertical sudden steps > 15, got {n_ss16}")
        self.assertGreaterEqual(
            ok_s16 / max(ok_s16 + bad_s16, 1), 0.80,
            f"Fine 1D stripes p=16 low right rate {ok_s16}/{ok_s16 + bad_s16}",
        )

        # (a-iii) Fine 2D checkerboard (period=24 -> eigenfunction w_bg_app=2.21 px >> sigma_edge=0.70)
        y_f24, fg_f24, box_f24 = _render_box_defocus_case(
            sigma_fg=0.7, sigma_bg=3.5, alpha_sigma=0.7, sigma_grain=1.0, seed=9412, period_px=24.0
        )
        r_f24 = run_step1_depth_frame(y_f24, sigma_grain=1.0)
        bf24_all, _, _ = _box_boundary_masks(r_f24, *box_f24)
        n_sf24, ok_f24, bad_f24, _ = _eval_front_votes_vs_mask(r_f24, bf24_all, fg_f24)
        print(f"  fine_tex2d(p=24)   : sud={n_sf24}, +{ok_f24}/-{bad_f24}")
        self.assertGreater(n_sf24, 15, f"Fine 2D texture p=24 expected sudden steps > 15, got {n_sf24}")
        self.assertGreaterEqual(
            ok_f24 / max(ok_f24 + bad_f24, 1), 0.80,
            f"Fine 2D texture p=24 low right rate {ok_f24}/{ok_f24 + bad_f24}",
        )

        # (b) Razor-sharp (sigma_fg = 0.0, unblurred step) sharp-before-soft
        y_rz, fg_rz, box_rz = _render_box_defocus_case(
            sigma_fg=0.0, sigma_bg=3.5, alpha_sigma=0.0, sigma_grain=1.0, seed=9402
        )
        r_rz = run_step1_depth_frame(y_rz, sigma_grain=1.0)
        brz_all, _, _ = _box_boundary_masks(r_rz, *box_rz)
        n_srz, ok_rz, bad_rz, _ = _eval_front_votes_vs_mask(r_rz, brz_all, fg_rz)
        print(f"  razor_sharp(0.0)   : sud={n_srz}, +{ok_rz}/-{bad_rz}")
        self.assertGreater(n_srz, 15, f"Razor-sharp sigma_fg=0.0 expected sudden steps > 15, got {n_srz}")
        self.assertGreaterEqual(ok_rz / max(ok_rz + bad_rz, 1), 0.85, f"Razor-sharp low right rate {ok_rz}/{ok_rz + bad_rz}")

        # (c) Case 7b: All-soft (sigma_fg=3.5, sigma_bg=3.5) -> SILENT
        y_as, _, _ = _render_box_defocus_case(
            sigma_fg=3.5, sigma_bg=3.5, alpha_sigma=3.5, sigma_grain=1.5, seed=9403
        )
        r_as = run_step1_depth_frame(y_as, sigma_grain=1.5)
        print(f"  all_soft(3.5/3.5)  : sud={r_as.diagnostics['n_sudden_steps']}, reason={r_as.frame_silence_reason.name}")
        self.assertEqual(int(r_as.diagnostics["n_sudden_steps"]), 0, "All-soft frame must have 0 sudden steps")
        self.assertEqual(r_as.frame_silence_reason, Step1SilenceReason.EQUAL_SHARPNESS)

        # (d) PLAIN_SIDE: sharp textured box over flat untextured background
        H, W = 320, 320
        yy, xx = np.mgrid[0:H, 0:W].astype(np.float64)
        plain_bg = np.full((H, W), 300.0, dtype=np.float32)
        fg_t = _gauss_blur_2d(_make_checker(H, W, 620.0, 820.0, period_px=32.0), 0.7)
        box_m = (xx >= 100.0) & (xx <= 220.0) & (yy >= 100.0) & (yy <= 220.0)
        y_pl = _add_grain(np.where(box_m, fg_t, plain_bg).astype(np.float32), 1.0, seed=9404)
        r_pl = run_step1_depth_frame(y_pl, sigma_grain=1.0)
        print(f"  plain_side         : sud={r_pl.diagnostics['n_sudden_steps']}, PLAIN_SIDE={r_pl.silence_counts['PLAIN_SIDE']}")
        self.assertEqual(int(r_pl.diagnostics["n_sudden_steps"]), 0, "Plain untextured side must stay silent")
        self.assertGreater(r_pl.silence_counts["PLAIN_SIDE"], 0, "Expected explicit PLAIN_SIDE silence counts")

        # (e) Tilted-background sudden-step: sharp flat FG box over smoothly ramping blurred BG
        bg_tex_r = _make_checker(H, W, 240.0, 440.0, period_px=32.0)
        sig_bg_ramp = 2.5 + 2.0 * (xx / float(W - 1))  # ramps smoothly 2.5 -> 4.5 px
        bg_ramped = _apply_spatial_gauss_bank(bg_tex_r, sig_bg_ramp, np.array([2.0, 2.5, 3.0, 3.5, 4.0, 4.5, 5.0]))
        fg_sharp_r = _gauss_blur_2d(_make_checker(H, W, 620.0, 820.0, period_px=32.0), 0.7)
        box_r = (96.0, 96.0, 224.0, 224.0)
        fg_rm = (xx >= box_r[0]) & (xx <= box_r[2]) & (yy >= box_r[1]) & (yy <= box_r[3])
        y_tb = _add_grain(np.where(fg_rm, fg_sharp_r, bg_ramped).astype(np.float32), 1.0, seed=9405)
        r_tb = run_step1_depth_frame(y_tb, sigma_grain=1.0)
        btb_all, _, _ = _box_boundary_masks(r_tb, *box_r)
        n_stb, ok_tb, bad_tb, _ = _eval_front_votes_vs_mask(r_tb, btb_all, fg_rm)
        print(f"  tilted_bg_step     : sud={n_stb}, +{ok_tb}/-{bad_tb}")
        self.assertGreater(n_stb, 20, f"Tilted-BG sudden step expected > 20 boundary steps, got {n_stb}")
        self.assertGreaterEqual(ok_tb / max(ok_tb + bad_tb, 1), 0.80, f"Tilted-BG low right rate {ok_tb}/{ok_tb + bad_tb}")

        # (f) Case 6b: True ramping slanted-bar crossing (BOTH bars ramp through focal plane)
        y_6b, front_6b, back_6b, cross_bnd_6b = _render_crossing_ramping_bars(sigma_grain=1.0, seed=9406)
        r_6b = run_step1_depth_frame(y_6b, sigma_grain=1.0)
        in_c6b = cross_bnd_6b[r_6b.y_int, r_6b.x_int]
        diam_6b = (front_6b & back_6b).astype(np.uint8)
        dist_6b = cv2.distanceTransform((1 - diam_6b).astype(np.uint8), cv2.DIST_L2, 5)
        out20_6b = dist_6b[r_6b.y_int, r_6b.x_int] > 20.0
        n_sc6b, ok_6b, bad_6b, sil_6b = _eval_front_votes_vs_mask(r_6b, in_c6b, front_6b, step_probe_px=4.0)
        n_out_6b_e = int(np.sum(out20_6b))
        n_out_6b_s = int(np.sum(out20_6b & r_6b.is_sudden_step))
        print(f"  case6b_ramp_cross  : cross_sud={n_sc6b} (+{ok_6b}/-{bad_6b}/s{sil_6b}), out20={n_out_6b_s}/{n_out_6b_e}")
        self.assertGreater(n_sc6b, 10, f"Case 6b ramping crossing expected sudden steps > 10, got {n_sc6b}")
        self.assertGreaterEqual(ok_6b / max(ok_6b + bad_6b, 1), 0.75, f"Case 6b front arm should win ({ok_6b}/{ok_6b + bad_6b})")
        self.assertLessEqual(
            n_out_6b_s, max(2, int(0.02 * max(n_out_6b_e, 1))),
            f"Case 6b non-crossing ramping arms should stay clean, got {n_out_6b_s}/{n_out_6b_e}",
        )

        # (g) Smoke tests: render_step1_depth_sheet, intensity_range, quantization_step
        sheet = render_step1_depth_sheet(
            y_rz, r_rz, crop_xywh=(80, 80, 160, 140), title="smoke", use_stretch_vote=False
        )
        self.assertEqual(sheet.shape, (140 + 44, 160, 3))
        self.assertEqual(sheet.dtype, np.uint8)
        sheet_sv = render_step1_depth_sheet(
            y_rz, r_rz, crop_xywh=(80, 80, 160, 140), title="smoke_sv", use_stretch_vote=True
        )
        self.assertEqual(sheet_sv.shape, (140 + 44, 160, 3))

        y_8bit_f = (y_rz * (255.0 / 1023.0)).astype(np.float32)
        r_ir = run_step1_depth_frame(y_8bit_f, sigma_grain=1.0 * (255.0 / 1023.0), intensity_range=255.0)
        self.assertGreater(int(r_ir.diagnostics["n_sudden_steps"]), 15, "intensity_range=255.0 should detect sudden steps")

        r_qs = run_step1_depth_frame((y_rz * 0.25).astype(np.float32), sigma_grain=0.25, quantization_step=0.25)
        self.assertGreater(int(r_qs.diagnostics["n_sudden_steps"]), 15, "quantization_step=0.25 should detect sudden steps")

    # ------------------------------------------------------------------
    # 11. Change Log #56: One-Sided Spread-Weighted Outer Evidence & Shading
    # ------------------------------------------------------------------
    def test_11_change_log_56_one_sided_outer_evidence_and_shading_control(self) -> None:
        print("\n=== TEST 11: CHANGE LOG #56 ONE-SIDED OUTER EVIDENCE & SHADING CONTROL ===")
        H, W = 360, 360
        yy, xx = np.mgrid[0:H, 0:W].astype(np.float64)
        box_a = (96.0, 96.0, 264.0, 264.0)
        x0, y0, x1, y1 = box_a
        dist_in = np.minimum(np.minimum(xx - x0, x1 - xx), np.minimum(yy - y0, y1 - yy))
        fg_mask_a = dist_in >= 0.0

        # Case A: Blurred foreground thing (alpha_sigma=5.0) with sparse/underestimated inner blur (~2.3 px)
        # in front of a richly sharp-textured background (sigma_bg=0.7 px).
        bg_sharp = _gauss_blur_2d(_make_checker(H, W, 180.0, 420.0, period_px=32.0, phase_x=3.0, phase_y=5.0), 0.7)
        fg_sparse = _gauss_blur_2d(_make_checker(H, W, 680.0, 800.0, period_px=40.0, phase_x=11.0, phase_y=7.0), 2.3)
        alpha_wide = _gauss_blur_2d(fg_mask_a.astype(np.float32), 5.0)
        img_a = _add_grain(alpha_wide * fg_sparse + (1.0 - alpha_wide) * bg_sharp, 1.0, seed=9501)

        r_a = run_step1_depth_frame(img_a, sigma_grain=1.0)
        ba_all, _, _ = _box_boundary_masks(r_a, *box_a, band_px=6.5)
        n_sud_a, ok_a, bad_a, sil_a = _eval_front_votes_vs_mask(r_a, ba_all, fg_mask_a, step_probe_px=8.0)

        # Measure how many right front votes have sigma_edge > max(w0, w1) + 0.1 * gap,
        # and run Mandatory Red Proof: symmetric 0.1 * gap outer-consistency cap on exact same points.
        idx_sud_a = np.flatnonzero(ba_all & r_a.is_sudden_step)
        n_wide_right = 0
        ok_sym_kept = 0
        n_sym_total_kept = 0
        for i in idx_sud_a:
            w0_i = float(r_a.sigma_side0[i])
            w1_i = float(r_a.sigma_side1[i])
            se_i = float(r_a.sigma_edge[i])
            v_i = int(r_a.vote[i])
            if not (math.isfinite(w0_i) and math.isfinite(w1_i) and math.isfinite(se_i)):
                continue
            gap_i = abs(w1_i - w0_i)
            hi_i = max(w0_i, w1_i)
            dmin_i = min(abs(se_i - w0_i), abs(se_i - w1_i))
            sym_ok = dmin_i <= (0.1 * gap_i)
            if sym_ok:
                n_sym_total_kept += 1
            if v_i == 0:
                continue
            fy = -float(v_i) * float(r_a.ny[i])
            fx = -float(v_i) * float(r_a.nx[i])
            yf = int(np.clip(round(float(r_a.y[i]) + 8.0 * fy), 0, H - 1))
            xf = int(np.clip(round(float(r_a.x[i]) + 8.0 * fx), 0, W - 1))
            yb = int(np.clip(round(float(r_a.y[i]) - 8.0 * fy), 0, H - 1))
            xb = int(np.clip(round(float(r_a.x[i]) - 8.0 * fx), 0, W - 1))
            is_right = bool(fg_mask_a[yf, xf]) and (not bool(fg_mask_a[yb, xb]))
            if is_right:
                if se_i > hi_i + 0.1 * gap_i:
                    n_wide_right += 1
                if sym_ok:
                    ok_sym_kept += 1

        print(
            f"  Case A (wide fg/sharp bg): sud={n_sud_a}, +{ok_a}/-{bad_a}/s{sil_a} "
            f"| wide_right(>max+0.1*gap)={n_wide_right} | sym_cap_red_proof_kept={ok_sym_kept}/{ok_a} (tot_kept={n_sym_total_kept})"
        )
        self.assertGreater(n_sud_a, 20, f"Case A: expected sudden steps > 20, got {n_sud_a}")
        self.assertGreater(ok_a + bad_a, 15, f"Case A: expected decided votes > 15, got {ok_a + bad_a}")
        self.assertGreaterEqual(
            ok_a / max(ok_a + bad_a, 1), 0.80,
            f"Case A: blurred foreground must win cleanly (>=80%), got {ok_a}/{ok_a + bad_a}",
        )
        self.assertGreater(
            n_wide_right, 0,
            "Case A: expected decided right front votes with sigma_edge > max(w0, w1) + 0.1 * gap",
        )
        # Mandatory Red Proof: symmetric 0.1 * gap outer cap must fail Case A by rejecting >= 50% of right votes
        self.assertLessEqual(
            ok_sym_kept, int(0.50 * ok_a),
            f"Case A Red Proof: symmetric 0.1*gap cap should reject >=50% of right votes (kept {ok_sym_kept}/{ok_a})",
        )

        # Case B: Smooth wide shading transition (sigma=8.0) without a foreground thing -> SILENT
        Hs, Ws = 320, 320
        _, xxs = np.mgrid[0:Hs, 0:Ws].astype(np.float64)
        tex_unif = _gauss_blur_2d(_make_checker(Hs, Ws, 420.0, 820.0, period_px=32.0, phase_x=3.0, phase_y=5.0), 0.7)
        shad_alpha = 0.5 * (1.0 + _erf_np((xxs - 160.0) / (math.sqrt(2.0) * 8.0)))
        shad_mult = 1.0 - 0.55 * shad_alpha  # 1.0 lit -> 0.45 shaded
        img_b_tex = _add_grain((tex_unif * shad_mult).astype(np.float32), 1.0, seed=9502)
        r_b_tex = run_step1_depth_frame(img_b_tex, sigma_grain=1.0)
        on_sh_b = np.abs(r_b_tex.x.astype(np.float64) - 160.0) <= 10.0
        n_b_pts = int(np.sum(on_sh_b))
        n_b_sud = int(np.sum(on_sh_b & r_b_tex.is_sudden_step))
        n_b_dec = int(np.sum(on_sh_b & r_b_tex.is_sudden_step & (r_b_tex.vote != 0)))
        n_b_dec_all = int(np.sum(r_b_tex.is_sudden_step & (r_b_tex.vote != 0)))
        print(
            f"  Case B1 (smooth shade/tex): line_sud={n_b_sud}/{n_b_pts}, line_dec={n_b_dec}, "
            f"frame_sud={r_b_tex.diagnostics['n_sudden_steps']}, frame_dec={n_b_dec_all}"
        )
        self.assertLessEqual(
            n_b_sud, max(0, int(0.02 * max(n_b_pts, 1))),
            f"Case B1: smooth shading line must stay silent, got {n_b_sud}/{n_b_pts} sudden",
        )
        self.assertEqual(n_b_dec, 0, f"Case B1: expected 0 decided votes on smooth shading line, got {n_b_dec}")
        self.assertEqual(n_b_dec_all, 0, f"Case B1: expected 0 decided votes frame-wide, got {n_b_dec_all}")

        # Smooth wide shading over plain uniform surface (no texture edges at all)
        plain_surf = np.full((Hs, Ws), 600.0, dtype=np.float32)
        img_b_plain = _add_grain((plain_surf * shad_mult).astype(np.float32), 1.0, seed=9503)
        r_b_plain = run_step1_depth_frame(img_b_plain, sigma_grain=1.0)
        n_bp_dec = int(np.sum(r_b_plain.is_sudden_step & (r_b_plain.vote != 0)))
        print(f"  Case B2 (smooth shade/pln): frame_sud={r_b_plain.diagnostics['n_sudden_steps']}, frame_dec={n_bp_dec}")
        self.assertEqual(int(r_b_plain.diagnostics["n_sudden_steps"]), 0)
        self.assertEqual(n_bp_dec, 0)

        # Case C: Direct one-sided asymmetry (narrower-than-both vs wider-than-both)
        # Sharp matte (alpha_sigma=0.0 -> se ~= 0.7 px) separating sigma_fg=2.5 vs sigma_bg=4.5:
        # sigma_edge sits strictly BELOW min(w0, w1).
        fg_25 = _gauss_blur_2d(_make_checker(H, W, 620.0, 820.0, period_px=32.0, phase_x=7.0, phase_y=5.0), 2.5)
        bg_45 = _gauss_blur_2d(_make_checker(H, W, 240.0, 440.0, period_px=32.0, phase_x=3.0, phase_y=11.0), 4.5)
        img_c = _add_grain(np.where(fg_mask_a, fg_25, bg_45).astype(np.float32), 1.0, seed=9504)
        r_c = run_step1_depth_frame(img_c, sigma_grain=1.0)
        bc_all, _, _ = _box_boundary_masks(r_c, *box_a, band_px=3.5)

        wide_confs = r_a.confidence[ba_all & r_a.is_sudden_step & (r_a.vote != 0) & (r_a.sigma_edge > np.maximum(r_a.sigma_side0, r_a.sigma_side1))]
        narrow_mask = bc_all & r_c.is_sudden_step & (r_c.vote != 0) & (r_c.sigma_edge < np.minimum(r_c.sigma_side0, r_c.sigma_side1))
        narrow_confs = r_c.confidence[narrow_mask]
        n_narrow_ok = 0
        n_narrow_wrong_hc = 0
        for i in np.flatnonzero(narrow_mask):
            v_i = int(r_c.vote[i])
            fy = -float(v_i) * float(r_c.ny[i])
            fx = -float(v_i) * float(r_c.nx[i])
            yf = int(np.clip(round(float(r_c.y[i]) + 4.0 * fy), 0, H - 1))
            xf = int(np.clip(round(float(r_c.x[i]) + 4.0 * fx), 0, W - 1))
            yb = int(np.clip(round(float(r_c.y[i]) - 4.0 * fy), 0, H - 1))
            xb = int(np.clip(round(float(r_c.x[i]) - 4.0 * fx), 0, W - 1))
            if bool(fg_mask_a[yf, xf]) and (not bool(fg_mask_a[yb, xb])):
                n_narrow_ok += 1
            elif (not bool(fg_mask_a[yf, xf])) and bool(fg_mask_a[yb, xb]) and float(r_c.confidence[i]) > 0.7:
                n_narrow_wrong_hc += 1

        med_wide_conf = float(np.median(wide_confs)) if wide_confs.size > 0 else 0.0
        med_narrow_conf = float(np.median(narrow_confs)) if narrow_confs.size > 0 else 0.0
        n_narrow_wrong_all = int(narrow_confs.size) - n_narrow_ok
        print(
            f"  Case C (asymmetry)        : wide_n={wide_confs.size} (med_conf={med_wide_conf:.3f}) | "
            f"narrow_n={narrow_confs.size} (med_conf={med_narrow_conf:.3f}, ok={n_narrow_ok}, wrong={n_narrow_wrong_all}, wrong_hc={n_narrow_wrong_hc})"
        )
        self.assertGreater(wide_confs.size, 0, "Case C: expected wider-than-both decided votes in Case A")
        self.assertEqual(n_narrow_wrong_hc, 0, f"Case C: narrower-than-both must not high-confidence flip wrong ({n_narrow_wrong_hc})")
        if narrow_confs.size > 0:
            self.assertLessEqual(
                med_narrow_conf, med_wide_conf,
                f"Case C: narrower-than-both confidence ({med_narrow_conf:.3f}) should not exceed wider-than-both ({med_wide_conf:.3f})",
            )
            self.assertGreaterEqual(
                n_narrow_ok, n_narrow_wrong_all,
                f"Case C: narrower-than-both must not favor the blurrier side ({n_narrow_ok} ok vs {n_narrow_wrong_all} wrong)",
            )


if __name__ == "__main__":
    unittest.main(verbosity=2)
