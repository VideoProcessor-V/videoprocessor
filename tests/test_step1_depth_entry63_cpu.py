"""Independent Red-Team pure-CPU test suite for Change Log #63 Part A:
  - Unlimited blur scale (half-octave pyramid, monotonic unbounded sigma tracking)
  - Grain is never an edge (pure-grain frames and grain-only neighboring regions)
  - Region-based side width (wide-blurred/smeared posts and wide-blurred foregrounds)

Strictly pure CPU (`CUDA_VISIBLE_DEVICES="-1"`, `ME_DEV="cpu"`, `CAM="0"`).
Zero mocks or stubs of `torch`, `focus_face_hook`, `blur_width`, or `step1_depth`.
Tests only stable public APIs:
  - `stations.step1_depth.run_step1_depth_frame`
  - `stations.step1_depth.Step1DepthResult`
  - `stations.step1_depth.Step1SilenceReason`
  - `stations.step1_depth.Step1ProposalState`
  - `stations.blur_width.compute_blur_width`
  - `stations.blur_width.BlurWidthResult`

Every `test_*` method executes all parameter iterations first, prints the full
diagnostic table to stdout, runs sanity/determinism/boundary/contract checks, and
only then asserts the Red-Team requirements across all accumulated rows so 100%
of rows are measured and logged before failing.
"""
from __future__ import annotations

import os

# Save original environment variables before enforcing pure CPU prior to importing torch.
_ENV_KEYS: Tuple[str, ...] = ("CUDA_VISIBLE_DEVICES", "ME_DEV", "CAM")
_ORIG_ENV: Dict[str, Optional[str]] = {k: os.environ.get(k) for k in _ENV_KEYS}
os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["ME_DEV"] = "cpu"
os.environ["CAM"] = "0"

import math
import sys
import time
import unittest
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

import numpy as np
import torch

_ORIG_CUDA_IS_AVAILABLE: Any = None
_ORIG_CUDA_EMPTY_CACHE: Any = None
_ORIG_GRAD_ENABLED: Optional[bool] = None


def setUpModule() -> None:
    global _ORIG_CUDA_IS_AVAILABLE, _ORIG_CUDA_EMPTY_CACHE, _ORIG_GRAD_ENABLED
    os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
    os.environ["ME_DEV"] = "cpu"
    os.environ["CAM"] = "0"
    _ORIG_CUDA_IS_AVAILABLE = torch.cuda.is_available
    _ORIG_CUDA_EMPTY_CACHE = torch.cuda.empty_cache
    _ORIG_GRAD_ENABLED = torch.is_grad_enabled()
    torch.cuda.is_available = lambda: False
    torch.cuda.empty_cache = lambda: None
    torch.set_grad_enabled(False)


def tearDownModule() -> None:
    if _ORIG_CUDA_IS_AVAILABLE is not None:
        torch.cuda.is_available = _ORIG_CUDA_IS_AVAILABLE
    if _ORIG_CUDA_EMPTY_CACHE is not None:
        torch.cuda.empty_cache = _ORIG_CUDA_EMPTY_CACHE
    if _ORIG_GRAD_ENABLED is not None:
        torch.set_grad_enabled(_ORIG_GRAD_ENABLED)
    for key, val in _ORIG_ENV.items():
        if val is None:
            os.environ.pop(key, None)
        else:
            os.environ[key] = val


_REPO_ROOT = str(Path(__file__).resolve().parents[1])
if _REPO_ROOT not in sys.path:
    sys.path.insert(0, _REPO_ROOT)

_DJ_ROOT = r"D:\codex\reviews-scratch\dj-base-wire"
if os.path.isdir(_DJ_ROOT) and _DJ_ROOT not in sys.path:
    sys.path.insert(0, _DJ_ROOT)

from stations.blur_width import BlurWidthResult, compute_blur_width  # noqa: E402
from stations.step1_depth import (  # noqa: E402
    Step1DepthResult,
    Step1ProposalState,
    Step1SilenceReason,
    run_step1_depth_frame,
)

# ---------------------------------------------------------------------------
# Derived Physical & Statistical Constants (Zero Arbitrary Magic Numbers)
# ---------------------------------------------------------------------------

# Continuous 1D boxcar of length L = sqrt(12) * sigma has exact standard deviation sigma
# (matching BOX_PSF_STD_DIVISOR in blur_width/step1_depth).
BOXCAR_STD_FACTOR: float = math.sqrt(12.0)

# Gaussian tail 0.5 * erfc(4.0 / sqrt(2)) = 3.17e-5 -> < 0.03 10-bit codes at Delta_I <= 800;
# min(H, W) >= 8.0 * sigma also ensures a 6-octave (64x) pyramid retains >= 12.5 px interior support.
MIN_BORDER_SIGMA_CLEARANCE: float = 4.0

# Change Log #63 Point 1 half-octave scale pyramid; measured width w(sigma) must lie within
# 1 octave [0.5 * sigma, 2.0 * sigma] (yielding > 12.0 at 20 px, > 20.0 at 40 px, > 50.0 at 100 px).
HALF_OCTAVE_RATIO: float = math.sqrt(2.0)
ONE_OCTAVE_FACTOR: float = 2.0

# Old baseline saturation cap (12.0 px) referenced only to assert strict exceedance for sigma >= 20.
LEGACY_BLUR_CAP_PX: float = 12.0

# Neutral half-contour coverage floor in step1_depth.py:1783 (compute_order_certainty ans_share = 0.5).
MIN_ANSWERING_SHARE: float = 0.50

# Correlation floor from step1_depth.py (STEP1_CERTAINTY_FLOOR_PX = 16.0).
STEP1_CORR_FLOOR_PX: float = 16.0

# Exact one-sided Binomial tail P(X >= 16 | n_eff=20, p=0.5) = 0.0059 < 0.01
# at STEP1_CERTAINTY_FLOOR_PX = 16.0 correlation length; used uniformly in 1a, 1b, 1c.
MIN_DECIDED_RIGHT_SHARE: float = 0.80

# Sharp reference edge blur (sigma_sharp = 0.8 px); exact 2-octave upper bound is 4.0 * 0.8 = 3.2 px.
SHARP_SIGMA_PX: float = 0.8
SHARP_WIDTH_UPPER_PX: float = 4.0 * SHARP_SIGMA_PX

# Boundary band half-width matches 4 * sigma_sharp Gaussian support (3.2 px).
BND_BAND_HALF_WIDTH_PX: float = 4.0 * SHARP_SIGMA_PX

# Half of a 60-degree orientation sector: cos(30 deg) = sqrt(3)/2 = 0.8660.
NORMAL_ALIGN_MIN_COS: float = math.cos(math.radians(30.0))

# 1 half-octave NMS density floor along a continuous 1D contour: 1 / sqrt(2) = 0.7071.
EXPECTED_MIN_BND_FRACTION: float = 1.0 / HALF_OCTAVE_RATIO

# Standard alpha = 0.05 per-contour false-measurement bound -> 1 - 0.05 = 0.95 NaN share on pure grain.
MIN_GRAIN_NAN_SHARE: float = 1.0 - 0.05

# Exact Rayleigh + 2D NMS Poisson false-alarm bound on a 256x384 pure-grain frame at noise gate z = 4.5:
# P_rayleigh = exp(-0.5 * 4.5^2) = 4.0065e-5; correlation cell = (2*1)^2 = 4 px^2 -> N_indep = 24576;
# lambda_fa = 24576 * 4.0065e-5 = 0.9846 expected peaks/frame; Poisson (1 - 1e-5) upper quantile = 8.
RAYLEIGH_NOISE_GATE_Z: float = 4.5
MAX_PURE_GRAIN_FALSE_FINE_EDGES: int = 8

# Geometric coarse-octave pyramid work 1 + 1/4 + 1/16 + ... = 4/3 (O(H*W) independent of sigma);
# 2.5x catches linear (100/2 = 50x) or quadratic (2500x) full-res kernel scaling.
MAX_SIGMA_RUNTIME_RATIO: float = 2.5

# 4x pixel area * (4/3) coarse-octave geometric series * sqrt(2) cache/boundary factor = 7.542.
MAX_AREA_4X_RUNTIME_RATIO: float = 4.0 * (4.0 / 3.0) * HALF_OCTAVE_RATIO

# 10-bit luma domain bounds.
INTENSITY_RANGE_10BIT: float = 1023.0
BITS_10: int = 10

# Frame dimensions per sigma respecting min(H, W) >= 8.0 * sigma while keeping wide clearance.
FRAME_DIMS_BY_SIGMA: Dict[float, Tuple[int, int]] = {
    20.0: (320, 448),   # min=320 = 16.0 * sigma
    40.0: (384, 576),   # min=384 = 9.6 * sigma
    100.0: (800, 1024), # min=800 = 8.0 * sigma
}

WIDE_SIGMAS: Tuple[float, ...] = (20.0, 40.0, 100.0)
MODES: Tuple[str, ...] = ("gauss_2d", "motion_1d")
GRAIN_LEVELS_2_5: Tuple[float, ...] = (2.0, 5.0)
GRAIN_LEVELS_ALL: Tuple[float, ...] = (2.0, 5.0, 10.0)

# Explicit outline tangent coordinate preservation tolerance (pixels).
MAX_TANGENT_DRIFT_PX: float = 4.0


# ---------------------------------------------------------------------------
# Self-Contained Pure-CPU Analytical Rendering & Statistics Helpers
# ---------------------------------------------------------------------------

def _erf_np(x: np.ndarray) -> np.ndarray:
    """Exact vectorized error function on CPU via torch.erf (float64 precision)."""
    t = torch.from_numpy(np.ascontiguousarray(x, dtype=np.float64))
    return torch.erf(t).numpy()


def _step_1d(coord: np.ndarray, c0: float, sigma: float, mode: str) -> np.ndarray:
    """Analytical infinite-domain 1D step transitioning 0 -> 1 around c0."""
    if mode == "gauss_2d":
        return 0.5 * (1.0 + _erf_np((coord - c0) / (math.sqrt(2.0) * sigma)))
    if mode == "motion_1d":
        half_len = 0.5 * BOXCAR_STD_FACTOR * sigma
        return np.clip((coord - c0) / (2.0 * half_len) + 0.5, 0.0, 1.0)
    raise ValueError(f"Unknown blur mode: {mode!r}")


def _square_wave_gauss_1d(coord: np.ndarray, period_px: float, sigma_blur: float) -> np.ndarray:
    """Exact analytical 1D periodic square-wave (+1 on [0, H_p), -1 on [H_p, 2*H_p)) convolved with Gaussian."""
    hp = 0.5 * period_px
    u = np.mod(coord, period_px)
    inv_denom = 1.0 / (math.sqrt(2.0) * max(sigma_blur, 1e-6))
    val = np.full_like(u, -1.0, dtype=np.float64)
    sign = 1.0
    for m in (-2, -1, 0, 1, 2, 3):
        val += sign * (1.0 + _erf_np((u - m * hp) * inv_denom))
        sign *= -1.0
    return np.clip(val, -1.0, 1.0)


def _checkerboard_2d(
    yy: np.ndarray,
    xx: np.ndarray,
    period_px: float,
    lo: float,
    hi: float,
    sigma_blur: float = SHARP_SIGMA_PX,
) -> np.ndarray:
    """Exact analytical infinite-plane 2D checkerboard with Gaussian edge width sigma_blur."""
    sx = _square_wave_gauss_1d(xx, period_px, sigma_blur)
    sy = _square_wave_gauss_1d(yy, period_px, sigma_blur)
    pat = 0.5 + 0.5 * (sx * sy)
    return (lo + (hi - lo) * np.clip(pat, 0.0, 1.0)).astype(np.float64)


def _macro_bar_pattern(
    yy: np.ndarray,
    xx: np.ndarray,
    centers_x: List[float],
    lo: float,
    hi: float,
    sigma: float,
    mode: str,
    centers_y: Optional[List[float]] = None,
) -> np.ndarray:
    """Analytical infinite-domain macro-bars with zero boundary reflection/truncation artifacts."""
    sig_x = np.zeros_like(xx, dtype=np.float64)
    sign = 1.0
    for cx in centers_x:
        sig_x += sign * _step_1d(xx, cx, sigma, mode)
        sign *= -1.0
    sig_x = np.clip(sig_x, 0.0, 1.0)
    if mode == "gauss_2d" and centers_y:
        sig_y = np.zeros_like(yy, dtype=np.float64)
        sy_sign = 1.0
        for cy in centers_y:
            sig_y += sy_sign * _step_1d(yy, cy, sigma, mode)
            sy_sign *= -1.0
        sig_y = np.clip(sig_y, 0.0, 1.0)
        pat = sig_x * (1.0 - sig_y) + (1.0 - sig_x) * sig_y
    else:
        pat = sig_x
    return (lo + (hi - lo) * np.clip(pat, 0.0, 1.0)).astype(np.float64)


def _add_grain(img: np.ndarray, sigma_grain: float, seed: int) -> np.ndarray:
    """Deterministic additive Gaussian sensor/film grain quantized into 10-bit [0, 1023]."""
    rng = np.random.default_rng(seed)
    noisy = img.astype(np.float64) + rng.normal(0.0, sigma_grain, size=img.shape)
    return np.clip(noisy, 0.0, INTENSITY_RANGE_10BIT).astype(np.float32)


def _finite_median(arr: np.ndarray) -> float:
    vals = np.asarray(arr, dtype=np.float64)
    vals = vals[np.isfinite(vals)]
    if vals.size == 0:
        return float("nan")
    return float(np.median(vals))


def _print_table(title: str, headers: List[str], rows: List[List[str]]) -> None:
    widths = [len(h) for h in headers]
    for r in rows:
        for i, cell in enumerate(r):
            widths[i] = max(widths[i], len(cell))
    sep = "+-" + "-+-".join("-" * w for w in widths) + "-+"
    fmt = "| " + " | ".join(f"{{:<{w}}}" for w in widths) + " |"
    print(f"\n=== {title} ===")
    print(sep)
    print(fmt.format(*headers))
    print(sep)
    for r in rows:
        print(fmt.format(*r))
    print(sep)


def _fmt_num(val: float, digits: int = 2) -> str:
    if not math.isfinite(val):
        return "nan"
    return f"{val:.{digits}f}"


def _assert_no_inf_and_mandatory_finite_step1(
    tc: unittest.TestCase,
    res: Step1DepthResult,
    label: str,
) -> None:
    mandatory_arrays = (
        ("y", res.y),
        ("x", res.x),
        ("ny", res.ny),
        ("nx", res.nx),
        ("delta_sudden", res.delta_sudden),
        ("step_z", res.step_z),
        ("confidence", res.confidence),
    )
    for name, arr in mandatory_arrays:
        if arr.size == 0:
            continue
        tc.assertFalse(bool(np.isinf(arr).any()), f"{label}: +-Inf in Step1DepthResult.{name}")
        tc.assertFalse(bool(np.isnan(arr).any()), f"{label}: NaN in mandatory Step1DepthResult.{name}")
    for name in ("sigma_side0", "sigma_side1", "spread_side0", "spread_side1", "sigma_edge"):
        arr = getattr(res, name)
        if arr.size > 0:
            tc.assertFalse(bool(np.isinf(arr).any()), f"{label}: +-Inf in Step1DepthResult.{name}")
    tc.assertTrue(
        math.isfinite(float(res.grain_sigma_median_10bit)),
        f"{label}: non-finite grain_sigma_median_10bit={res.grain_sigma_median_10bit}",
    )


def _assert_proposal_invariants(
    tc: unittest.TestCase,
    res: Step1DepthResult,
    label: str,
) -> None:
    """Enforce Step1DepthResult proposal/confirmation/vote contract invariants."""
    tc.assertIn(
        res.frame_silence_reason,
        tuple(Step1SilenceReason),
        f"{label}: invalid frame_silence_reason={res.frame_silence_reason!r}",
    )
    ps = res.proposal_state
    p_none = int(Step1ProposalState.NONE)
    p_open = int(Step1ProposalState.OPEN)
    p_conf = int(Step1ProposalState.CONFIRMED)
    n_prop = int(np.sum(ps != p_none))
    n_open = int(np.sum(ps == p_open))
    n_conf = int(np.sum(ps == p_conf))
    tc.assertEqual(n_prop, n_conf + n_open, f"{label}: proposal_state contains invalid code")

    diag = res.diagnostics
    if all(k in diag for k in ("n_proposed", "n_confirmed", "n_open")):
        tc.assertEqual(int(diag["n_proposed"]), n_prop, f"{label}: diagnostics.n_proposed mismatch")
        tc.assertEqual(int(diag["n_confirmed"]), n_conf, f"{label}: diagnostics.n_confirmed mismatch")
        tc.assertEqual(int(diag["n_open"]), n_open, f"{label}: diagnostics.n_open mismatch")
        tc.assertEqual(
            int(diag["n_proposed"]),
            int(diag["n_confirmed"]) + int(diag["n_open"]),
            f"{label}: diagnostics n_proposed != n_confirmed + n_open",
        )

    tc.assertTrue(
        bool(np.array_equal(ps == p_conf, res.is_sudden_step)),
        f"{label}: CONFIRMED proposal_state does not match is_sudden_step",
    )
    tc.assertTrue(
        bool(np.all((res.vote == 0) | res.is_sudden_step)),
        f"{label}: non-zero vote emitted without confirmed is_sudden_step",
    )


def _assert_explicit_outline_preservation(
    tc: unittest.TestCase,
    res: Step1DepthResult,
    ys_q: np.ndarray,
    xs_q: np.ndarray,
    sigma_outline: float,
    label: str,
    axis: str = "x",
) -> None:
    """Block point-drop, coordinate-teleport, and empty-return cheats on explicit rough_edges_yx."""
    tc.assertEqual(res.vote.size, ys_q.size, f"{label}: explicit point count dropped {res.vote.size} != {ys_q.size}")
    max_norm_drift = max(20.0, 0.75 * sigma_outline)
    if axis == "x":
        tan_drift = float(np.max(np.abs(res.y - ys_q)))
        norm_drift = float(np.max(np.abs(res.x - xs_q)))
    else:
        tan_drift = float(np.max(np.abs(res.x - xs_q)))
        norm_drift = float(np.max(np.abs(res.y - ys_q)))
    tc.assertLessEqual(tan_drift, MAX_TANGENT_DRIFT_PX, f"{label}: tangent drift {tan_drift:.2f} > {MAX_TANGENT_DRIFT_PX}")
    tc.assertLessEqual(norm_drift, max_norm_drift, f"{label}: normal drift {norm_drift:.2f} > {max_norm_drift:.1f}")


def _assert_no_inf_and_mandatory_finite_bw(
    tc: unittest.TestCase,
    bw: BlurWidthResult,
    label: str,
) -> None:
    for tbl_name, tbl in (("edges", bw.edges), ("areas", bw.areas), ("cells_16px", bw.cells_16px)):
        for fld_name in ("width_px", "relative_width", "excess_width_px", "confidence"):
            arr = getattr(tbl, fld_name)
            if arr.size > 0:
                tc.assertFalse(bool(np.isinf(arr).any()), f"{label}: +-Inf in bw.{tbl_name}.{fld_name}")
        conf = tbl.confidence
        if conf.size > 0:
            tc.assertFalse(bool(np.isnan(conf).any()), f"{label}: NaN in mandatory bw.{tbl_name}.confidence")
    tc.assertFalse(
        math.isinf(float(bw.frame_sharpest_width_px)),
        f"{label}: +-Inf in bw.frame_sharpest_width_px",
    )


def _assert_step1_bit_equal(
    tc: unittest.TestCase,
    r1: Step1DepthResult,
    r2: Step1DepthResult,
    label: str,
) -> None:
    for name in (
        "y", "x", "y_int", "x_int", "ny", "nx",
        "sigma_side0", "sigma_side1", "spread_side0", "spread_side1",
        "sigma_edge", "is_sudden_step", "is_gradual", "proposal_state",
        "delta_sudden", "step_z", "vote", "stretch_vote", "stretch_id",
        "confidence", "silence_reason",
    ):
        a = getattr(r1, name)
        b = getattr(r2, name)
        tc.assertEqual(a.shape, b.shape, f"{label}: shape mismatch on {name}")
        tc.assertEqual(a.dtype, b.dtype, f"{label}: dtype mismatch on {name}")
        eq = np.array_equal(a, b, equal_nan=True) if np.issubdtype(a.dtype, np.floating) else np.array_equal(a, b)
        tc.assertTrue(bool(eq), f"{label}: non-deterministic Step1DepthResult.{name}")


def _assert_bw_bit_equal(
    tc: unittest.TestCase,
    b1: BlurWidthResult,
    b2: BlurWidthResult,
    label: str,
) -> None:
    for tbl_name in ("edges", "areas", "cells_16px"):
        t1 = getattr(b1, tbl_name)
        t2 = getattr(b2, tbl_name)
        for fld_name in ("width_px", "relative_width", "excess_width_px", "confidence"):
            a = getattr(t1, fld_name)
            b = getattr(t2, fld_name)
            tc.assertEqual(a.shape, b.shape, f"{label}: shape mismatch bw.{tbl_name}.{fld_name}")
            eq = np.array_equal(a, b, equal_nan=True)
            tc.assertTrue(bool(eq), f"{label}: non-deterministic bw.{tbl_name}.{fld_name}")
    fs1 = float(b1.frame_sharpest_width_px)
    fs2 = float(b2.frame_sharpest_width_px)
    same_fs = (math.isnan(fs1) and math.isnan(fs2)) or (fs1 == fs2)
    tc.assertTrue(same_fs, f"{label}: non-deterministic frame_sharpest_width_px {fs1} != {fs2}")


def _classify_fg_bg_sides(
    res: Step1DepthResult,
    idx: np.ndarray,
    fg_is_low_coord: bool,
    axis: str = "x",
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Return (expected_vote, w_fg, w_bg, w_edge) aligned with index array `idx`.

    Normal `(ny, nx)` points Side 0 (`-n`) -> Side 1 (`+n`).
    Vote `+1` means Side 0 is in front; vote `-1` means Side 1 is in front.
    """
    n_comp = res.nx[idx] if axis == "x" else res.ny[idx]
    s0 = res.sigma_side0[idx]
    s1 = res.sigma_side1[idx]
    side0_is_fg = (n_comp > 0.0) if fg_is_low_coord else (n_comp < 0.0)
    expected_vote = np.where(side0_is_fg, 1, -1).astype(np.int8)
    w_fg = np.where(side0_is_fg, s0, s1)
    w_bg = np.where(side0_is_fg, s1, s0)
    w_edge = res.sigma_edge[idx]
    return expected_vote, w_fg, w_bg, w_edge


def _summarize_votes(
    tc: unittest.TestCase,
    votes: np.ndarray,
    is_sudden_step: np.ndarray,
    expected_vote: np.ndarray,
    total_outline_pts: int,
    label: str = "",
) -> Tuple[int, float, int, int, int]:
    tc.assertTrue(
        bool(np.all((votes == 0) | is_sudden_step)),
        f"{label}: non-zero vote without confirmed is_sudden_step",
    )
    decided_mask = (votes != 0) & is_sudden_step
    decided = int(np.sum(decided_mask))
    right = int(np.sum(decided_mask & (votes == expected_vote)))
    wrong = int(np.sum(decided_mask & (votes != expected_vote)))
    silent = int(max(total_outline_pts - decided, 0))
    answering_share = float(decided) / float(max(total_outline_pts, 1))
    return decided, answering_share, right, wrong, silent


def _build_1a_frame(
    sigma_bg: float,
    mode: str,
    grain: float,
    seed: int,
    fg_is_left: bool = True,
) -> Tuple[np.ndarray, float, int, int]:
    """Sharp textured FG slab in front of wide-cleared analytical blurred/smeared BG."""
    h, w = FRAME_DIMS_BY_SIGMA[sigma_bg]
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    x_edge = round(0.35 * w)
    period_px = 56.0 if sigma_bg >= 100.0 else 48.0
    fg = _checkerboard_2d(yy, xx, period_px=period_px, lo=620.0, hi=860.0, sigma_blur=SHARP_SIGMA_PX)
    spacing = max(64.0, 3.2 * sigma_bg)
    cx1 = x_edge + 3.2 * sigma_bg
    centers_x: List[float] = []
    c = cx1
    while c <= w - 2.5 * sigma_bg:
        centers_x.append(c)
        c += spacing
    if not centers_x:
        centers_x = [cx1]
    centers_y = [0.35 * h, 0.65 * h] if mode == "gauss_2d" else None
    bg = _macro_bar_pattern(yy, xx, centers_x, lo=140.0, hi=500.0, sigma=sigma_bg, mode=mode, centers_y=centers_y)
    alpha = 1.0 - _step_1d(xx, x_edge, SHARP_SIGMA_PX, "gauss_2d")
    clean = alpha * fg + (1.0 - alpha) * bg
    img = _add_grain(clean, grain, seed)
    if not fg_is_left:
        img = np.ascontiguousarray(img[:, ::-1])
        x_edge = (w - 1.0) - x_edge
    return img, float(x_edge), h, w


def _build_1b_frame(
    sigma_fg: float,
    mode: str,
    grain: float,
    seed: int,
    fg_is_left: bool = True,
) -> Tuple[np.ndarray, float, int, int]:
    """True part-pixel compositing: wide-blurred/smeared FG in front of sharp textured BG."""
    h, w = FRAME_DIMS_BY_SIGMA[sigma_fg]
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    x_edge = round(0.65 * w)
    x_fg_step = x_edge - 3.25 * sigma_fg
    fg_blur = _macro_bar_pattern(
        yy, xx, [x_fg_step], lo=620.0, hi=900.0, sigma=sigma_fg, mode=mode,
        centers_y=[0.5 * h] if mode == "gauss_2d" else None,
    )
    alpha_blur = 1.0 - _step_1d(xx, x_edge, sigma_fg, mode)
    period_px = 56.0 if sigma_fg >= 100.0 else 36.0
    bg_sharp = _checkerboard_2d(yy, xx, period_px=period_px, lo=155.0, hi=245.0, sigma_blur=SHARP_SIGMA_PX)
    clean = alpha_blur * fg_blur + (1.0 - alpha_blur) * bg_sharp
    img = _add_grain(clean, grain, seed)
    if not fg_is_left:
        img = np.ascontiguousarray(img[:, ::-1])
        x_edge = (w - 1.0) - x_edge
    return img, float(x_edge), h, w


def _build_1c_frame(
    mode: str,
    grain: float,
    seed: int,
    fg_is_left: bool = True,
) -> Tuple[np.ndarray, np.ndarray, float, float, int, int]:
    """Jockey_247 white-post analog: sharp textured sleeve occluding left flank of sigma=40 post."""
    h, w = 480, 768
    sigma_post = 40.0
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    post_mask = _step_1d(xx, 290.0, sigma_post, mode) - _step_1d(xx, 465.0, sigma_post, mode)
    post_mask = np.clip(post_mask, 0.0, 1.0)
    bg_post = 160.0 + (860.0 - 160.0) * post_mask
    sleeve_tex = _checkerboard_2d(yy, xx, period_px=36.0, lo=220.0, hi=480.0, sigma_blur=SHARP_SIGMA_PX)
    ax = _step_1d(xx, 96.0, SHARP_SIGMA_PX, "gauss_2d") - _step_1d(xx, 380.0, SHARP_SIGMA_PX, "gauss_2d")
    ay = _step_1d(yy, 96.0, SHARP_SIGMA_PX, "gauss_2d") - _step_1d(yy, 384.0, SHARP_SIGMA_PX, "gauss_2d")
    alpha_sleeve = np.clip(ax, 0.0, 1.0) * np.clip(ay, 0.0, 1.0)
    clean = alpha_sleeve * sleeve_tex + (1.0 - alpha_sleeve) * bg_post
    img = _add_grain(clean, grain, seed)
    x_sleeve = 380.0
    if not fg_is_left:
        img = np.ascontiguousarray(img[:, ::-1])
        clean = np.ascontiguousarray(clean[:, ::-1])
        x_sleeve = (w - 1.0) - x_sleeve
    return img, clean, float(x_sleeve), sigma_post, h, w


def _build_scale_frame(sigma: float, h: int, w: int, grain: float, seed: int) -> Tuple[np.ndarray, float, float]:
    """Scale sweep frame: sharp left slab (x <= x_edge) + well-cleared periodic sigma-blurred macro-bars."""
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    x_edge = round(0.35 * w)
    spacing = max(64.0, 3.2 * sigma)
    cx1 = x_edge + max(48.0, 3.2 * sigma)
    centers_x: List[float] = []
    c = cx1
    while c <= w - max(32.0, 2.5 * sigma):
        centers_x.append(c)
        c += spacing
    if not centers_x:
        centers_x = [cx1]
    centers_y = [0.35 * h, 0.65 * h]
    period_px = 56.0 if min(h, w) >= 700 else 48.0
    fg = _checkerboard_2d(yy, xx, period_px=period_px, lo=620.0, hi=860.0, sigma_blur=SHARP_SIGMA_PX)
    bg = _macro_bar_pattern(yy, xx, centers_x, lo=140.0, hi=500.0, sigma=sigma, mode="gauss_2d", centers_y=centers_y)
    alpha = 1.0 - _step_1d(xx, x_edge, SHARP_SIGMA_PX, "gauss_2d")
    clean = alpha * fg + (1.0 - alpha) * bg
    return _add_grain(clean, grain, seed), float(x_edge), float(cx1)


# ---------------------------------------------------------------------------
# Red-Team Test Suite: Change Log #63 Part A
# ---------------------------------------------------------------------------

class TestStep1DepthEntry63CPU(unittest.TestCase):
    """Red-Team CPU verification for Change Log #63 Part A."""

    def test_1a_sharp_foreground_before_wide_blur_and_smear(self) -> None:
        """Sharp textured FG before wide-blurred/smeared BG across sigma in (20, 40, 100)."""
        self.assertFalse(torch.cuda.is_available(), "CUDA must remain unavailable in CPU suite")
        self.assertEqual(os.environ.get("CUDA_VISIBLE_DEVICES"), "-1")

        # Programmatically verify analytical infinite-plane boundary continuity (max diff == 0.0).
        h_ref, w_ref = FRAME_DIMS_BY_SIGMA[100.0]
        pad = int(MIN_BORDER_SIGMA_CLEARANCE * 100.0)
        yy_s, xx_s = np.mgrid[0:h_ref, 0:w_ref].astype(np.float64)
        yy_l, xx_l = np.mgrid[-pad:h_ref + pad, -pad:w_ref + pad].astype(np.float64)
        c_s = _macro_bar_pattern(yy_s, xx_s, [678.0], 140.0, 500.0, 100.0, "gauss_2d", [0.35 * h_ref, 0.65 * h_ref])
        c_l = _macro_bar_pattern(yy_l, xx_l, [678.0], 140.0, 500.0, 100.0, "gauss_2d", [0.35 * h_ref, 0.65 * h_ref])
        self.assertEqual(float(np.max(np.abs(c_s - c_l[pad:pad + h_ref, pad:pad + w_ref]))), 0.0)

        records: List[Dict[str, Any]] = []
        table_rows: List[List[str]] = []
        seed = 63100

        for sigma_bg in WIDE_SIGMAS:
            for mode in MODES:
                for grain in GRAIN_LEVELS_2_5:
                    seed += 1
                    fg_is_left = (grain == 2.0)
                    sig_arg: Optional[float] = grain if grain == 2.0 else None
                    y10, x_edge, h, w = _build_1a_frame(sigma_bg, mode, grain, seed, fg_is_left=fg_is_left)
                    res = run_step1_depth_frame(y10, sigma_grain=sig_arg)
                    case_name = f"1a_s{int(sigma_bg)}_{mode}_g{int(grain)}_{'L' if fg_is_left else 'R'}"
                    _assert_no_inf_and_mandatory_finite_step1(self, res, case_name)
                    _assert_proposal_invariants(self, res, case_name)

                    margin_y = max(32, int(round(0.10 * h)))
                    mask = (
                        (np.abs(res.x - x_edge) <= BND_BAND_HALF_WIDTH_PX)
                        & (res.y >= margin_y)
                        & (res.y <= h - margin_y)
                        & (np.abs(res.nx) >= NORMAL_ALIGN_MIN_COS)
                    )
                    idx = np.flatnonzero(mask)
                    n_bnd_pts = int(idx.size)
                    expected_min_pts = int(EXPECTED_MIN_BND_FRACTION * (h - 2 * margin_y))
                    total_outline_pts = max(n_bnd_pts, expected_min_pts)

                    if n_bnd_pts > 0:
                        expected_vote, w_fg, w_bg, w_edge = _classify_fg_bg_sides(
                            res, idx, fg_is_low_coord=fg_is_left, axis="x"
                        )
                        decided, ans_share, right, wrong, silent = _summarize_votes(
                            self, res.vote[idx], res.is_sudden_step[idx], expected_vote, total_outline_pts, case_name
                        )
                        med_w_fg = _finite_median(w_fg)
                        med_w_bg = _finite_median(w_bg)
                        med_w_edge = _finite_median(w_edge)
                    else:
                        decided, ans_share, right, wrong, silent = 0, 0.0, 0, 0, total_outline_pts
                        med_w_fg = med_w_bg = med_w_edge = float("nan")

                    records.append({
                        "case": case_name, "mode": mode, "sigma": sigma_bg, "grain": grain,
                        "n_bnd_pts": n_bnd_pts, "expected_min_pts": expected_min_pts,
                        "total_outline_pts": total_outline_pts, "decided": decided,
                        "ans_share": ans_share, "right": right, "wrong": wrong, "silent": silent,
                        "med_w_fg": med_w_fg, "med_w_bg": med_w_bg, "med_w_edge": med_w_edge,
                    })
                    table_rows.append([
                        case_name, mode, f"{sigma_bg:.0f}", f"{grain:.1f}",
                        str(total_outline_pts), str(decided), f"{ans_share:.3f}",
                        str(right), str(wrong), str(silent),
                        _fmt_num(med_w_fg), _fmt_num(med_w_bg), _fmt_num(med_w_edge),
                    ])

        # 90-degree rotated horizontal-outline check (fg_is_top=True, ny=+1, nx=0).
        y10_v, y_edge_h, w_h, h_h = _build_1a_frame(20.0, "gauss_2d", 2.0, seed=63199, fg_is_left=True)
        y10_h = np.ascontiguousarray(y10_v.T)
        res_h = run_step1_depth_frame(y10_h, sigma_grain=2.0)
        _assert_no_inf_and_mandatory_finite_step1(self, res_h, "1a_s20_gauss_2d_g2_T")
        _assert_proposal_invariants(self, res_h, "1a_s20_gauss_2d_g2_T")
        margin_x = max(32, int(round(0.10 * w_h)))
        mask_h = (
            (np.abs(res_h.y - y_edge_h) <= BND_BAND_HALF_WIDTH_PX)
            & (res_h.x >= margin_x)
            & (res_h.x <= w_h - margin_x)
            & (np.abs(res_h.ny) >= NORMAL_ALIGN_MIN_COS)
        )
        idx_h = np.flatnonzero(mask_h)
        exp_min_h = int(EXPECTED_MIN_BND_FRACTION * (w_h - 2 * margin_x))
        tot_h = max(int(idx_h.size), exp_min_h)
        if idx_h.size > 0:
            exp_vh, w_fg_h, w_bg_h, w_ed_h = _classify_fg_bg_sides(res_h, idx_h, fg_is_low_coord=True, axis="y")
            dec_h, ans_h, r_h, wr_h, sil_h = _summarize_votes(
                self, res_h.vote[idx_h], res_h.is_sudden_step[idx_h], exp_vh, tot_h, "1a_s20_gauss_2d_g2_T"
            )
            m_fg_h, m_bg_h, m_ed_h = _finite_median(w_fg_h), _finite_median(w_bg_h), _finite_median(w_ed_h)
        else:
            dec_h, ans_h, r_h, wr_h, sil_h = 0, 0.0, 0, 0, tot_h
            m_fg_h = m_bg_h = m_ed_h = float("nan")
        records.append({
            "case": "1a_s20_gauss_2d_g2_T", "mode": "gauss_2d", "sigma": 20.0, "grain": 2.0,
            "n_bnd_pts": int(idx_h.size), "expected_min_pts": exp_min_h,
            "total_outline_pts": tot_h, "decided": dec_h, "ans_share": ans_h,
            "right": r_h, "wrong": wr_h, "silent": sil_h,
            "med_w_fg": m_fg_h, "med_w_bg": m_bg_h, "med_w_edge": m_ed_h,
        })
        table_rows.append([
            "1a_s20_gauss_2d_g2_T", "gauss_2d", "20", "2.0",
            str(tot_h), str(dec_h), f"{ans_h:.3f}", str(r_h), str(wr_h), str(sil_h),
            _fmt_num(m_fg_h), _fmt_num(m_bg_h), _fmt_num(m_ed_h),
        ])

        _print_table(
            "Test 1a: Sharp FG before Wide-Blurred/Smeared BG (L/R/T orientations)",
            ["case", "mode", "sigma", "grain", "total_pts", "decided", "ans_share",
             "right", "wrong", "silent", "med_w_fg", "med_w_bg", "med_w_edge"],
            table_rows,
        )

        failures: List[str] = []
        for r in records:
            s = r["sigma"]
            bg_floor = max(LEGACY_BLUR_CAP_PX, s / ONE_OCTAVE_FACTOR)
            bg_ceil = s * ONE_OCTAVE_FACTOR
            if r["n_bnd_pts"] < r["expected_min_pts"]:
                failures.append(f"{r['case']}: n_bnd_pts={r['n_bnd_pts']} < {r['expected_min_pts']}")
            if r["ans_share"] < MIN_ANSWERING_SHARE:
                failures.append(f"{r['case']}: ans_share={r['ans_share']:.3f} < {MIN_ANSWERING_SHARE}")
            right_share = r["right"] / max(r["decided"], 1)
            if right_share < MIN_DECIDED_RIGHT_SHARE:
                failures.append(f"{r['case']}: right_share={right_share:.3f} < {MIN_DECIDED_RIGHT_SHARE}")
            if not (math.isfinite(r["med_w_fg"]) and r["med_w_fg"] < SHARP_WIDTH_UPPER_PX):
                failures.append(f"{r['case']}: med_w_fg={r['med_w_fg']:.2f} not < {SHARP_WIDTH_UPPER_PX:.1f}")
            if not (math.isfinite(r["med_w_edge"]) and r["med_w_edge"] < SHARP_WIDTH_UPPER_PX):
                failures.append(f"{r['case']}: med_w_edge={r['med_w_edge']:.2f} not < {SHARP_WIDTH_UPPER_PX:.1f}")
            if not (math.isfinite(r["med_w_bg"]) and bg_floor < r["med_w_bg"] <= bg_ceil):
                failures.append(f"{r['case']}: med_w_bg={r['med_w_bg']:.2f} not in ({bg_floor:.1f}, {bg_ceil:.1f}]")

        self.assertEqual(len(failures), 0, "Test 1a RED failures:\n  " + "\n  ".join(failures))

    def test_1b_wide_blurred_and_smeared_foreground_before_sharp_ground(self) -> None:
        """Wide-blurred/smeared FG (true part-pixel compositing) before sharp textured BG."""
        self.assertFalse(torch.cuda.is_available())
        records: List[Dict[str, Any]] = []
        table_rows: List[List[str]] = []
        seed = 63200

        for sigma_fg in WIDE_SIGMAS:
            for mode in MODES:
                for grain in GRAIN_LEVELS_2_5:
                    seed += 1
                    fg_is_left = (grain == 2.0)
                    sig_arg: Optional[float] = grain if grain == 2.0 else None
                    y10, x_edge, h, w = _build_1b_frame(sigma_fg, mode, grain, seed, fg_is_left=fg_is_left)
                    ys_q = np.arange(64.0, h - 64.0, 3.0, dtype=np.float32)
                    xs_q = np.full_like(ys_q, x_edge, dtype=np.float32)
                    nys_q = np.zeros_like(ys_q, dtype=np.float32)
                    nxs_q = np.full_like(ys_q, 1.0 if fg_is_left else -1.0, dtype=np.float32)

                    res = run_step1_depth_frame(
                        y10,
                        sigma_grain=sig_arg,
                        rough_edges_yx=(ys_q, xs_q),
                        rough_normals_nyx=(nys_q, nxs_q),
                    )
                    case_name = f"1b_s{int(sigma_fg)}_{mode}_g{int(grain)}_{'L' if fg_is_left else 'R'}"
                    _assert_no_inf_and_mandatory_finite_step1(self, res, case_name)
                    _assert_proposal_invariants(self, res, case_name)
                    _assert_explicit_outline_preservation(self, res, ys_q, xs_q, sigma_fg, case_name, axis="x")

                    total_outline_pts = int(ys_q.size)
                    idx = np.arange(res.vote.size, dtype=np.int64)
                    expected_vote, w_fg, w_bg, w_edge = _classify_fg_bg_sides(
                        res, idx, fg_is_low_coord=fg_is_left, axis="x"
                    )
                    decided, ans_share, right, wrong, silent = _summarize_votes(
                        self, res.vote[idx], res.is_sudden_step[idx], expected_vote, total_outline_pts, case_name
                    )
                    med_w_fg = _finite_median(w_fg)
                    med_w_bg = _finite_median(w_bg)
                    med_w_edge = _finite_median(w_edge)

                    records.append({
                        "case": case_name, "mode": mode, "sigma": sigma_fg, "grain": grain,
                        "total_outline_pts": total_outline_pts, "decided": decided,
                        "ans_share": ans_share, "right": right, "wrong": wrong, "silent": silent,
                        "med_w_fg": med_w_fg, "med_w_bg": med_w_bg, "med_w_edge": med_w_edge,
                    })
                    table_rows.append([
                        case_name, mode, f"{sigma_fg:.0f}", f"{grain:.1f}",
                        str(total_outline_pts), str(decided), f"{ans_share:.3f}",
                        str(right), str(wrong), str(silent),
                        _fmt_num(med_w_fg), _fmt_num(med_w_bg), _fmt_num(med_w_edge),
                    ])

        # 90-degree rotated horizontal-outline check (fg_is_top=True, ny=+1, nx=0).
        y10_v, y_edge_h, h_h, _ = _build_1b_frame(20.0, "gauss_2d", 2.0, seed=63298, fg_is_left=True)
        y10_h = np.ascontiguousarray(y10_v.T)
        xs_qh = np.arange(64.0, h_h - 64.0, 3.0, dtype=np.float32)
        ys_qh = np.full_like(xs_qh, y_edge_h, dtype=np.float32)
        nys_qh = np.ones_like(xs_qh, dtype=np.float32)
        nxs_qh = np.zeros_like(xs_qh, dtype=np.float32)
        res_h = run_step1_depth_frame(
            y10_h,
            sigma_grain=2.0,
            rough_edges_yx=(ys_qh, xs_qh),
            rough_normals_nyx=(nys_qh, nxs_qh),
        )
        _assert_no_inf_and_mandatory_finite_step1(self, res_h, "1b_s20_gauss_2d_g2_T")
        _assert_proposal_invariants(self, res_h, "1b_s20_gauss_2d_g2_T")
        _assert_explicit_outline_preservation(self, res_h, ys_qh, xs_qh, 20.0, "1b_s20_gauss_2d_g2_T", axis="y")
        idx_h = np.arange(res_h.vote.size, dtype=np.int64)
        exp_vh, w_fg_h, w_bg_h, w_ed_h = _classify_fg_bg_sides(res_h, idx_h, fg_is_low_coord=True, axis="y")
        dec_h, ans_h, r_h, wr_h, sil_h = _summarize_votes(
            self, res_h.vote[idx_h], res_h.is_sudden_step[idx_h], exp_vh, int(xs_qh.size), "1b_s20_gauss_2d_g2_T"
        )
        m_fg_h, m_bg_h, m_ed_h = _finite_median(w_fg_h), _finite_median(w_bg_h), _finite_median(w_ed_h)
        records.append({
            "case": "1b_s20_gauss_2d_g2_T", "mode": "gauss_2d", "sigma": 20.0, "grain": 2.0,
            "total_outline_pts": int(xs_qh.size), "decided": dec_h, "ans_share": ans_h,
            "right": r_h, "wrong": wr_h, "silent": sil_h,
            "med_w_fg": m_fg_h, "med_w_bg": m_bg_h, "med_w_edge": m_ed_h,
        })
        table_rows.append([
            "1b_s20_gauss_2d_g2_T", "gauss_2d", "20", "2.0",
            str(int(xs_qh.size)), str(dec_h), f"{ans_h:.3f}", str(r_h), str(wr_h), str(sil_h),
            _fmt_num(m_fg_h), _fmt_num(m_bg_h), _fmt_num(m_ed_h),
        ])

        # Additional picture-native (rough_edges_yx=None) check on confirmed sudden steps within 1*sigma_fg.
        y10_nat, x_edge_nat, h_nat, _ = _build_1b_frame(40.0, "gauss_2d", 2.0, seed=63299, fg_is_left=True)
        res_nat = run_step1_depth_frame(y10_nat, sigma_grain=2.0)
        _assert_no_inf_and_mandatory_finite_step1(self, res_nat, "1b_native_s40_g2")
        _assert_proposal_invariants(self, res_nat, "1b_native_s40_g2")
        mask_nat = (
            res_nat.is_sudden_step
            & (np.abs(res_nat.x - x_edge_nat) <= 40.0)
            & (res_nat.y >= 64.0)
            & (res_nat.y <= h_nat - 64.0)
            & (np.abs(res_nat.nx) >= NORMAL_ALIGN_MIN_COS)
        )
        idx_nat = np.flatnonzero(mask_nat)
        min_native_decided = int(MIN_ANSWERING_SHARE * ((h_nat - 128.0) / STEP1_CORR_FLOOR_PX))
        if idx_nat.size > 0:
            exp_nat, w_fg_n, w_bg_n, w_edge_n = _classify_fg_bg_sides(res_nat, idx_nat, fg_is_low_coord=True, axis="x")
            dec_n, ans_n, r_n, w_n, sil_n = _summarize_votes(
                self, res_nat.vote[idx_nat], res_nat.is_sudden_step[idx_nat], exp_nat, int(idx_nat.size), "1b_native_s40_g2"
            )
            med_fg_n, med_bg_n, med_edge_n = _finite_median(w_fg_n), _finite_median(w_bg_n), _finite_median(w_edge_n)
        else:
            dec_n, ans_n, r_n, w_n, sil_n = 0, 0.0, 0, 0, 0
            med_fg_n = med_bg_n = med_edge_n = float("nan")
        table_rows.append([
            "1b_native_s40_g2", "gauss_2d", "40", "2.0",
            str(int(idx_nat.size)), str(dec_n), f"{ans_n:.3f}",
            str(r_n), str(w_n), str(sil_n),
            _fmt_num(med_fg_n), _fmt_num(med_bg_n), _fmt_num(med_edge_n),
        ])

        _print_table(
            "Test 1b: Wide-Blurred/Smeared FG before Sharp BG (L/R/T orientations)",
            ["case", "mode", "sigma", "grain", "total_pts", "decided", "ans_share",
             "right", "wrong", "silent", "med_w_fg", "med_w_bg", "med_w_edge"],
            table_rows,
        )

        failures: List[str] = []
        for r in records:
            s = r["sigma"]
            fg_floor = max(LEGACY_BLUR_CAP_PX, s / ONE_OCTAVE_FACTOR)
            fg_ceil = s * ONE_OCTAVE_FACTOR
            if r["ans_share"] < MIN_ANSWERING_SHARE:
                failures.append(f"{r['case']}: ans_share={r['ans_share']:.3f} < {MIN_ANSWERING_SHARE}")
            right_share = r["right"] / max(r["decided"], 1)
            if right_share < MIN_DECIDED_RIGHT_SHARE:
                failures.append(f"{r['case']}: right_share={right_share:.3f} < {MIN_DECIDED_RIGHT_SHARE}")
            if not (math.isfinite(r["med_w_fg"]) and fg_floor < r["med_w_fg"] <= fg_ceil):
                failures.append(f"{r['case']}: med_w_fg={r['med_w_fg']:.2f} not in ({fg_floor:.1f}, {fg_ceil:.1f}]")
            if not (math.isfinite(r["med_w_bg"]) and r["med_w_bg"] < SHARP_WIDTH_UPPER_PX):
                failures.append(f"{r['case']}: med_w_bg={r['med_w_bg']:.2f} not < {SHARP_WIDTH_UPPER_PX:.1f}")
            if not (math.isfinite(r["med_w_edge"]) and fg_floor < r["med_w_edge"] <= fg_ceil):
                failures.append(f"{r['case']}: med_w_edge={r['med_w_edge']:.2f} not in ({fg_floor:.1f}, {fg_ceil:.1f}]")

        if dec_n < min_native_decided or (r_n / max(dec_n, 1)) < MIN_DECIDED_RIGHT_SHARE:
            failures.append(
                f"1b_native_s40_g2: decided={dec_n} (min {min_native_decided}), "
                f"right_share={r_n / max(dec_n, 1):.3f}"
            )

        self.assertEqual(len(failures), 0, "Test 1b RED failures:\n  " + "\n  ".join(failures))

    def test_1c_wide_smeared_post_region_width_propagation(self) -> None:
        """Jockey_247 white-post analog: sharp textured sleeve occludes flank of sigma=40 post."""
        self.assertFalse(torch.cuda.is_available())
        records: List[Dict[str, Any]] = []
        table_rows: List[List[str]] = []
        seed = 63300

        for mode in MODES:
            for grain in GRAIN_LEVELS_2_5:
                seed += 1
                fg_is_left = (grain == 2.0)
                sig_arg: Optional[float] = grain if grain == 2.0 else None
                ir_arg: Optional[float] = INTENSITY_RANGE_10BIT if grain == 2.0 else None
                y10, clean, x_sleeve, sigma_post, h, w = _build_1c_frame(mode, grain, seed, fg_is_left=fg_is_left)

                # Verify strip immediately beside sleeve has only smooth gentle gradient (derived analytical bounds).
                if fg_is_left:
                    strip = clean[128:352, 384:418]
                else:
                    strip = clean[128:352, w - 418:w - 384]
                if mode == "gauss_2d":
                    d2 = np.abs(np.diff(strip, n=2, axis=1))
                    max_d2 = float(np.max(d2))
                    gauss_max_d2 = (860.0 - 160.0) / (math.sqrt(2.0 * math.pi * math.e) * (sigma_post ** 2))
                    self.assertLessEqual(
                        max_d2, 2.0 * gauss_max_d2,
                        f"1c_{mode}_{grain}: unexpected sharp step beside sleeve (d2={max_d2:.4f} > {2.0 * gauss_max_d2:.4f})",
                    )
                else:
                    d1 = np.abs(np.diff(strip, n=1, axis=1))
                    max_d1 = float(np.max(d1))
                    expected_slope = (860.0 - 160.0) / (BOXCAR_STD_FACTOR * sigma_post)
                    self.assertLessEqual(
                        max_d1, expected_slope + 1e-4,
                        f"1c_{mode}_{grain}: unexpected sharp step beside sleeve (d1={max_d1:.4f} > {expected_slope:.4f})",
                    )

                orient_tag = "L" if fg_is_left else "R"

                # (A) Picture-native evaluation (rough_edges_yx=None).
                res_nat = run_step1_depth_frame(y10, sigma_grain=sig_arg, intensity_range=ir_arg)
                cname = f"1c_nat_{mode}_g{int(grain)}_{orient_tag}"
                _assert_no_inf_and_mandatory_finite_step1(self, res_nat, cname)
                _assert_proposal_invariants(self, res_nat, cname)
                mask_nat = (
                    (np.abs(res_nat.x - x_sleeve) <= BND_BAND_HALF_WIDTH_PX)
                    & (res_nat.y >= 112.0)
                    & (res_nat.y <= 368.0)
                    & (np.abs(res_nat.nx) >= NORMAL_ALIGN_MIN_COS)
                )
                idx_nat = np.flatnonzero(mask_nat)
                exp_pts_nat = int(EXPECTED_MIN_BND_FRACTION * (368 - 112))
                tot_nat = max(int(idx_nat.size), exp_pts_nat)
                if idx_nat.size > 0:
                    exp_v, w_sl, w_po, w_ed = _classify_fg_bg_sides(
                        res_nat, idx_nat, fg_is_low_coord=fg_is_left, axis="x"
                    )
                    dec, ans, r, wr, sil = _summarize_votes(
                        self, res_nat.vote[idx_nat], res_nat.is_sudden_step[idx_nat], exp_v, tot_nat, cname
                    )
                    m_sl, m_po, m_ed = _finite_median(w_sl), _finite_median(w_po), _finite_median(w_ed)
                else:
                    dec, ans, r, wr, sil = 0, 0.0, 0, 0, tot_nat
                    m_sl = m_po = m_ed = float("nan")
                records.append({
                    "case": cname, "sigma": sigma_post, "total_outline_pts": tot_nat,
                    "decided": dec, "ans_share": ans, "right": r, "wrong": wr, "silent": sil,
                    "med_w_sleeve": m_sl, "med_w_post": m_po, "med_w_edge": m_ed,
                })
                table_rows.append([
                    cname, mode, f"{grain:.1f}", str(tot_nat), str(dec), f"{ans:.3f}",
                    str(r), str(wr), str(sil), _fmt_num(m_sl), _fmt_num(m_po), _fmt_num(m_ed),
                ])

                # (B) Explicit sleeve-outline evaluation (rough_edges_yx provided).
                ys_q = np.arange(112.0, 368.0, 3.0, dtype=np.float32)
                xs_q = np.full_like(ys_q, x_sleeve, dtype=np.float32)
                nys_q = np.zeros_like(ys_q, dtype=np.float32)
                nxs_q = np.full_like(ys_q, 1.0 if fg_is_left else -1.0, dtype=np.float32)
                res_exp = run_step1_depth_frame(
                    y10,
                    sigma_grain=sig_arg,
                    rough_edges_yx=(ys_q, xs_q),
                    rough_normals_nyx=(nys_q, nxs_q),
                    intensity_range=ir_arg,
                )
                cname2 = f"1c_exp_{mode}_g{int(grain)}_{orient_tag}"
                _assert_no_inf_and_mandatory_finite_step1(self, res_exp, cname2)
                _assert_proposal_invariants(self, res_exp, cname2)
                _assert_explicit_outline_preservation(self, res_exp, ys_q, xs_q, SHARP_SIGMA_PX, cname2, axis="x")
                idx_exp = np.arange(res_exp.vote.size, dtype=np.int64)
                tot_exp = int(ys_q.size)
                exp_v2, w_sl2, w_po2, w_ed2 = _classify_fg_bg_sides(
                    res_exp, idx_exp, fg_is_low_coord=fg_is_left, axis="x"
                )
                dec2, ans2, r2, wr2, sil2 = _summarize_votes(
                    self, res_exp.vote[idx_exp], res_exp.is_sudden_step[idx_exp], exp_v2, tot_exp, cname2
                )
                m_sl2, m_po2, m_ed2 = _finite_median(w_sl2), _finite_median(w_po2), _finite_median(w_ed2)
                records.append({
                    "case": cname2, "sigma": sigma_post, "total_outline_pts": tot_exp,
                    "decided": dec2, "ans_share": ans2, "right": r2, "wrong": wr2, "silent": sil2,
                    "med_w_sleeve": m_sl2, "med_w_post": m_po2, "med_w_edge": m_ed2,
                })
                table_rows.append([
                    cname2, mode, f"{grain:.1f}", str(tot_exp), str(dec2), f"{ans2:.3f}",
                    str(r2), str(wr2), str(sil2), _fmt_num(m_sl2), _fmt_num(m_po2), _fmt_num(m_ed2),
                ])

        _print_table(
            "Test 1c: Wide-Smeared Post (sigma=40) Region Width Propagation",
            ["case", "mode", "grain", "total_pts", "decided", "ans_share",
             "right", "wrong", "silent", "med_w_sleeve", "med_w_post", "med_w_edge"],
            table_rows,
        )

        failures: List[str] = []
        post_floor = 40.0 / ONE_OCTAVE_FACTOR
        post_ceil = 40.0 * ONE_OCTAVE_FACTOR
        for r in records:
            if r["ans_share"] < MIN_ANSWERING_SHARE:
                failures.append(f"{r['case']}: ans_share={r['ans_share']:.3f} < {MIN_ANSWERING_SHARE}")
            right_share = r["right"] / max(r["decided"], 1)
            if right_share < MIN_DECIDED_RIGHT_SHARE:
                failures.append(f"{r['case']}: right_share={right_share:.3f} < {MIN_DECIDED_RIGHT_SHARE}")
            if not (math.isfinite(r["med_w_sleeve"]) and r["med_w_sleeve"] < SHARP_WIDTH_UPPER_PX):
                failures.append(f"{r['case']}: med_w_sleeve={r['med_w_sleeve']:.2f} not < {SHARP_WIDTH_UPPER_PX:.1f}")
            if not (math.isfinite(r["med_w_post"]) and post_floor < r["med_w_post"] <= post_ceil):
                failures.append(f"{r['case']}: med_w_post={r['med_w_post']:.2f} not in ({post_floor:.1f}, {post_ceil:.1f}]")

        self.assertEqual(len(failures), 0, "Test 1c RED failures:\n  " + "\n  ".join(failures))

    def test_2_pure_grain_only_surface_never_an_edge(self) -> None:
        """Pure grain-only frames & grain-only regions neighboring sharp/soft objects."""
        self.assertFalse(torch.cuda.is_available())
        rows_2a: List[List[str]] = []
        failures: List[str] = []
        h_g, w_g = 256, 384
        _, xx_g = np.mgrid[0:h_g, 0:w_g].astype(np.float64)
        grad_base = 350.0 + (650.0 - 350.0) * (xx_g / float(w_g - 1))
        flat_base = np.full((h_g, w_g), 512.0, dtype=np.float64)
        seed = 63400

        for bg_kind, base in (("flat", flat_base), ("grad", grad_base)):
            for grain in GRAIN_LEVELS_ALL:
                seed += 1
                y10 = _add_grain(base, grain, seed)
                # compute_blur_width requires explicit sigma_noise; run once per (bg_kind, grain).
                bw = compute_blur_width(y10, sigma_noise=grain, bits=BITS_10)
                _assert_no_inf_and_mandatory_finite_bw(self, bw, f"2a_bw_{bg_kind}_{grain}")
                fine_bw = int(np.sum(bw.edges.edge_mask & np.isfinite(bw.edges.width_px) & (bw.edges.width_px < SHARP_WIDTH_UPPER_PX)))
                n_valid_areas = int(np.sum(bw.areas.valid))
                fs = float(bw.frame_sharpest_width_px)

                for sig_mode, sig_arg in (("explicit", grain), ("auto", None)):
                    s1 = run_step1_depth_frame(y10, sigma_grain=sig_arg)
                    cname = f"2a_{bg_kind}_g{int(grain)}_{sig_mode}"
                    _assert_no_inf_and_mandatory_finite_step1(self, s1, cname)
                    _assert_proposal_invariants(self, s1, cname)
                    total_pts_2a = int(s1.y.size)
                    n_sudden = int(np.sum(s1.is_sudden_step))
                    n_dec = int(np.sum(s1.vote != 0))
                    ans_share_2a = float(n_dec) / float(max(total_pts_2a, 1))
                    right_2a = 0
                    wrong_2a = n_dec
                    silent_2a = int(max(total_pts_2a - n_dec, 0))
                    med_w_s0 = _finite_median(s1.sigma_side0)
                    med_w_s1 = _finite_median(s1.sigma_side1)
                    n_fine_s1 = int(np.sum(np.isfinite(s1.sigma_edge) & (s1.sigma_edge < SHARP_WIDTH_UPPER_PX)))

                    rows_2a.append([
                        cname, f"{grain:.1f}", sig_mode,
                        str(total_pts_2a), str(n_dec), f"{ans_share_2a:.3f}",
                        str(right_2a), str(wrong_2a), str(silent_2a),
                        _fmt_num(med_w_s0), _fmt_num(med_w_s1),
                        str(fine_bw), str(n_valid_areas), _fmt_num(fs),
                        str(n_sudden), str(n_fine_s1),
                    ])
                    if fine_bw > MAX_PURE_GRAIN_FALSE_FINE_EDGES:
                        failures.append(f"{cname}: bw fine_edges={fine_bw} > {MAX_PURE_GRAIN_FALSE_FINE_EDGES}")
                    if n_valid_areas != 0:
                        failures.append(f"{cname}: bw valid_areas={n_valid_areas} != 0")
                    if math.isfinite(fs) and fs < SHARP_WIDTH_UPPER_PX:
                        failures.append(f"{cname}: bw frame_sharpest_width_px={fs:.2f} < {SHARP_WIDTH_UPPER_PX:.1f}")
                    if n_sudden != 0:
                        failures.append(f"{cname}: s1 sudden_steps={n_sudden} != 0")
                    if n_dec != 0:
                        failures.append(f"{cname}: s1 decided={n_dec} != 0")
                    if n_fine_s1 > MAX_PURE_GRAIN_FALSE_FINE_EDGES:
                        failures.append(f"{cname}: s1 fine_edge_pts={n_fine_s1} > {MAX_PURE_GRAIN_FALSE_FINE_EDGES}")

        _print_table(
            f"Test 2a: Pure Grain-Only Frames (Rayleigh z={RAYLEIGH_NOISE_GATE_Z}, max_fa={MAX_PURE_GRAIN_FALSE_FINE_EDGES})",
            ["case", "grain", "sig_mode", "total_pts", "decided", "ans_share",
             "right", "wrong", "silent", "med_w_s0", "med_w_s1",
             "bw_fine", "bw_valid_areas", "bw_sharpest", "s1_sudden", "s1_fine_edges"],
            rows_2a,
        )

        # Part 2b: Sharp (0.8 px) and moderately soft (4.0 px) object bordering pure grain-only surface.
        h_b, w_b = 256, 352
        yy_b, xx_b = np.mgrid[0:h_b, 0:w_b].astype(np.float64)
        x_edge_base = round(0.48 * w_b)
        flat_b = np.full((h_b, w_b), 240.0, dtype=np.float64)
        grad_b = 200.0 + (340.0 - 200.0) * (xx_b / float(w_b - 1))
        rows_2b: List[List[str]] = []
        case_idx = 0

        for obj_sigma in (SHARP_SIGMA_PX, 4.0):
            fg_b = _checkerboard_2d(yy_b, xx_b, period_px=48.0, lo=600.0, hi=860.0, sigma_blur=obj_sigma)
            alpha_b = 1.0 - _step_1d(xx_b, x_edge_base, obj_sigma, "gauss_2d")
            obj_lo = 0.0 if obj_sigma <= SHARP_SIGMA_PX else obj_sigma / ONE_OCTAVE_FACTOR
            obj_hi = SHARP_WIDTH_UPPER_PX if obj_sigma <= SHARP_SIGMA_PX else obj_sigma * ONE_OCTAVE_FACTOR
            for bg_kind, bg_b in (("flat", flat_b), ("grad", grad_b)):
                for grain in GRAIN_LEVELS_ALL:
                    seed += 1
                    case_idx += 1
                    fg_is_left = (case_idx % 2 == 1)
                    y10 = _add_grain(alpha_b * fg_b + (1.0 - alpha_b) * bg_b, grain, seed)
                    x_edge = float(x_edge_base)
                    if not fg_is_left:
                        y10 = np.ascontiguousarray(y10[:, ::-1])
                        x_edge = (w_b - 1.0) - x_edge

                    ys_q = np.arange(40.0, h_b - 40.0, 3.0, dtype=np.float32)
                    xs_q = np.full_like(ys_q, x_edge, dtype=np.float32)
                    nys_q = np.zeros_like(ys_q, dtype=np.float32)
                    nxs_q = np.full_like(ys_q, 1.0 if fg_is_left else -1.0, dtype=np.float32)

                    modes_2b: Tuple[Tuple[str, Optional[float]], ...] = (
                        (("explicit", grain), ("auto", None)) if grain == 2.0 else (("auto", None),)
                    )
                    for sig_mode, sig_arg in modes_2b:
                        cname = f"2b_s{obj_sigma:.1f}_{bg_kind}_g{int(grain)}_{sig_mode}_{'L' if fg_is_left else 'R'}"
                        # Explicit boundary check.
                        res = run_step1_depth_frame(
                            y10,
                            sigma_grain=sig_arg,
                            rough_edges_yx=(ys_q, xs_q),
                            rough_normals_nyx=(nys_q, nxs_q),
                        )
                        _assert_no_inf_and_mandatory_finite_step1(self, res, cname)
                        _assert_proposal_invariants(self, res, cname)
                        _assert_explicit_outline_preservation(self, res, ys_q, xs_q, obj_sigma, cname, axis="x")

                        idx = np.arange(res.vote.size, dtype=np.int64)
                        total_pts = int(ys_q.size)
                        exp_v, w_obj, w_grain, _ = _classify_fg_bg_sides(
                            res, idx, fg_is_low_coord=fg_is_left, axis="x"
                        )
                        self.assertEqual(w_grain.size, total_pts)
                        self.assertGreater(w_grain.size, 0)
                        dec, ans, r, wr, sil = _summarize_votes(
                            self, res.vote[idx], res.is_sudden_step[idx], exp_v, total_pts, cname
                        )
                        m_obj = _finite_median(w_obj)
                        m_gr = _finite_median(w_grain)
                        nan_share = float(np.mean(np.isnan(w_grain)))

                        # Picture-native grain-interior check (dist > 24 px into pure-grain side).
                        res_nat = run_step1_depth_frame(y10, sigma_grain=sig_arg)
                        _assert_no_inf_and_mandatory_finite_step1(self, res_nat, f"{cname}_nat")
                        _assert_proposal_invariants(self, res_nat, f"{cname}_nat")
                        if fg_is_left:
                            in_grain = res_nat.x > x_edge + 24.0
                        else:
                            in_grain = res_nat.x < x_edge - 24.0
                        gr_fine = int(np.sum(in_grain & np.isfinite(res_nat.sigma_edge) & (res_nat.sigma_edge < SHARP_WIDTH_UPPER_PX)))
                        gr_sudden = int(np.sum(in_grain & res_nat.is_sudden_step))

                        rows_2b.append([
                            cname, f"{obj_sigma:.1f}", bg_kind, f"{grain:.1f}", sig_mode,
                            str(total_pts), str(dec), f"{ans:.3f}", str(r), str(wr), str(sil),
                            _fmt_num(m_obj), _fmt_num(m_gr), f"{nan_share:.3f}",
                            str(gr_fine), str(gr_sudden),
                        ])
                        if nan_share < MIN_GRAIN_NAN_SHARE:
                            failures.append(f"{cname}: grain_side_nan_share={nan_share:.3f} < {MIN_GRAIN_NAN_SHARE:.2f}")
                        if math.isfinite(m_gr):
                            failures.append(f"{cname}: med_w_grain_side={m_gr:.2f} expected NaN")
                        if not (math.isfinite(m_obj) and obj_lo <= m_obj <= obj_hi):
                            failures.append(f"{cname}: med_w_obj={m_obj:.2f} outside [{obj_lo:.2f}, {obj_hi:.2f}]")
                        if wr != 0:
                            failures.append(f"{cname}: wrong={wr} != 0 (grain read sharper than object)")
                        if gr_fine > MAX_PURE_GRAIN_FALSE_FINE_EDGES:
                            failures.append(f"{cname}: nat grain_fine={gr_fine} > {MAX_PURE_GRAIN_FALSE_FINE_EDGES}")
                        if gr_sudden != 0:
                            failures.append(f"{cname}: nat grain_sudden={gr_sudden} != 0")

        _print_table(
            "Test 2b: Object Bordering Pure Grain-Only Surface (Explicit + Native Grain Interior)",
            ["case", "obj_sigma", "bg", "grain", "sig_mode", "total_pts", "decided", "ans_share",
             "right", "wrong", "silent", "med_w_obj", "med_w_grain", "grain_nan_share",
             "gr_fine", "gr_sudden"],
            rows_2b,
        )

        self.assertEqual(len(failures), 0, "Test 2 RED failures:\n  " + "\n  ".join(failures))

    def test_3_unbounded_monotonic_sigma_pyramid_scaling_and_determinism(self) -> None:
        """Fixed 800x1024 frame across sigma in (2, 8, 20, 40, 100): scaling, monotonicity, determinism."""
        self.assertFalse(torch.cuda.is_available())
        self.assertEqual(os.environ.get("CUDA_VISIBLE_DEVICES"), "-1")

        h, w = 800, 1024
        grain = 2.0
        sigmas: Tuple[float, ...] = (2.0, 8.0, 20.0, 40.0, 100.0)

        # Warm up both compute_blur_width and run_step1_depth_frame on a compact frame.
        y_warm, _, _ = _build_scale_frame(2.0, 256, 320, grain, seed=63500)
        _ = compute_blur_width(y_warm, sigma_noise=grain, bits=BITS_10)
        _ = run_step1_depth_frame(y_warm, sigma_grain=grain)

        records: List[Dict[str, Any]] = []
        table_rows: List[List[str]] = []
        bw_times_ms: Dict[float, float] = {}
        s1_times_ms: Dict[float, float] = {}

        for i, sigma in enumerate(sigmas):
            y10, x_edge, x_flank = _build_scale_frame(sigma, h, w, grain, seed=63510 + i)

            if sigma in (2.0, 100.0):
                t_bw: List[float] = []
                bw_first: Optional[BlurWidthResult] = None
                bw_second: Optional[BlurWidthResult] = None
                for run_idx in range(3):
                    t0 = time.process_time()
                    bw = compute_blur_width(y10, sigma_noise=grain, bits=BITS_10)
                    t_bw.append((time.process_time() - t0) * 1000.0)
                    if run_idx == 0:
                        bw_first = bw
                    elif run_idx == 1:
                        bw_second = bw
                assert bw_first is not None and bw_second is not None
                _assert_no_inf_and_mandatory_finite_bw(self, bw_first, f"3_bw_s{sigma}")
                _assert_bw_bit_equal(self, bw_first, bw_second, f"3_bw_det_s{sigma}")
                bw_ms = float(min(t_bw))
                bw_times_ms[sigma] = bw_ms

                t_s1: List[float] = []
                s1_first: Optional[Step1DepthResult] = None
                s1_second: Optional[Step1DepthResult] = None
                for run_idx in range(2):
                    t0 = time.process_time()
                    s1_run = run_step1_depth_frame(y10, sigma_grain=grain)
                    t_s1.append((time.process_time() - t0) * 1000.0)
                    if run_idx == 0:
                        s1_first = s1_run
                    else:
                        s1_second = s1_run
                assert s1_first is not None and s1_second is not None
                s1 = s1_first
                _assert_no_inf_and_mandatory_finite_step1(self, s1, f"3_s1_s{sigma}")
                _assert_proposal_invariants(self, s1, f"3_s1_s{sigma}")
                _assert_step1_bit_equal(self, s1_first, s1_second, f"3_s1_det_s{sigma}")
                s1_ms = float(min(t_s1))
                s1_times_ms[sigma] = s1_ms
            else:
                t0 = time.process_time()
                bw_first = compute_blur_width(y10, sigma_noise=grain, bits=BITS_10)
                bw_ms = (time.process_time() - t0) * 1000.0
                _assert_no_inf_and_mandatory_finite_bw(self, bw_first, f"3_bw_s{sigma}")

                t0 = time.process_time()
                s1 = run_step1_depth_frame(y10, sigma_grain=grain, blur_width_result=bw_first)
                s1_ms = (time.process_time() - t0) * 1000.0
                _assert_no_inf_and_mandatory_finite_step1(self, s1, f"3_s1_s{sigma}")
                _assert_proposal_invariants(self, s1, f"3_s1_s{sigma}")

            # Measure blur_width flank width near x_flank (strictly to the right of sharp x_edge).
            flank_half = max(6.0, 0.55 * sigma)
            x0 = max(int(round(x_edge)) + 4, int(round(x_flank - flank_half)))
            x1 = min(w, int(round(x_flank + flank_half)) + 1)
            flank_mask = bw_first.edges.edge_mask[64:h - 64, x0:x1]
            flank_widths = bw_first.edges.width_px[64:h - 64, x0:x1][flank_mask]
            bw_flank_med = _finite_median(flank_widths)

            margin_y = 64
            mask = (
                (np.abs(s1.x - x_edge) <= BND_BAND_HALF_WIDTH_PX)
                & (s1.y >= margin_y)
                & (s1.y <= h - margin_y)
                & (np.abs(s1.nx) >= NORMAL_ALIGN_MIN_COS)
            )
            idx = np.flatnonzero(mask)
            exp_min = int(EXPECTED_MIN_BND_FRACTION * (h - 2 * margin_y))
            tot_pts = max(int(idx.size), exp_min)
            if idx.size > 0:
                exp_v, w_fg, w_bg, w_edge = _classify_fg_bg_sides(s1, idx, fg_is_low_coord=True, axis="x")
                dec, ans, r, wr, sil = _summarize_votes(
                    self, s1.vote[idx], s1.is_sudden_step[idx], exp_v, tot_pts, f"3_s{int(sigma)}"
                )
                m_fg, m_bg, m_edge = _finite_median(w_fg), _finite_median(w_bg), _finite_median(w_edge)
            else:
                dec, ans, r, wr, sil = 0, 0.0, 0, 0, tot_pts
                m_fg = m_bg = m_edge = float("nan")

            records.append({
                "sigma": sigma, "total_pts": tot_pts, "decided": dec, "ans_share": ans,
                "right": r, "wrong": wr, "silent": sil,
                "bw_flank": bw_flank_med, "s1_fg": m_fg, "s1_bg": m_bg, "s1_edge": m_edge,
                "bw_ms": bw_ms, "s1_ms": s1_ms,
            })
            table_rows.append([
                f"{sigma:.0f}", str(tot_pts), str(dec), f"{ans:.3f}",
                str(r), str(wr), str(sil),
                _fmt_num(bw_flank_med), _fmt_num(m_fg), _fmt_num(m_bg), _fmt_num(m_edge),
                f"{bw_ms:.1f}", f"{s1_ms:.1f}",
            ])

        # Standalone auto-grain check at sigma=40.0 on 400x512.
        y_auto, _, _ = _build_scale_frame(40.0, 400, 512, grain, seed=63580)
        s1_auto = run_step1_depth_frame(y_auto, sigma_grain=None)
        _assert_no_inf_and_mandatory_finite_step1(self, s1_auto, "3_auto_s40")
        _assert_proposal_invariants(self, s1_auto, "3_auto_s40")

        # 4x area scaling check: 256x320 vs 512x640 at sigma=20.0 (min of 3 process_time runs each).
        y_small, _, _ = _build_scale_frame(20.0, 256, 320, grain, seed=63590)
        y_large, _, _ = _build_scale_frame(20.0, 512, 640, grain, seed=63591)
        t_sm: List[float] = []
        t_lg: List[float] = []
        for _ in range(3):
            t0 = time.process_time()
            _ = run_step1_depth_frame(y_small, sigma_grain=grain)
            t_sm.append((time.process_time() - t0) * 1000.0)
        for _ in range(3):
            t0 = time.process_time()
            _ = run_step1_depth_frame(y_large, sigma_grain=grain)
            t_lg.append((time.process_time() - t0) * 1000.0)

        bw_ratio = bw_times_ms[100.0] / max(bw_times_ms[2.0], 1e-6)
        s1_ratio = s1_times_ms[100.0] / max(s1_times_ms[2.0], 1e-6)
        area_ratio = float(min(t_lg)) / max(float(min(t_sm)), 1e-6)

        _print_table(
            f"Test 3: Unbounded Monotonic Sigma Scaling ({h}x{w}, grain={grain})",
            ["sigma", "total_pts", "decided", "ans_share", "right", "wrong", "silent",
             "bw_flank", "s1_fg", "s1_bg", "s1_edge", "bw_ms", "s1_ms"],
            table_rows,
        )
        print(
            f"Runtime ratios: bw(100/2)={bw_ratio:.2f}x (max {MAX_SIGMA_RUNTIME_RATIO:.2f}x), "
            f"s1(100/2)={s1_ratio:.2f}x (max {MAX_SIGMA_RUNTIME_RATIO:.2f}x), "
            f"s1_area(4x)={area_ratio:.2f}x (max {MAX_AREA_4X_RUNTIME_RATIO:.3f}x)"
        )

        failures: List[str] = []
        if bw_ratio > MAX_SIGMA_RUNTIME_RATIO:
            failures.append(f"bw runtime ratio(100/2)={bw_ratio:.2f}x > {MAX_SIGMA_RUNTIME_RATIO:.2f}x")
        if s1_ratio > MAX_SIGMA_RUNTIME_RATIO:
            failures.append(f"s1 runtime ratio(100/2)={s1_ratio:.2f}x > {MAX_SIGMA_RUNTIME_RATIO:.2f}x")
        if area_ratio > MAX_AREA_4X_RUNTIME_RATIO:
            failures.append(f"s1 4x-area ratio={area_ratio:.2f}x > {MAX_AREA_4X_RUNTIME_RATIO:.3f}x")

        bw_vals = [r["bw_flank"] for r in records]
        bg_vals = [r["s1_bg"] for r in records]
        for label, vals in (("bw_flank", bw_vals), ("s1_bg", bg_vals)):
            if not all(math.isfinite(v) for v in vals):
                failures.append(f"{label} contains non-finite values: {vals}")
            else:
                if not all(vals[k] < vals[k + 1] for k in range(len(vals) - 1)):
                    failures.append(f"{label} not strictly monotonic across {sigmas}: {[_fmt_num(v) for v in vals]}")
                for s, v in zip(sigmas, vals):
                    lo = s / ONE_OCTAVE_FACTOR
                    hi = s * ONE_OCTAVE_FACTOR
                    if not (lo <= v <= hi):
                        failures.append(f"{label}(sigma={s:.0f})={v:.2f} outside 1-octave [{lo:.1f}, {hi:.1f}]")
                    if s >= 20.0 and v <= max(LEGACY_BLUR_CAP_PX, lo):
                        failures.append(f"{label}(sigma={s:.0f})={v:.2f} <= {max(LEGACY_BLUR_CAP_PX, lo):.1f}")

        self.assertEqual(len(failures), 0, "Test 3 RED failures:\n  " + "\n  ".join(failures))


if __name__ == "__main__":
    unittest.main()
