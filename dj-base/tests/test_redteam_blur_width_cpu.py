"""Independent Red-Team adversarial pure-CPU tests for VP-V Entries #35 & #36 (`stations.blur_width`).

Written strictly blind to `stations/blur_width.py` from:
- Entries #35 & #36 specification (`2026-12-29_claude-answer-focus.md`)
- Public API contract (`blur_width_api_contract.md`)

Hard constraints:
- Pure NumPy + OpenCV + stdlib ONLY (zero `torch`, zero CUDA/GPU, zero MSBuild).
- Deterministic RNG seeds throughout.
- Mandatory in-test negative controls on the exact same input data for every protection/invariant test.
- Run with: `CUDA_VISIBLE_DEVICES=-1 D:\\hfr\\venv\\Scripts\\python.exe -I -B -m unittest tests.test_redteam_blur_width_cpu`
"""

from __future__ import annotations

import ast
import importlib.util
import math
import os
import re
import sys
import time
import unittest
from pathlib import Path
from typing import Dict, List, Tuple

import cv2
import numpy as np

# Ensure dj-base package root is importable without altering cwd assumptions.
_DJ_BASE_ROOT = str(Path(__file__).resolve().parent.parent)
if _DJ_BASE_ROOT not in sys.path:
    sys.path.insert(0, _DJ_BASE_ROOT)

# Refuse accidental GPU visibility if executed directly.
os.environ.setdefault("CUDA_VISIBLE_DEVICES", "-1")


# ---------------------------------------------------------------------------
# Pure-NumPy analytic synthetic signal generators (zero scipy/torch)
# ---------------------------------------------------------------------------


def _erf_vec(x: np.ndarray) -> np.ndarray:
    """Vectorized error function (Abramowitz & Stegun 7.1.26, max err < 1.5e-7)."""
    x64 = np.asarray(x, dtype=np.float64)
    sign = np.sign(x64)
    ax = np.abs(x64)
    t = 1.0 / (1.0 + 0.3275911 * ax)
    poly = (
        ((((1.061405429 * t - 1.453152027) * t + 1.421413741) * t - 0.284496736) * t + 0.254829592)
        * t
    )
    y = 1.0 - poly * np.exp(-ax * ax)
    return (sign * y).astype(np.float64)


def _gaussian_step_1d(coords: np.ndarray, edge_pos: float, sigma: float, low: float, high: float) -> np.ndarray:
    """Exact analytic 1D step edge convolved with N(0, sigma^2)."""
    if sigma <= 0.0:
        return np.where(coords >= edge_pos, high, low).astype(np.float32)
    u = (coords - edge_pos) / (math.sqrt(2.0) * float(sigma))
    return (low + (high - low) * 0.5 * (1.0 + _erf_vec(u))).astype(np.float32)


def _make_gaussian_edge_frame(
    height: int,
    width: int,
    sigma: float,
    *,
    low: float = 412.0,
    high: float = 612.0,
    orientation: str = "vertical",
    sigma_noise: float = 0.0,
    seed: int = 0,
) -> np.ndarray:
    """Single clean analytic Gaussian-blurred step edge centered in the frame."""
    if orientation == "vertical":
        xs = np.arange(width, dtype=np.float64)
        profile = _gaussian_step_1d(xs, (width - 1) * 0.5, sigma, low, high)
        img = np.broadcast_to(profile[None, :], (height, width)).copy()
    elif orientation == "horizontal":
        ys = np.arange(height, dtype=np.float64)
        profile = _gaussian_step_1d(ys, (height - 1) * 0.5, sigma, low, high)
        img = np.broadcast_to(profile[:, None], (height, width)).copy()
    else:
        raise ValueError(f"Unsupported orientation: {orientation}")
    if sigma_noise > 0.0:
        rng = np.random.default_rng(seed)
        img = img + rng.normal(0.0, sigma_noise, size=img.shape).astype(np.float32)
    return img.astype(np.float32)


def _make_disc_kernel(radius_px: float, supersample: int = 15) -> np.ndarray:
    """True 2D supersampled circular pillbox (disc) PSF kernel, normalized to sum 1.0."""
    r = float(radius_px)
    if r <= 0.0:
        return np.array([[1.0]], dtype=np.float32)
    half = int(math.ceil(r)) + 1
    offsets = (np.arange(supersample, dtype=np.float64) + 0.5) / supersample - 0.5
    kernel = np.zeros((2 * half + 1, 2 * half + 1), dtype=np.float64)
    r2 = r * r
    for iy in range(-half, half + 1):
        dy = (iy + offsets)[:, None]
        dy2 = dy * dy
        for ix in range(-half, half + 1):
            dx = (ix + offsets)[None, :]
            kernel[iy + half, ix + half] = np.mean((dx * dx + dy2) <= r2)
    total = float(kernel.sum())
    if total <= 0.0:
        raise RuntimeError(f"Degenerate disc kernel for radius={radius_px}")
    return (kernel / total).astype(np.float32)


def _make_disc_edge_frame(
    height: int,
    width: int,
    radius_px: float,
    *,
    low: float = 412.0,
    high: float = 612.0,
    sigma_noise: float = 0.0,
    seed: int = 0,
) -> np.ndarray:
    """Step edge convolved with an independent supersampled 2D disc (pillbox) PSF."""
    xs = np.arange(width, dtype=np.float64)
    base_1d = np.where(xs >= (width - 1) * 0.5, high, low).astype(np.float32)
    img = np.broadcast_to(base_1d[None, :], (height, width)).copy()
    kernel = _make_disc_kernel(radius_px)
    blurred = cv2.filter2D(img, ddepth=cv2.CV_32F, kernel=kernel, borderType=cv2.BORDER_REPLICATE)
    if sigma_noise > 0.0:
        rng = np.random.default_rng(seed)
        blurred = blurred + rng.normal(0.0, sigma_noise, size=blurred.shape).astype(np.float32)
    return blurred.astype(np.float32)


def _apply_gaussian_blur(img: np.ndarray, sigma: float) -> np.ndarray:
    """Accurate 2D isotropic Gaussian blur with generous replicate border."""
    if sigma <= 0.0:
        return img.astype(np.float32, copy=True)
    radius = max(3, int(math.ceil(4.5 * sigma)))
    ksize = 2 * radius + 1
    return cv2.GaussianBlur(
        img.astype(np.float32),
        ksize=(ksize, ksize),
        sigmaX=float(sigma),
        sigmaY=float(sigma),
        borderType=cv2.BORDER_REPLICATE,
    ).astype(np.float32)


def _apply_horizontal_boxcar(img: np.ndarray, length_px: float) -> np.ndarray:
    """Exact 1D horizontal uniform boxcar smear of length `length_px` (supports integer lengths)."""
    L = int(round(length_px))
    if abs(L - length_px) > 1e-6 or L < 1:
        raise ValueError(f"Expected positive integer boxcar length, got {length_px}")
    if L == 1:
        return img.astype(np.float32, copy=True)
    kernel = np.full((1, L), 1.0 / float(L), dtype=np.float32)
    return cv2.filter2D(
        img.astype(np.float32),
        ddepth=cv2.CV_32F,
        kernel=kernel,
        anchor=(L // 2, 0),
        borderType=cv2.BORDER_REPLICATE,
    ).astype(np.float32)


def _apply_directional_boxcar(img: np.ndarray, dx_total: float, dy_total: float, samples: int = 41) -> np.ndarray:
    """Continuous 1D directional boxcar smear along vector `(dx_total, dy_total)`."""
    h, w = img.shape
    length = math.hypot(dx_total, dy_total)
    if length <= 1e-6:
        return img.astype(np.float32, copy=True)
    m = max(samples, int(math.ceil(length * 3.0)) | 1)
    ts = (np.arange(m, dtype=np.float64) + 0.5) / m - 0.5
    acc = np.zeros((h, w), dtype=np.float64)
    src = img.astype(np.float32)
    for t in ts:
        M = np.array([[1.0, 0.0, t * dx_total], [0.0, 1.0, t * dy_total]], dtype=np.float32)
        shifted = cv2.warpAffine(
            src, M, (w, h), flags=cv2.INTER_CUBIC, borderMode=cv2.BORDER_REPLICATE
        )
        acc += shifted
    return (acc / float(m)).astype(np.float32)


def _make_centered_square(
    size: int,
    half_extent: int,
    sigma_opt: float,
    *,
    low: float = 412.0,
    high: float = 612.0,
) -> np.ndarray:
    """Centered bright square on dark background with optical Gaussian blur."""
    c = size // 2
    img = np.full((size, size), low, dtype=np.float32)
    img[c - half_extent : c + half_extent, c - half_extent : c + half_extent] = high
    return _apply_gaussian_blur(img, sigma_opt)


def _make_rotated_square(
    size: int,
    half_extent: float,
    sigma_opt: float,
    angle_deg: float = 45.0,
    *,
    low: float = 412.0,
    high: float = 612.0,
) -> np.ndarray:
    """Analytic soft-edged rotated square so diagonal edges are clean with zero stair-stepping."""
    yy, xx = np.mgrid[0:size, 0:size].astype(np.float64)
    cx = (size - 1) * 0.5
    cy = (size - 1) * 0.5
    theta = math.radians(angle_deg)
    ca, sa = math.cos(theta), math.sin(theta)
    u = ca * (xx - cx) + sa * (yy - cy)
    v = -sa * (xx - cx) + ca * (yy - cy)
    # Separable Gaussian-convolved 2D box = product of 1D erf box profiles.
    inv = 1.0 / (math.sqrt(2.0) * max(float(sigma_opt), 1e-6))
    bx = 0.5 * (_erf_vec((u + half_extent) * inv) - _erf_vec((u - half_extent) * inv))
    by = 0.5 * (_erf_vec((v + half_extent) * inv) - _erf_vec((v - half_extent) * inv))
    return (low + (high - low) * (bx * by)).astype(np.float32)


def _make_stripe_patch(
    height: int,
    width: int,
    period: int,
    sigma: float,
    *,
    low: float = 412.0,
    high: float = 612.0,
    orientation: str = "vertical",
) -> np.ndarray:
    """Periodic square-wave stripe patch blurred by Gaussian `sigma`."""
    if orientation == "vertical":
        xs = np.arange(width)
        wave = np.where((xs % period) < (period // 2), high, low).astype(np.float32)
        base = np.broadcast_to(wave[None, :], (height, width)).copy()
    else:
        ys = np.arange(height)
        wave = np.where((ys % period) < (period // 2), high, low).astype(np.float32)
        base = np.broadcast_to(wave[:, None], (height, width)).copy()
    return _apply_gaussian_blur(base, sigma)


def _naive_single_scale_zhuo_sim_width(
    img: np.ndarray,
    x_center: int,
    y_slice: slice,
    *,
    s1: float = 1.0,
    s2: float = 1.5,
) -> float:
    """Uncompensated single-scale Zhuo-Sim gradient ratio (NO noise subtraction, NO SNR gating).

    Serves as the mandatory same-input negative control for grain-bias protection:
    for a noisy step edge, noise energy inflates R = |G_s1|/|G_s2|, collapsing sigma_est.
    """
    def _gauss_deriv_x(arr: np.ndarray, sigma: float) -> np.ndarray:
        r = max(3, int(math.ceil(4.0 * sigma)))
        xs = np.arange(-r, r + 1, dtype=np.float64)
        g = np.exp(-0.5 * (xs / sigma) ** 2)
        g /= g.sum()
        dg = -(xs / (sigma * sigma)) * g
        return cv2.filter2D(
            arr.astype(np.float32), ddepth=cv2.CV_32F, kernel=dg[None, :].astype(np.float32), borderType=cv2.BORDER_REPLICATE
        )

    g1 = np.abs(_gauss_deriv_x(img, s1)[y_slice, x_center - 2 : x_center + 3]).astype(np.float64)
    g2 = np.abs(_gauss_deriv_x(img, s2)[y_slice, x_center - 2 : x_center + 3]).astype(np.float64)
    r = g1 / np.maximum(g2, 1e-6)
    r2 = r * r
    num = s2 * s2 - r2 * s1 * s1
    den = r2 - 1.0
    valid = (den > 1e-6) & (num > 0.0)
    widths = np.zeros_like(r)
    widths[valid] = np.sqrt(num[valid] / den[valid])
    # Ratios above s2/s1 map to 0 (completely sharp/collapsed under naive inversion).
    widths[r >= (s2 / s1)] = 0.0
    # Ratios <= 1.0 are invalid noise flips; take median over finite samples (incl. collapsed zeros).
    sample = widths[(r > 1.0)]
    if sample.size == 0:
        return 0.0
    return float(np.median(sample))


def _finite_median(arr: np.ndarray, mask: np.ndarray) -> float:
    vals = arr[mask]
    vals = vals[np.isfinite(vals)]
    if vals.size == 0:
        return float("nan")
    return float(np.median(vals))


def _weighted_quantile(values: np.ndarray, weights: np.ndarray, q: float) -> float:
    """Confidence-weighted quantile for independent verification of piece summaries."""
    v = np.asarray(values, dtype=np.float64).ravel()
    w = np.asarray(weights, dtype=np.float64).ravel()
    good = np.isfinite(v) & np.isfinite(w) & (w > 0.0)
    if not np.any(good):
        return float("nan")
    v = v[good]
    w = w[good]
    order = np.argsort(v)
    v = v[order]
    w = w[order]
    cdf = np.cumsum(w) / float(np.sum(w))
    idx = int(np.searchsorted(cdf, float(q), side="left"))
    idx = min(idx, v.size - 1)
    return float(v[idx])


def _coarse_deriv_outer_ratio_1d(profile: np.ndarray, center_x: int, sigma_meas: float, s_e1: float = 1.0) -> float:
    """Compute 0.5 * (g_n(+2*s_tot) + g_n(-2*s_tot)) / g_n(0) on a 1D row profile.

    Independent physical check of Entry #39 Item 4a course-termination rule:
    real Gaussian step edges decay to exp(-2) = 0.1353 at +-2*s_tot, whereas
    smooth spotlight/wall illumination gradients stay > 0.50.
    """
    s_tot = math.sqrt(float(sigma_meas) ** 2 + float(s_e1) ** 2)
    r = max(3, int(math.ceil(4.0 * s_e1)))
    xs = np.arange(-r, r + 1, dtype=np.float64)
    g = np.exp(-0.5 * (xs / s_e1) ** 2)
    g /= g.sum()
    dg = -(xs / (s_e1 * s_e1)) * g
    deriv = np.convolve(profile.astype(np.float64), dg, mode="same")
    g0 = float(deriv[center_x])
    if abs(g0) < 1e-12:
        return float("nan")
    offset = int(round(2.0 * s_tot))
    gp = float(deriv[min(profile.size - 1, center_x + offset)])
    gm = float(deriv[max(0, center_x - offset)])
    return float(0.5 * (gp + gm) / g0)


# ---------------------------------------------------------------------------
# Test Suite
# ---------------------------------------------------------------------------


class TestRedTeamBlurWidthCPU(unittest.TestCase):
    """Independent adversarial pure-CPU verification for `stations.blur_width`."""

    @classmethod
    def setUpClass(cls) -> None:
        # Must NOT already have torch loaded before importing stations.blur_width.
        if "torch" in sys.modules:
            raise AssertionError("`torch` was already imported before testing blur_width!")
        bw_path = Path(_DJ_BASE_ROOT) / "stations" / "blur_width.py"
        # Import-only AST check (never inspects algorithm logic): confirm zero torch imports.
        bw_tree = ast.parse(bw_path.read_text(encoding="utf-8"), filename=str(bw_path))
        bw_imports = set()
        for node in ast.walk(bw_tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    bw_imports.add(alias.name.split(".")[0])
            elif isinstance(node, ast.ImportFrom) and node.module:
                bw_imports.add(node.module.split(".")[0])
        if "torch" in bw_imports:
            raise AssertionError(f"stations/blur_width.py must not import torch, found: {sorted(bw_imports)}")
        spec = importlib.util.spec_from_file_location("blur_width", str(bw_path))
        if spec is None or spec.loader is None:
            raise RuntimeError(f"Failed to create module spec for {bw_path}")
        bw = importlib.util.module_from_spec(spec)
        # Register before exec_module for Python 3.14 @dataclass compatibility.
        sys.modules["blur_width"] = bw
        spec.loader.exec_module(bw)

        cls.bw = bw

    def _assert_unknown_contract(self, width: np.ndarray, conf: np.ndarray, valid: np.ndarray, msg: str = "") -> None:
        """All unknown entries must be (valid=False, conf=0.0, width=NaN) — NEVER 'sharp'."""
        u = ~valid
        if np.any(u):
            self.assertTrue(np.all(np.isnan(width[u])), f"Unknown pixels must have NaN width {msg}")
            self.assertTrue(np.all(conf[u] == 0.0), f"Unknown pixels must have exact 0.0 confidence {msg}")

    def _assert_full_map_unknown_contract(self, obj: object, valid: np.ndarray, msg: str = "") -> None:
        """All unknown entries in EdgeBlurMap / AreaBlurMap / CellBlurGrid must carry NaN widths & 0.0 conf."""
        u = ~valid
        if np.any(u):
            self.assertTrue(bool(np.all(np.isnan(obj.width_px[u]))), f"Unknown width_px must be NaN {msg}")
            self.assertTrue(bool(np.all(np.isnan(obj.relative_width[u]))), f"Unknown relative_width must be NaN {msg}")
            self.assertTrue(bool(np.all(np.isnan(obj.excess_width_px[u]))), f"Unknown excess_width_px must be NaN {msg}")
            self.assertTrue(bool(np.all(obj.confidence[u] == 0.0)), f"Unknown confidence must be 0.0 {msg}")

    # -----------------------------------------------------------------------
    # 1. Contract, Pure-CPU Isolation, Card Spec & Fail-Closed Validation
    # -----------------------------------------------------------------------

    def test_01_pure_cpu_no_torch_and_card_spec_contract(self) -> None:
        bw = self.bw
        self.assertNotIn("torch", sys.modules, "stations.blur_width must NOT import torch!")

        img = _make_gaussian_edge_frame(160, 160, sigma=2.0, sigma_noise=2.0, seed=101)
        res = bw.compute_blur_width(img, sigma_noise=2.0)
        self.assertNotIn("torch", sys.modules, "Running compute_blur_width must NOT import torch!")

        # Card spec sanity
        spec = bw.BLUR_WIDTH_CARD_SPEC
        self.assertEqual(spec.name, "blur_width")
        self.assertEqual(res.card_spec, spec)
        self.assertTrue(isinstance(spec.method_name, str) and len(spec.method_name) > 0)
        self.assertTrue(isinstance(spec.card_form, str) and len(spec.card_form) > 0)
        self.assertTrue(math.isfinite(spec.card_ms_est) and spec.card_ms_est > 0.0)
        self.assertTrue(math.isfinite(spec.vram_mb_4k) and spec.vram_mb_4k > 0.0)
        self.assertTrue(isinstance(spec.card_ms_basis, str) and len(spec.card_ms_basis) > 10)
        self.assertTrue(isinstance(spec.literature_sources, tuple) and len(spec.literature_sources) >= 1)
        self.assertTrue(isinstance(spec.primary_text_status, str) and len(spec.primary_text_status) > 5)
        self.assertIsInstance(res.diagnostics, dict)
        self.assertEqual((res.height, res.width, res.bits), (160, 160, 10))
        self.assertGreater(res.block_px, 0)

        # Public derived constants
        self.assertAlmostEqual(bw.DEFAULT_SHUTTER_DUTY, 0.5, places=6)
        self.assertAlmostEqual(bw.BOX_PSF_STD_DIVISOR, math.sqrt(12.0), places=9)
        self.assertAlmostEqual(bw.FOCUS_MIN_CONFIDENCE, 0.3, places=6)
        self.assertAlmostEqual(bw.RIM_ALPHA_97_Z, 1.8807936081512509, places=9)
        self.assertAlmostEqual(bw.MAX_RIM_HALF_WIDTH_PX, 16.0, places=6)
        self.assertAlmostEqual(bw.BLUR_WIDTH_MIN_SIGMA_PX, 0.7, places=6)
        self.assertAlmostEqual(bw.BLUR_WIDTH_MAX_SIGMA_PX, 8.0, places=6)
        self.assertEqual(bw.TD_CELL_PX, 16)

        # EdgeBlurMap candidate/non-candidate & static-motion structural invariants
        self.assertTrue(bool(np.all(res.edges.candidate_edge_mask[res.edges.edge_mask])))
        non_cand = ~res.edges.candidate_edge_mask
        if np.any(non_cand):
            self.assertTrue(bool(np.all(res.edges.normal_x[non_cand] == 0.0)))
            self.assertTrue(bool(np.all(res.edges.normal_y[non_cand] == 0.0)))
            self.assertTrue(bool(np.all(np.isnan(res.edges.normal_angle_rad[non_cand]))))
            self.assertTrue(bool(np.all(np.isnan(res.edges.raw_width_px[non_cand]))))
        self.assertTrue(bool(np.all(res.edges.motion_sigma_perp_px == 0.0)))
        self.assertFalse(bool(np.any(res.edges.motion_swamped_mask)))

        # Edge record keys, unit normals, finite widths, valid confidence
        recs = res.edges.as_edge_records()
        expected_keys = {
            "y",
            "x",
            "nx",
            "ny",
            "angle_rad",
            "width_px",
            "relative_width",
            "excess_width_px",
            "confidence",
        }
        self.assertEqual(set(recs.keys()), expected_keys)
        n_edges = int(res.edges.edge_mask.sum())
        self.assertGreater(n_edges, 20)
        for k in expected_keys:
            self.assertEqual(recs[k].ndim, 1)
            self.assertEqual(recs[k].shape[0], n_edges)
        norms = np.hypot(recs["nx"], recs["ny"])
        np.testing.assert_allclose(norms, 1.0, atol=1e-4)
        np.testing.assert_allclose(recs["angle_rad"], np.arctan2(recs["ny"], recs["nx"]), atol=1e-4)
        self.assertTrue(np.all(np.isfinite(recs["width_px"])))
        self.assertTrue(np.all((recs["confidence"] > 0.0) & (recs["confidence"] <= 1.0)))

        # Exact relative_width & excess_width_px formulas on valid pixels
        w_sharp = res.frame_sharpest_width_px
        self.assertTrue(math.isfinite(w_sharp) and w_sharp > 0.0)
        np.testing.assert_allclose(recs["relative_width"], recs["width_px"] / w_sharp, rtol=1e-5, atol=1e-5)
        np.testing.assert_allclose(
            recs["excess_width_px"],
            np.sqrt(np.maximum(recs["width_px"] ** 2 - w_sharp ** 2, 0.0)),
            rtol=1e-5,
            atol=1e-5,
        )

        # Check full unknown contract everywhere (edges, areas, cells_16px)
        self._assert_full_map_unknown_contract(res.edges, res.edges.edge_mask, "(edges)")
        self._assert_full_map_unknown_contract(res.areas, res.areas.valid, "(areas)")
        self._assert_full_map_unknown_contract(res.cells_16px, res.cells_16px.valid, "(cells_16px)")

    def test_02_fail_closed_input_validation(self) -> None:
        bw = self.bw
        img = np.full((64, 64), 512.0, dtype=np.float32)

        # Noise parameter mutual exclusivity & requirement
        with self.assertRaises(ValueError):
            bw.compute_blur_width(img)
        with self.assertRaises(ValueError):
            bw.compute_blur_width(img, sigma_noise=2.0, grain_var_N=4.0)

        # Invalid noise values
        for bad_noise in (-0.1, -10.0, float("nan"), float("inf"), float("-inf")):
            with self.assertRaises(ValueError):
                bw.compute_blur_width(img, sigma_noise=bad_noise)
            with self.assertRaises(ValueError):
                bw.compute_blur_width(img, grain_var_N=bad_noise)
        # Negative finite element or invalid dimensionality in 2D noise map
        bad_nmap = np.full((64, 64), 4.0, dtype=np.float32)
        bad_nmap[10, 10] = -1.0
        with self.assertRaises(ValueError):
            bw.compute_blur_width(img, sigma_noise=bad_nmap)
        with self.assertRaises(ValueError):
            bw.compute_blur_width(img, grain_var_N=bad_nmap)
        with self.assertRaises(ValueError):
            bw.compute_blur_width(img, sigma_noise=np.ones((64,), dtype=np.float32))
        with self.assertRaises(ValueError):
            bw.compute_blur_width(img, sigma_noise=np.ones((0, 8), dtype=np.float32))

        # Invalid shutter duty (kwarg and BlurWidthConfig)
        for bad_tau in (0.0, -0.5, float("nan"), float("inf")):
            with self.assertRaises(ValueError):
                bw.compute_blur_width(img, sigma_noise=2.0, shutter_duty=bad_tau)
            with self.assertRaises(ValueError):
                bw.compute_blur_width(img, sigma_noise=2.0, config=bw.BlurWidthConfig(shutter_duty=bad_tau))

        # Unsupported bit depths (kwarg and BlurWidthConfig)
        for bad_bits in (0, 7, 9, 12, 16, -8):
            with self.assertRaises(ValueError):
                bw.compute_blur_width(img, sigma_noise=2.0, bits=bad_bits)
            with self.assertRaises(ValueError):
                bw.compute_blur_width(img, sigma_noise=2.0, config=bw.BlurWidthConfig(bits=bad_bits))

        # Invalid luma shapes
        with self.assertRaises(ValueError):
            bw.compute_blur_width(np.zeros((0, 64), dtype=np.float32), sigma_noise=2.0)
        with self.assertRaises(ValueError):
            bw.compute_blur_width(np.zeros((64, 0), dtype=np.float32), sigma_noise=2.0)
        with self.assertRaises(ValueError):
            bw.compute_blur_width(np.zeros((64,), dtype=np.float32), sigma_noise=2.0)
        with self.assertRaises(ValueError):
            bw.compute_blur_width(np.zeros((64, 64, 3), dtype=np.float32), sigma_noise=2.0)

        # Invalid piece_labels
        with self.assertRaises(ValueError):
            bw.compute_blur_width(img, sigma_noise=2.0, piece_labels=np.zeros((32, 32), dtype=np.int32))
        with self.assertRaises(ValueError):
            bw.compute_blur_width(img, sigma_noise=2.0, piece_labels=np.zeros((64, 64, 1), dtype=np.int32))

        # Invalid motion_xy / motion_trust
        with self.assertRaises(ValueError):
            bw.compute_blur_width(img, sigma_noise=2.0, motion_xy=np.zeros((3, 64, 64), dtype=np.float32))
        with self.assertRaises(ValueError):
            bw.compute_blur_width(img, sigma_noise=2.0, motion_xy=np.zeros((64, 64, 3), dtype=np.float32))
        with self.assertRaises(ValueError):
            bw.compute_blur_width(img, sigma_noise=2.0, motion_xy=np.zeros((64,), dtype=np.float32))
        with self.assertRaises(ValueError):
            bw.compute_blur_width(img, sigma_noise=2.0, motion_trust=np.ones((64, 64), dtype=np.float32))

    # -----------------------------------------------------------------------
    # 2. Gaussian Blur Sweep (0.7 .. 8.0 px) x 3 Grain Strengths + Negative Control
    # -----------------------------------------------------------------------

    def test_03_gaussian_blur_sweep_three_grain_levels_and_negative_control(self) -> None:
        bw = self.bw
        sigmas = [0.7, 1.0, 1.5, 2.5, 4.0, 6.0, 8.0]
        grain_levels = [
            ("low", 2.0, 0.25, 0.20),
            ("medium", 8.0, 0.25, 0.20),
            ("heavy", 20.0, 0.45, 0.28),
        ]

        h, w = 224, 224
        for g_idx, (label, sigma_n, abs_tol, rel_tol) in enumerate(grain_levels):
            measured = []
            for s_idx, sigma_true in enumerate(sigmas):
                img = _make_gaussian_edge_frame(
                    h, w, sigma=sigma_true, low=412.0, high=612.0, sigma_noise=sigma_n, seed=1000 + g_idx * 100 + s_idx
                )
                res = bw.compute_blur_width(img, sigma_noise=sigma_n)
                self.assertGreater(int(res.edges.edge_mask.sum()), 25, f"Missing edges at {label}, sigma={sigma_true}")
                med_w = _finite_median(res.edges.width_px, res.edges.edge_mask)
                self.assertTrue(math.isfinite(med_w), f"Non-finite median at {label}, sigma={sigma_true}")
                tol = max(abs_tol, rel_tol * sigma_true)
                self.assertLessEqual(
                    abs(med_w - sigma_true),
                    tol,
                    f"Gaussian accuracy fail ({label}, sigma_n={sigma_n}): true={sigma_true}, got={med_w:.3f}, tol=±{tol:.3f}",
                )
                measured.append(med_w)

            # Strictly monotonic across the entire 0.7..8.0 px ladder
            for i in range(len(sigmas) - 1):
                self.assertGreater(
                    measured[i + 1],
                    measured[i],
                    f"Non-monotonic Gaussian sweep ({label}): {sigmas[i]}->{measured[i]:.3f}, {sigmas[i+1]}->{measured[i+1]:.3f}",
                )

        # grain_var_N == sigma_noise**2 exact equivalence
        probe_img = _make_gaussian_edge_frame(192, 192, sigma=3.0, sigma_noise=8.0, seed=4242)
        res_sigma = bw.compute_blur_width(probe_img, sigma_noise=8.0)
        res_var = bw.compute_blur_width(probe_img, grain_var_N=64.0)
        np.testing.assert_array_equal(res_sigma.edges.edge_mask, res_var.edges.edge_mask)
        np.testing.assert_allclose(res_sigma.edges.width_px, res_var.edges.width_px, rtol=1e-6, atol=1e-6, equal_nan=True)
        np.testing.assert_allclose(res_sigma.edges.confidence, res_var.edges.confidence, rtol=1e-6, atol=1e-6)

        # MANDATORY IN-TEST NEGATIVE CONTROL on heavy-grain sigma=6.0, sigma_n=20.0
        heavy_img = _make_gaussian_edge_frame(224, 224, sigma=6.0, low=412.0, high=612.0, sigma_noise=20.0, seed=7777)
        res_aware = bw.compute_blur_width(heavy_img, sigma_noise=20.0)
        w_aware = _finite_median(res_aware.edges.width_px, res_aware.edges.edge_mask)
        w_naive = _naive_single_scale_zhuo_sim_width(heavy_img, x_center=w // 2, y_slice=slice(24, h - 24))
        self.assertGreater(w_aware, 4.3, f"Noise-aware call failed to recover sigma=6.0 under heavy grain: {w_aware:.3f}")
        self.assertLess(
            w_naive,
            w_aware - 1.5,
            f"Negative control failed: naive uncompensated Zhuo-Sim ({w_naive:.3f}) should severely collapse vs aware ({w_aware:.3f})",
        )

    # -----------------------------------------------------------------------
    # 3. Disc (Pillbox) Blur Sweep (0.7 .. 8.0 px eq std) x 3 Grain Strengths
    # -----------------------------------------------------------------------

    def test_04_disc_pillbox_blur_sweep_three_grain_levels(self) -> None:
        bw = self.bw
        sigma_eqs = [0.7, 1.5, 3.0, 5.0, 8.0]  # disc radius r = 2 * sigma_eq in [1.4 .. 16.0]
        grain_levels = [
            ("low", 2.0),
            ("medium", 8.0),
            ("heavy", 20.0),
        ]

        h, w = 224, 224
        for g_idx, (label, sigma_n) in enumerate(grain_levels):
            measured = []
            for s_idx, s_eq in enumerate(sigma_eqs):
                radius = 2.0 * s_eq
                img = _make_disc_edge_frame(
                    h, w, radius_px=radius, low=412.0, high=612.0, sigma_noise=sigma_n, seed=2000 + g_idx * 100 + s_idx
                )
                res = bw.compute_blur_width(img, sigma_noise=sigma_n)
                self.assertGreater(int(res.edges.edge_mask.sum()), 25, f"Missing disc edges at {label}, s_eq={s_eq}")
                med_w = _finite_median(res.edges.width_px, res.edges.edge_mask)
                self.assertTrue(
                    0.75 * s_eq <= med_w <= 2.0 * s_eq,
                    f"Disc width out of physical bounds ({label}, s_eq={s_eq}, r={radius}): got={med_w:.3f}",
                )
                measured.append(med_w)

            # Strictly monotonic across disc defocus ladder
            for i in range(len(sigma_eqs) - 1):
                self.assertGreater(
                    measured[i + 1],
                    measured[i],
                    f"Non-monotonic disc sweep ({label}): s_eq={sigma_eqs[i]}->{measured[i]:.3f}, {sigma_eqs[i+1]}->{measured[i+1]:.3f}",
                )

            # Strong separation between sharp (0.7) and defocused (4.0 ~ 5.0)
            # measured[0] is s_eq=0.7, measured[2] is s_eq=3.0, measured[3] is s_eq=5.0
            self.assertGreater(
                measured[3] - measured[0],
                3.0,
                f"Insufficient sharp-vs-defocused disc separation ({label}): {measured[0]:.3f} vs {measured[3]:.3f}",
            )

    # -----------------------------------------------------------------------
    # 4. 8-Bit (<< 2) vs 10-Bit Exact Parity + Negative Control
    # -----------------------------------------------------------------------

    def test_05_eight_bit_ten_bit_exact_parity_and_negative_control(self) -> None:
        bw = self.bw
        h, w = 224, 224
        left = _make_stripe_patch(h, w // 2, period=32, sigma=1.0, low=48.0, high=180.0, orientation="vertical")
        right = _make_stripe_patch(h, w - w // 2, period=40, sigma=4.0, low=48.0, high=180.0, orientation="vertical")
        rng = np.random.default_rng(31415)
        s8 = 2.0
        y8_f = np.concatenate([left, right], axis=1) + rng.normal(0.0, s8, size=(h, w)).astype(np.float32)
        y8 = np.clip(np.rint(y8_f), 16, 235).astype(np.uint8)
        y10 = (y8.astype(np.uint16) << 2).astype(np.float32)

        res8 = bw.compute_blur_width(y8, bits=8, sigma_noise=s8)
        res10 = bw.compute_blur_width(y10, bits=10, sigma_noise=4.0 * s8)

        self.assertGreater(int(res8.edges.edge_mask.sum()), 100)
        np.testing.assert_array_equal(res8.edges.edge_mask, res10.edges.edge_mask)
        np.testing.assert_allclose(res8.edges.width_px, res10.edges.width_px, rtol=1e-6, atol=1e-6, equal_nan=True)
        np.testing.assert_allclose(res8.edges.confidence, res10.edges.confidence, rtol=1e-6, atol=1e-6)
        np.testing.assert_allclose(res8.areas.width_px, res10.areas.width_px, rtol=1e-6, atol=1e-6, equal_nan=True)
        np.testing.assert_allclose(res8.frame_sharpest_width_px, res10.frame_sharpest_width_px, rtol=1e-6, atol=1e-6)

        # grain_var_N (* 16.0 scaling) 8-bit vs 10-bit exact parity
        res8_var = bw.compute_blur_width(y8, bits=8, grain_var_N=s8 * s8)
        res10_var = bw.compute_blur_width(y10, bits=10, grain_var_N=16.0 * s8 * s8)
        np.testing.assert_array_equal(res8_var.edges.edge_mask, res10_var.edges.edge_mask)
        np.testing.assert_allclose(res8_var.edges.width_px, res10_var.edges.width_px, rtol=1e-6, atol=1e-6, equal_nan=True)
        np.testing.assert_allclose(res8_var.areas.width_px, res10_var.areas.width_px, rtol=1e-6, atol=1e-6, equal_nan=True)
        np.testing.assert_allclose(res8_var.cells_16px.width_px, res10_var.cells_16px.width_px, rtol=1e-6, atol=1e-6, equal_nan=True)

        # MANDATORY NEGATIVE CONTROL on moderate-contrast frame (A_8bit=28 -> A_10bit=112, s8=2.0):
        # True 10-bit SNR = 14.0 (measurable); unshifted y8 passed as bits=10 drops to SNR = 3.5!
        left_m = _make_stripe_patch(h, w // 2, period=32, sigma=1.0, low=96.0, high=124.0, orientation="vertical")
        right_m = _make_stripe_patch(h, w - w // 2, period=40, sigma=4.0, low=96.0, high=124.0, orientation="vertical")
        rng_m = np.random.default_rng(31416)
        y8_m = np.clip(
            np.rint(np.concatenate([left_m, right_m], axis=1) + rng_m.normal(0.0, s8, size=(h, w)).astype(np.float32)),
            16,
            235,
        ).astype(np.uint8)
        y10_m = (y8_m.astype(np.uint16) << 2).astype(np.float32)

        res8_m = bw.compute_blur_width(y8_m, bits=8, sigma_noise=s8)
        res10_m = bw.compute_blur_width(y10_m, bits=10, sigma_noise=4.0 * s8)
        self.assertGreater(int(res8_m.edges.edge_mask.sum()), 100)
        np.testing.assert_array_equal(res8_m.edges.edge_mask, res10_m.edges.edge_mask)
        np.testing.assert_allclose(res8_m.edges.width_px, res10_m.edges.width_px, rtol=1e-6, atol=1e-6, equal_nan=True)
        np.testing.assert_allclose(res8_m.edges.confidence, res10_m.edges.confidence, rtol=1e-6, atol=1e-6)
        np.testing.assert_allclose(res8_m.areas.width_px, res10_m.areas.width_px, rtol=1e-6, atol=1e-6, equal_nan=True)
        np.testing.assert_allclose(res8_m.frame_sharpest_width_px, res10_m.frame_sharpest_width_px, rtol=1e-6, atol=1e-6)

        res_bad = bw.compute_blur_width(y8_m.astype(np.float32), bits=10, sigma_noise=4.0 * s8)
        edge_diff = int(np.sum(res_bad.edges.edge_mask != res10_m.edges.edge_mask))
        mean_conf_diff = abs(float(np.mean(res_bad.edges.confidence)) - float(np.mean(res10_m.edges.confidence)))
        self.assertTrue(
            edge_diff > 20 or mean_conf_diff > 0.05,
            f"Negative control failed: mis-scaled bits=10 did not diverge (edge_diff={edge_diff}, conf_diff={mean_conf_diff:.4f})",
        )

    # -----------------------------------------------------------------------
    # 5. Exact 24-px 1D Pan Probe (Non-Swamped, Swamped, Piece Recovery, Oblique)
    # -----------------------------------------------------------------------

    def test_06a_pan_24px_non_swamped_optical_parity_and_confidence_drop(self) -> None:
        bw = self.bw
        size = 256
        half = 64
        sigma_opt = 4.5
        # v = (24, 0), shutter_duty = 0.5 -> L_perp = 12 px, sigma_mot = 12/sqrt(12) = 3.464 px
        base = _make_centered_square(size, half_extent=half, sigma_opt=sigma_opt, low=412.0, high=612.0)
        smeared = _apply_horizontal_boxcar(base, length_px=12.0)
        rng = np.random.default_rng(5001)
        sigma_n = 2.0
        noisy = smeared + rng.normal(0.0, sigma_n, size=smeared.shape).astype(np.float32)

        motion_xy = np.zeros((size, size, 2), dtype=np.float32)
        motion_xy[..., 0] = 24.0

        res = bw.compute_blur_width(noisy, sigma_noise=sigma_n, motion_xy=motion_xy, shutter_duty=0.5)

        c = size // 2
        along_roi = np.zeros((size, size), dtype=bool)
        # Top and bottom horizontal edges, away from corners by >= 32 px
        along_roi[c - half - 10 : c - half + 10, c - 32 : c + 32] = True
        along_roi[c + half - 10 : c + half + 10, c - 32 : c + 32] = True
        along_mask = res.edges.edge_mask & along_roi

        across_roi = np.zeros((size, size), dtype=bool)
        # Left and right vertical edges, away from corners by >= 32 px
        across_roi[c - 32 : c + 32, c - half - 12 : c - half + 12] = True
        across_roi[c - 32 : c + 32, c + half - 12 : c + half + 12] = True
        across_mask = res.edges.edge_mask & across_roi

        self.assertGreater(int(along_mask.sum()), 30, "Too few along-pan edges recovered")
        self.assertGreater(int(across_mask.sum()), 30, "Too few across-pan edges recovered")

        w_along = _finite_median(res.edges.width_px, along_mask)
        w_across = _finite_median(res.edges.width_px, across_mask)
        c_along = _finite_median(res.edges.confidence, along_mask)
        c_across = _finite_median(res.edges.confidence, across_mask)

        self.assertAlmostEqual(w_along, sigma_opt, delta=0.55)
        self.assertAlmostEqual(w_across, sigma_opt, delta=0.75)
        self.assertLessEqual(
            abs(w_across - w_along),
            0.6,
            f"Motion compensation failed optical parity: across={w_across:.3f}, along={w_along:.3f}",
        )
        self.assertLess(
            c_across,
            c_along,
            f"Across-pan confidence ({c_across:.3f}) must be strictly lower than along-pan ({c_along:.3f})",
        )

        # Coarse-grid motion_xy resampling contract: (2, Hm, Wm) != (H, W) in full-res px/frame
        motion_coarse = np.zeros((2, size // 16, size // 16), dtype=np.float32)
        motion_coarse[0] = 24.0
        res_coarse = bw.compute_blur_width(noisy, sigma_noise=sigma_n, motion_xy=motion_coarse, shutter_duty=0.5)
        w_along_c = _finite_median(res_coarse.edges.width_px, res_coarse.edges.edge_mask & along_roi)
        w_across_c = _finite_median(res_coarse.edges.width_px, res_coarse.edges.edge_mask & across_roi)
        self.assertLessEqual(abs(w_across_c - w_along_c), 0.6)
        self.assertAlmostEqual(w_across_c, sigma_opt, delta=0.75)

        # MANDATORY IN-TEST NEGATIVE CONTROL on the EXACT same smeared frame with motion_xy=None
        res_raw = bw.compute_blur_width(noisy, sigma_noise=sigma_n, motion_xy=None)
        w_along_raw = _finite_median(res_raw.edges.width_px, res_raw.edges.edge_mask & along_roi)
        w_across_raw = _finite_median(res_raw.edges.width_px, res_raw.edges.edge_mask & across_roi)
        self.assertGreaterEqual(
            w_across_raw - w_along_raw,
            1.0,
            f"Negative control failed: uncompensated across ({w_across_raw:.3f}) vs along ({w_along_raw:.3f}) did not inflate >= 1.0 px",
        )

    def test_06b_pan_24px_swamped_abstention_and_piece_recovery(self) -> None:
        bw = self.bw
        size = 256
        sigma_opt = 1.0
        sigma_n = 2.0

        # Build two labeled pieces on a sharp target smeared by L_perp = 24 px horizontal boxcar:
        #   Piece 1: contains BOTH horizontal (along-pan) AND vertical (across-pan) inner edges.
        #   Piece 2: contains ONLY vertical (across-pan) inner edges.
        base = np.full((size, size), 412.0, dtype=np.float32)
        # Piece 1 inner bright square inside [16:144, 16:144] -> inner square [48:112, 48:112]
        base[48:112, 48:112] = 612.0
        # Piece 2 vertical stripe running full height past label 2 borders -> ONLY vertical inner edges inside [16:240, 172:236]
        base[:, 200:260] = 612.0
        base = _apply_gaussian_blur(base, sigma_opt)

        # Un-panned control for Piece 1
        rng_ctrl = np.random.default_rng(5100)
        ctrl_img = base + rng_ctrl.normal(0.0, sigma_n, size=base.shape).astype(np.float32)

        # Exact 24-px 1D horizontal smear (v=(24, 0), shutter_duty=1.0 -> L_perp=24, sigma_mot=6.93 >> 1.0)
        smeared = _apply_horizontal_boxcar(base, length_px=24.0)
        rng = np.random.default_rng(5100)
        noisy = smeared + rng.normal(0.0, sigma_n, size=smeared.shape).astype(np.float32)

        labels = np.zeros((size, size), dtype=np.int32)
        labels[16:144, 16:144] = 1
        labels[40:216, 168:238] = 2

        motion_xy = np.zeros((size, size, 2), dtype=np.float32)
        motion_xy[..., 0] = 24.0

        res_ctrl = bw.compute_blur_width(ctrl_img, sigma_noise=sigma_n, piece_labels=labels)
        res = bw.compute_blur_width(noisy, sigma_noise=sigma_n, motion_xy=motion_xy, shutter_duty=1.0, piece_labels=labels)

        # Along-pan horizontal edges of Piece 1's inner square (x in [68, 92], away from corners)
        along_roi = np.zeros((size, size), dtype=bool)
        along_roi[42:54, 68:92] = True
        along_roi[106:118, 68:92] = True
        along_mask = res.edges.edge_mask & along_roi
        self.assertGreater(int(along_mask.sum()), 15, "Along-pan edges missing in swamped 24-px pan")
        self.assertAlmostEqual(_finite_median(res.edges.width_px, along_mask), sigma_opt, delta=0.35)
        self.assertGreater(_finite_median(res.edges.confidence, along_mask), 0.6)
        self.assertFalse(bool(np.any(res.edges.motion_swamped_mask & along_roi)))

        # Across-pan vertical edges inside Piece 2 (x near 200, y in [80, 176]) MUST abstain cleanly!
        across_roi = np.zeros((size, size), dtype=bool)
        across_roi[80:176, 186:214] = True
        self.assertTrue(
            bool(np.any(res.edges.motion_swamped_mask & across_roi)),
            "Swamped across-pan edges must set motion_swamped_mask=True",
        )
        swamped_here = res.edges.motion_swamped_mask & across_roi
        self.assertFalse(bool(np.any(res.edges.edge_mask & swamped_here)))
        self.assertTrue(bool(np.all(np.isnan(res.edges.width_px[swamped_here]))))
        self.assertTrue(bool(np.all(res.edges.confidence[swamped_here] == 0.0)))

        # Piece 1 recovers true optical width (~1.0 px) matching un-panned control
        p1 = res.areas.piece_stats[1]
        p1_ctrl = res_ctrl.areas.piece_stats[1]
        self.assertTrue(p1.valid, "Piece 1 has along-pan edges and must recover optical width")
        self.assertAlmostEqual(p1.width_px, p1_ctrl.width_px, delta=0.45)
        self.assertAlmostEqual(p1.width_px, sigma_opt, delta=0.45)

        # Piece 2 (ONLY across-pan edges) MUST report unknown (NEVER fake defocus, NEVER 'sharp')
        p2 = res.areas.piece_stats[2]
        self.assertFalse(p2.valid, "Piece 2 has only swamped across-pan edges -> must be unknown")
        self.assertTrue(math.isnan(p2.width_px))
        self.assertEqual(p2.confidence, 0.0)
        self.assertGreater(p2.motion_swamped_edge_count, 0)

        # MANDATORY IN-TEST NEGATIVE CONTROL: motion_xy=None on exact same frame falsely reports huge optical blur!
        res_raw = bw.compute_blur_width(noisy, sigma_noise=sigma_n, motion_xy=None)
        w_across_raw = _finite_median(res_raw.edges.width_px, res_raw.edges.edge_mask & across_roi)
        self.assertGreaterEqual(
            w_across_raw,
            4.0,
            f"Negative control failed: uncompensated 24-px pan edge should falsely report >= 4.0 px, got {w_across_raw:.3f}",
        )

    def test_06c_oblique_45deg_motion_projection(self) -> None:
        bw = self.bw
        size = 256
        sigma_opt = 4.5
        sigma_n = 2.0
        # Rotated square at 45 deg: edges have normals (+1,+1)/sqrt(2) and (-1,+1)/sqrt(2).
        base = _make_rotated_square(size, half_extent=56.0, sigma_opt=sigma_opt, angle_deg=45.0, low=412.0, high=612.0)
        # v = (16, 16), shutter_duty = 0.5 -> total boxcar shift = (8, 8), L = 8*sqrt(2) = 11.31 px
        smeared = _apply_directional_boxcar(base, dx_total=8.0, dy_total=8.0)
        rng = np.random.default_rng(5200)
        noisy = smeared + rng.normal(0.0, sigma_n, size=smeared.shape).astype(np.float32)

        motion_xy = np.zeros((2, size, size), dtype=np.float32)
        motion_xy[0] = 16.0
        motion_xy[1] = 16.0

        res = bw.compute_blur_width(noisy, sigma_noise=sigma_n, motion_xy=motion_xy, shutter_duty=0.5)

        # Separate edges by |nx + ny| (across diagonal motion) vs |nx - ny| (along diagonal motion)
        dot_along_v = np.abs(res.edges.normal_x + res.edges.normal_y) / math.sqrt(2.0)
        across_mask = res.edges.edge_mask & (dot_along_v > 0.85)
        along_mask = res.edges.edge_mask & (dot_along_v < 0.25)

        self.assertGreater(int(along_mask.sum()), 30, "Too few diagonal along-motion edges")
        self.assertGreater(int(across_mask.sum()), 30, "Too few diagonal across-motion edges")

        w_along = _finite_median(res.edges.width_px, along_mask)
        w_across = _finite_median(res.edges.width_px, across_mask)
        self.assertLessEqual(
            abs(w_across - w_along),
            0.75,
            f"Oblique 45° compensation failed parity: across={w_across:.3f}, along={w_along:.3f}",
        )
        self.assertAlmostEqual(w_across, sigma_opt, delta=0.9)

        # Negative control: uncompensated diagonal motion must inflate across vs along
        res_raw = bw.compute_blur_width(noisy, sigma_noise=sigma_n, motion_xy=None)
        dot_raw = np.abs(res_raw.edges.normal_x + res_raw.edges.normal_y) / math.sqrt(2.0)
        w_along_raw = _finite_median(res_raw.edges.width_px, res_raw.edges.edge_mask & (dot_raw < 0.25))
        w_across_raw = _finite_median(res_raw.edges.width_px, res_raw.edges.edge_mask & (dot_raw > 0.85))
        self.assertGreaterEqual(
            w_across_raw - w_along_raw,
            0.85,
            f"Oblique negative control failed: raw across={w_across_raw:.3f}, raw along={w_along_raw:.3f}",
        )

    # -----------------------------------------------------------------------
    # 6. Areas — Inner-Edges-Only Rule, Unknown != Sharp, Dark/Flat, Label-Free Spread
    # -----------------------------------------------------------------------

    def test_07_inner_edges_only_and_outline_poisoning_negative_control(self) -> None:
        bw = self.bw
        h, w = 256, 256
        img = np.full((h, w), 300.0, dtype=np.float32)

        # Label 0: background with sharp interior stripes (sigma = 1.0), kept clear of label 1 & 2 borders.
        bg_stripes = _make_stripe_patch(h, w, period=28, sigma=1.0, low=220.0, high=420.0, orientation="vertical")
        img[:, :] = bg_stripes

        # Label 1: large foreground [32:160, 32:160] with pure BLURRED interior (sigma = 4.5, NO inner seam!)
        # and RAZOR-SHARP outline against bg_stripes!
        fg1_xs = np.arange(128, dtype=np.float64)
        fg1_prof = _gaussian_step_1d(fg1_xs, 63.5, sigma=4.5, low=540.0, high=740.0)
        img[32:160, 32:160] = np.broadcast_to(fg1_prof[None, :], (128, 128)).copy()
        # Crisp high-contrast outline directly along label 1's perimeter (sharp step: 300 vs 640)
        labels = np.zeros((h, w), dtype=np.int32)
        labels[32:160, 32:160] = 1

        # Label 2: completely FLAT interior [32:160, 180:240] (value 740) with RAZOR-SHARP outline!
        img[32:160, 180:240] = 740.0
        labels[32:160, 180:240] = 2

        # Smooth very lightly at sigma=0.7 ONLY around outlines to stay realistic razor-sharp (0.7 px)
        # while keeping background and inner_blur untouched.
        rng = np.random.default_rng(6001)
        sigma_n = 2.0
        noisy = img + rng.normal(0.0, sigma_n, size=img.shape).astype(np.float32)

        res = bw.compute_blur_width(noisy, sigma_noise=sigma_n, piece_labels=labels)
        ps = res.areas.piece_stats

        # Piece 0 (background): sharp (~1.0 px)
        self.assertTrue(ps[0].valid)
        self.assertAlmostEqual(ps[0].width_px, 1.0, delta=0.45)

        # Piece 1 (blurred interior, razor-sharp outline): MUST stay > 3.2 px, NOT pulled sharp!
        self.assertTrue(ps[1].valid, "Piece 1 has blurred inner edges and must be valid")
        self.assertGreater(
            ps[1].width_px,
            3.2,
            f"Outline poisoning! Piece 1 interior is 4.5 px blurred but got {ps[1].width_px:.3f}",
        )
        self.assertGreater(ps[1].excluded_outline_edge_count, 0, "Sharp outline edges on Piece 1 must be counted as excluded")

        # Piece 2 (flat interior, razor-sharp outline): MUST be unknown, NEVER 'sharp'!
        self.assertFalse(ps[2].valid, "Flat Piece 2 with sharp outline MUST be unknown")
        self.assertTrue(math.isnan(ps[2].width_px))
        self.assertTrue(math.isnan(ps[2].relative_width))
        self.assertTrue(math.isnan(ps[2].excess_width_px))
        self.assertEqual(ps[2].confidence, 0.0)
        self.assertEqual(ps[2].inner_edge_count, 0)
        self.assertGreater(ps[2].excluded_outline_edge_count, 0)

        # AreaBlurMap.inner_edge_mask contract: strictly subset of valid edges, excludes outlines & empty Piece 2
        self.assertTrue(bool(np.all(res.edges.edge_mask[res.areas.inner_edge_mask])))
        self.assertEqual(int(np.sum(res.areas.inner_edge_mask & (labels == 1))), ps[1].inner_edge_count)
        self.assertGreater(ps[1].inner_edge_count, 0)
        self.assertFalse(bool(np.any(res.areas.inner_edge_mask & (labels == 2))))

        # Dense AreaBlurMap checks inside Piece 1 vs Piece 2
        inner1_valid = res.areas.valid[60:132, 60:132]
        self.assertGreater(float(np.mean(inner1_valid)), 0.8)
        self.assertGreater(_finite_median(res.areas.width_px[60:132, 60:132], inner1_valid), 3.2)

        inner2_slice = (slice(48, 144), slice(192, 228))
        self.assertFalse(
            bool(np.any(res.areas.valid[inner2_slice])),
            "Dense AreaBlurMap inside flat Piece 2 must be unknown (valid=False), never 'sharp'!",
        )
        self._assert_full_map_unknown_contract(res.areas, res.areas.valid, "(piece 2 areas)")

        # MANDATORY NEGATIVE CONTROL: prove the sharp-outline trap genuinely exists on Piece 1 & 2 boundaries!
        bound1 = np.zeros((h, w), dtype=bool)
        bound1[30:35, 48:144] = True
        bound1[157:162, 48:144] = True
        bound2 = np.zeros((h, w), dtype=bool)
        bound2[30:35, 192:228] = True
        bound2[157:162, 192:228] = True
        self.assertFalse(bool(np.any(res.areas.inner_edge_mask & (bound1 | bound2))))

        w_b1 = _finite_median(res.edges.width_px, res.edges.edge_mask & bound1)
        w_b2 = _finite_median(res.edges.width_px, res.edges.edge_mask & bound2)
        self.assertLessEqual(w_b1, 1.3, f"Negative control failed: Piece 1 boundary should be razor-sharp, got {w_b1:.3f}")
        self.assertLessEqual(w_b2, 1.3, f"Negative control failed: Piece 2 boundary should be razor-sharp, got {w_b2:.3f}")

    def test_08_dark_flat_and_pure_grain_abstain_as_unknown(self) -> None:
        bw = self.bw
        cases = [
            ("dark_heavy_grain", 68.0, 12.0, 6101),
            ("mid_gray_flat_grain", 512.0, 6.0, 6102),
            ("pure_zero_gradient", 512.0, 0.0, 6103),
        ]
        for name, level, sigma_n, seed in cases:
            img = np.full((192, 192), level, dtype=np.float32)
            if sigma_n > 0.0:
                rng = np.random.default_rng(seed)
                img = np.clip(img + rng.normal(0.0, sigma_n, size=img.shape).astype(np.float32), 0.0, 1023.0)
            res = bw.compute_blur_width(img, sigma_noise=sigma_n)
            frac_unknown = float(np.mean(~res.areas.valid))
            edge_density = float(np.mean(res.edges.edge_mask))
            self.assertGreaterEqual(
                frac_unknown,
                0.98,
                f"{name}: expected >=98% unknown, got {100.0 * frac_unknown:.2f}%",
            )
            self.assertLessEqual(edge_density, 0.002, f"{name}: too many false edges ({edge_density:.5f})")
            self._assert_full_map_unknown_contract(res.edges, res.edges.edge_mask, f"({name} edges)")
            self._assert_full_map_unknown_contract(res.areas, res.areas.valid, f"({name} areas)")
            self._assert_full_map_unknown_contract(res.cells_16px, res.cells_16px.valid, f"({name} cells_16px)")
            if name == "pure_zero_gradient":
                self.assertEqual(int(res.edges.edge_mask.sum()), 0)
                self.assertTrue(math.isnan(res.frame_sharpest_width_px))
                self.assertFalse(bool(np.any(res.areas.valid)))
                self.assertFalse(bool(np.any(res.cells_16px.valid)))

    def test_09_edge_aware_spread_without_labels_keeps_distant_flat_unknown(self) -> None:
        bw = self.bw
        h, w = 224, 320
        img = np.full((h, w), 100.0, dtype=np.float32)
        # Sharp stripes left [0:96], isolated blurred step middle [96:192], distant flat dark right [192:320]
        img[:, 0:96] = _make_stripe_patch(h, 96, period=28, sigma=1.0, low=300.0, high=460.0, orientation="vertical")
        mid_xs = np.arange(96, dtype=np.float64)
        mid_prof = _gaussian_step_1d(mid_xs, 47.5, sigma=4.5, low=580.0, high=780.0)
        img[:, 96:192] = np.broadcast_to(mid_prof[None, :], (h, 96)).copy()
        rng = np.random.default_rng(6200)
        noisy = img + rng.normal(0.0, 2.0, size=img.shape).astype(np.float32)

        res = bw.compute_blur_width(noisy, sigma_noise=2.0, piece_labels=None)
        self.assertEqual(res.areas.piece_stats, {})

        sharp_roi = (slice(32, 192), slice(16, 76))
        blur_roi = (slice(32, 192), slice(116, 176))
        flat_roi = (slice(32, 192), slice(256, 312))

        w_sharp = _finite_median(res.areas.width_px[sharp_roi], res.areas.valid[sharp_roi])
        w_blur = _finite_median(res.areas.width_px[blur_roi], res.areas.valid[blur_roi])
        self.assertTrue(math.isfinite(w_sharp) and math.isfinite(w_blur))
        self.assertGreater(
            w_blur,
            w_sharp + 1.5,
            f"Label-free spread failed separation: blur={w_blur:.3f}, sharp={w_sharp:.3f}",
        )
        self.assertGreater(
            float(np.mean(~res.areas.valid[flat_roi])),
            0.95,
            "Distant flat region far from all edges must remain unknown!",
        )
        self._assert_unknown_contract(
            res.areas.width_px[flat_roi], res.areas.confidence[flat_roi], res.areas.valid[flat_roi], "(distant flat)"
        )

    # -----------------------------------------------------------------------
    # 7. Relative-to-Sharpest-Edges Invariance (Soft Scan vs Sharp Film)
    # -----------------------------------------------------------------------

    def test_10_relative_to_sharpest_edges_soft_scan_invariance(self) -> None:
        bw = self.bw
        h, w = 224, 256
        scene_a = np.zeros((h, w), dtype=np.float32)
        scene_a[:, :128] = _make_stripe_patch(h, 128, period=32, sigma=1.0, low=412.0, high=612.0, orientation="vertical")
        scene_a[:, 128:] = _make_stripe_patch(h, 128, period=64, sigma=3.5, low=412.0, high=612.0, orientation="vertical")
        scene_b = _apply_gaussian_blur(scene_a, sigma=2.0)  # fg -> sqrt(1+4)=2.236, bg -> sqrt(12.25+4)=4.031

        rng_a = np.random.default_rng(7001)
        rng_b = np.random.default_rng(7002)
        res_a = bw.compute_blur_width(scene_a + rng_a.normal(0.0, 2.0, scene_a.shape).astype(np.float32), sigma_noise=2.0)
        res_b = bw.compute_blur_width(scene_b + rng_b.normal(0.0, 2.0, scene_b.shape).astype(np.float32), sigma_noise=2.0)

        # Sharpest plane tracks global softness
        self.assertAlmostEqual(res_a.frame_sharpest_width_px, 1.0, delta=0.35)
        self.assertAlmostEqual(res_b.frame_sharpest_width_px, math.sqrt(5.0), delta=0.45)
        self.assertGreater(res_b.frame_sharpest_width_px, res_a.frame_sharpest_width_px + 0.8)

        # Relative width & excess width on soft scan (Scene B)
        fg_b = np.zeros((h, w), dtype=bool)
        fg_b[24:200, 12:112] = True
        bg_b = np.zeros((h, w), dtype=bool)
        bg_b[24:200, 144:244] = True

        fg_rel = _finite_median(res_b.edges.relative_width, res_b.edges.edge_mask & fg_b)
        bg_rel = _finite_median(res_b.edges.relative_width, res_b.edges.edge_mask & bg_b)
        fg_exc = _finite_median(res_b.edges.excess_width_px, res_b.edges.edge_mask & fg_b)
        bg_exc = _finite_median(res_b.edges.excess_width_px, res_b.edges.edge_mask & bg_b)

        self.assertTrue(0.85 <= fg_rel <= 1.25, f"Soft-scan foreground relative_width={fg_rel:.3f} should be near 1.0")
        self.assertGreater(bg_rel, 1.4, f"Soft-scan background relative_width={bg_rel:.3f} should exceed 1.4")
        self.assertGreater(bg_rel, fg_rel)
        self.assertLessEqual(fg_exc, 0.9, f"Soft-scan foreground excess_width={fg_exc:.3f} should be near 0")
        self.assertTrue(2.2 <= bg_exc <= 4.5, f"Soft-scan background excess_width={bg_exc:.3f} expected ~3.35 px")

    # -----------------------------------------------------------------------
    # 8. All 4 Consumer Adapters (Single Contract)
    # -----------------------------------------------------------------------

    def test_11_all_four_consumers_single_contract(self) -> None:
        bw = self.bw
        h, w = 224, 320
        sigma_n = 2.0

        # ---- Scene 1: Sharp A (left) | Blurred B (right) | Flat Unknown (far right) ----
        img = np.full((h, w), 100.0, dtype=np.float32)
        img[:, 0:112] = _make_stripe_patch(h, 112, period=28, sigma=1.0, low=280.0, high=440.0, orientation="vertical")
        b_xs = np.arange(112, dtype=np.float64)
        b_prof = _gaussian_step_1d(b_xs, 55.5, sigma=4.5, low=600.0, high=780.0)
        img[:, 112:224] = np.broadcast_to(b_prof[None, :], (h, 112)).copy()
        labels = np.zeros((h, w), dtype=np.int32)
        labels[:, 0:112] = 1   # side A (sharp)
        labels[:, 112:224] = 2 # side B (blurred)
        labels[:, 224:320] = 3 # flat unknown

        rng = np.random.default_rng(8001)
        res = bw.compute_blur_width(img + rng.normal(0.0, sigma_n, img.shape).astype(np.float32), sigma_noise=sigma_n, piece_labels=labels)

        # (a) focus_split: NO front/behind opinion, high contrast at sharp/blurred seam, 0 in uniform/unknown
        fs = res.for_focus_split()
        self.assertIsNone(fs.front_behind_opinion, "focus_split MUST NEVER express a front/behind opinion")
        self.assertGreater(fs.cell_px, 0)
        self.assertEqual(fs.split_contrast.shape, fs.width_px.shape)
        self.assertTrue(np.all((fs.split_contrast >= 0.0) & (fs.split_contrast <= 1.0)))
        seam_col = 112 // fs.cell_px
        self.assertGreater(float(np.max(fs.split_contrast[:, max(0, seam_col - 1) : seam_col + 2])), 0.3)
        # Uniform sharp interior far from seam
        self.assertEqual(float(np.median(fs.split_contrast[:, 0:max(1, seam_col - 2)])), 0.0)
        # Unknown flat region
        unk_cells = ~fs.valid
        self.assertTrue(np.any(unk_cells))
        self.assertTrue(np.all(np.isnan(fs.width_px[unk_cells])))
        self.assertTrue(np.all(np.isnan(fs.relative_width[unk_cells])))
        self.assertTrue(np.all(fs.confidence[unk_cells] == 0.0))
        self.assertTrue(np.all(fs.split_contrast[unk_cells] == 0.0))

        # Construct boundary mask along x = 112
        bound_ab = np.zeros((h, w), dtype=bool)
        bound_ab[24:200, 111:114] = True
        side_a = labels == 1
        side_b = labels == 2
        side_unk = labels == 3

        # (b) edge_blur_order: Case 1 — sharp A + sharp outline vs blurred B => vote +1 (A in front)
        ebo1 = res.for_edge_blur_order(bound_ab, side_a, side_b)
        self.assertEqual(ebo1.order_vote.dtype, np.int8)
        self.assertTrue(np.any(ebo1.valid_mask), "Expected valid order votes on sharp-A vs blurred-B seam")
        self.assertFalse(bool(np.any(ebo1.valid_mask & ~bound_ab)), "Votes must stay inside boundary_mask")
        self.assertTrue(bool(np.all(ebo1.order_vote[~ebo1.valid_mask] == 0)))
        self.assertTrue(bool(np.all(ebo1.order_confidence[~ebo1.valid_mask] == 0.0)))
        self.assertTrue(bool(np.all(np.isnan(ebo1.outline_width_px[~bound_ab]))))
        self.assertTrue(bool(np.all((ebo1.order_confidence[ebo1.valid_mask] > 0.0) & (ebo1.order_confidence[ebo1.valid_mask] <= 1.0))))
        self.assertTrue(bool(np.all(np.isfinite(ebo1.outline_width_px[ebo1.valid_mask]))))
        self.assertTrue(bool(np.all(np.isfinite(ebo1.side_a_width_px[ebo1.valid_mask]))))
        self.assertTrue(bool(np.all(np.isfinite(ebo1.side_b_width_px[ebo1.valid_mask]))))
        self.assertGreater(float(np.mean(ebo1.order_vote[ebo1.valid_mask] == 1)), 0.8)
        # Anti-symmetry when swapping side_a and side_b
        ebo1_swap = res.for_edge_blur_order(bound_ab, side_b, side_a)
        self.assertTrue(np.any(ebo1_swap.valid_mask))
        self.assertGreater(float(np.mean(ebo1_swap.order_vote[ebo1_swap.valid_mask] == -1)), 0.8)

        # (c) sharp_pixel: eligible along sharp-vs-blurred seam, sharp_side == +1
        sp1 = res.for_sharp_pixel(bound_ab, side_a, side_b)
        self.assertEqual(sp1.sharp_side.dtype, np.int8)
        self.assertTrue(np.any(sp1.eligible_strip_mask))
        self.assertTrue(np.all(sp1.sharp_side[sp1.eligible_strip_mask] == 1))
        self.assertTrue(np.all((sp1.confidence[sp1.eligible_strip_mask] > 0.0) & (sp1.confidence[sp1.eligible_strip_mask] <= 1.0)))
        self.assertTrue(np.all(np.isfinite(sp1.sharp_width_px[sp1.eligible_strip_mask])))
        self.assertTrue(np.all(np.isfinite(sp1.soft_width_px[sp1.eligible_strip_mask])))
        self.assertTrue(np.all(sp1.sharp_width_px[sp1.eligible_strip_mask] < sp1.soft_width_px[sp1.eligible_strip_mask]))
        # Outside eligible_strip_mask must be strictly unknown (0 side, 0.0 conf, NaN widths)
        sp_out = ~sp1.eligible_strip_mask
        self.assertTrue(bool(np.all(sp1.sharp_side[sp_out] == 0)))
        self.assertTrue(bool(np.all(sp1.confidence[sp_out] == 0.0)))
        self.assertTrue(bool(np.all(np.isnan(sp1.sharp_width_px[sp_out]))))
        self.assertTrue(bool(np.all(np.isnan(sp1.soft_width_px[sp_out]))))
        # Swapped sides -> sharp_side == -1
        sp_swap = res.for_sharp_pixel(bound_ab, side_b, side_a)
        self.assertTrue(np.all(sp_swap.sharp_side[sp_swap.eligible_strip_mask] == -1))

        # Unknown side -> abstain on both edge_blur_order and sharp_pixel
        bound_bu = np.zeros((h, w), dtype=bool)
        bound_bu[24:200, 223:226] = True
        ebo_unk = res.for_edge_blur_order(bound_bu, side_b, side_unk)
        self.assertFalse(bool(np.any(ebo_unk.valid_mask)))
        self.assertTrue(np.all(ebo_unk.order_vote == 0))
        self.assertGreater(sum(ebo_unk.abstain_reasons.values()), 0)

        sp_unk = res.for_sharp_pixel(bound_bu, side_b, side_unk)
        self.assertFalse(bool(np.any(sp_unk.eligible_strip_mask)))
        self.assertTrue(np.all(sp_unk.sharp_side == 0))
        self.assertTrue(np.all(sp_unk.confidence == 0.0))

        # (d) rim_ramp: sharp front small, blurred front wide (<= 16 px), unknown front NaN/invalid
        rim_default = res.for_rim_ramp()
        rim_sharp = res.for_rim_ramp(front_mask=side_a)
        rim_sharp_bound = res.for_rim_ramp(front_mask=side_a, boundary_mask=bound_ab)
        rim_blur = res.for_rim_ramp(front_mask=side_b)
        rim_unk = res.for_rim_ramp(front_mask=side_unk)
        for tag, r_view in (
            ("default", rim_default),
            ("sharp", rim_sharp),
            ("sharp_bound", rim_sharp_bound),
            ("blur", rim_blur),
            ("unk", rim_unk),
        ):
            self._assert_unknown_contract(r_view.rim_half_width_px, r_view.confidence, r_view.valid, f"(rim {tag})")
            if np.any(r_view.valid):
                self.assertTrue(bool(np.all(np.isfinite(r_view.rim_half_width_px[r_view.valid]))))
                self.assertLessEqual(float(np.max(r_view.rim_half_width_px[r_view.valid])), bw.MAX_RIM_HALF_WIDTH_PX)
        w_rim_sharp = _finite_median(rim_sharp.rim_half_width_px, rim_sharp.valid & side_a)
        w_rim_blur = _finite_median(rim_blur.rim_half_width_px, rim_blur.valid & side_b)
        self.assertAlmostEqual(w_rim_sharp, bw.RIM_ALPHA_97_Z * 1.0, delta=0.8)
        self.assertGreater(w_rim_blur, w_rim_sharp + 3.0)
        self.assertLessEqual(float(np.nanmax(rim_blur.rim_half_width_px)), bw.MAX_RIM_HALF_WIDTH_PX)
        self.assertFalse(bool(np.any(rim_unk.valid & side_unk)))

        # ---- Scene 2: Case 2 — blurred outline matching blurred side B => vote -1 (B in front per contract!) ----
        # Keep side A's sharp edge at x=55.5 and side B's blurred edge at x=167.5 (both 56 px from x=111.5)
        # so the outline at x=111.5 is a pure uncontaminated sigma=4.5 step (430 -> 600) matching side B!
        xs = np.arange(224, dtype=np.float64)
        a_prof2 = _gaussian_step_1d(xs, 55.5, sigma=1.0, low=250.0, high=430.0)
        a_tex = np.broadcast_to(a_prof2[None, :], (h, 224)).copy()
        step_blur = _gaussian_step_1d(xs, 111.5, sigma=4.5, low=0.0, high=1.0)[None, :]
        b_prof2 = _gaussian_step_1d(xs, 167.5, sigma=4.5, low=600.0, high=780.0)
        b_tex = np.broadcast_to(b_prof2[None, :], (h, 224)).copy()
        img2 = a_tex * (1.0 - step_blur) + b_tex * step_blur
        lbl2 = np.zeros((h, 224), dtype=np.int32)
        lbl2[:, 0:112] = 1
        lbl2[:, 112:224] = 2
        res2 = bw.compute_blur_width(
            img2 + np.random.default_rng(8002).normal(0.0, sigma_n, img2.shape).astype(np.float32),
            sigma_noise=sigma_n,
            piece_labels=lbl2,
        )
        bound2 = np.zeros((h, 224), dtype=bool)
        bound2[24:200, 108:116] = True
        ebo2 = res2.for_edge_blur_order(bound2, lbl2 == 1, lbl2 == 2)
        self.assertTrue(np.any(ebo2.valid_mask), "Expected valid order votes on blurred-outline case")
        self.assertGreater(float(np.mean(ebo2.order_vote[ebo2.valid_mask] == -1)), 0.8)

        # ---- Scene 3: Equal blur on both sides => abstain with reasons ----
        img3 = np.zeros((h, 224), dtype=np.float32)
        img3[:, 0:112] = _make_stripe_patch(h, 112, period=28, sigma=1.5, low=260.0, high=420.0, orientation="vertical")
        img3[:, 112:224] = _make_stripe_patch(h, 112, period=28, sigma=1.5, low=600.0, high=760.0, orientation="vertical")
        res3 = bw.compute_blur_width(
            img3 + np.random.default_rng(8003).normal(0.0, sigma_n, img3.shape).astype(np.float32),
            sigma_noise=sigma_n,
            piece_labels=lbl2,
        )
        ebo3 = res3.for_edge_blur_order(bound2, lbl2 == 1, lbl2 == 2)
        self.assertFalse(bool(np.any(ebo3.valid_mask)), "Equal-blur sides must abstain in edge_blur_order")
        self.assertTrue(np.all(ebo3.order_vote == 0))
        self.assertGreater(sum(ebo3.abstain_reasons.values()), 0)
        sp3 = res3.for_sharp_pixel(bound2, lbl2 == 1, lbl2 == 2)
        self.assertFalse(bool(np.any(sp3.eligible_strip_mask)), "Equal-blur sides must not be eligible in sharp_pixel")

    # -----------------------------------------------------------------------
    # 9. Non-Finite Isolation, Untrusted Motion, Odd Prime & 4K Geometry
    # -----------------------------------------------------------------------

    def test_12_non_finite_isolation_and_untrusted_motion(self) -> None:
        bw = self.bw
        h, w = 192, 256
        clean = _make_stripe_patch(h, w, period=32, sigma=2.0, low=412.0, high=612.0, orientation="vertical")
        rng = np.random.default_rng(9001)
        clean = clean + rng.normal(0.0, 2.0, clean.shape).astype(np.float32)

        # (a) Localized NaN / +Inf in luma
        bad_luma = clean.copy()
        bad_luma[20:36, 20:36] = np.nan
        bad_luma[20:36, 60:76] = np.inf
        res_luma = bw.compute_blur_width(bad_luma, sigma_noise=2.0)
        self.assertFalse(bool(np.any(res_luma.edges.edge_mask[20:36, 20:36])))
        self.assertFalse(bool(np.any(res_luma.edges.edge_mask[20:36, 60:76])))
        self._assert_unknown_contract(res_luma.edges.width_px, res_luma.edges.confidence, res_luma.edges.edge_mask, "(bad luma)")
        far_mask = res_luma.edges.edge_mask[112:176, 128:240]
        self.assertGreater(int(far_mask.sum()), 30)
        self.assertAlmostEqual(_finite_median(res_luma.edges.width_px[112:176, 128:240], far_mask), 2.0, delta=0.45)

        # (b) Localized NaN / +Inf in 2D sigma_noise
        nmap = np.full((h, w), 2.0, dtype=np.float32)
        nmap[20:36, 20:36] = np.nan
        nmap[20:36, 60:76] = np.inf
        res_nmap = bw.compute_blur_width(clean, sigma_noise=nmap)
        self.assertFalse(bool(np.any(res_nmap.edges.edge_mask[20:36, 20:36])))
        self.assertFalse(bool(np.any(res_nmap.edges.edge_mask[20:36, 60:76])))
        self.assertAlmostEqual(
            _finite_median(res_nmap.edges.width_px[112:176, 128:240], res_nmap.edges.edge_mask[112:176, 128:240]),
            2.0,
            delta=0.45,
        )

        # (c) Localized NaN in motion_xy and untrusted motion (trust < 0.5 with garbage 1000 px vector!)
        motion = np.zeros((h, w, 2), dtype=np.float32)
        motion[20:48, 20:64, :] = np.nan
        motion[20:48, 120:180, 0] = 1000.0
        motion[20:48, 120:180, 1] = -1000.0
        trust = np.ones((h, w), dtype=np.float32)
        trust[20:48, 120:180] = 0.25  # below 0.5 threshold
        res_mot = bw.compute_blur_width(clean, sigma_noise=2.0, motion_xy=motion, motion_trust=trust)
        self.assertFalse(bool(np.any(res_mot.edges.edge_mask[20:48, 20:64])))
        self.assertFalse(bool(np.any(res_mot.edges.edge_mask[20:48, 120:180])))
        self._assert_unknown_contract(res_mot.edges.width_px, res_mot.edges.confidence, res_mot.edges.edge_mask, "(bad motion)")
        self.assertAlmostEqual(
            _finite_median(res_mot.edges.width_px[112:176, 128:240], res_mot.edges.edge_mask[112:176, 128:240]),
            2.0,
            delta=0.45,
        )

    def test_13_odd_prime_and_4k_uhd_geometry(self) -> None:
        bw = self.bw

        # Odd prime dimensions: 137 x 193
        odd = _make_gaussian_edge_frame(137, 193, sigma=2.0, sigma_noise=2.0, seed=9100)
        res_odd = bw.compute_blur_width(odd, sigma_noise=2.0)
        self.assertEqual((res_odd.height, res_odd.width), (137, 193))
        self.assertEqual(res_odd.edges.width_px.shape, (137, 193))
        self.assertEqual(res_odd.areas.width_px.shape, (137, 193))
        self.assertAlmostEqual(_finite_median(res_odd.edges.width_px, res_odd.edges.edge_mask), 2.0, delta=0.45)
        fs_odd = res_odd.for_focus_split()
        self.assertEqual(fs_odd.width_px.shape, fs_odd.split_contrast.shape)
        self.assertEqual(fs_odd.width_px.shape, fs_odd.valid.shape)

        # Lightweight 4K UHD (2160 x 3840) geometry & runtime check
        h4k, w4k = 2160, 3840
        xs = np.arange(w4k, dtype=np.float64)
        prof = _gaussian_step_1d(xs, (w4k - 1) * 0.5, sigma=2.0, low=412.0, high=612.0)
        img4k = np.broadcast_to(prof[None, :], (h4k, w4k)).copy()
        t0 = time.perf_counter()
        res4k = bw.compute_blur_width(img4k, sigma_noise=0.0)
        elapsed_s = time.perf_counter() - t0
        self.assertEqual((res4k.height, res4k.width), (h4k, w4k))
        self.assertEqual(res4k.block_px, 32)
        self.assertEqual(res4k.edges.width_px.shape, (h4k, w4k))
        self.assertEqual(res4k.areas.width_px.shape, (h4k, w4k))
        self.assertEqual(res4k.cells_16px.cell_px, bw.TD_CELL_PX)
        g4k = res4k.cells_16px
        g4k_td = res4k.for_td_protect_focus()
        self.assertEqual(g4k_td.cell_px, 16)
        for field in ("width_px", "relative_width", "excess_width_px", "confidence", "valid"):
            self.assertEqual(getattr(g4k, field).shape, (135, 240))
            np.testing.assert_array_equal(getattr(g4k, field), getattr(g4k_td, field))
        self._assert_full_map_unknown_contract(g4k, g4k.valid, "(4K cells_16px)")
        # Distant left/right 4K columns far from center edge (x=1919.5 -> cx=119..120) must remain unmeasured (unknown)
        self.assertFalse(bool(np.any(g4k.valid[:, :60])))
        self.assertFalse(bool(np.any(g4k.valid[:, 180:])))
        self.assertTrue(bool(np.any(g4k.valid[:, 119:121])))
        self.assertAlmostEqual(_finite_median(g4k.width_px[:, 119:121], g4k.valid[:, 119:121]), 2.0, delta=0.4)
        self.assertAlmostEqual(_finite_median(res4k.edges.width_px, res4k.edges.edge_mask), 2.0, delta=0.35)
        # Pure-CPU prototype hang guard ONLY (NOT GPU card_ms_est; GPU timing is verified separately on RTX hardware).
        self.assertLess(
            elapsed_s,
            15.0,
            f"Pure-CPU prototype hang guard exceeded on 4K frame (NOT GPU card_ms_est): {elapsed_s:.2f}s",
        )

    def test_14_partial_edge_block_grid_noise_alignment(self) -> None:
        """VP-V partial-edge block invariant (analogous to 4K 2160 = 67*32 + 16).

        At H=772, W=128, RegionEvidence::BlockSizeFor(772) == 16 gives a (49, 8) block grid
        where bottom block row by=48 is a 4-px partial block [768..772), while by=47 spans
        [752..768). Exact y // B indexing keeps [758..766) strictly clean when by=48 is NaN;
        buggy uniform cv2.resize(INTER_NEAREST) stretches by=48 up to y=756 and kills by=47.
        """
        bw = self.bw
        h, w = 772, 128
        b_px = 16
        gh, gw = (h + b_px - 1) // b_px, (w + b_px - 1) // b_px
        self.assertEqual((gh, gw), (49, 8))

        sigma_true = 1.5
        img = _make_gaussian_edge_frame(
            h, w, sigma=sigma_true, low=412.0, high=612.0, orientation="vertical", sigma_noise=2.0, seed=9400
        )

        # Block-grid noise map: clean 2.0 everywhere except full interior row by=14 and partial bottom row by=48.
        block_noise = np.full((gh, gw), 2.0, dtype=np.float32)
        block_noise[14, :] = np.nan  # [224..240)
        block_noise[48, :] = np.nan  # [768..772) partial 4-px row

        res = bw.compute_blur_width(img, sigma_noise=block_noise)
        self.assertEqual(res.block_px, b_px)

        # Full interior tainted block row by=14 [224..240) must abstain cleanly.
        self.assertFalse(bool(np.any(res.edges.edge_mask[224:240, :])))
        self._assert_unknown_contract(
            res.edges.width_px[224:240, :],
            res.edges.confidence[224:240, :],
            res.edges.edge_mask[224:240, :],
            "(tainted block row by=14)",
        )
        # Adjacent clean rows [210..222) and [242..254) stay valid & accurate.
        self.assertGreater(int(res.edges.edge_mask[210:222, :].sum()), 0)
        self.assertGreater(int(res.edges.edge_mask[242:254, :].sum()), 0)
        self.assertAlmostEqual(_finite_median(res.edges.width_px[210:222, :], res.edges.edge_mask[210:222, :]), sigma_true, delta=0.45)
        self.assertAlmostEqual(_finite_median(res.edges.width_px[242:254, :], res.edges.edge_mask[242:254, :]), sigma_true, delta=0.45)

        # Partial bottom block row by=48 [768..772) MUST be strictly invalid.
        self.assertFalse(bool(np.any(res.edges.edge_mask[768:772, :])))
        self._assert_unknown_contract(
            res.edges.width_px[768:772, :],
            res.edges.confidence[768:772, :],
            res.edges.edge_mask[768:772, :],
            "(tainted partial row by=48)",
        )

        # Clean tail of block row by=47 [758..766) MUST remain valid & accurate!
        tail_mask = res.edges.edge_mask[758:766, :]
        self.assertGreater(int(tail_mask.sum()), 0, "Partial-block bleed killed clean rows [758..766) of by=47!")
        row_valid = np.any(tail_mask, axis=1)
        self.assertTrue(
            bool(np.all(row_valid)),
            f"Expected every clean row in [758..766) of by=47 to retain valid edges, got {row_valid.tolist()}",
        )
        self.assertAlmostEqual(
            _finite_median(res.edges.width_px[758:766, :], tail_mask),
            sigma_true,
            delta=0.45,
        )

        # MANDATORY IN-TEST NEGATIVE CONTROL: prove uniform cv2.resize(INTER_NEAREST) bleeds NaN into [758..766)!
        naive_upsampled = cv2.resize(block_noise, (w, h), interpolation=cv2.INTER_NEAREST)
        self.assertTrue(
            bool(np.all(np.isnan(naive_upsampled[758:766, :]))),
            "Negative control failed: INTER_NEAREST should wrongly smear by=48 NaN across [758..766)",
        )

    def test_15_entry36_16px_cell_grid_for_td_protect_focus(self) -> None:
        """Entry #36 contract: TD_CELL_PX=16 CellBlurGrid (`cells_16px` / `for_td_protect_focus`)."""
        bw = self.bw
        self.assertEqual(bw.TD_CELL_PX, 16)

        def _assert_cell_unknown_contract(grid: object, mask: np.ndarray, msg: str) -> None:
            if np.any(mask):
                self.assertTrue(bool(np.all(np.isnan(grid.width_px[mask]))), f"unknown width_px must be NaN {msg}")
                self.assertTrue(bool(np.all(np.isnan(grid.relative_width[mask]))), f"unknown relative_width must be NaN {msg}")
                self.assertTrue(bool(np.all(np.isnan(grid.excess_width_px[mask]))), f"unknown excess_width_px must be NaN {msg}")
                self.assertTrue(bool(np.all(grid.confidence[mask] == 0.0)), f"unknown confidence must be 0.0 {msg}")

        # 1. Exact (ceil(H/16), ceil(W/16)) shapes across non-multiple cinema/test dimensions + accessor parity.
        shape_cases = [
            (137, 193, 9, 13),
            (858, 266, 54, 17),   # Cosmos 858 height (53*16+10) + non-multiple width (16*16+10)
            (1080, 197, 68, 13),  # 1080p height (67*16+8) + non-multiple width
            (800, 197, 50, 13),   # ToS 800 height + non-multiple width
        ]
        for h_s, w_s, ch_exp, cw_exp in shape_cases:
            frame = _make_gaussian_edge_frame(h_s, w_s, sigma=2.0, sigma_noise=0.0)
            r = bw.compute_blur_width(frame, sigma_noise=0.0)
            g = r.cells_16px
            g_td = r.for_td_protect_focus()
            self.assertEqual(g.cell_px, 16)
            self.assertEqual(g_td.cell_px, 16)
            for field in ("width_px", "relative_width", "excess_width_px", "confidence", "valid"):
                arr = getattr(g, field)
                arr_td = getattr(g_td, field)
                self.assertEqual(arr.shape, (ch_exp, cw_exp), f"Shape mismatch for {field} at ({h_s},{w_s})")
                np.testing.assert_array_equal(arr, arr_td)
            _assert_cell_unknown_contract(g, ~g.valid, f"(shape {h_s}x{w_s})")

        # 1b. Non-multiple partial-cell spatial & inner-edge check on 858x266 (partial bottom row cy=53 [848..858),
        #     partial right col cx=16 [256..266)).
        h_nm, w_nm = 858, 266
        nm_img = np.full((h_nm, w_nm), 512.0, dtype=np.float32)
        nm_img[0:400, :] = _make_stripe_patch(400, w_nm, period=28, sigma=1.0, low=220.0, high=420.0, orientation="vertical")
        nm_xs = np.arange(w_nm, dtype=np.float64)
        nm_img[704:858, :] = np.broadcast_to(
            _gaussian_step_1d(nm_xs, 128.0, sigma=4.5, low=560.0, high=760.0)[None, :], (154, w_nm)
        ).copy()
        nm_labels = np.zeros((h_nm, w_nm), dtype=np.int32)
        nm_labels[0:400, :] = 1    # sharp interior
        nm_labels[400:704, :] = 2  # flat interior bounded by sharp horizontal outlines at y=400 & y=704
        nm_labels[704:858, :] = 3  # blurred 4.5 px vertical edge extending through partial bottom row [848..858)
        res_nm = bw.compute_blur_width(
            nm_img + np.random.default_rng(9500).normal(0.0, 2.0, nm_img.shape).astype(np.float32),
            sigma_noise=2.0,
            piece_labels=nm_labels,
        )
        gnm = res_nm.cells_16px
        self.assertEqual(gnm.width_px.shape, (54, 17))
        _assert_cell_unknown_contract(gnm, ~gnm.valid, "(858x266 partial cells)")
        # Flat Piece 2 interior cells (including partial right col cx=16) must stay strictly unknown
        self.assertFalse(bool(np.any(gnm.valid[27:42, :])))
        # Partial bottom cell row cy=53 [848..858) straddling blurred edge x=128 (cx=7..8) must be valid & blurred
        self.assertTrue(bool(np.any(gnm.valid[53, 7:9])), "Partial bottom 16-px cell row cy=53 was truncated or unpopulated")
        self.assertGreater(_finite_median(gnm.width_px[53, 7:9], gnm.valid[53, 7:9]), 3.2)
        self.assertAlmostEqual(_finite_median(gnm.width_px[2:22, 2:15], gnm.valid[2:22, 2:15]), 1.0, delta=0.45)

        # 2. Strict unknown != sharp on dark/flat/grainy frame.
        rng_d = np.random.default_rng(9501)
        dark = np.clip(68.0 + rng_d.normal(0.0, 12.0, size=(192, 192)).astype(np.float32), 0.0, 1023.0)
        res_dark = bw.compute_blur_width(dark, sigma_noise=12.0)
        gd = res_dark.cells_16px
        self.assertGreaterEqual(float(np.mean(~gd.valid)), 0.98)
        _assert_cell_unknown_contract(gd, ~gd.valid, "(dark grainy frame)")

        # 3. Inner-edges-only anti-outline-poisoning + sharp/blurred separation on cells_16px.
        h, w = 256, 256
        img = _make_stripe_patch(h, w, period=28, sigma=1.0, low=220.0, high=420.0, orientation="vertical")
        fg1_xs = np.arange(128, dtype=np.float64)
        fg1_prof = _gaussian_step_1d(fg1_xs, 63.5, sigma=4.5, low=540.0, high=740.0)
        img[32:160, 32:160] = np.broadcast_to(fg1_prof[None, :], (128, 128)).copy()
        img[32:160, 180:240] = 740.0
        labels = np.zeros((h, w), dtype=np.int32)
        labels[32:160, 32:160] = 1
        labels[32:160, 180:240] = 2

        rng_p = np.random.default_rng(9502)
        noisy = img + rng_p.normal(0.0, 2.0, size=img.shape).astype(np.float32)
        res_p = bw.compute_blur_width(noisy, sigma_noise=2.0, piece_labels=labels)
        gp = res_p.cells_16px

        # Interior 16-px cells of Piece 1 ([64..128, 64..128]) must be valid & blurred (> 3.2 px).
        p1_cells = (slice(4, 8), slice(4, 8))
        self.assertTrue(bool(np.all(gp.valid[p1_cells])), "Interior 16-px cells of Piece 1 must be valid")
        w_p1_cells = _finite_median(gp.width_px[p1_cells], gp.valid[p1_cells])
        self.assertGreater(w_p1_cells, 3.2, f"Outline poisoned Piece 1 cells_16px: {w_p1_cells:.3f}")

        # Interior 16-px cells of Piece 2 ([48..144, 192..224]) must be strictly unknown.
        p2_cells = (slice(3, 9), slice(12, 14))
        self.assertFalse(bool(np.any(gp.valid[p2_cells])), "Flat Piece 2 cells_16px must be unknown, never 'sharp'")
        self.assertTrue(bool(np.all(np.isnan(gp.width_px[p2_cells]))))
        self.assertTrue(bool(np.all(np.isnan(gp.relative_width[p2_cells]))))
        self.assertTrue(bool(np.all(np.isnan(gp.excess_width_px[p2_cells]))))
        self.assertTrue(bool(np.all(gp.confidence[p2_cells] == 0.0)))

        # Sharp background cells ([192..240, 16..240]) vs blurred Piece 1 cells separation.
        bg_cells = (slice(12, 15), slice(1, 15))
        w_bg_cells = _finite_median(gp.width_px[bg_cells], gp.valid[bg_cells])
        self.assertAlmostEqual(w_bg_cells, 1.0, delta=0.45)
        self.assertGreater(w_p1_cells - w_bg_cells, 2.2)

        # Consistency with for_focus_split(cell_px=16).
        fs16 = res_p.for_focus_split(cell_px=16)
        self.assertEqual(fs16.cell_px, 16)
        np.testing.assert_array_equal(gp.valid, fs16.valid)
        np.testing.assert_allclose(gp.width_px, fs16.width_px, rtol=1e-6, atol=1e-6, equal_nan=True)
        np.testing.assert_allclose(gp.relative_width, fs16.relative_width, rtol=1e-6, atol=1e-6, equal_nan=True)
        np.testing.assert_allclose(gp.confidence, fs16.confidence, rtol=1e-6, atol=1e-6)

        # MANDATORY NEGATIVE CONTROL: boundary edges of Pieces 1 & 2 genuinely measure sharp (<= 1.3 px).
        b1 = np.zeros((h, w), dtype=bool)
        b1[30:35, 48:144] = True
        b1[157:162, 48:144] = True
        b2 = np.zeros((h, w), dtype=bool)
        b2[30:35, 192:228] = True
        b2[157:162, 192:228] = True
        self.assertLessEqual(_finite_median(res_p.edges.width_px, res_p.edges.edge_mask & b1), 1.3)
        self.assertLessEqual(_finite_median(res_p.edges.width_px, res_p.edges.edge_mask & b2), 1.3)

        # 4. Exact 8-bit (<< 2) vs 10-bit parity on cells_16px.
        left8 = _make_stripe_patch(192, 96, period=32, sigma=1.0, low=48.0, high=180.0, orientation="vertical")
        right8 = _make_stripe_patch(192, 96, period=40, sigma=4.0, low=48.0, high=180.0, orientation="vertical")
        rng8 = np.random.default_rng(9503)
        s8 = 2.0
        y8 = np.clip(np.rint(np.concatenate([left8, right8], axis=1) + rng8.normal(0.0, s8, size=(192, 192)).astype(np.float32)), 16, 235).astype(np.uint8)
        y10 = (y8.astype(np.uint16) << 2).astype(np.float32)
        g8 = bw.compute_blur_width(y8, bits=8, sigma_noise=s8).cells_16px
        g10 = bw.compute_blur_width(y10, bits=10, sigma_noise=4.0 * s8).cells_16px
        np.testing.assert_array_equal(g8.valid, g10.valid)
        np.testing.assert_allclose(g8.width_px, g10.width_px, rtol=1e-6, atol=1e-6, equal_nan=True)
        np.testing.assert_allclose(g8.relative_width, g10.relative_width, rtol=1e-6, atol=1e-6, equal_nan=True)
        np.testing.assert_allclose(g8.excess_width_px, g10.excess_width_px, rtol=1e-6, atol=1e-6, equal_nan=True)
        np.testing.assert_allclose(g8.confidence, g10.confidence, rtol=1e-6, atol=1e-6)

    # -----------------------------------------------------------------------
    # 10. Adversarial Physics: Sharp 3D-Shaded Object vs Defocused Background,
    #     Out-of-Range Illumination Ramp Abstention, and Static AST Hygiene Lint
    # -----------------------------------------------------------------------

    def test_16_sharp_shaded_object_vs_defocused_background(self) -> None:
        """Sharp in-focus 3D-shaded object (curved dome + sharp 1.0 px features) vs 4.5 px defocused bg."""
        bw = self.bw
        h, w = 256, 384
        w_half = w // 2  # 192
        sigma_n = 2.0

        # ---- Left region [0:192]: smooth curved Lambertian dome (A=240, R=48 px) + sharp 1.0 px bars ----
        yy_l, xx_l = np.mgrid[0:h, 0:w_half].astype(np.float64)
        dome = 220.0 + 240.0 * np.exp(-0.5 * ((xx_l - 96.0) ** 2 + (yy_l - 128.0) ** 2) / (48.0 ** 2))
        bars = np.zeros((h, w_half), dtype=np.float32)
        # Upper-half crisp 24-px-wide vertical bars on the dome flanks & summit
        v_bars = ((24, 48), (72, 96), (120, 144))
        for x0, x1 in v_bars:
            bars[28:120, x0:x1] = 120.0
        # Lower-half crisp 24-px-tall horizontal bars across the dome's lower slope
        h_bars = ((144, 168), (192, 216))
        for y0, y1 in h_bars:
            bars[y0:y1, 24:164] = 120.0
        left_clean = _apply_gaussian_blur((dome + bars).astype(np.float32), sigma=1.0)

        # ---- Right region [192:384]: periodic step stripes optically defocused by Gaussian sigma = 4.5 px ----
        right_clean = _make_stripe_patch(
            h, w - w_half, period=56, sigma=4.5, low=280.0, high=540.0, orientation="vertical"
        )

        scene_clean = np.concatenate([left_clean, right_clean], axis=1)
        rng_scene = np.random.default_rng(9601)
        scene_noisy = scene_clean + rng_scene.normal(0.0, sigma_n, size=scene_clean.shape).astype(np.float32)

        res = bw.compute_blur_width(scene_noisy, sigma_noise=sigma_n)

        # 1. No coarse-scale hijacking on fine sharp 1.0 px edges inside the sloped Lambertian dome.
        sharp_feature_roi = np.zeros((h, w), dtype=bool)
        for x0, x1 in v_bars:
            sharp_feature_roi[38:110, x0 - 3 : x0 + 4] = True
            sharp_feature_roi[38:110, x1 - 3 : x1 + 4] = True
        for y0, y1 in h_bars:
            sharp_feature_roi[y0 - 3 : y0 + 4, 34:154] = True
            sharp_feature_roi[y1 - 3 : y1 + 4, 34:154] = True

        sharp_edges = res.edges.edge_mask & sharp_feature_roi
        self.assertGreater(int(sharp_edges.sum()), 200, "Too few valid edges detected on sharp 1.0 px dome features")
        w_sharp_feat = _finite_median(res.edges.width_px, sharp_edges)
        self.assertLessEqual(
            w_sharp_feat,
            1.45,
            f"Coarse-scale illumination gradient hijacked sharp 1.0 px features: median={w_sharp_feat:.3f} px",
        )

        # 2. Optical lower-envelope separation on BOTH areas AND cells_16px (label-free).
        left_area_roi = (slice(32, 224), slice(24, 156))
        right_area_roi = (slice(32, 224), slice(216, 360))
        w_left_area = _finite_median(res.areas.width_px[left_area_roi], res.areas.valid[left_area_roi])
        w_right_area = _finite_median(res.areas.width_px[right_area_roi], res.areas.valid[right_area_roi])
        self.assertTrue(math.isfinite(w_left_area) and math.isfinite(w_right_area))
        self.assertLessEqual(w_left_area, 2.25, f"Left sharp-shaded areas.width_px too high: {w_left_area:.3f}")
        self.assertTrue(
            3.9 <= w_right_area <= 5.1,
            f"Right defocused areas.width_px out of [3.9, 5.1]: {w_right_area:.3f}",
        )
        self.assertGreaterEqual(
            w_right_area / w_left_area,
            1.85,
            f"Insufficient areas separation ratio: right={w_right_area:.3f}, left={w_left_area:.3f}",
        )

        g16 = res.cells_16px
        left_cell_roi = (slice(2, 14), slice(2, 10))
        right_cell_roi = (slice(2, 14), slice(14, 22))
        w_left_cells = _finite_median(g16.width_px[left_cell_roi], g16.valid[left_cell_roi])
        w_right_cells = _finite_median(g16.width_px[right_cell_roi], g16.valid[right_cell_roi])
        self.assertTrue(math.isfinite(w_left_cells) and math.isfinite(w_right_cells))
        self.assertLessEqual(w_left_cells, 2.25, f"Left sharp-shaded cells_16px.width_px too high: {w_left_cells:.3f}")
        self.assertTrue(
            3.9 <= w_right_cells <= 5.1,
            f"Right defocused cells_16px.width_px out of [3.9, 5.1]: {w_right_cells:.3f}",
        )
        self.assertGreaterEqual(
            w_right_cells / w_left_cells,
            1.85,
            f"Insufficient cells_16px separation ratio: right={w_right_cells:.3f}, left={w_left_cells:.3f}",
        )

        # Labeled piece mode (piece_labels): Piece 1 = left sharp-shaded object, Piece 2 = right defocused bg.
        labels = np.ones((h, w), dtype=np.int32)
        labels[:, w_half:] = 2
        res_lbl = bw.compute_blur_width(scene_noisy, sigma_noise=sigma_n, piece_labels=labels)
        p1 = res_lbl.areas.piece_stats[1]
        p2 = res_lbl.areas.piece_stats[2]
        self.assertTrue(p1.valid and p2.valid)
        self.assertLessEqual(p1.width_px, 2.25, f"Piece 1 (sharp-shaded) width_px too high: {p1.width_px:.3f}")
        self.assertTrue(
            3.9 <= p2.width_px <= 5.1,
            f"Piece 2 (4.5 px defocused) width_px out of [3.9, 5.1]: {p2.width_px:.3f}",
        )
        self.assertGreaterEqual(
            p2.width_px / p1.width_px,
            1.85,
            f"Insufficient PieceBlurSummary separation ratio: right={p2.width_px:.3f}, left={p1.width_px:.3f}",
        )

        # 3. Zero uniform-blur bias: pure uniform 4.5 px optically blurred control frame (same noise = 2.0).
        uni_clean = _make_stripe_patch(h, w, period=56, sigma=4.5, low=280.0, high=540.0, orientation="vertical")
        uni_noisy = uni_clean + np.random.default_rng(9602).normal(0.0, sigma_n, size=uni_clean.shape).astype(np.float32)
        res_uni = bw.compute_blur_width(uni_noisy, sigma_noise=sigma_n)
        w_uni_area = _finite_median(res_uni.areas.width_px, res_uni.areas.valid)
        w_uni_cells = _finite_median(res_uni.cells_16px.width_px, res_uni.cells_16px.valid)
        self.assertAlmostEqual(w_uni_area, 4.5, delta=0.35, msg=f"Uniform 4.5 px areas bias: {w_uni_area:.3f}")
        self.assertAlmostEqual(w_uni_cells, 4.5, delta=0.35, msg=f"Uniform 4.5 px cells_16px bias: {w_uni_cells:.3f}")

        # 4. MANDATORY IN-TEST NEGATIVE CONTROLS (Rule 3):
        # (a) Same-input naive coarse-scale Zhuo-Sim (s1=5.0, s2=7.5) on the dome's sharp 1.0 px bar edge x=72
        #     is hijacked well above the 1.45 px sharp bound by the smooth Lambertian dome gradient!
        w_naive_coarse_dome = _naive_single_scale_zhuo_sim_width(
            scene_noisy, x_center=72, y_slice=slice(84, 114), s1=5.0, s2=7.5
        )
        self.assertGreater(
            w_naive_coarse_dome,
            2.4,
            f"Negative control (a) failed: coarse-scale ratio on dome bar was not hijacked ({w_naive_coarse_dome:.3f})",
        )

        # (b) Single mixed piece containing ~30% sharp 1.0 px surface detail edges + ~70% soft 7.5 px 3D shading
        #     contours: Entry #39 Item 4 supersedes Entry #35 lower-envelope rule with weighted median + spread.
        #     Expect weighted median reflecting the ~70% majority (>= 5.0 px) AND large spread (>= 1.5 px) so
        #     comparison against a uniform 7.5 px piece stays SILENT via 2 * hypot(sp_a, sp_b) gating.
        hm, wm = 256, 256
        xs_m = np.arange(wm, dtype=np.float64)
        # 5 soft 7.5 px vertical shading steps (48 px = 6.4*sigma spacing -> 5*256 = 1280 px, ~69% of edge length)
        shade_1d = (
            300.0
            + (_gaussian_step_1d(xs_m, 32.0, 7.5, 0.0, 160.0))
            - (_gaussian_step_1d(xs_m, 80.0, 7.5, 0.0, 160.0))
            + (_gaussian_step_1d(xs_m, 128.0, 7.5, 0.0, 160.0))
            - (_gaussian_step_1d(xs_m, 176.0, 7.5, 0.0, 160.0))
            + (_gaussian_step_1d(xs_m, 224.0, 7.5, 0.0, 160.0))
        )
        mix_clean = np.broadcast_to(shade_1d[None, :], (hm, wm)).copy()
        # 4 sharp 1.0 px horizontal bar edges across x in [56, 200) (4*144 = 576 px, ~31% of edge length)
        sharp_bars_m = np.zeros((hm, wm), dtype=np.float32)
        sharp_bars_m[36:98, 56:200] = 160.0
        sharp_bars_m[158:220, 56:200] = 160.0
        mix_clean = mix_clean + _apply_gaussian_blur(sharp_bars_m, sigma=1.0)
        mix_noisy = mix_clean + np.random.default_rng(9603).normal(0.0, sigma_n, size=(hm, wm)).astype(np.float32)
        mix_labels = np.ones((hm, wm), dtype=np.int32)

        res_mix = bw.compute_blur_width(mix_noisy, sigma_noise=sigma_n, piece_labels=mix_labels)
        inner_widths = res_mix.edges.width_px[res_mix.areas.inner_edge_mask]
        inner_widths = inner_widths[np.isfinite(inner_widths)]
        self.assertGreater(inner_widths.size, 500)
        naive_arith_mean = float(np.mean(inner_widths))
        self.assertGreater(
            naive_arith_mean,
            3.8,
            f"Negative control (b) failed: naive arithmetic mean on 30%/70% sharp+shading mix was too low ({naive_arith_mean:.3f})",
        )
        p_mix = res_mix.areas.piece_stats[1]
        self.assertTrue(p_mix.valid)
        self.assertGreaterEqual(
            p_mix.width_px,
            5.0,
            f"Entry #39 Item 4 weighted median on 30%/70% mix should reflect majority (>= 5.0 px), got {p_mix.width_px:.3f}",
        )
        self.assertGreaterEqual(
            p_mix.spread_px,
            1.5,
            f"Entry #39 Item 4 bimodal 30%/70% mix must report large spread_px (>= 1.5 px), got {p_mix.spread_px:.3f}",
        )
        # Uniform 7.5 px reference piece: gap |w_mix - w_ref| <= 2 * hypot(sp_mix, sp_ref) -> SILENT!
        ref_clean = _make_gaussian_edge_frame(hm, wm, sigma=7.5, low=340.0, high=540.0, sigma_noise=sigma_n, seed=9604)
        res_ref = bw.compute_blur_width(ref_clean, sigma_noise=sigma_n, piece_labels=np.ones((hm, wm), dtype=np.int32))
        p_ref = res_ref.areas.piece_stats[1]
        self.assertTrue(p_ref.valid)
        is_diff_mr, strength_mr = bw.pieces_differ_significantly(p_mix, p_ref)
        self.assertFalse(
            is_diff_mr,
            f"Spread-gated pieces_differ_significantly should stay silent vs 7.5 px ref "
            f"(mix={p_mix.width_px:.2f}±{p_mix.spread_px:.2f}, ref={p_ref.width_px:.2f}±{p_ref.spread_px:.2f})",
        )
        self.assertEqual(strength_mr, 0.0)

    def test_17_out_of_range_smooth_ramp_rejected_not_clamped(self) -> None:
        """Out-of-range smooth illumination ramp (sigma=24 px > max_width_px=12 px) must abstain, not clamp."""
        bw = self.bw
        h, w = 224, 256
        sigma_n = 2.0

        # Frame A: pure wide smooth illumination ramp sigma = 24.0 px (twice max_width_px = 12.0 px)
        frame_a = _make_gaussian_edge_frame(
            h, w, sigma=24.0, low=390.0, high=610.0, orientation="vertical", sigma_noise=sigma_n, seed=9701
        )
        # Frame B: genuine heavy optical defocus sigma = 7.5 px within Entry #35 [0.7, 8.0] range (contrast = 220)
        frame_b = _make_gaussian_edge_frame(
            h, w, sigma=7.5, low=390.0, high=610.0, orientation="vertical", sigma_noise=sigma_n, seed=9702
        )

        res_a = bw.compute_blur_width(frame_a, sigma_noise=sigma_n)
        res_b = bw.compute_blur_width(frame_b, sigma_noise=sigma_n)

        # 1. Frame A (24 px ramp): ZERO fake edges silently clamped near max_width_px (12.0 px), and areas abstain!
        clamped_edges_a = int(np.sum(res_a.edges.edge_mask & (res_a.edges.width_px >= 11.5)))
        self.assertEqual(
            clamped_edges_a,
            0,
            f"Out-of-range 24 px illumination ramp silently clamped {clamped_edges_a} edges to max_width_px!",
        )
        self.assertLess(
            float(np.mean(res_a.areas.valid)),
            0.05,
            f"Out-of-range 24 px ramp must abstain as unknown in areas, got valid fraction {float(np.mean(res_a.areas.valid)):.3f}",
        )
        self.assertLess(
            float(np.mean(res_a.cells_16px.valid)),
            0.05,
            f"Out-of-range 24 px ramp must abstain as unknown in cells_16px, got valid fraction {float(np.mean(res_a.cells_16px.valid)):.3f}",
        )
        self._assert_full_map_unknown_contract(res_a.edges, res_a.edges.edge_mask, "(24 px ramp edges)")
        self._assert_full_map_unknown_contract(res_a.areas, res_a.areas.valid, "(24 px ramp areas)")
        self._assert_full_map_unknown_contract(res_a.cells_16px, res_a.cells_16px.valid, "(24 px ramp cells_16px)")

        # 2. Frame B (7.5 px heavy optical defocus): cleanly detected and accurately measured!
        valid_b = int(res_b.edges.edge_mask.sum())
        self.assertGreaterEqual(valid_b, 100, f"Genuine 7.5 px optical blur lost too many edges: count={valid_b}")
        w_edge_b = _finite_median(res_b.edges.width_px, res_b.edges.edge_mask)
        w_area_b = _finite_median(res_b.areas.width_px, res_b.areas.valid)
        w_cell_b = _finite_median(res_b.cells_16px.width_px, res_b.cells_16px.valid)
        self.assertTrue(6.6 <= w_edge_b <= 8.4, f"7.5 px edge median out of [6.6, 8.4]: {w_edge_b:.3f}")
        self.assertTrue(6.6 <= w_area_b <= 8.4, f"7.5 px area median out of [6.6, 8.4]: {w_area_b:.3f}")
        self.assertTrue(6.6 <= w_cell_b <= 8.4, f"7.5 px cells_16px median out of [6.6, 8.4]: {w_cell_b:.3f}")

        # 3. MANDATORY IN-TEST NEGATIVE CONTROL (Rule 3):
        # Measure Frame A's center crest with raw coarse-scale gradient ratio (s1=4.0, s2=8.0) and verify that a
        # naive clamp-to-max_width_px (12.0 px) policy falsely emits 12.0 px instead of abstaining!
        max_w = bw.BlurWidthConfig().max_width_px
        w_raw_ramp = _naive_single_scale_zhuo_sim_width(
            frame_a, x_center=w // 2, y_slice=slice(32, h - 32), s1=4.0, s2=8.0
        )
        w_naive_clamped = min(w_raw_ramp, max_w)
        self.assertGreater(w_raw_ramp, 16.0, f"Expected raw 24 px ramp measurement > 16 px, got {w_raw_ramp:.3f}")
        self.assertEqual(w_naive_clamped, max_w)

    def test_18_ast_lint_zero_hardcoded_sizes_clips_or_torch(self) -> None:
        """Static AST + token lint matching dj-base TestZeroClipNamesAndSizesASTLint + negative controls."""
        banned_resolutions = {1080, 1920, 2160, 3840, 1088, 270, 480, 960, 540, 135, 240}
        clip_re = re.compile(r"(?:Jockey|ReadySetGo|YachtRide|crowd_run|park_joy)", re.IGNORECASE)
        place_re = re.compile(r"(?:^|(?<![A-Za-z0-9]))(?:O(?:0[1-9]|1[0-8])|B(?:0[1-9]|1[0-9]|2[0-6]))(?![A-Za-z0-9])")
        opt6_re = re.compile(r"(?:opt6_pieces|opt6b_pieces)")

        def _scan_source(src: str, filename: str = "<mem>") -> Dict[str, List[str]]:
            tree = ast.parse(src, filename=filename)
            findings: Dict[str, List[str]] = {
                "resolutions": [],
                "clips_or_places": [],
                "opt6_pieces": [],
                "torch_or_cuda": [],
            }

            for node in ast.walk(tree):
                if (
                    isinstance(node, ast.Constant)
                    and not isinstance(node.value, bool)
                    and isinstance(node.value, (int, float))
                    and node.value in banned_resolutions
                ):
                    findings["resolutions"].append(f"line {getattr(node, 'lineno', '?')}: {node.value!r}")
                elif isinstance(node, ast.Import):
                    for alias in node.names:
                        parts = [p.lower() for p in alias.name.split(".")]
                        if any(("torch" in p or "cuda" in p) for p in parts):
                            findings["torch_or_cuda"].append(f"line {node.lineno}: import {alias.name}")
                elif isinstance(node, ast.ImportFrom):
                    mod = (node.module or "").lower()
                    mod_parts = mod.split(".") if mod else []
                    alias_parts = [alias.name.lower() for alias in node.names]
                    if any(("torch" in p or "cuda" in p) for p in mod_parts + alias_parts):
                        findings["torch_or_cuda"].append(
                            f"line {node.lineno}: from {node.module} import {[a.name for a in node.names]}"
                        )
                elif isinstance(node, ast.Call):
                    func_name = ""
                    if isinstance(node.func, ast.Name):
                        func_name = node.func.id
                    elif isinstance(node.func, ast.Attribute):
                        func_name = node.func.attr
                    if func_name in ("__import__", "import_module") and node.args:
                        arg0 = node.args[0]
                        if isinstance(arg0, ast.Constant) and isinstance(arg0.value, str):
                            low = arg0.value.lower()
                            if "torch" in low or "cuda" in low:
                                findings["torch_or_cuda"].append(f"line {node.lineno}: {func_name}({arg0.value!r})")

            for lineno, line in enumerate(src.splitlines(), start=1):
                for m in clip_re.finditer(line):
                    findings["clips_or_places"].append(f"line {lineno}: clip {m.group(0)!r}")
                for m in place_re.finditer(line):
                    findings["clips_or_places"].append(f"line {lineno}: place {m.group(0)!r}")
                for m in opt6_re.finditer(line):
                    findings["opt6_pieces"].append(f"line {lineno}: {m.group(0)!r}")

            return findings

        # MANDATORY IN-TEST NEGATIVE CONTROL (Rule 3): verify scanner catches all 4 violation categories!
        bad_sample = (
            "import torch\n"
            "from torch.cuda import is_available\n"
            "# Tuned on Jockey and park_joy for fix_O04 and B18\n"
            "def bad_fn(h, w, d):\n"
            "    if h == 1080 or w == 3840 or h == 135:\n"
            "        return d['opt6_pieces'], d.opt6b_pieces\n"
            "    return 240\n"
        )
        bad_hits = _scan_source(bad_sample, "<negative_control>")
        self.assertGreaterEqual(len(bad_hits["resolutions"]), 4)
        self.assertGreaterEqual(len(bad_hits["clips_or_places"]), 4)
        self.assertEqual(len(bad_hits["opt6_pieces"]), 2)
        self.assertEqual(len(bad_hits["torch_or_cuda"]), 2)

        # Clean control: descriptive 4K card_ms_basis string without numeric resolution AST constants stays clean
        clean_sample = 'CARD_BASIS = "4K 3840x2160 bandwidth estimate"\nTD_CELL_PX = 16\n'
        clean_hits = _scan_source(clean_sample, "<clean_control>")
        for cat, items in clean_hits.items():
            self.assertEqual(items, [], f"False positive in clean control ({cat}): {items}")

        # Lint real stations/blur_width.py source
        bw_path = Path(_DJ_BASE_ROOT) / "stations" / "blur_width.py"
        bw_src = bw_path.read_text(encoding="utf-8")
        real_hits = _scan_source(bw_src, str(bw_path))
        for cat, items in real_hits.items():
            self.assertEqual(items, [], f"stations/blur_width.py violated AST/token lint [{cat}]: {items}")

    # -----------------------------------------------------------------------
    # 11. Entry #39 Extensions (Items 3, 4a, 4b, 5)
    # -----------------------------------------------------------------------

    def test_19_entry39_slow_head_turn_not_over_swamped(self) -> None:
        """Entry #39 Item 3: slow head turns stay valid with reduced confidence; fast 24-px pan still abstains."""
        bw = self.bw
        h, w = 224, 256
        sigma_n = 2.0
        contrast_low, contrast_high = 402.0, 622.0  # contrast = 220
        edge_roi = np.zeros((h, w), dtype=bool)
        edge_roi[24 : h - 24, w // 2 - 12 : w // 2 + 12] = True

        # (a) Slow head turns: v = (4, 0) & v = (6, 0), tau = 0.5 -> L_perp = 2.0, 3.0 px
        #     sigma_mot = 0.58, 0.87 px <= 2 * BLUR_WIDTH_MIN_SIGMA_PX (1.40 px).
        slow_cases = [
            # (tag, sigma_opt, vx, boxcar_len, max_med_width, seed)
            ("smeared_1p5_v4", 1.5, 4.0, 2.0, 1.8, 9901),
            ("smeared_1p5_v6", 1.5, 6.0, 3.0, 1.8, 9902),
            ("short_shutter_0p8_v4", 0.8, 4.0, 1.0, 1.2, 9903),
            ("short_shutter_0p8_v6", 0.8, 6.0, 1.0, 1.2, 9904),
        ]
        for tag, sigma_opt, vx, box_len, max_med_w, seed in slow_cases:
            with self.subTest(case=tag):
                base = _make_gaussian_edge_frame(
                    h, w, sigma=sigma_opt, low=contrast_low, high=contrast_high, orientation="vertical", sigma_noise=0.0
                )
                smeared = _apply_horizontal_boxcar(base, length_px=box_len)
                rng = np.random.default_rng(seed)
                noisy = smeared + rng.normal(0.0, sigma_n, size=smeared.shape).astype(np.float32)

                motion_xy = np.zeros((h, w, 2), dtype=np.float32)
                motion_xy[..., 0] = vx

                res_mot = bw.compute_blur_width(noisy, sigma_noise=sigma_n, motion_xy=motion_xy, shutter_duty=0.5)
                res_stat = bw.compute_blur_width(noisy, sigma_noise=sigma_n, motion_xy=None)

                cand = res_mot.edges.candidate_edge_mask & edge_roi
                valid = res_mot.edges.edge_mask & edge_roi
                swamped = res_mot.edges.motion_swamped_mask & edge_roi
                n_cand = int(cand.sum())
                n_valid = int(valid.sum())
                n_swamped = int(swamped.sum())

                self.assertGreaterEqual(n_cand, 30, f"{tag}: expected >= 30 candidate edges, got {n_cand}")
                valid_frac = n_valid / float(n_cand)
                self.assertGreaterEqual(
                    valid_frac,
                    0.80,
                    f"{tag}: slow head turn over-swamped! valid={n_valid}/{n_cand} ({valid_frac:.2%}), swamped={n_swamped}",
                )
                med_w = _finite_median(res_mot.edges.width_px, valid)
                self.assertTrue(math.isfinite(med_w) and med_w >= 0.0, f"{tag}: non-finite or negative width {med_w}")
                self.assertLessEqual(
                    med_w,
                    max_med_w,
                    f"{tag}: recovered width too wide: got {med_w:.3f} px > {max_med_w:.3f} px",
                )
                mot_conf = _finite_median(res_mot.edges.confidence, valid)
                stat_valid = res_stat.edges.edge_mask & edge_roi
                self.assertGreaterEqual(int(stat_valid.sum()), 30)
                stat_conf = _finite_median(res_stat.edges.confidence, stat_valid)
                self.assertGreater(mot_conf, 0.0)
                self.assertLess(
                    mot_conf,
                    stat_conf,
                    f"{tag}: motion-compensated confidence ({mot_conf:.3f}) must be < static ({stat_conf:.3f})",
                )
                self._assert_unknown_contract(
                    res_mot.edges.width_px, res_mot.edges.confidence, res_mot.edges.edge_mask, f"({tag})"
                )

        # (b) MANDATORY NEGATIVE CONTROL (Rule 3): fast 24-px pan (v=(24, 0), tau=0.5 -> L_perp=12.0 px,
        #     sigma_mot = 3.464 px >> 1.40 px) on a sharp 0.8 px edge MUST STILL abstain as motion_swamped!
        pan_cases = [
            ("fast_pan_24px_smeared_0p8", 12.0, 9910),
            ("fast_pan_24px_short_shutter_0p8", 1.0, 9911),
        ]
        for tag, box_len, seed in pan_cases:
            with self.subTest(case=tag):
                base = _make_gaussian_edge_frame(
                    h, w, sigma=0.8, low=contrast_low, high=contrast_high, orientation="vertical", sigma_noise=0.0
                )
                smeared = _apply_horizontal_boxcar(base, length_px=box_len)
                noisy = smeared + np.random.default_rng(seed).normal(0.0, sigma_n, size=smeared.shape).astype(np.float32)
                motion_xy = np.zeros((h, w, 2), dtype=np.float32)
                motion_xy[..., 0] = 24.0

                res_pan = bw.compute_blur_width(noisy, sigma_noise=sigma_n, motion_xy=motion_xy, shutter_duty=0.5)
                cand_p = res_pan.edges.candidate_edge_mask & edge_roi
                swamped_p = res_pan.edges.motion_swamped_mask & edge_roi
                n_cand_p = int(cand_p.sum())
                n_swamped_p = int(swamped_p.sum())
                self.assertGreaterEqual(n_cand_p, 30, f"{tag}: expected >= 30 candidate pan edges")
                swamp_frac = n_swamped_p / float(n_cand_p)
                self.assertGreaterEqual(
                    swamp_frac,
                    0.95,
                    f"{tag}: fast 24-px pan failed to abstain! swamped={n_swamped_p}/{n_cand_p} ({swamp_frac:.2%})",
                )
                self.assertFalse(bool(np.any(res_pan.edges.edge_mask & swamped_p)))
                self.assertTrue(bool(np.all(np.isnan(res_pan.edges.width_px[swamped_p]))))
                self.assertTrue(bool(np.all(res_pan.edges.confidence[swamped_p] == 0.0)))

    def test_20_entry39_smooth_light_gradient_rejected_not_blurred_edge(self) -> None:
        """Entry #39 Item 4a: smooth spotlight/wall gradients rejected as unknown while real defocused steps pass."""
        bw = self.bw
        h, w = 256, 384

        # (a) Broad smooth spotlight + linear wall illumination gradient (sigma_dome = 75 px)
        #     with mild 8-bit (<< 2) quantization steps.
        yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
        dome = 220.0 + 280.0 * np.exp(-0.5 * ((xx - w * 0.5) ** 2 + (yy - h * 0.5) ** 2) / (75.0 ** 2))
        linear = 0.35 * xx
        grad_clean_10 = np.clip(dome + linear, 0.0, 1023.0)
        # Mild 8-bit << 2 quantization steps
        grad_q10 = (np.rint(grad_clean_10 / 4.0) * 4.0).astype(np.float32)
        grad_noisy = grad_q10 + np.random.default_rng(10001).normal(0.0, 1.5, size=(h, w)).astype(np.float32)

        res_grad = bw.compute_blur_width(grad_noisy, sigma_noise=1.5)
        self.assertLess(
            float(np.mean(res_grad.areas.valid)),
            0.05,
            f"Smooth spotlight wall leaked into areas.valid: {float(np.mean(res_grad.areas.valid)):.3f}",
        )
        self.assertLess(
            float(np.mean(res_grad.cells_16px.valid)),
            0.05,
            f"Smooth spotlight wall leaked into cells_16px.valid: {float(np.mean(res_grad.cells_16px.valid)):.3f}",
        )
        fake_blobs = int(
            np.sum(
                res_grad.edges.edge_mask
                & (res_grad.edges.confidence >= bw.FOCUS_MIN_CONFIDENCE)
                & (res_grad.edges.width_px >= 4.0)
                & (res_grad.edges.width_px <= 11.0)
            )
        )
        self.assertEqual(fake_blobs, 0, f"Smooth light gradient emitted {fake_blobs} fake 4..11 px high-conf edges!")
        self.assertIn("gradient_rejected_edge_count", res_grad.diagnostics)
        grad_rej = res_grad.diagnostics["gradient_rejected_edge_count"]
        self.assertIsInstance(grad_rej, int)
        self.assertGreater(
            grad_rej,
            0,
            "Expected diagnostics['gradient_rejected_edge_count'] > 0 on smooth spotlight wall",
        )
        self._assert_full_map_unknown_contract(res_grad.edges, res_grad.edges.edge_mask, "(spotlight edges)")
        self._assert_full_map_unknown_contract(res_grad.areas, res_grad.areas.valid, "(spotlight areas)")
        self._assert_full_map_unknown_contract(res_grad.cells_16px, res_grad.cells_16px.valid, "(spotlight cells)")

        # (b) Genuine defocused step edges MUST pass cleanly without being rejected as illumination gradients:
        #     Gaussian sigma = 4.5 px AND disc pillbox r = 10 px (sigma_eq = 5.0 px), plus disc r = 6 px for monotonicity.
        g_step = _make_gaussian_edge_frame(
            h, w, sigma=4.5, low=412.0, high=612.0, orientation="vertical", sigma_noise=2.0, seed=10002
        )
        res_g = bw.compute_blur_width(g_step, sigma_noise=2.0)
        n_g = int(res_g.edges.edge_mask.sum())
        self.assertGreaterEqual(n_g, 100, f"Genuine 4.5 px Gaussian step lost too many edges: {n_g}")
        w_g = _finite_median(res_g.edges.width_px, res_g.edges.edge_mask)
        self.assertAlmostEqual(w_g, 4.5, delta=0.6, msg=f"Gaussian 4.5 px median out of ±0.6 px: {w_g:.3f}")

        d_step_small = _make_disc_edge_frame(h, w, radius_px=6.0, low=412.0, high=612.0, sigma_noise=2.0, seed=10003)
        d_step_big = _make_disc_edge_frame(h, w, radius_px=10.0, low=412.0, high=612.0, sigma_noise=2.0, seed=10004)
        res_ds = bw.compute_blur_width(d_step_small, sigma_noise=2.0)
        res_db = bw.compute_blur_width(d_step_big, sigma_noise=2.0)
        self.assertGreaterEqual(int(res_ds.edges.edge_mask.sum()), 100)
        self.assertGreaterEqual(int(res_db.edges.edge_mask.sum()), 100)
        w_ds = _finite_median(res_ds.edges.width_px, res_ds.edges.edge_mask)
        w_db = _finite_median(res_db.edges.width_px, res_db.edges.edge_mask)
        self.assertGreater(
            w_db,
            w_ds + 0.5,
            f"Disc pillbox edges failed monotonicity (r=6 -> {w_ds:.3f}, r=10 -> {w_db:.3f})",
        )

        # (c) MANDATORY IN-TEST NEGATIVE CONTROL (Rule 3):
        #     Verify coarse outer derivative ratio g_n(+-2*s_tot)/g_n(0) on the exact same inputs!
        row_grad = grad_clean_10[h // 2, :]
        # Evaluate on dome flank where |g_n(0)| peaks (x ~ w/2 + 75)
        flank_x = int(w * 0.5 + 75)
        ratio_grad = _coarse_deriv_outer_ratio_1d(row_grad, flank_x, sigma_meas=4.5, s_e1=1.0)
        g_clean_row = _gaussian_step_1d(np.arange(w, dtype=np.float64), (w - 1) * 0.5, 4.5, 412.0, 612.0)
        ratio_step = _coarse_deriv_outer_ratio_1d(g_clean_row, w // 2, sigma_meas=4.5, s_e1=1.0)
        self.assertGreater(
            ratio_grad,
            0.50,
            f"Negative control failed: spotlight flank outer ratio ({ratio_grad:.3f}) should exceed 0.50",
        )
        self.assertLess(
            ratio_step,
            0.25,
            f"Negative control failed: true 4.5 px Gaussian step outer ratio ({ratio_step:.3f}) should be < 0.25",
        )

    def test_21_entry39_per_piece_weighted_median_spread_and_td_cells(self) -> None:
        """Entry #39 Item 4b: PieceBlurSummary weighted median + spread, spread-gated comparison, TD 16-px cells."""
        bw = self.bw
        h, w = 256, 448
        sigma_n = 2.0

        img = np.full((h, w), 68.0, dtype=np.float32)
        labels = np.zeros((h, w), dtype=np.int32)

        # Piece 1 [0:128]: clean sharp uniform vertical texture (sigma = 1.0 px)
        img[:, 0:128] = _make_stripe_patch(h, 128, period=32, sigma=1.0, low=350.0, high=570.0, orientation="vertical")
        labels[:, 0:128] = 1

        # Piece 2 [128:256]: clean defocused uniform vertical texture (sigma = 4.5 px)
        img[:, 128:256] = _make_stripe_patch(h, 128, period=56, sigma=4.5, low=350.0, high=570.0, orientation="vertical")
        labels[:, 128:256] = 2

        # Piece 3 [256:384]: mixed-blur piece (~40% sigma=1.2 px, ~20% sigma=2.8 px, ~40% sigma=5.5 px)
        # so the weighted median stays firmly centered near ~2.8 px (>= 1.0 px away from Piece 2 = 4.5 px)
        # with a large robust MAD spread (>> 1.2 px) regardless of mild confidence weighting tilt.
        p3_top = _make_stripe_patch(102, 128, period=56, sigma=1.2, low=350.0, high=570.0, orientation="vertical")
        p3_mid = _make_stripe_patch(52, 128, period=56, sigma=2.8, low=350.0, high=570.0, orientation="vertical")
        p3_bot = _make_stripe_patch(102, 128, period=56, sigma=5.5, low=350.0, high=570.0, orientation="vertical")
        img[0:102, 256:384] = p3_top
        img[102:154, 256:384] = p3_mid
        img[154:256, 256:384] = p3_bot
        labels[:, 256:384] = 3

        # Piece 4 [384:448]: flat dark unknown region (0 inner edges)
        labels[:, 384:448] = 4

        rng = np.random.default_rng(10101)
        noisy = np.clip(img + rng.normal(0.0, sigma_n, size=img.shape).astype(np.float32), 0.0, 1023.0)

        res = bw.compute_blur_width(noisy, sigma_noise=sigma_n, piece_labels=labels)
        ps = res.areas.piece_stats
        p1, p2, p3, p4 = ps[1], ps[2], ps[3], ps[4]

        # 1. Weighted median + finite spread_px + inner_edge_count >= 100
        for pid, p in ((1, p1), (2, p2), (3, p3)):
            self.assertTrue(p.valid, f"Piece {pid} must be valid")
            self.assertGreaterEqual(p.inner_edge_count, 100, f"Piece {pid} expected >= 100 inner edges, got {p.inner_edge_count}")
            self.assertTrue(math.isfinite(p.spread_px) and p.spread_px >= 0.0, f"Piece {pid} invalid spread_px={p.spread_px}")
            m = res.areas.inner_edge_mask & (labels == pid)
            exp_wmed = _weighted_quantile(res.edges.width_px[m], res.edges.confidence[m], 0.50)
            self.assertAlmostEqual(
                p.width_px,
                exp_wmed,
                delta=0.05,
                msg=f"Piece {pid} width_px={p.width_px:.3f} does not match weighted median={exp_wmed:.3f}",
            )

        self.assertAlmostEqual(p1.width_px, 1.0, delta=0.4)
        self.assertLess(p1.spread_px, 0.5, f"Uniform sharp Piece 1 spread too wide: {p1.spread_px:.3f}")
        self.assertAlmostEqual(p2.width_px, 4.5, delta=0.5)
        self.assertLess(p2.spread_px, 0.8, f"Uniform defocused Piece 2 spread too wide: {p2.spread_px:.3f}")
        self.assertGreaterEqual(p3.spread_px, 1.2, f"Mixed-blur Piece 3 spread too small: {p3.spread_px:.3f}")

        # Flat dark Piece 4 must stay unknown with NaN spread_px
        self.assertFalse(p4.valid)
        self.assertTrue(math.isnan(p4.width_px))
        self.assertTrue(math.isnan(p4.spread_px))
        self.assertEqual(p4.inner_edge_count, 0)

        # 2. pieces_differ_significantly(p1, p2) -> (True, strength > 0.5)
        diff_12, str_12 = bw.pieces_differ_significantly(p1, p2)
        self.assertTrue(diff_12, f"Clear sharp vs defocused pieces must differ: p1={p1}, p2={p2}")
        self.assertGreater(str_12, 0.5, f"Expected split strength > 0.5, got {str_12:.3f}")

        # Invalid piece comparison stays silent
        self.assertEqual(bw.pieces_differ_significantly(p1, p4), (False, 0.0))
        self.assertEqual(bw.pieces_differ_significantly(p4, p2), (False, 0.0))

        # 3. pieces_differ_significantly(p2, p3) -> (False, 0.0) SILENT due to spread gating!
        gap_23 = abs(p2.width_px - p3.width_px)
        comb_spread_23 = 2.0 * math.hypot(p2.spread_px, p3.spread_px)
        self.assertLessEqual(
            gap_23,
            comb_spread_23,
            f"Test geometry check: |w2-w3|={gap_23:.3f} must lie within 2*hypot(sp2,sp3)={comb_spread_23:.3f}",
        )
        diff_23, str_23 = bw.pieces_differ_significantly(p2, p3)
        self.assertFalse(diff_23, f"Spread-overlapping pieces (p2={p2}, p3={p3}) must stay SILENT")
        self.assertEqual(str_23, 0.0)

        # MANDATORY IN-TEST NEGATIVE CONTROL (Rule 3): naive unguarded |w2 - w3| >= 0.5 px WOULD falsely fire!
        self.assertGreaterEqual(
            gap_23,
            0.5,
            f"Negative control failed: |w2-w3|={gap_23:.3f} must be >= 0.5 px so unguarded threshold falsely fires",
        )

        # 4. TD 16-px cells (`cells_16px` / `for_td_protect_focus()`): spread_px & edge_count contract
        g = res.cells_16px
        g_td = res.for_td_protect_focus()
        np.testing.assert_allclose(g.spread_px, g_td.spread_px, rtol=0.0, atol=0.0, equal_nan=True)
        np.testing.assert_array_equal(g.edge_count, g_td.edge_count)
        self.assertTrue(np.any(g.valid))
        self.assertTrue(np.any(~g.valid))
        self.assertTrue(bool(np.all(np.isfinite(g.spread_px[g.valid]))))
        self.assertTrue(bool(np.all(g.spread_px[g.valid] >= 0.0)))
        self.assertTrue(bool(np.all(g.edge_count[g.valid] > 0)))
        # Flat dark Piece 4 cells strictly unknown (NaN spread_px, 0 edge_count)
        p4_cells = ~g.valid[:, 25:]
        self.assertTrue(bool(np.all(p4_cells)), "Flat dark Piece 4 16-px cells must remain unknown")
        self.assertTrue(bool(np.all(np.isnan(g.spread_px[~g.valid]))))
        self.assertTrue(bool(np.all(g.edge_count[~g.valid] == 0)))

    def test_22_entry39_sparse_outline_tile_mode_and_cost_spec(self) -> None:
        """Entry #39 Item 5 (L-19 separated): analytic GPU card-spec metadata vs pure-CPU sparse reference verification."""
        bw = self.bw

        # 1. Analytic GPU card-spec metadata contract (4K RTX 3050 Ti HLSL indirect-dispatch tile kernel budget:
        #    <= 0.5 ms, <= 15 MB — analytic metadata check ONLY, NOT a measured pure-CPU timing claim).
        sp_spec = bw.BLUR_WIDTH_SPARSE_CARD_SPEC
        self.assertEqual(sp_spec.name, "blur_width_sparse")
        self.assertTrue(math.isfinite(sp_spec.card_ms_est) and 0.0 < sp_spec.card_ms_est <= 0.5)
        self.assertTrue(math.isfinite(sp_spec.vram_mb_4k) and 0.0 < sp_spec.vram_mb_4k <= 15.0)
        self.assertTrue(isinstance(sp_spec.card_ms_basis, str) and len(sp_spec.card_ms_basis) > 10)
        self.assertTrue(isinstance(sp_spec.card_form, str) and len(sp_spec.card_form) > 5)

        # 2. Pure-CPU functional & active-tile isolation verification (`compute_blur_width_sparse` CPU reference):
        #    1.0, 4.5, 7.0 px vertical steps inside outline_mask + strong stripes FAR outside
        h, w = 256, 384
        sigma_n = 2.0
        img = np.full((h, w), 360.0, dtype=np.float32)
        xs_s = np.arange(64, dtype=np.float64)
        # Edge 1 (x = 64): sigma = 1.0 px inside [32:96]
        img[:, 32:96] = np.broadcast_to(_gaussian_step_1d(xs_s, 31.5, 1.0, 360.0, 580.0)[None, :], (h, 64)).copy()
        # Edge 2 (x = 128): sigma = 4.5 px inside [96:160]
        img[:, 96:160] = np.broadcast_to(_gaussian_step_1d(xs_s, 31.5, 4.5, 360.0, 580.0)[None, :], (h, 64)).copy()
        # Edge 3 (x = 192): sigma = 7.0 px inside [160:224]
        img[:, 160:224] = np.broadcast_to(_gaussian_step_1d(xs_s, 31.5, 7.0, 360.0, 580.0)[None, :], (h, 64)).copy()
        # Strong sharp stripes FAR outside outline_mask [288:384]
        img[:, 288:384] = _make_stripe_patch(h, 96, period=24, sigma=1.0, low=320.0, high=560.0, orientation="vertical")

        noisy = img + np.random.default_rng(10201).normal(0.0, sigma_n, size=(h, w)).astype(np.float32)

        outline_mask = np.zeros((h, w), dtype=bool)
        for ex in (64, 128, 192):
            outline_mask[48:208, ex - 1 : ex + 1] = True

        # Exact active 16x16 tile pixel mask from outline_mask
        tile = bw.TD_CELL_PX
        active_pixel_mask = np.zeros((h, w), dtype=bool)
        for ty in range((h + tile - 1) // tile):
            y0, y1 = ty * tile, min(h, (ty + 1) * tile)
            for tx in range((w + tile - 1) // tile):
                x0, x1 = tx * tile, min(w, (tx + 1) * tile)
                if np.any(outline_mask[y0:y1, x0:x1]):
                    active_pixel_mask[y0:y1, x0:x1] = True

        res_full = bw.compute_blur_width(noisy, sigma_noise=sigma_n)
        res_sparse = bw.compute_blur_width_sparse(noisy, outline_mask=outline_mask, sigma_noise=sigma_n)

        self.assertEqual(res_sparse.card_spec, sp_spec)
        self.assertIs(res_sparse.diagnostics.get("sparse_mode"), True)
        # L-19 / M-20 disclosure contract: diagnostics must distinguish CPU full-frame reference from GPU tile-local kernel
        impl_note = res_sparse.diagnostics.get("sparse_implementation_note")
        self.assertIsInstance(
            impl_note,
            str,
            "compute_blur_width_sparse must surface diagnostics['sparse_implementation_note']",
        )
        self.assertGreater(len(impl_note.strip()), 20)
        note_lc = impl_note.lower()
        self.assertTrue(
            ("cpu" in note_lc) and (("full-frame" in note_lc) or ("full frame" in note_lc)),
            f"sparse_implementation_note must disclose CPU full-frame reference filtering: {impl_note!r}",
        )
        self.assertTrue(
            (("gpu" in note_lc) or ("hlsl" in note_lc)) and (("tile" in note_lc) or ("indirect" in note_lc)),
            f"sparse_implementation_note must distinguish GPU tile-local / indirect-dispatch design: {impl_note!r}",
        )
        self.assertGreater(res_sparse.diagnostics["active_tile_count"], 0)
        self.assertTrue(0.0 < res_sparse.diagnostics["active_tile_fraction"] < 0.5)

        # Inside active 16x16 outline tiles: sparse width_px matches full within +-0.45 px across 1.0, 4.5, 7.0 px
        for label, ex in (("1.0px", 64), ("4.5px", 128), ("7.0px", 192)):
            roi = np.zeros((h, w), dtype=bool)
            roi[52:204, ex - 10 : ex + 10] = True
            roi &= active_pixel_mask
            m_full = res_full.edges.edge_mask & roi
            m_sp = res_sparse.edges.edge_mask & roi
            self.assertGreaterEqual(int(m_full.sum()), 20, f"Full mode missing edges for {label}")
            self.assertGreaterEqual(int(m_sp.sum()), 20, f"Sparse mode missing edges for {label}")
            w_full = _finite_median(res_full.edges.width_px, m_full)
            w_sp = _finite_median(res_sparse.edges.width_px, m_sp)
            self.assertLessEqual(
                abs(w_sp - w_full),
                0.45,
                f"Sparse vs full mismatch at {label}: sparse={w_sp:.3f}, full={w_full:.3f}",
            )

        # Strictly outside active 16x16 outline tiles: 0 edges computed, strict unknown contract
        inactive = ~active_pixel_mask
        self.assertFalse(
            bool(np.any(res_sparse.edges.edge_mask & inactive)),
            "Sparse mode must compute 0 edges strictly outside active 16x16 outline tiles",
        )
        self._assert_unknown_contract(
            res_sparse.edges.width_px[inactive],
            res_sparse.edges.confidence[inactive],
            res_sparse.edges.edge_mask[inactive],
            "(sparse inactive tiles)",
        )

        # MANDATORY IN-TEST NEGATIVE CONTROL (Rule 3): full mode DOES detect the strong outer edges [288:384]!
        outer_full_count = int(np.sum(res_full.edges.edge_mask[:, 288:]))
        self.assertGreaterEqual(
            outer_full_count,
            100,
            f"Negative control failed: full mode found only {outer_full_count} outer edges in [288:384]",
        )
        self.assertEqual(int(np.sum(res_sparse.edges.edge_mask[:, 288:])), 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
