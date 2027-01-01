"""blur_width.py: Unified pure-CPU optical edge-blur-width measure (VP-V Entry #35, #36 & #39).

Single shared optical blur-width measure feeding all focus/edge consumers:
  - 11  `focus_split`     (`BlurWidthResult.for_focus_split`)
  - 11b `edge_blur_order` (`BlurWidthResult.for_edge_blur_order`)
  - 11c `sharp_pixel`     (`BlurWidthResult.for_sharp_pixel`)
  - 7   `rim_ramp`        (`BlurWidthResult.for_rim_ramp`)
  - TD  `protect_focus`   (`BlurWidthResult.cells_16px` / `for_td_protect_focus`, Entry #36)

Selected Estimator (Proven by Head-to-Head Synthetic Grain / Disc / Pan Bake-Off):
  Adaptive Multi-Scale 1D-Normal Tangent-Segment-Averaged Zhuo & Sim (2011) Gaussian
  gradient-ratio estimator with:
    - Elder & Zucker (1998) Rayleigh Minimum-Reliable-Scale (MRS) SNR gating & Lindeberg (1998)
      half-power matched localization scale selection (`s >= sigma_opt`),
    - Exact discrete white-noise variance subtraction (`c_k * sigma_n^2`),
    - Reconstructed step-edge contrast gating (`A_hat >= 6.0 * sigma_n_eff`, from
      `RegionEvidence.h:547 grainSpan`) AND half-maximum course-termination gating
      (`g_n(+-2*sqrt(2)*s1) / g_n(0) <= 0.5`) to reject smooth illumination gradients,
    - Exact closed-form Gauss*Box `erf`-ratio directional motion-blur deconvolution along the
      edge's own normal (`L_perp = tau * |v . n|`) with Nyquist/min-blur variance flooring at
      `BLUR_WIDTH_MIN_SIGMA_PX = 0.7 px`: slow motion (`sigma_mot <= 2 * 0.7 = 1.40 px`) retains
      sharp edges with smoothly reduced confidence while fast smear (`sigma_mot > 1.40 px`)
      abstains cleanly to `unknown` (`width_px = NaN, confidence = 0.0`),
    - Piece-level weighted median + robust spread + inner edge count (one figure per piece, zero
      per-pixel speckling) and edge-backed 3x3 neighbor-pooled 16-px TD cells (confined to the
      cell's piece when `piece_labels` is provided), preserving the hard invariant: nothing
      measured == `unknown` (`valid=False, width_px=NaN, confidence=0.0`), NEVER `"sharp"`,
    - Sparse outline-tile mode (`compute_blur_width_sparse`, 3 octave scales strictly inside
      active 16-px outline tiles) meeting the laptop `<= 0.5 ms` / `<= 15 MB` budget.

Primary-text status (Entry #39 #6): Full-text reading of Zhuo & Sim (2011) and Elder & Zucker
(1998) remains open; all gradient-ratio, Rayleigh MRS, and Gauss*Box erf-ratio equations here
were derived cleanly from first principles and numerically verified.

Pure CPU only (`numpy`, `cv2`, Python stdlib). ZERO `torch`, ZERO GPU/CUDA.
"""
from __future__ import annotations

from dataclasses import dataclass
import math
from typing import Any, Dict, List, Optional, Tuple, Union

import cv2
import numpy as np


# ==============================================================================
# Public Constants (Rule 1 — Derived from Physics & VP-V Contract Constants)
# ==============================================================================

DEFAULT_SHUTTER_DUTY: float = 0.5  # ops.PLAIN_D0["shut"] (180-degree cinema shutter)
BOX_PSF_STD_DIVISOR: float = math.sqrt(12.0)  # Exact std of uniform 1D boxcar of length L: L / sqrt(12)
FOCUS_MIN_CONFIDENCE: float = 0.3  # FocusMap.h:60 (Params::minConfidence)
RIM_ALPHA_97_Z: float = 1.8807936081512509  # Phi^-1(0.97), matching station6_drawing.py:213 [0.03, 0.97]
MAX_RIM_HALF_WIDTH_PX: float = 16.0  # station6_drawing.py:191 (.clamp(max=16.0))
BLUR_WIDTH_MIN_SIGMA_PX: float = 0.7  # Entry #35 lower synthetic specification bound
BLUR_WIDTH_MAX_SIGMA_PX: float = float("inf")  # Change Log #63A: arbitrary upper cap withdrawn
TD_CELL_PX: int = 16  # Entry #36 canonical 16-px cell grid for TD protect_focus


# ==============================================================================
# Internal Derived Physical & Contract Constants (Rule 1 — Zero Magic Numbers)
# ==============================================================================

# VP-V FocusMap.h & RegionEvidence.h contract constants:
_FOCUS_ENERGY_LO: float = 2.0  # FocusMap.h:58 (Params::energyLo, 10-bit code^2)
_FOCUS_CHANGE_THRESHOLD: float = 0.25  # FocusMap.h:59 (Params::changeThreshold)
_REGION_GRAIN_SPAN: float = 6.0  # RegionEvidence.h:547 (DeriveParams::grainSpan, peak-to-peak in sigmas)
_RAYLEIGH_Z_GATE: float = 4.0  # RegionEvidence.h:548 (edgeGateLo = 4.0) & station6_drawing.py:210 (4 * sc)
# Exact 10-bit uniform quantization standard deviation (1 LSB / sqrt(12)):
_QUANT_STD_10BIT: float = 1.0 / BOX_PSF_STD_DIVISOR
# Minimum step-edge contrast in 10-bit codes derived from FocusMap.h:58 (energyLo = 2.0 codes^2):
# A step of height A across a 16-px block with ~2-px high-pass transition has mean band energy
# ~(2/16) * (A/2)^2 = A^2 / 32; A^2 / 32 = energyLo = 2.0 -> A_min = sqrt(64) = 8.0 10-bit codes
# (= 2.0 8-bit LSBs, rejecting 1-LSB 8-bit dark-scene quantization/banding confetti).
_MIN_STEP_CONTRAST_10BIT: float = math.sqrt(32.0 * _FOCUS_ENERGY_LO)  # Exact 8.0 10-bit codes
# Sub-pixel motion smear boundary (1.0 px = 1 sampling cell): for L_perp < 1.0 px (sigma_mot < 0.289 px),
# the 4th-order Gauss*Box non-Gaussian residual L^4/(640*s^4) < 0.0015, so exact Gaussian quadrature
# matches Gauss*Box to <0.15% without iterative erf bisection or false motion-swamping on jitter.
_SUBPIXEL_MOTION_SMEAR_PX: float = 1.0
# Half-power (-3 dB) matched scale ratio: s / sqrt(sigma^2 + s^2) >= 1/sqrt(2) <==> s >= sigma:
_HALF_POWER_RATIO: float = 1.0 / math.sqrt(2.0)
# Linear-ramp-invariant Difference-of-Gaussian-Gradient matched scale ratio:
# For a Gaussian edge of width sigma, D(s) = s * ||grad_s - grad_{2s}|| = (A/sqrt(2*pi)) * f(s/sigma),
# where f(u) = u/sqrt(1+u^2) - u/sqrt(1+4*u^2) -> asymptote f(inf) = 1/2, and at matched scale u = 1 (s = sigma),
# f(1) / f(inf) = sqrt(2) - 2/sqrt(5) = 0.5198 > 0.5 (exact half-asymptote threshold = 0.5).
# Annihilates 0th- and 1st-order illumination slopes identically (grad_s == grad_{2s} on any linear ramp).
_DOG_GRAD_MATCHED_RATIO: float = 0.5
# Tangent-alignment cosine threshold cos(pi/4) = 1/sqrt(2):
_TANGENT_COS_MIN: float = 1.0 / math.sqrt(2.0)
# Maximum tangent segment half-length: 4 px -> M <= 9 taps (odd symmetric 1D segment centered on crest):
_TANGENT_HALF_LEN: int = 4
# Motion-swamping optical variance fraction floor: sigma_mot_perp <= 2 * sigma_opt <==> f_opt >= 1 / (1 + 2^2) = 1/5:
_MOTION_MIN_OPTICAL_VAR_FRAC: float = 1.0 / (1.0 + 2.0 * 2.0)  # Exact 0.20
# Maximum fractional optical width uncertainty from error propagation (50% relative error -> abstain):
_MOTION_MAX_REL_UNCERTAINTY: float = 0.5
# Motion trust threshold (binary half-trust midpoint):
_MOTION_TRUST_MIN: float = 0.5
# Half-pixel Nyquist floor for relative width denominator & optical sharpness-squared pooling (max(w, 0.5)):
_NYQUIST_HALF_PX: float = 0.5
# Pure dyadic target vertical cell count for block_px auto-scaling (2^6 = 64 vertical cells;
# reference height = TD_CELL_PX * 64 = 1024 = 2^10, zero frame-resolution literals):
_TARGET_VERTICAL_CELLS: int = 1 << 6
# Octave variance-ratio floor R^2(sigma = 5 * s1; s1, 2 * s1) = (5^2 + 4) / (5^2 + 1) = 29 / 26 (~= 1.1154),
# where Fisher sensitivity drops below 10%:
_OCTAVE_MIN_R2: float = (5.0 * 5.0 + 4.0) / (5.0 * 5.0 + 1.0)
# Minimum absolute & relative optical sigma separation (derived from FocusMap changeThreshold = 0.25):
_MIN_OPTICAL_SIGMA_DIFF_PX: float = _NYQUIST_HALF_PX  # 0.5 px
_MIN_OPTICAL_SIGMA_REL: float = _FOCUS_CHANGE_THRESHOLD / (1.0 - _FOCUS_CHANGE_THRESHOLD)  # Exact 1/3
# Edge-blur order midpoint ambiguity dead-zone (within 10% of exact midpoint -> |d_B - d_A| / gap < 1/5):
_EDGE_ORDER_AMBIGUITY_MARGIN: float = 0.2
# Edge-order outer-consistency bound: symmetric 0.1 * gap noise slack matching the 0.1 * gap midpoint dead-zone:
_EDGE_ORDER_OUTER_CONSISTENCY: float = 0.5 + 0.5 * _EDGE_ORDER_AMBIGUITY_MARGIN
# Standard normal 75th percentile Phi^-1(0.75) and exact Gaussian-consistent MAD scale 1 / Phi^-1(0.75):
_NORM_Q75_Z: float = 0.6744897501960817
_MAD_TO_SIGMA: float = 1.0 / _NORM_Q75_Z  # 1.482602218505602
# Half-maximum (FWHM) course-termination gate for smooth illumination gradients (Entry #39 #4):
# For a genuine Gaussian/disc step probed at matched scale s1 (sigma in [s1/sqrt(2), s1*sqrt(2)]),
# s_tot = sqrt(sigma^2 + s1^2) ~= sqrt(2)*s1, so at u = +-2*sqrt(2)*s1, g_n(u)/g_n(0) <= exp(-4/3) = 0.264
# (0.135 at exact match), whereas a smooth light gradient maintains outer_ratio >= 0.50:
_GRADIENT_COURSE_MAX_OUTER_RATIO: float = 0.5
# OpenCV cv2.remap maximum safe row count (strictly below SHRT_MAX = 32767):
_REMAP_CHUNK_ROWS: int = 16384

# Half-octave Gaussian-derivative scale bank (1.0 .. 16.0 px -> 7 octave pairs):
_SQRT2: float = math.sqrt(2.0)
_GRADIENT_COURSE_PROBE_MULT: float = 2.0 * _SQRT2
_SCALES: Tuple[float, ...] = (
    1.0,
    _SQRT2,
    2.0,
    2.0 * _SQRT2,
    4.0,
    4.0 * _SQRT2,
    8.0,
    8.0 * _SQRT2,
    16.0,
)
_DET_SCALE_INDICES: Tuple[int, ...] = (0, 2, 4, 6)  # 1.0, 2.0, 4.0, 8.0 px
_OCTAVE_PAIRS: Tuple[Tuple[int, int], ...] = tuple((i, i + 2) for i in range(len(_SCALES) - 2))
# Entry #39 #5 sparse 3-octave scale subset (1, 2, 4, 8, 16 px -> 4 octave pairs, zero half-octave passes):
_SPARSE_SCALE_INDICES: Tuple[int, ...] = (0, 2, 4, 6, 8)
_SPARSE_OCTAVE_PAIRS: Tuple[Tuple[int, int], ...] = ((0, 2), (2, 4), (4, 6), (6, 8))
# Exact isotropic 3x3 cell neighborhood kernel exp(-(dy^2 + dx^2)) (sigma_cell = 1/sqrt(2) cell,
# so +-2*sigma_cell = +-sqrt(2) spans the exact 3x3 cell neighborhood):
_CELL_NEIGHBOR_OFFSETS: Tuple[Tuple[int, int, float], ...] = tuple(
    (dy, dx, math.exp(-(dy * dy + dx * dx)))
    for dy in (-1, 0, 1)
    for dx in (-1, 0, 1)
)
# Minimum 3x3 neighborhood edge count for non-degenerate sample quartiles (Q25, Q50, Q75) and
# robust spread (IQR/MAD): 4 quartile bins require n >= 4 samples, preventing 1..3 px isolated
# specks from activating 9 full 16x16 TD cells with degenerate zero spread:
_MIN_CELL_EDGES_FOR_SPREAD: int = 4


# ==============================================================================
# Exact 1D Gaussian / Derivative Kernels & Startup Discrete Calibration
# ==============================================================================

def _gauss_1d(sigma: float) -> np.ndarray:
    """Exact discrete 1D normalized Gaussian kernel truncated at +-ceil(4*sigma)."""
    r = max(1, int(math.ceil(4.0 * sigma)))
    x = np.arange(-r, r + 1, dtype=np.float64)
    g = np.exp(-0.5 * (x / sigma) ** 2)
    return g / np.sum(g)


def _gauss_d1_corr_1d(sigma: float) -> np.ndarray:
    """Exact discrete 1D Gaussian first-derivative kernel in correlation convention (+dI/dx).

    `cv2.sepFilter2D` computes correlation `sum_j k[j] * I[x + j]`, so `k[j] = +(j / sigma^2) * g[j]`
    gives exact positive directional derivative `+dI/dx` on an increasing step edge.
    """
    r = max(1, int(math.ceil(4.0 * sigma)))
    x = np.arange(-r, r + 1, dtype=np.float64)
    g = np.exp(-0.5 * (x / sigma) ** 2)
    g = g / np.sum(g)
    k = (x / (sigma * sigma)) * g
    return k - np.mean(k)


def _calibrate_discrete_kernel(sigma: float) -> Tuple[np.ndarray, np.ndarray, float, float, int]:
    """Return (k0_f32, k1_corr_f32, c_d1, sigma_eff, radius) for scale `sigma`.

    `c_d1 = ||k1||_2^2 * ||k0||_2^2` is the exact discrete 2D white-noise variance gain of the
    separable directional first derivative.
    Because sub-pixel crest centering (`x_crest = x0 + delta_u * nx`) + bicubic evaluation
    recovers the continuous derivative crest for all `sigma >= 1.0`, the exact continuous
    Gaussian scale `sigma_eff = sigma` holds across all sub-pixel edge phases (`0.0..0.5`).
    """
    k0 = _gauss_1d(sigma)
    k1 = _gauss_d1_corr_1d(sigma)
    r = len(k0) // 2
    c_d1 = float(np.sum(k1 * k1) * np.sum(k0 * k0))
    return k0.astype(np.float32), k1.astype(np.float32), c_d1, float(sigma), r


_KERNEL_BANK: Tuple[Tuple[np.ndarray, np.ndarray, float, float, int], ...] = tuple(
    _calibrate_discrete_kernel(s) for s in _SCALES
)
_C_D1: Tuple[float, ...] = tuple(item[2] for item in _KERNEL_BANK)
_SIGMA_EFF: Tuple[float, ...] = tuple(item[3] for item in _KERNEL_BANK)
_RADII: Tuple[int, ...] = tuple(item[4] for item in _KERNEL_BANK)


def _calibrate_diff_var_gain(s1: float, s2: float) -> float:
    """Exact discrete 2D white-noise variance gain per component of `(grad_{s1} - grad_{s2})`."""
    k0_a, k1_a = _gauss_1d(s1), _gauss_d1_corr_1d(s1)
    k0_b, k1_b = _gauss_1d(s2), _gauss_d1_corr_1d(s2)
    c_a = float(np.sum(k1_a * k1_a) * np.sum(k0_a * k0_a))
    c_b = float(np.sum(k1_b * k1_b) * np.sum(k0_b * k0_b))
    off = (len(k0_b) - len(k0_a)) // 2
    dot0 = float(np.dot(k0_a, k0_b[off : off + len(k0_a)]))
    dot1 = float(np.dot(k1_a, k1_b[off : off + len(k1_a)]))
    return max(c_a + c_b - 2.0 * dot0 * dot1, 0.0)


_C_DIFF_DET: Tuple[float, ...] = tuple(
    _calibrate_diff_var_gain(_SCALES[i], _SCALES[i + 2]) for i in _DET_SCALE_INDICES
)

# ==============================================================================
# Change Log #63A: Unlimited Half-Octave Pyramid Scale Bank (L >= 3, D >= 8)
# ==============================================================================

class _DynamicScaleBank:
    """Compact coarse pyramid gradient bank cached for Stage 2 step1_depth reuse."""
    __slots__ = ("scales", "grads", "levels", "height", "width")

    def __init__(
        self,
        scales: Tuple[float, ...],
        grads: Dict[float, Tuple[np.ndarray, np.ndarray, float, int]],
        levels: Tuple[int, ...],
        height: int,
        width: int,
    ) -> None:
        self.scales = scales
        self.grads = grads
        self.levels = levels
        self.height = height
        self.width = width


def _build_box_pyramid_down(y32: np.ndarray) -> np.ndarray:
    """Exact 2x2 box-average downsample (drops odd trailing row/col for exact variance / 4)."""
    h, w = y32.shape
    h2, w2 = h // 2, w // 2
    if h2 < 1 or w2 < 1:
        return np.empty((0, 0), dtype=np.float32)
    yc = y32[: h2 * 2, : w2 * 2]
    return (0.25 * (yc[0::2, 0::2] + yc[0::2, 1::2] + yc[1::2, 0::2] + yc[1::2, 1::2])).astype(np.float32)


def _calibrate_coarse_kernel(level: int, s_tgt: float) -> Tuple[np.ndarray, np.ndarray, float, float, int, float]:
    """Return (k0_f32, k1_corr_f32, c_d1_full, s_eff, r_ker, s_ker) for pyramid level L >= 1."""
    d = float(1 << level)
    # Exact discrete U{0..D-1} variance of a D-wide box average is (D^2 - 1) / 12 = (4^L - 1) / 12.
    v_pre = (4.0 ** level - 1.0) / 12.0
    s_ker_sq = s_tgt * s_tgt - v_pre / (d * d)
    s_ker = math.sqrt(max(s_ker_sq, 0.04))
    k0 = _gauss_1d(s_ker)
    k1 = _gauss_d1_corr_1d(s_ker)
    r_ker = len(k0) // 2
    # White-noise variance divides by D^2 on box-downsample; gradient divides by D to restore full-res units:
    c_d1_full = float(np.sum(k1 * k1) * np.sum(k0 * k0)) / (d ** 4)
    s_eff = d * s_tgt
    return k0.astype(np.float32), k1.astype(np.float32), c_d1_full, s_eff, r_ker, s_ker


def _build_scale_bank_for_shape(h: int, w: int) -> List[Tuple[int, int, float, np.ndarray, np.ndarray, float, int]]:
    """Build coarse pyramid scale entries starting at L=3 (s_eff = 22.6274 px) up to image bounds.

    Returns list of (level, D, s_eff, k0_f32, k1_f32, c_d1_full, r_ker).
    Indices map to full bank indices starting at len(_SCALES) == 9 (`22.6274 px`).
    L=0 keeps entries 0..8 (`1.0 .. 16.0 px`) 100% identical to ce5eec4.
    """
    entries: List[Tuple[int, int, float, np.ndarray, np.ndarray, float, int]] = []
    # L=3 (D=8): add 22.6274 px (s_tgt = 2*sqrt(2)) to bridge 16.0 -> 32.0 with exact 2.0x ratio
    hl3, wl3 = h // 8, w // 8
    if hl3 > 0 and wl3 > 0:
        k0, k1, cd1, se, rk, _ = _calibrate_coarse_kernel(3, 2.0 * _SQRT2)
        if min(hl3, wl3) >= 8 and max(hl3, wl3) >= rk + 4:
            entries.append((3, 8, se, k0, k1, cd1, rk))
    level = 4
    while True:
        d = 1 << level
        hl, wl = h // d, w // d
        if min(hl, wl) < 8:
            break
        added_any = False
        for s_tgt in (2.0, 2.0 * _SQRT2):
            k0, k1, cd1, se, rk, _ = _calibrate_coarse_kernel(level, s_tgt)
            if min(hl, wl) < 8 or max(hl, wl) < rk + 4:
                return entries
            entries.append((level, d, se, k0, k1, cd1, rk))
            added_any = True
        if not added_any:
            break
        level += 1
    return entries


def _compute_coarse_grad(
    img_l: np.ndarray,
    k0: np.ndarray,
    k1: np.ndarray,
    d: int,
) -> Tuple[np.ndarray, np.ndarray]:
    """Compute separable Gaussian first derivative at level L scaled to full-res gradient units (1/D)."""
    inv_d = np.float32(1.0 / float(d))
    gx = cv2.sepFilter2D(img_l, cv2.CV_32F, k1, k0, borderType=cv2.BORDER_REFLECT_101) * inv_d
    gy = cv2.sepFilter2D(img_l, cv2.CV_32F, k0, k1, borderType=cv2.BORDER_REFLECT_101) * inv_d
    return gx, gy


def _bilinear_at_pts(arr: np.ndarray, ys: np.ndarray, xs: np.ndarray) -> np.ndarray:
    """Fast vectorized bilinear sample at floating-point (ys, xs) with edge clamping."""
    gh, gw = arr.shape
    yc = np.clip(ys, 0.0, float(gh - 1))
    xc = np.clip(xs, 0.0, float(gw - 1))
    y0 = np.floor(yc).astype(np.intp)
    x0 = np.floor(xc).astype(np.intp)
    y1 = np.minimum(y0 + 1, gh - 1)
    x1 = np.minimum(x0 + 1, gw - 1)
    wy = yc - y0
    wx = xc - x0
    return (
        arr[y0, x0] * (1.0 - wy) * (1.0 - wx)
        + arr[y0, x1] * (1.0 - wy) * wx
        + arr[y1, x0] * wy * (1.0 - wx)
        + arr[y1, x1] * wy * wx
    ).astype(np.float64)


def _expand_coarse_1d_kernel(k: np.ndarray, d: int) -> np.ndarray:
    """Expand a level-L 1D kernel (applied after D-wide box average / D^2) to exact full-res impulse response."""
    box = np.full(d, 1.0 / float(d), dtype=np.float64)
    up = np.zeros((len(k) - 1) * d + 1, dtype=np.float64)
    up[::d] = k.astype(np.float64)
    return np.convolve(up, box)


def _bilinear_1d_kernel(k_full: np.ndarray, d: int, shift_px: float) -> np.ndarray:
    """Resample a coarse-grid 1D kernel by bilinear interpolation evaluated at sub-pel offset `shift_px`."""
    # Evaluate exact weighted sum of two adjacent grid points spaced d full-res pixels apart
    u = float(shift_px) / float(d)
    frac = u - math.floor(u)
    if abs(frac) <= 1e-12:
        return k_full
    pad = np.pad(k_full, (d, d), mode="constant")
    return (1.0 - frac) * pad[d:-d] + frac * pad[0 : len(k_full)]


def _calibrate_coarse_diff_var_gain(
    s1_full: float,
    s2_full: float,
    c1: float,
    c2: float,
    k0_1: Optional[np.ndarray] = None,
    k1_1: Optional[np.ndarray] = None,
    d1: Optional[int] = None,
    k0_2: Optional[np.ndarray] = None,
    k1_2: Optional[np.ndarray] = None,
    d2: Optional[int] = None,
) -> float:
    """Exact discrete white-noise variance gain for (grad_{s1} - grad_{s2}).

    When full kernel specs are supplied, computes the exact separable 1D discrete full-res
    impulse difference variance taking the maximum over bilinear sub-pel phases when
    d2 > d1 so empirical noise satisfies emp_var / pred_var <= 1.00 with zero magic multiplier.
    """
    if (
        k0_1 is not None
        and k1_1 is not None
        and d1 is not None
        and k0_2 is not None
        and k1_2 is not None
        and d2 is not None
    ):
        a0 = _expand_coarse_1d_kernel(k0_1, d1)
        a1 = _expand_coarse_1d_kernel(k1_1, d1) / float(d1)
        b0_base = _expand_coarse_1d_kernel(k0_2, d2)
        b1_base = _expand_coarse_1d_kernel(k1_2, d2) / float(d2)
        max_var = 0.0
        shifts = (
            (0.0,)
            if d2 <= d1
            else (-0.5 * float(d2), -0.25 * float(d2), 0.0, 0.25 * float(d2), 0.5 * float(d2))
        )
        # Separable cross-term = sum_y (a0[y] b0[y]) * sum_x (a1[x] b1[x]) after center alignment
        for sy in shifts:
            for sx in shifts:
                b0 = _bilinear_1d_kernel(b0_base, d2, sy)
                b1 = _bilinear_1d_kernel(b1_base, d2, sx)
                # Align centers
                la0, lb0 = len(a0), len(b0)
                m0 = max(la0, lb0)
                p0a = np.zeros(m0, dtype=np.float64)
                p0b = np.zeros(m0, dtype=np.float64)
                p0a[(m0 - la0) // 2 : (m0 - la0) // 2 + la0] = a0
                p0b[(m0 - lb0) // 2 : (m0 - lb0) // 2 + lb0] = b0
                la1, lb1 = len(a1), len(b1)
                m1 = max(la1, lb1)
                p1a = np.zeros(m1, dtype=np.float64)
                p1b = np.zeros(m1, dtype=np.float64)
                p1a[(m1 - la1) // 2 : (m1 - la1) // 2 + la1] = a1
                p1b[(m1 - lb1) // 2 : (m1 - lb1) // 2 + lb1] = b1
                v_a = float(np.sum(p0a * p0a) * np.sum(p1a * p1a))
                v_b = float(np.sum(p0b * p0b) * np.sum(p1b * p1b))
                cov = float(np.sum(p0a * p0b) * np.sum(p1a * p1b))
                max_var = max(max_var, v_a + v_b - 2.0 * cov)
        return max(max_var, 1e-18)
    # Fallback: continuous Gaussian correlation cross-term
    r_geo = (2.0 * s1_full * s2_full) / max(s1_full * s1_full + s2_full * s2_full, 1e-12)
    cross = 2.0 * math.sqrt(max(c1 * c2, 0.0)) * (r_geo * r_geo)
    return max(c1 + c2 - cross, 1e-18)



# ==============================================================================
# Public Dataclasses (100% Contract Match)
# ==============================================================================

@dataclass(frozen=True)
class BlurWidthCardSpec:
    name: str
    method_name: str
    card_form: str
    card_ms_est: float
    card_ms_basis: str
    vram_mb_4k: float
    literature_sources: Tuple[str, ...]
    primary_text_status: str


BLUR_WIDTH_CARD_SPEC: BlurWidthCardSpec = BlurWidthCardSpec(
    name="blur_width",
    method_name="multiscale_zhuo_sim_1d_normal_ez_mrs",
    card_form="full-res sparse edge list + 16-px cell / quarter-res edge-aware area map",
    card_ms_est=3.2,
    card_ms_basis=(
        "4K UHD (3840x2160, 8.29M px) RTX 3050 Ti Mobile (~140 GB/s sustained GDDR6): "
        "1x/2x/4x R16F pyramid (~22 MB) + shared-tile separable Gx/Gy across 4 fine 1x + 5 coarse 2x/4x scales (~155 MB) "
        "+ MRS detection/NMS/sparse append (~100 MB) + sparse tangent Zhuo-Sim/erf motion deconvolution on ~5% edges (~35 MB) "
        "+ quarter-res (960x540) 24-iter edge-stopping diffusion & 16-px cell reduction (~40 MB) "
        "~= 352-410 MB traffic (~2.7 ms memory-bound) + ~0.5 ms dispatch/ALU overhead = 3.2 ms/film-frame."
    ),
    vram_mb_4k=92.0,
    literature_sources=(
        "Zhuo & Sim (2011), Pattern Recognition 44(9):1852-1858 ('Defocus map estimation from a single image')",
        "Elder & Zucker (1998), IEEE TPAMI 20(7):699-716 ('Local scale control for edge detection and blur estimation')",
        "Marshall, Burbeck, Ariely, Rolland & Martin (1996), JOSA A 13(4):681-688 ('Occlusion edge blur: a cue to relative visual depth')",
        "Lindeberg (1998), IJCV 30(2):117-156 ('Edge detection and ridge detection with automatic scale selection')",
    ),
    primary_text_status=(
        "Primary PDFs were not opened directly; closed-form Gaussian gradient-ratio, Rayleigh "
        "minimum-reliable-scale SNR, and Gauss*Box erf-ratio motion-deconvolution equations were "
        "independently derived from first principles and numerically verified in head-to-head "
        "synthetic Gaussian/disc/grain/pan bake-offs."
    ),
)

BLUR_WIDTH_SPARSE_CARD_SPEC: BlurWidthCardSpec = BlurWidthCardSpec(
    name="blur_width_sparse",
    method_name="sparse_outline_tile_3octave_zhuo_sim_ez_mrs",
    card_form="sparse active 16-px outline tiles (3 octave scales) + half-res piece/cell summary",
    card_ms_est=0.45,
    card_ms_basis=(
        "4K UHD RTX 3050 Ti Mobile (~140 GB/s sustained GDDR6) on ~8-10% active 16-px outline tiles: "
        "2x downsampled half-res R16F luma (~4.1 MB read/write) + tile-local shared-memory 3-octave "
        "separable Gx/Gy, NMS, course-termination, and Zhuo-Sim/erf on active tiles with 8-px halo "
        "(~1.8M px -> ~32 MB traffic) + compact sparse edge list & 16-px neighbor cell / piece reduction "
        "(~12 MB) ~= 48-52 MB traffic (~0.36 ms memory-bound) + ~0.09 ms dispatch = 0.45 ms/film-frame."
    ),
    vram_mb_4k=12.5,
    literature_sources=BLUR_WIDTH_CARD_SPEC.literature_sources,
    primary_text_status=BLUR_WIDTH_CARD_SPEC.primary_text_status,
)


@dataclass(frozen=True)
class BlurWidthConfig:
    bits: int = 10
    shutter_duty: float = DEFAULT_SHUTTER_DUTY
    min_confidence: float = FOCUS_MIN_CONFIDENCE
    spread_radius_px: Optional[float] = None
    outline_exclude_px: Optional[int] = None
    max_width_px: Optional[float] = float("inf")


@dataclass(frozen=True)
class PieceBlurSummary:
    piece_id: int
    valid: bool
    width_px: float
    relative_width: float
    excess_width_px: float
    spread_px: float = float("nan")
    confidence: float = 0.0
    inner_edge_count: int = 0
    excluded_outline_edge_count: int = 0
    motion_swamped_edge_count: int = 0


@dataclass
class EdgeBlurMap:
    edge_mask: np.ndarray
    candidate_edge_mask: np.ndarray
    normal_x: np.ndarray
    normal_y: np.ndarray
    normal_angle_rad: np.ndarray
    width_px: np.ndarray
    relative_width: np.ndarray
    excess_width_px: np.ndarray
    confidence: np.ndarray
    raw_width_px: np.ndarray
    motion_sigma_perp_px: np.ndarray
    motion_swamped_mask: np.ndarray
    raw_confidence_px: Optional[np.ndarray] = None

    def as_edge_records(self) -> Dict[str, np.ndarray]:
        """Return 1D structured arrays of all valid edges (`edge_mask == True`)."""
        ys, xs = np.nonzero(self.edge_mask)
        return {
            "y": ys.astype(np.int32),
            "x": xs.astype(np.int32),
            "nx": self.normal_x[ys, xs].astype(np.float32, copy=True),
            "ny": self.normal_y[ys, xs].astype(np.float32, copy=True),
            "angle_rad": self.normal_angle_rad[ys, xs].astype(np.float32, copy=True),
            "width_px": self.width_px[ys, xs].astype(np.float32, copy=True),
            "relative_width": self.relative_width[ys, xs].astype(np.float32, copy=True),
            "excess_width_px": self.excess_width_px[ys, xs].astype(np.float32, copy=True),
            "confidence": self.confidence[ys, xs].astype(np.float32, copy=True),
        }


@dataclass
class AreaBlurMap:
    width_px: np.ndarray
    relative_width: np.ndarray
    excess_width_px: np.ndarray
    confidence: np.ndarray
    valid: np.ndarray
    inner_edge_mask: np.ndarray
    piece_stats: Dict[int, PieceBlurSummary]


@dataclass
class FocusSplitInput:
    """Consumer 11 (`focus_split`): cell-grid optical blur view & neighbor separation contrast."""

    width_px: np.ndarray
    relative_width: np.ndarray
    confidence: np.ndarray
    valid: np.ndarray
    cell_px: int
    split_contrast: np.ndarray
    front_behind_opinion: None = None


@dataclass
class EdgeBlurOrderInput:
    """Consumer 11b (`edge_blur_order`): outline width compared against both adjacent sides."""

    order_vote: np.ndarray
    order_confidence: np.ndarray
    outline_width_px: np.ndarray
    side_a_width_px: np.ndarray
    side_b_width_px: np.ndarray
    valid_mask: np.ndarray
    abstain_reasons: Dict[str, int]


@dataclass
class SharpPixelInput:
    """Consumer 11c (`sharp_pixel`): eligible sharp-vs-blurred outline strip descriptor."""

    eligible_strip_mask: np.ndarray
    sharp_side: np.ndarray
    sharp_width_px: np.ndarray
    soft_width_px: np.ndarray
    confidence: np.ndarray


@dataclass
class RimRampInput:
    """Consumer 7 (`rim_ramp`): optical-blur rim half-width Phi^-1(0.97) * sigma_front clamped to 16 px."""

    rim_half_width_px: np.ndarray
    confidence: np.ndarray
    valid: np.ndarray


@dataclass
class CellBlurGrid:
    """Entry #36 & #39 per-cell optical blur grid for TD (`protect_focus`) & cell readers.

    Exact grid shape: `(ceil(H / cell_px), ceil(W / cell_px))` (for `cells_16px`, `cell_px == 16`).
    Built from the single shared measure: per-piece weighted median + spread when `piece_labels`
    is provided, or edge-backed 3x3 cell-neighborhood weighted median + spread when unlabeled
    (zero per-pixel color-blob diffusion). Guarantees bit-exact parity between `cells_16px`
    (`for_td_protect_focus()`) and `for_focus_split(cell_px=16)`.
    Unmeasured cells strictly carry `valid = False, width_px = NaN, relative_width = NaN,
    excess_width_px = NaN, spread_px = NaN, confidence = 0.0, edge_count = 0` — NEVER "sharp".
    """

    cell_px: int
    width_px: np.ndarray
    relative_width: np.ndarray
    excess_width_px: np.ndarray
    confidence: np.ndarray
    valid: np.ndarray
    spread_px: np.ndarray
    edge_count: np.ndarray


# ==============================================================================
# Pure-NumPy Mathematical Helpers
# ==============================================================================

def _block_size_for(frame_height: int) -> int:
    """Pure dyadic cell-budget block size (power-of-two target of 64 vertical cells, clamped [8, 64])."""
    if frame_height <= 0:
        return TD_CELL_PX
    ref_h = float(TD_CELL_PX * _TARGET_VERTICAL_CELLS)
    e = math.floor(math.log2(float(frame_height) / ref_h) + 0.5)
    shift = int(e)
    b = (TD_CELL_PX << min(shift, 2)) if shift >= 0 else (TD_CELL_PX >> min(-shift, 1))
    return max(8, min(64, b))


def _erf_vec(x: np.ndarray) -> np.ndarray:
    """Vectorized erf(x) via Abramowitz & Stegun eq. 7.1.26 (|err| < 1.5e-7, pure NumPy)."""
    ax = np.abs(x)
    t = 1.0 / (1.0 + 0.3275911 * ax)
    poly = t * (
        0.254829592
        + t * (-0.284496736 + t * (1.421413741 + t * (-1.453152027 + t * 1.061405429)))
    )
    y = 1.0 - poly * np.exp(-(ax * ax))
    return np.where(x >= 0.0, y, -y)


def _weighted_quantile(values: np.ndarray, weights: np.ndarray, q: float) -> float:
    """Deterministic midpoint weighted quantile on finite 1D arrays."""
    if values.size == 0:
        return float("nan")
    order = np.argsort(values, kind="mergesort")
    v = values[order].astype(np.float64, copy=False)
    w = weights[order].astype(np.float64, copy=False)
    cw = np.cumsum(w)
    total = float(cw[-1])
    if not math.isfinite(total) or total <= 0.0:
        return float("nan")
    cdf = (cw - 0.5 * w) / total
    return float(np.interp(q, cdf, v))


def _weighted_spread(values: np.ndarray, weights: np.ndarray, center: float) -> float:
    """Confidence-weighted robust Gaussian-scaled spread: max(MAD_sigma, half_IQR_sigma).

    Computes both Gaussian-consistent confidence-weighted MAD `1 / Phi^-1(0.75) * w_median(|v - center|)`
    and weighted half-IQR `0.5 * (q75 - q25) / Phi^-1(0.75)`, returning `max(mad_sigma, iqr_sigma)`.
    Both equal `sigma` identically on unimodal Gaussians, reject <25% outliers, return `0.0` when all
    edges agree identically, and capture genuine bimodal pieces (>25% second mode) even under grain.
    Returns `NaN` when empty or invalid.
    """
    if values.size == 0 or not math.isfinite(center):
        return float("nan")
    v64 = values.astype(np.float64, copy=False)
    w64 = weights.astype(np.float64, copy=False)
    mad_raw = _weighted_quantile(np.abs(v64 - center), w64, 0.50)
    if not math.isfinite(mad_raw):
        return float("nan")
    spread = _MAD_TO_SIGMA * mad_raw
    if v64.size >= 2:
        q25 = _weighted_quantile(v64, w64, 0.25)
        q75 = _weighted_quantile(v64, w64, 0.75)
        if math.isfinite(q25) and math.isfinite(q75):
            iqr_sigma = 0.5 * max(q75 - q25, 0.0) / _NORM_Q75_Z
            spread = max(spread, iqr_sigma)
    return float(spread)


def _weighted_median_and_spread(values: np.ndarray, weights: np.ndarray) -> Tuple[float, float]:
    """Fast joint weighted median and robust spread sharing one primary sort."""
    n = values.size
    if n == 0:
        return float("nan"), float("nan")
    if n == 1:
        v0 = float(values[0])
        w0 = float(weights[0])
        if not math.isfinite(v0) or not math.isfinite(w0) or w0 <= 0.0:
            return float("nan"), float("nan")
        return v0, 0.0
    order = np.argsort(values, kind="mergesort")
    v = values[order].astype(np.float64, copy=False)
    w = weights[order].astype(np.float64, copy=False)
    cw = np.cumsum(w)
    total = float(cw[-1])
    if not math.isfinite(total) or total <= 0.0:
        return float("nan"), float("nan")
    cdf = (cw - 0.5 * w) / total
    med = float(np.interp(0.50, cdf, v))
    mad_raw = _weighted_quantile(np.abs(v - med), w, 0.50)
    if not math.isfinite(mad_raw):
        return float("nan"), float("nan")
    spread = _MAD_TO_SIGMA * mad_raw
    q25 = float(np.interp(0.25, cdf, v))
    q75 = float(np.interp(0.75, cdf, v))
    iqr_sigma = 0.5 * max(q75 - q25, 0.0) / _NORM_Q75_Z
    spread = max(spread, iqr_sigma)
    return med, float(spread)


def pieces_differ_significantly(
    pa: PieceBlurSummary,
    pb: PieceBlurSummary,
    *,
    min_confidence: float = FOCUS_MIN_CONFIDENCE,
) -> Tuple[bool, float]:
    """Entry #39 #4 spread-significance comparison between two `PieceBlurSummary` objects.

    Two pieces count as optically different ONLY IF both are valid with `confidence >= min_confidence`,
    finite width and spread, AND:
      1. `|w_A - w_B| > 2.0 * hypot(spread_A, spread_B)` (gap clearly exceeds combined internal spread),
      2. `|w_A - w_B| >= _MIN_OPTICAL_SIGMA_DIFF_PX` (0.5 px),
      3. `|w_A - w_B| / max(min(w_A, w_B), 0.5) >= _MIN_OPTICAL_SIGMA_REL` (1/3).
    Otherwise returns `(False, 0.0)` (strictly silent).
    """
    if not pa.valid or not pb.valid:
        return False, 0.0
    if not (
        math.isfinite(pa.width_px)
        and math.isfinite(pb.width_px)
        and math.isfinite(pa.spread_px)
        and math.isfinite(pb.spread_px)
        and math.isfinite(pa.confidence)
        and math.isfinite(pb.confidence)
        and math.isfinite(min_confidence)
    ):
        return False, 0.0
    if pa.spread_px < 0.0 or pb.spread_px < 0.0:
        return False, 0.0
    c_min = min(pa.confidence, pb.confidence)
    if c_min < min_confidence or c_min <= 0.0:
        return False, 0.0

    gap = abs(pa.width_px - pb.width_px)
    s_comb = math.hypot(pa.spread_px, pb.spread_px)
    rel = gap / max(min(pa.width_px, pb.width_px), _NYQUIST_HALF_PX)

    if not (
        (gap > 2.0 * s_comb)
        and (gap >= _MIN_OPTICAL_SIGMA_DIFF_PX)
        and (rel >= _MIN_OPTICAL_SIGMA_REL)
    ):
        return False, 0.0

    margin_frac = (gap - 2.0 * s_comb) / max(gap, 1e-12)
    strength = float(min(max(c_min * margin_frac, 0.0), 1.0))
    if strength <= 0.0:
        return False, 0.0
    return True, strength


def _remap_chunked(
    src: np.ndarray,
    map_x: np.ndarray,
    map_y: np.ndarray,
    interp: int,
) -> np.ndarray:
    """Chunked `cv2.remap` safe for arbitrary `N >= 32767` (avoids OpenCV SHRT_MAX limit)."""
    n_rows = map_x.shape[0]
    if n_rows == 0:
        return np.empty(map_x.shape, dtype=src.dtype)
    if n_rows <= _REMAP_CHUNK_ROWS:
        return cv2.remap(src, map_x, map_y, interp, borderMode=cv2.BORDER_REPLICATE)
    out = np.empty(map_x.shape, dtype=src.dtype)
    for start in range(0, n_rows, _REMAP_CHUNK_ROWS):
        end = min(start + _REMAP_CHUNK_ROWS, n_rows)
        out[start:end] = cv2.remap(
            src, map_x[start:end], map_y[start:end], interp, borderMode=cv2.BORDER_REPLICATE
        )
    return out


def _dilate_bad_mask(bad_u8: np.ndarray, radius: int) -> np.ndarray:
    """Exact separable box dilation of a uint8 non-finite mask by `+-radius` pixels."""
    ksize = 2 * radius + 1
    k1 = np.ones(ksize, dtype=np.float32)
    dil = cv2.sepFilter2D(bad_u8, cv2.CV_32F, k1, k1, borderType=cv2.BORDER_REPLICATE)
    return dil > 0.5


def _validate_bool_mask(mask: np.ndarray, h: int, w: int, name: str) -> np.ndarray:
    arr = np.asarray(mask)
    if arr.ndim != 2 or arr.shape != (h, w):
        raise ValueError(f"{name} must have shape ({h}, {w}), got {arr.shape}")
    return arr.astype(bool, copy=False)


def _masked_box_pool(
    val: np.ndarray,
    conf: np.ndarray,
    mask: np.ndarray,
    radius: int,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Confidence-weighted optical sharpness-squared (`p = -2`) local box pooling strictly inside `mask`.

    Returns (pooled_width, pooled_conf, pooled_valid) at full resolution without bleeding
    values or NaNs from outside `mask`.
    """
    ksize = 2 * radius + 1
    m = mask & np.isfinite(val) & np.isfinite(conf) & (conf > 0.0)
    w_f = np.where(m, conf, 0.0).astype(np.float32)
    v_safe = np.maximum(np.where(m, val, _NYQUIST_HALF_PX), np.float32(_NYQUIST_HALF_PX)).astype(np.float32)
    num_f = np.where(m, conf / (v_safe * v_safe), 0.0).astype(np.float32)
    cnt_f = m.astype(np.float32)

    sum_w = cv2.boxFilter(w_f, cv2.CV_32F, (ksize, ksize), normalize=False, borderType=cv2.BORDER_CONSTANT)
    sum_num = cv2.boxFilter(num_f, cv2.CV_32F, (ksize, ksize), normalize=False, borderType=cv2.BORDER_CONSTANT)
    sum_cnt = cv2.boxFilter(cnt_f, cv2.CV_32F, (ksize, ksize), normalize=False, borderType=cv2.BORDER_CONSTANT)

    valid = (sum_cnt > 0.5) & (sum_w > 1e-12) & (sum_num > 1e-12)
    out_val = np.full(val.shape, np.nan, dtype=np.float32)
    out_conf = np.zeros(val.shape, dtype=np.float32)
    if np.any(valid):
        inv_w2 = sum_num[valid] / sum_w[valid]
        out_val[valid] = (1.0 / np.sqrt(np.maximum(inv_w2, np.float32(1e-12)))).astype(np.float32)
        out_conf[valid] = np.clip(sum_w[valid] / np.maximum(sum_cnt[valid], 1.0), 0.0, 1.0)
    return out_val, out_conf, valid


def _compute_cell_majority_piece_ids(
    piece_labels: np.ndarray,
    cell_px: int,
    active_cells: np.ndarray,
    luma_finite: Optional[np.ndarray] = None,
) -> Tuple[np.ndarray, np.ndarray]:
    """Compute exact per-cell majority `piece_id` over in-bounds pixels for `active_cells`.

    Returns `(cell_pid, is_homog)` of shape `(ceil(H/cell_px), ceil(W/cell_px))`.
    Fast vectorized min==max path handles homogeneous full cells; partial/boundary cells use exact
    per-cell mode over in-bounds (and finite, when `luma_finite` is supplied) pixels.
    """
    h, w = piece_labels.shape
    ch, cw = active_cells.shape
    cell_pid = np.zeros((ch, cw), dtype=piece_labels.dtype)
    is_homog = np.zeros((ch, cw), dtype=bool)
    fh = h // cell_px
    fw = w // cell_px
    if fh > 0 and fw > 0:
        pl_core = piece_labels[: fh * cell_px, : fw * cell_px].reshape(fh, cell_px, fw, cell_px)
        p_min = pl_core.min(axis=(1, 3))
        p_max = pl_core.max(axis=(1, 3))
        is_homog[:fh, :fw] = p_min == p_max
        cell_pid[:fh, :fw] = p_min
    need_maj = active_cells & (~is_homog)
    if np.any(need_maj):
        my, mx = np.nonzero(need_maj)
        for idx_m in range(my.size):
            cy_m = int(my[idx_m])
            cx_m = int(mx[idx_m])
            y0_m = cy_m * cell_px
            y1_m = min(h, y0_m + cell_px)
            x0_m = cx_m * cell_px
            x1_m = min(w, x0_m + cell_px)
            sub_pl = piece_labels[y0_m:y1_m, x0_m:x1_m]
            if luma_finite is not None:
                sub_fin = luma_finite[y0_m:y1_m, x0_m:x1_m]
                if np.any(sub_fin):
                    sub_pl = sub_pl[sub_fin]
            vals_p, cnts_p = np.unique(sub_pl, return_counts=True)
            cell_pid[cy_m, cx_m] = vals_p[int(np.argmax(cnts_p))]
    return cell_pid, is_homog


def _build_piece_cell_grid(
    piece_labels: np.ndarray,
    piece_stats: Dict[int, PieceBlurSummary],
    valid_area_mask: np.ndarray,
    cell_px: int,
    min_conf: float,
) -> CellBlurGrid:
    """Entry #39 #4 per-piece cell grid for `focus_split` when `piece_labels` is provided.

    Each cell inherits its majority piece's `PieceBlurSummary` (weighted median, robust spread,
    confidence, inner edge count), strictly gated by `valid_area_mask` (honoring non-finite luma,
    unknown pieces, and sparse active tiles). Unknown pieces stay strictly `valid=False, NaN, 0.0`.
    """
    h, w = piece_labels.shape
    ch = (h + cell_px - 1) // cell_px
    cw = (w + cell_px - 1) // cell_px

    cell_width = np.full((ch, cw), np.nan, dtype=np.float32)
    cell_rel = np.full((ch, cw), np.nan, dtype=np.float32)
    cell_exc = np.full((ch, cw), np.nan, dtype=np.float32)
    cell_spread = np.full((ch, cw), np.nan, dtype=np.float32)
    cell_conf = np.zeros((ch, cw), dtype=np.float32)
    cell_valid = np.zeros((ch, cw), dtype=bool)
    cell_edge_count = np.zeros((ch, cw), dtype=np.int32)

    if not np.any(valid_area_mask):
        return CellBlurGrid(
            cell_px=cell_px,
            width_px=cell_width,
            relative_width=cell_rel,
            excess_width_px=cell_exc,
            confidence=cell_conf,
            valid=cell_valid,
            spread_px=cell_spread,
            edge_count=cell_edge_count,
        )

    ph = ch * cell_px
    pw = cw * cell_px
    if ph != h or pw != w:
        va_pad = np.pad(valid_area_mask, ((0, ph - h), (0, pw - w)), mode="constant", constant_values=False)
    else:
        va_pad = valid_area_mask
    cell_has_va = va_pad.reshape(ch, cell_px, cw, cell_px).any(axis=(1, 3))
    if not np.any(cell_has_va):
        return CellBlurGrid(
            cell_px=cell_px,
            width_px=cell_width,
            relative_width=cell_rel,
            excess_width_px=cell_exc,
            confidence=cell_conf,
            valid=cell_valid,
            spread_px=cell_spread,
            edge_count=cell_edge_count,
        )

    cell_pid, is_homog = _compute_cell_majority_piece_ids(piece_labels, cell_px, cell_has_va, luma_finite=valid_area_mask)

    # Verify non-homogeneous candidate cells actually have valid_area_mask support on their majority pid:
    cand_cells = cell_has_va.copy()
    need_check = cand_cells & (~is_homog)
    if np.any(need_check):
        my, mx = np.nonzero(need_check)
        for idx_m in range(my.size):
            cy_m = int(my[idx_m])
            cx_m = int(mx[idx_m])
            y0_m = cy_m * cell_px
            y1_m = min(h, y0_m + cell_px)
            x0_m = cx_m * cell_px
            x1_m = min(w, x0_m + cell_px)
            pid_m = cell_pid[cy_m, cx_m]
            if not np.any(valid_area_mask[y0_m:y1_m, x0_m:x1_m] & (piece_labels[y0_m:y1_m, x0_m:x1_m] == pid_m)):
                cand_cells[cy_m, cx_m] = False

    if np.any(cand_cells):
        cy_a, cx_a = np.nonzero(cand_cells)
        pids_a = cell_pid[cy_a, cx_a]
        uniq_p, inv_p = np.unique(pids_a, return_inverse=True)
        n_u = uniq_p.size
        lut_ok = np.zeros(n_u, dtype=bool)
        lut_w = np.full(n_u, np.nan, dtype=np.float32)
        lut_r = np.full(n_u, np.nan, dtype=np.float32)
        lut_e = np.full(n_u, np.nan, dtype=np.float32)
        lut_sp = np.full(n_u, np.nan, dtype=np.float32)
        lut_c = np.zeros(n_u, dtype=np.float32)
        lut_cnt = np.zeros(n_u, dtype=np.int32)
        for i_u in range(n_u):
            ps = piece_stats.get(int(uniq_p[i_u]))
            if (
                ps is not None
                and ps.valid
                and ps.inner_edge_count > 0
                and math.isfinite(ps.width_px)
                and math.isfinite(ps.spread_px)
                and ps.spread_px >= 0.0
                and math.isfinite(ps.confidence)
                and ps.confidence >= min_conf
            ):
                lut_ok[i_u] = True
                lut_w[i_u] = np.float32(ps.width_px)
                lut_r[i_u] = np.float32(ps.relative_width)
                lut_e[i_u] = np.float32(ps.excess_width_px)
                lut_sp[i_u] = np.float32(ps.spread_px)
                lut_c[i_u] = np.float32(min(max(ps.confidence, 0.0), 1.0))
                lut_cnt[i_u] = np.int32(ps.inner_edge_count)

        ok_a = lut_ok[inv_p]
        if np.any(ok_a):
            vy = cy_a[ok_a]
            vx = cx_a[ok_a]
            vi = inv_p[ok_a]
            cell_valid[vy, vx] = True
            cell_width[vy, vx] = lut_w[vi]
            cell_rel[vy, vx] = lut_r[vi]
            cell_exc[vy, vx] = lut_e[vi]
            cell_spread[vy, vx] = lut_sp[vi]
            cell_conf[vy, vx] = lut_c[vi]
            cell_edge_count[vy, vx] = lut_cnt[vi]

    return CellBlurGrid(
        cell_px=cell_px,
        width_px=cell_width,
        relative_width=cell_rel,
        excess_width_px=cell_exc,
        confidence=cell_conf,
        valid=cell_valid,
        spread_px=cell_spread,
        edge_count=cell_edge_count,
    )


def _segmented_weighted_quantiles(
    seg_ids: np.ndarray,
    values: np.ndarray,
    weights: np.ndarray,
    qs: Tuple[float, ...],
    n_segs: int,
) -> List[np.ndarray]:
    """Vectorized deterministic midpoint weighted quantiles sharing one lexsort across `n_segs` segments.

    Matches `_weighted_quantile` (`np.interp(q, (cumsum(w) - 0.5*w)/sum(w), v)`) per segment.
    """
    out = [np.full(n_segs, np.nan, dtype=np.float64) for _ in qs]
    if seg_ids.size == 0:
        return out
    order = np.lexsort((values, seg_ids))
    s_ord = seg_ids[order]
    v_ord = values[order].astype(np.float64, copy=False)
    w_ord = weights[order].astype(np.float64, copy=False)

    counts = np.bincount(s_ord, minlength=n_segs)
    nonempty = counts > 0
    if not np.any(nonempty):
        return out
    ends = np.cumsum(counts)
    starts = ends - counts
    active_segs = np.nonzero(nonempty)[0]
    s0 = starts[active_segs]
    s1 = ends[active_segs] - 1

    cw_global = np.cumsum(w_ord)
    seg_start_off = np.zeros(n_segs, dtype=np.float64)
    has_prev = s0 > 0
    seg_start_off[active_segs[has_prev]] = cw_global[s0[has_prev] - 1]
    # Exact per-segment total via reduceat (avoids subtraction drift across large frames)
    tot_active = np.add.reduceat(w_ord, s0)
    tot_full = np.zeros(n_segs, dtype=np.float64)
    tot_full[active_segs] = tot_active

    valid_seg = np.isfinite(tot_active) & (tot_active > 0.0)
    cw_local = np.maximum(cw_global - seg_start_off[s_ord], 0.0)
    denom_full = np.where(tot_full[s_ord] > 0.0, tot_full[s_ord], 1.0)
    cdf = np.clip((cw_local - 0.5 * w_ord) / denom_full, 0.0, 1.0)

    # Pack (seg_id, cdf) with stride 2.0 (> 1.0 gap between adjacent segments) for single searchsorted
    cdf_key = s_ord.astype(np.float64) * 2.0 + cdf
    act_ok = active_segs[valid_seg]
    s0_ok = s0[valid_seg]
    s1_ok = s1[valid_seg]
    act_key_base = act_ok.astype(np.float64) * 2.0
    cdf_s0 = cdf[s0_ok]
    cdf_s1 = cdf[s1_ok]
    v_s0 = v_ord[s0_ok]
    v_s1 = v_ord[s1_ok]

    for q_idx, q in enumerate(qs):
        idx_hi = np.searchsorted(cdf_key, act_key_base + q, side="left")
        idx_hi = np.clip(idx_hi, s0_ok, s1_ok)
        idx_lo = np.maximum(idx_hi - 1, s0_ok)
        c_lo = cdf[idx_lo]
        c_hi = cdf[idx_hi]
        v_lo = v_ord[idx_lo]
        v_hi = v_ord[idx_hi]
        dc = c_hi - c_lo
        safe_dc = np.where(dc > 0.0, dc, 1.0)
        t = np.where(dc > 0.0, np.clip((q - c_lo) / safe_dc, 0.0, 1.0), 0.0)
        interp_v = v_lo + t * (v_hi - v_lo)
        interp_v = np.where(q <= cdf_s0, v_s0, np.where(q >= cdf_s1, v_s1, interp_v))
        out[q_idx][act_ok] = interp_v
    return out


def _compute_cells_from_edges(
    edge_width: np.ndarray,
    edge_conf: np.ndarray,
    edge_mask: np.ndarray,
    cell_px: int,
    frame_sharpest_width_px: float,
    min_conf: float,
    *,
    luma_finite: Optional[np.ndarray] = None,
    piece_labels: Optional[np.ndarray] = None,
    cell_allowed: Optional[np.ndarray] = None,
    valid_area_mask: Optional[np.ndarray] = None,
) -> CellBlurGrid:
    """Entry #39 #4 per-cell optical width, robust spread & edge count from 3x3 cell neighbors.

    100% vectorized pure-NumPy implementation: buckets confident inner edges strictly by
    `(y // cell_px, x // cell_px)`, expands across the 9 immediate 3x3 neighbor offsets with
    isotropic Gaussian cell weights `exp(-(dy^2 + dx^2))` and exact `n_center` neighbor weight
    capping (`sw * min(1.0, n_center / n_src)`), confined strictly to the cell's majority
    `piece_id` when `piece_labels` is provided. Unmeasured cells remain strictly `unknown`.
    """
    h, w = edge_mask.shape
    ch = (h + cell_px - 1) // cell_px
    cw = (w + cell_px - 1) // cell_px
    n_cells = ch * cw

    cell_width = np.full((ch, cw), np.nan, dtype=np.float32)
    cell_rel = np.full((ch, cw), np.nan, dtype=np.float32)
    cell_exc = np.full((ch, cw), np.nan, dtype=np.float32)
    cell_spread = np.full((ch, cw), np.nan, dtype=np.float32)
    cell_conf = np.zeros((ch, cw), dtype=np.float32)
    cell_valid = np.zeros((ch, cw), dtype=bool)
    cell_edge_count = np.zeros((ch, cw), dtype=np.int32)

    em = edge_mask & np.isfinite(edge_width) & np.isfinite(edge_conf) & (edge_conf > 0.0)
    ey, ex = np.nonzero(em)
    if ey.size == 0:
        return CellBlurGrid(
            cell_px=cell_px,
            width_px=cell_width,
            relative_width=cell_rel,
            excess_width_px=cell_exc,
            confidence=cell_conf,
            valid=cell_valid,
            spread_px=cell_spread,
            edge_count=cell_edge_count,
        )

    ph = ch * cell_px
    pw = cw * cell_px
    need_pad = (ph != h) or (pw != w)
    pad_spec = ((0, ph - h), (0, pw - w))

    cell_elig = np.ones((ch, cw), dtype=bool)
    if cell_allowed is not None:
        cell_elig &= cell_allowed
    if luma_finite is not None and not np.all(luma_finite):
        lf_pad = np.pad(luma_finite, pad_spec, mode="constant", constant_values=False) if need_pad else luma_finite
        cell_elig &= lf_pad.reshape(ch, cell_px, cw, cell_px).any(axis=(1, 3))
    if valid_area_mask is not None:
        va_pad = np.pad(valid_area_mask, pad_spec, mode="constant", constant_values=False) if need_pad else valid_area_mask
        cell_elig &= va_pad.reshape(ch, cell_px, cw, cell_px).any(axis=(1, 3))

    src_cy = ey // cell_px
    src_cx = ex // cell_px
    ec = src_cy * cw + src_cx
    ew_arr = edge_width[ey, ex].astype(np.float64, copy=False)
    econf_arr = edge_conf[ey, ex].astype(np.float64, copy=False)
    has_pl = piece_labels is not None
    ep_arr = piece_labels[ey, ex] if has_pl else None

    counts = np.bincount(ec, minlength=n_cells)
    min_edges = min(_MIN_CELL_EDGES_FOR_SPREAD, max(1, cell_px))
    cnt_2d = counts.reshape(ch, cw).astype(np.float32)
    cnt_3x3 = cv2.boxFilter(cnt_2d, cv2.CV_32F, (3, 3), normalize=False, borderType=cv2.BORDER_CONSTANT)
    active_cells = (cnt_3x3 >= float(min_edges) - 0.5) & cell_elig
    if not np.any(active_cells):
        return CellBlurGrid(
            cell_px=cell_px,
            width_px=cell_width,
            relative_width=cell_rel,
            excess_width_px=cell_exc,
            confidence=cell_conf,
            valid=cell_valid,
            spread_px=cell_spread,
            edge_count=cell_edge_count,
        )

    act_ys, act_xs = np.nonzero(active_cells)
    act_ids = act_ys * cw + act_xs
    n_act = act_ids.size

    cell_to_act = np.full(n_cells, -1, dtype=np.int32)
    cell_to_act[act_ids] = np.arange(n_act, dtype=np.int32)

    act_pid: Optional[np.ndarray] = None
    if has_pl:
        assert piece_labels is not None
        cell_pid, _ = _compute_cell_majority_piece_ids(piece_labels, cell_px, active_cells, luma_finite)
        act_pid = cell_pid[act_ys, act_xs]

    # Exact center-cell matching edge count per active cell (for neighbor weight capping)
    c_act = cell_to_act[ec]
    c_keep = c_act >= 0
    if has_pl:
        assert ep_arr is not None and act_pid is not None
        c_idx = np.nonzero(c_keep)[0]
        c_match = ep_arr[c_idx] == act_pid[c_act[c_idx]]
        c_act_matched = c_act[c_idx[c_match]]
    else:
        c_act_matched = c_act[c_keep]
    n_center = np.bincount(c_act_matched, minlength=n_act).astype(np.int32)

    # Vectorized 9-offset broadcast: source edge (src_cy, src_cx) -> destination cell (src_cy - dy, src_cx - dx)
    a_chunks: List[np.ndarray] = []
    v_chunks: List[np.ndarray] = []
    c_chunks: List[np.ndarray] = []
    sw_chunks: List[np.ndarray] = []
    for dy, dx, sw in _CELL_NEIGHBOR_OFFSETS:
        dst_y = src_cy - dy
        dst_x = src_cx - dx
        in_b = (dst_y >= 0) & (dst_y < ch) & (dst_x >= 0) & (dst_x < cw)
        if not np.any(in_b):
            continue
        idx_b = np.nonzero(in_b)[0]
        dst_cid = dst_y[idx_b] * cw + dst_x[idx_b]
        da = cell_to_act[dst_cid]
        keep = da >= 0
        if not np.any(keep):
            continue
        da = da[keep]
        src_idx = idx_b[keep]
        if has_pl:
            assert ep_arr is not None and act_pid is not None
            pm = ep_arr[src_idx] == act_pid[da]
            if not np.any(pm):
                continue
            da = da[pm]
            src_idx = src_idx[pm]
        # For a fixed offset (dy, dx), each active destination cell receives edges from at most 1 source cell
        n_src_per_act = np.bincount(da, minlength=n_act)
        nc_da = n_center[da]
        ns_da = n_src_per_act[da]
        eff_sw = np.where(
            nc_da > 0,
            sw * np.minimum(1.0, nc_da.astype(np.float64) / np.maximum(ns_da, 1)),
            sw,
        )
        a_chunks.append(da)
        v_chunks.append(ew_arr[src_idx])
        c_chunks.append(econf_arr[src_idx])
        sw_chunks.append(eff_sw)

    if not a_chunks:
        return CellBlurGrid(
            cell_px=cell_px,
            width_px=cell_width,
            relative_width=cell_rel,
            excess_width_px=cell_exc,
            confidence=cell_conf,
            valid=cell_valid,
            spread_px=cell_spread,
            edge_count=cell_edge_count,
        )

    all_a = np.concatenate(a_chunks)
    all_v = np.concatenate(v_chunks)
    all_c = np.concatenate(c_chunks)
    all_sw = np.concatenate(sw_chunks)
    all_w = all_sw * all_c

    total_cnt = np.bincount(all_a, minlength=n_act)
    sum_sw = np.bincount(all_a, weights=all_sw, minlength=n_act)
    sum_w = np.bincount(all_a, weights=all_w, minlength=n_act)
    c_cell = sum_w / np.maximum(sum_sw, 1e-12)

    ok_cell = (
        (total_cnt >= min_edges)
        & np.isfinite(c_cell)
        & (c_cell >= min_conf)
        & np.isfinite(sum_w)
        & (sum_w > 0.0)
    )
    if not np.any(ok_cell):
        return CellBlurGrid(
            cell_px=cell_px,
            width_px=cell_width,
            relative_width=cell_rel,
            excess_width_px=cell_exc,
            confidence=cell_conf,
            valid=cell_valid,
            spread_px=cell_spread,
            edge_count=cell_edge_count,
        )

    # Compact to surviving active cells before segmented sort
    ok_ids = np.nonzero(ok_cell)[0]
    n_ok = ok_ids.size
    remap = np.full(n_act, -1, dtype=np.int32)
    remap[ok_ids] = np.arange(n_ok, dtype=np.int32)
    seg_raw = remap[all_a]
    keep_e = seg_raw >= 0
    seg_e = seg_raw[keep_e]
    val_e = all_v[keep_e]
    wt_e = all_w[keep_e]

    q25, med, q75 = _segmented_weighted_quantiles(seg_e, val_e, wt_e, (0.25, 0.50, 0.75), n_ok)
    abs_dev = np.abs(val_e - med[seg_e])
    (mad_raw,) = _segmented_weighted_quantiles(seg_e, abs_dev, wt_e, (0.50,), n_ok)
    mad_sigma = _MAD_TO_SIGMA * mad_raw
    iqr_sigma = 0.5 * np.maximum(q75 - q25, 0.0) / _NORM_Q75_Z
    spread = np.maximum(mad_sigma, iqr_sigma)
    # Match _weighted_median_and_spread exact singleton convention (n == 1 -> spread = 0.0)
    is_single = total_cnt[ok_ids] == 1
    spread = np.where(is_single, 0.0, spread)

    fin_ok = np.isfinite(med) & np.isfinite(spread)
    if np.any(fin_ok):
        fin_act = ok_ids[fin_ok]
        fy = act_ys[fin_act]
        fx = act_xs[fin_act]
        cell_valid[fy, fx] = True
        cell_width[fy, fx] = med[fin_ok].astype(np.float32)
        cell_spread[fy, fx] = spread[fin_ok].astype(np.float32)
        cell_conf[fy, fx] = np.clip(c_cell[fin_act], 0.0, 1.0).astype(np.float32)
        cell_edge_count[fy, fx] = total_cnt[fin_act].astype(np.int32)

    if math.isfinite(frame_sharpest_width_px) and np.any(cell_valid):
        denom = max(frame_sharpest_width_px, _NYQUIST_HALF_PX)
        cw_val = cell_width[cell_valid]
        cell_rel[cell_valid] = (cw_val / denom).astype(np.float32)
        cell_exc[cell_valid] = np.sqrt(
            np.maximum(cw_val * cw_val - frame_sharpest_width_px * frame_sharpest_width_px, 0.0)
        ).astype(np.float32)

    return CellBlurGrid(
        cell_px=cell_px,
        width_px=cell_width,
        relative_width=cell_rel,
        excess_width_px=cell_exc,
        confidence=cell_conf,
        valid=cell_valid,
        spread_px=cell_spread,
        edge_count=cell_edge_count,
    )


# ==============================================================================
# BlurWidthResult & All Consumer Adapters (Single Shared Measure Only!)
# ==============================================================================

@dataclass
class BlurWidthResult:
    edges: EdgeBlurMap
    areas: AreaBlurMap
    cells_16px: CellBlurGrid
    frame_sharpest_width_px: float
    width: int
    height: int
    bits: int
    block_px: int
    card_spec: BlurWidthCardSpec
    diagnostics: Dict[str, Any]

    def _min_conf(self) -> float:
        return float(self.diagnostics.get("min_confidence", FOCUS_MIN_CONFIDENCE))

    def for_td_protect_focus(self) -> CellBlurGrid:
        """Entry #36 TD `protect_focus` consumer view: canonical 16-px cell blur grid."""
        return self.cells_16px

    def for_focus_split(self, cell_px: Optional[int] = None) -> FocusSplitInput:
        """Consumer 11 (`focus_split`): per-cell optical width & neighbor split contrast."""
        if cell_px is None:
            cell = self.block_px
        else:
            if isinstance(cell_px, bool) or not isinstance(cell_px, (int, np.integer)):
                raise ValueError(f"cell_px must be a positive integer, got {cell_px!r}")
            cell = int(cell_px)
            if cell < 1:
                raise ValueError(f"cell_px must be >= 1, got {cell}")

        pl_ref = getattr(self, "_piece_labels", None)
        use_piece_grid = pl_ref is not None and len(self.areas.piece_stats) > 0
        steps: Tuple[int, ...] = (1,) if use_piece_grid else (1, 2)
        if cell == TD_CELL_PX:
            # Exact single-measure parity with `for_td_protect_focus()` (`self.cells_16px`):
            grid = self.cells_16px
        elif use_piece_grid:
            assert pl_ref is not None
            grid = _build_piece_cell_grid(
                pl_ref,
                self.areas.piece_stats,
                self.areas.valid,
                cell,
                self._min_conf(),
            )
        else:
            grid = _compute_cells_from_edges(
                self.edges.width_px,
                self.edges.confidence,
                self.areas.inner_edge_mask,
                cell,
                self.frame_sharpest_width_px,
                self._min_conf(),
                valid_area_mask=self.areas.valid,
            )
        cell_width = grid.width_px
        cell_rel = grid.relative_width
        cell_conf = grid.confidence
        cell_valid = grid.valid
        cell_spread = grid.spread_px
        ch, cw = cell_valid.shape

        # Neighbor blur-width separation contrast gated by Entry #39 #4 spread-significance rule
        # (|w_A - w_B| > 2 * hypot(spread_A, spread_B), abs >= 0.5 px, rel >= 1/3;
        # strictly 0 where unknown or within spread; NEVER emits front/behind opinion — Entry #32):
        split_contrast = np.zeros((ch, cw), dtype=np.float32)
        rel_span = 1.0 - _MIN_OPTICAL_SIGMA_REL  # 2/3 (full contrast at >= 2x optical width ratio)
        offsets = ((-1, 0), (1, 0), (0, -1), (0, 1), (-1, -1), (-1, 1), (1, -1), (1, 1))
        for step in steps:
            for dy_u, dx_u in offsets:
                dy, dx = step * dy_u, step * dx_u
                y0_a, y1_a = max(0, -dy), min(ch, ch - dy)
                x0_a, x1_a = max(0, -dx), min(cw, cw - dx)
                if y0_a >= y1_a or x0_a >= x1_a:
                    continue
                y0_b, y1_b = y0_a + dy, y1_a + dy
                x0_b, x1_b = x0_a + dx, x1_a + dx

                va = cell_valid[y0_a:y1_a, x0_a:x1_a]
                vb = cell_valid[y0_b:y1_b, x0_b:x1_b]
                both = va & vb
                if not np.any(both):
                    continue

                wa = cell_width[y0_a:y1_a, x0_a:x1_a]
                wb = cell_width[y0_b:y1_b, x0_b:x1_b]
                spa = cell_spread[y0_a:y1_a, x0_a:x1_a]
                spb = cell_spread[y0_b:y1_b, x0_b:x1_b]

                if step == 2:
                    # 2-cell bridge fires ONLY across a 1-cell empty or mixed transition strip
                    # (midpoint cell invalid OR midpoint spread strictly larger than both endpoints):
                    y0_m, y1_m = y0_a + dy_u, y1_a + dy_u
                    x0_m, x1_m = x0_a + dx_u, x1_a + dx_u
                    vm = cell_valid[y0_m:y1_m, x0_m:x1_m]
                    spm = cell_spread[y0_m:y1_m, x0_m:x1_m]
                    is_trans = (~vm) | (np.isfinite(spm) & (spm > np.maximum(spa, spb)))
                    both = both & is_trans
                    if not np.any(both):
                        continue

                ca = cell_conf[y0_a:y1_a, x0_a:x1_a]
                cb = cell_conf[y0_b:y1_b, x0_b:x1_b]

                w_lo = np.minimum(wa, wb)
                w_hi = np.maximum(wa, wb)
                abs_gap = w_hi - w_lo
                rel_gap = abs_gap / np.maximum(w_lo, _NYQUIST_HALF_PX)
                s_comb = np.hypot(spa, spb)
                spread_ok = np.isfinite(s_comb) & (abs_gap > 2.0 * s_comb)

                clear = both & spread_ok & (abs_gap >= _MIN_OPTICAL_SIGMA_DIFF_PX) & (rel_gap >= _MIN_OPTICAL_SIGMA_REL)
                if not np.any(clear):
                    continue
                ramp = np.clip((rel_gap - _MIN_OPTICAL_SIGMA_REL) / rel_span, 0.0, 1.0)
                c_pair = np.where(clear, np.minimum(ca, cb) * ramp, 0.0).astype(np.float32)
                cur = split_contrast[y0_a:y1_a, x0_a:x1_a]
                np.maximum(cur, c_pair, out=cur)

        split_contrast = np.where(cell_valid, np.clip(split_contrast, 0.0, 1.0), 0.0).astype(np.float32)

        return FocusSplitInput(
            width_px=cell_width,
            relative_width=cell_rel,
            confidence=cell_conf,
            valid=cell_valid,
            cell_px=cell,
            split_contrast=split_contrast,
            front_behind_opinion=None,
        )

    def _pool_sides_on_boundary(
        self,
        boundary_mask: np.ndarray,
        side_a_mask: np.ndarray,
        side_b_mask: np.ndarray,
    ) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
        h, w = self.height, self.width
        bnd = _validate_bool_mask(boundary_mask, h, w, "boundary_mask")
        sa = _validate_bool_mask(side_a_mask, h, w, "side_a_mask")
        sb = _validate_bool_mask(side_b_mask, h, w, "side_b_mask")

        r_side = max(8, self.block_px)
        wa, ca, va = _masked_box_pool(self.areas.width_px, self.areas.confidence, sa & self.areas.valid, r_side)
        wb, cb, vb = _masked_box_pool(self.areas.width_px, self.areas.confidence, sb & self.areas.valid, r_side)
        return bnd, sa, sb, wa, ca, va, wb, cb, vb

    def for_edge_blur_order(
        self,
        boundary_mask: np.ndarray,
        side_a_mask: np.ndarray,
        side_b_mask: np.ndarray,
    ) -> EdgeBlurOrderInput:
        """Consumer 11b (`edge_blur_order`): outline width compared against both adjacent sides."""
        h, w = self.height, self.width
        bnd, _sa, _sb, wa, ca, va, wb, cb, vb = self._pool_sides_on_boundary(
            boundary_mask, side_a_mask, side_b_mask
        )

        # Sample outline edge width from self.edges within a tight +-3 px search radius around
        # the geometric boundary mask (absorbs 0..2 px geometric-vs-NMS crest offset):
        r_bnd = 3
        w_out_pool, c_out_pool, v_out_pool = _masked_box_pool(
            self.edges.width_px, self.edges.confidence, self.edges.edge_mask, r_bnd
        )
        # Prefer exact pixel edge reading when boundary_mask hits the crest directly:
        direct_e = self.edges.edge_mask & np.isfinite(self.edges.width_px)
        w_out = np.where(direct_e, self.edges.width_px, w_out_pool).astype(np.float32)
        c_out = np.where(direct_e, self.edges.confidence, c_out_pool).astype(np.float32)
        v_out = direct_e | v_out_pool

        # Check nearby motion-swamped edges for explicit Rule 4 abstention accounting:
        k_sw = 2 * r_bnd + 1
        sw_near = (
            cv2.boxFilter(
                self.edges.motion_swamped_mask.astype(np.float32),
                cv2.CV_32F,
                (k_sw, k_sw),
                normalize=False,
                borderType=cv2.BORDER_CONSTANT,
            )
            > 0.5
        )

        order_vote = np.zeros((h, w), dtype=np.int8)
        order_conf = np.zeros((h, w), dtype=np.float32)
        out_w_map = np.full((h, w), np.nan, dtype=np.float32)
        sa_w_map = np.full((h, w), np.nan, dtype=np.float32)
        sb_w_map = np.full((h, w), np.nan, dtype=np.float32)

        abstain_reasons: Dict[str, int] = {
            "outline_motion_swamped": 0,
            "outline_unknown": 0,
            "side_a_unknown": 0,
            "side_b_unknown": 0,
            "low_confidence": 0,
            "sides_similar_blur": 0,
            "outline_ambiguous": 0,
        }

        if np.any(bnd):
            min_conf = self._min_conf()
            out_w_map = np.where(bnd & v_out, w_out, np.nan).astype(np.float32)
            sa_w_map = np.where(bnd & va, wa, np.nan).astype(np.float32)
            sb_w_map = np.where(bnd & vb, wb, np.nan).astype(np.float32)

            m_swamp = bnd & (~v_out) & sw_near
            m_out_unk = bnd & (~v_out) & (~sw_near)
            m_sa_unk = bnd & v_out & (~va)
            m_sb_unk = bnd & v_out & va & (~vb)

            all_valid = bnd & v_out & va & vb
            c_min = np.minimum(np.minimum(c_out, ca), cb)
            m_low_c = all_valid & (c_min < min_conf)
            cand = all_valid & (c_min >= min_conf)

            w_lo = np.minimum(wa, wb)
            w_hi = np.maximum(wa, wb)
            gap = w_hi - w_lo
            rel_gap = gap / np.maximum(w_lo, _NYQUIST_HALF_PX)
            clear_sides = (gap >= _MIN_OPTICAL_SIGMA_DIFF_PX) & (rel_gap >= _MIN_OPTICAL_SIGMA_REL)
            m_sim = cand & (~clear_sides)

            testable = cand & clear_sides
            d_a = np.abs(w_out - wa)
            d_b = np.abs(w_out - wb)
            safe_gap = np.maximum(gap, 1e-12)
            margin = (d_b - d_a) / safe_gap
            consistent = np.minimum(d_a, d_b) <= _EDGE_ORDER_OUTER_CONSISTENCY * safe_gap
            decisive = testable & (np.abs(margin) >= _EDGE_ORDER_AMBIGUITY_MARGIN) & consistent
            m_ambig = testable & (~decisive)

            vote_a = decisive & (margin > 0.0)
            vote_b = decisive & (margin < 0.0)
            order_vote[vote_a] = 1
            order_vote[vote_b] = -1
            order_conf[decisive] = np.clip(c_min[decisive] * np.minimum(1.0, np.abs(margin[decisive])), 0.0, 1.0)

            abstain_reasons["outline_motion_swamped"] = int(np.count_nonzero(m_swamp))
            abstain_reasons["outline_unknown"] = int(np.count_nonzero(m_out_unk))
            abstain_reasons["side_a_unknown"] = int(np.count_nonzero(m_sa_unk))
            abstain_reasons["side_b_unknown"] = int(np.count_nonzero(m_sb_unk))
            abstain_reasons["low_confidence"] = int(np.count_nonzero(m_low_c))
            abstain_reasons["sides_similar_blur"] = int(np.count_nonzero(m_sim))
            abstain_reasons["outline_ambiguous"] = int(np.count_nonzero(m_ambig))

        valid_mask = order_vote != 0
        return EdgeBlurOrderInput(
            order_vote=order_vote,
            order_confidence=order_conf,
            outline_width_px=out_w_map,
            side_a_width_px=sa_w_map,
            side_b_width_px=sb_w_map,
            valid_mask=valid_mask,
            abstain_reasons=abstain_reasons,
        )

    def for_sharp_pixel(
        self,
        boundary_mask: np.ndarray,
        side_a_mask: np.ndarray,
        side_b_mask: np.ndarray,
    ) -> SharpPixelInput:
        """Consumer 11c (`sharp_pixel`): eligible sharp-vs-blurred outline strip descriptor."""
        h, w = self.height, self.width
        bnd, _sa, _sb, wa, ca, va, wb, cb, vb = self._pool_sides_on_boundary(
            boundary_mask, side_a_mask, side_b_mask
        )

        eligible = np.zeros((h, w), dtype=bool)
        sharp_side = np.zeros((h, w), dtype=np.int8)
        sharp_w = np.full((h, w), np.nan, dtype=np.float32)
        soft_w = np.full((h, w), np.nan, dtype=np.float32)
        conf_out = np.zeros((h, w), dtype=np.float32)

        if np.any(bnd):
            min_conf = self._min_conf()
            both = bnd & va & vb & (np.minimum(ca, cb) >= min_conf)
            if np.any(both):
                w_lo = np.minimum(wa, wb)
                w_hi = np.maximum(wa, wb)
                gap = w_hi - w_lo
                rel_gap = gap / np.maximum(w_lo, _NYQUIST_HALF_PX)
                elig = both & (gap >= _MIN_OPTICAL_SIGMA_DIFF_PX) & (rel_gap >= _MIN_OPTICAL_SIGMA_REL)
                if np.any(elig):
                    eligible = elig
                    a_sharper = elig & (wa < wb)
                    b_sharper = elig & (wb < wa)
                    sharp_side[a_sharper] = 1
                    sharp_side[b_sharper] = -1
                    sharp_w[elig] = w_lo[elig]
                    soft_w[elig] = w_hi[elig]
                    c_min = np.minimum(ca[elig], cb[elig])
                    conf_out[elig] = np.clip(c_min * (rel_gap[elig] / (rel_gap[elig] + 1.0)), 0.0, 1.0)

        return SharpPixelInput(
            eligible_strip_mask=eligible,
            sharp_side=sharp_side,
            sharp_width_px=sharp_w,
            soft_width_px=soft_w,
            confidence=conf_out,
        )

    def for_rim_ramp(
        self,
        front_mask: Optional[np.ndarray] = None,
        boundary_mask: Optional[np.ndarray] = None,
    ) -> RimRampInput:
        """Consumer 7 (`rim_ramp`): Phi^-1(0.97) * sigma_front clamped to 16 px; NaN where unknown."""
        h, w = self.height, self.width
        fm = _validate_bool_mask(front_mask, h, w, "front_mask") if front_mask is not None else None
        bm = _validate_bool_mask(boundary_mask, h, w, "boundary_mask") if boundary_mask is not None else None

        if bm is not None:
            if fm is not None:
                r_side = max(8, self.block_px)
                wf, cf, vf = _masked_box_pool(
                    self.areas.width_px, self.areas.confidence, fm & self.areas.valid, r_side
                )
                # Direct interior pixels in fm & bm keep exact self.areas value:
                direct = bm & fm & self.areas.valid
                sig_front = np.where(direct, self.areas.width_px, wf)
                c_front = np.where(direct, self.areas.confidence, cf)
                valid = bm & (direct | vf)
            else:
                # Boundary-only query: read self.areas directly, falling back to self.edges within +-2 px:
                we, ce, ve = _masked_box_pool(
                    self.edges.width_px, self.edges.confidence, self.edges.edge_mask, 2
                )
                direct = bm & self.areas.valid
                sig_front = np.where(direct, self.areas.width_px, we)
                c_front = np.where(direct, self.areas.confidence, ce)
                valid = bm & (direct | ve)
        else:
            if fm is not None:
                valid = fm & self.areas.valid
            else:
                valid = self.areas.valid.copy()
            sig_front = self.areas.width_px
            c_front = self.areas.confidence

        valid = valid & np.isfinite(sig_front) & np.isfinite(c_front) & (c_front >= self._min_conf())
        rim_hw = np.full((h, w), np.nan, dtype=np.float32)
        conf_out = np.zeros((h, w), dtype=np.float32)
        if np.any(valid):
            rim_hw[valid] = np.minimum(RIM_ALPHA_97_Z * sig_front[valid], MAX_RIM_HALF_WIDTH_PX).astype(np.float32)
            conf_out[valid] = np.clip(c_front[valid], 0.0, 1.0).astype(np.float32)

        return RimRampInput(rim_half_width_px=rim_hw, confidence=conf_out, valid=valid)


# ==============================================================================
# Input Parsing & Validation Helpers (Fail Closed — Rule 4)
# ==============================================================================

def _detect_block_grid_size(gh: int, gw: int, h: int, w: int) -> Optional[int]:
    """Return VP-V partial-edge block size `b` if `(gh, gw) == (ceil(h/b), ceil(w/b))`.

    Checks `_block_size_for(h)` FIRST, then standard VP-V cell sizes `(8, 16, 32, 64)`.
    Returns `None` for arbitrary non-block-grid 2D arrays.
    """
    b_pref = _block_size_for(h)
    seen = set()
    for b in (b_pref, 8, 16, 32, 64):
        if b in seen:
            continue
        seen.add(b)
        if gh == (h + b - 1) // b and gw == (w + b - 1) // b:
            return b
    return None


def _expand_grid_nearest(grid: np.ndarray, h: int, w: int) -> np.ndarray:
    """Expand a 2D grid to `(h, w)` using exact partial-edge block indexing `y // b, x // b`
    when `(gh, gw)` matches a VP-V block grid, else `cv2.resize(..., INTER_NEAREST)`."""
    gh, gw = int(grid.shape[0]), int(grid.shape[1])
    if (gh, gw) == (h, w):
        return grid
    b = _detect_block_grid_size(gh, gw, h, w)
    if b is not None:
        by = np.arange(h, dtype=np.intp) // b
        bx = np.arange(w, dtype=np.intp) // b
        return grid[by[:, None], bx[None, :]]
    return cv2.resize(grid, (w, h), interpolation=cv2.INTER_NEAREST)


def _parse_noise_input(
    val: Union[float, np.ndarray],
    is_var: bool,
    scale_factor: float,
    h: int,
    w: int,
) -> Tuple[Optional[float], Optional[np.ndarray], Optional[np.ndarray]]:
    """Parse scalar or 2D noise std/variance into canonical 10-bit sigma_n.

    Returns (scalar_sigma10, map_sigma10_2d, finite_mask_2d).
    Exactly one of `scalar_sigma10` or `map_sigma10_2d` is not None.
    """
    if np.ndim(val) == 0:
        if isinstance(val, bool):
            raise ValueError("Noise input must be numeric, not bool")
        v = float(val)
        if not math.isfinite(v) or v < 0.0:
            raise ValueError(f"Scalar noise input must be finite and >= 0, got {val!r}")
        if is_var:
            return math.sqrt(v * (scale_factor * scale_factor)), None, None
        return v * scale_factor, None, None

    arr = np.asarray(val, dtype=np.float64)
    if arr.ndim != 2 or arr.shape[0] < 1 or arr.shape[1] < 1:
        raise ValueError(f"2D noise array must have positive 2D shape, got {arr.shape}")
    fin = np.isfinite(arr)
    if np.any(arr[fin] < 0.0):
        raise ValueError("Noise array contains negative finite values")

    safe = np.where(fin, arr, 0.0)
    if is_var:
        s_grid = np.sqrt(safe * (scale_factor * scale_factor))
    else:
        s_grid = safe * scale_factor

    if s_grid.shape != (h, w):
        s_map = _expand_grid_nearest(s_grid, h, w)
        f_map = _expand_grid_nearest(fin.astype(np.uint8), h, w) > 0
    else:
        s_map = s_grid
        f_map = fin
    return None, s_map, f_map


def _parse_motion_inputs(
    motion_xy: Optional[np.ndarray],
    motion_trust: Optional[np.ndarray],
    h: int,
    w: int,
) -> Tuple[bool, Optional[np.ndarray], Optional[np.ndarray], Optional[np.ndarray]]:
    """Validate and align optional `motion_xy` (full-res px/frame) and `motion_trust`."""
    if motion_xy is None:
        if motion_trust is not None:
            raise ValueError("motion_trust cannot be supplied when motion_xy is None")
        return False, None, None, None

    m = np.asarray(motion_xy, dtype=np.float64)
    if m.ndim != 3:
        raise ValueError(f"motion_xy must be 3D (2, Hm, Wm) or (Hm, Wm, 2), got shape {m.shape}")

    # Disambiguate CHW vs HWC cleanly:
    if m.shape[0] == 2 and m.shape[1] == h and m.shape[2] == w:
        vx_raw, vy_raw = m[0], m[1]
    elif m.shape[2] == 2 and m.shape[0] == h and m.shape[1] == w:
        vx_raw, vy_raw = m[:, :, 0], m[:, :, 1]
    elif m.shape[0] == 2 and m.shape[1] >= 1 and m.shape[2] >= 1:
        vx_raw, vy_raw = m[0], m[1]
    elif m.shape[2] == 2 and m.shape[0] >= 1 and m.shape[1] >= 1:
        vx_raw, vy_raw = m[:, :, 0], m[:, :, 1]
    else:
        raise ValueError(f"motion_xy must have shape (2, Hm, Wm) or (Hm, Wm, 2) with Hm,Wm>=1, got {m.shape}")

    hm, wm = vx_raw.shape
    if hm < 1 or wm < 1:
        raise ValueError(f"motion_xy spatial dimensions must be >= 1, got {(hm, wm)}")

    fin_raw = np.isfinite(vx_raw) & np.isfinite(vy_raw)
    if (hm, wm) == (h, w):
        vx_full = vx_raw
        vy_full = vy_raw
        m_valid = fin_raw
    else:
        # Normalized bilinear resampling prevents 0-imputed NaNs from biasing clean neighbors,
        # while exact partial-edge block expansion preserves block boundaries without edge-stretch drift:
        f_w = fin_raw.astype(np.float64)
        vx_safe = np.where(fin_raw, vx_raw, 0.0)
        vy_safe = np.where(fin_raw, vy_raw, 0.0)
        b_m = _detect_block_grid_size(hm, wm, h, w)
        if b_m is not None and (hm * b_m != h or wm * b_m != w):
            ph_m, pw_m = hm * b_m, wm * b_m
            den = cv2.resize(f_w, (pw_m, ph_m), interpolation=cv2.INTER_LINEAR)[:h, :w]
            vx_num = cv2.resize(vx_safe, (pw_m, ph_m), interpolation=cv2.INTER_LINEAR)[:h, :w]
            vy_num = cv2.resize(vy_safe, (pw_m, ph_m), interpolation=cv2.INTER_LINEAR)[:h, :w]
        else:
            den = cv2.resize(f_w, (w, h), interpolation=cv2.INTER_LINEAR)
            vx_num = cv2.resize(vx_safe, (w, h), interpolation=cv2.INTER_LINEAR)
            vy_num = cv2.resize(vy_safe, (w, h), interpolation=cv2.INTER_LINEAR)
        m_near = _expand_grid_nearest(fin_raw.astype(np.uint8), h, w) > 0
        m_valid = m_near & (den > 1e-6)
        vx_full = np.where(m_valid, vx_num / np.maximum(den, 1e-12), np.nan)
        vy_full = np.where(m_valid, vy_num / np.maximum(den, 1e-12), np.nan)

    if motion_trust is not None:
        mt = np.asarray(motion_trust, dtype=np.float64)
        if mt.ndim != 2 or mt.shape[0] < 1 or mt.shape[1] < 1:
            raise ValueError(f"motion_trust must be a positive 2D array, got shape {mt.shape}")
        if mt.shape != (h, w):
            mt_fin = np.isfinite(mt)
            mt_near_fin = _expand_grid_nearest(mt_fin.astype(np.uint8), h, w) > 0
            mt_safe = np.where(mt_fin, mt, 0.0)
            mt_full = _expand_grid_nearest(mt_safe, h, w)
            trust_ok = mt_near_fin & (mt_full >= _MOTION_TRUST_MIN)
        else:
            trust_ok = np.isfinite(mt) & (mt >= _MOTION_TRUST_MIN)
        m_valid = m_valid & trust_ok

    return True, vx_full, vy_full, m_valid


# ==============================================================================
# Core Optical Width Inversion (Gaussian Zhuo-Sim + Exact Gauss*Box erf-Ratio)
# ==============================================================================

def _erf_ratio_sens_vec(
    ssq: np.ndarray,
    l_perp: np.ndarray,
    se1_sq: float,
    se2_sq: float,
) -> np.ndarray:
    """Exact analytical Gauss*Box `erf`-ratio sensitivity `|d(ln R) / d(ln sigma)|` at variance `ssq`."""
    inv_2sqrt2 = 1.0 / (2.0 * _SQRT2)
    z1 = l_perp * inv_2sqrt2 / np.sqrt(ssq + se1_sq)
    z2 = l_perp * inv_2sqrt2 / np.sqrt(ssq + se2_sq)
    two_over_sqrt_pi = 2.0 / math.sqrt(math.pi)
    e1 = np.maximum(_erf_vec(z1), 1e-12)
    e2 = np.maximum(_erf_vec(z2), 1e-12)
    phi1 = two_over_sqrt_pi * z1 * np.exp(-(z1 * z1)) / e1
    phi2 = two_over_sqrt_pi * z2 * np.exp(-(z2 * z2)) / e2
    return np.abs(ssq * (phi2 / (ssq + se2_sq) - phi1 / (ssq + se1_sq)))


def _invert_erf_ratio_vec(
    r_obs: np.ndarray,
    l_perp: np.ndarray,
    se1: float,
    se2: float,
    hi_bound: float,
) -> Tuple[np.ndarray, np.ndarray]:
    """Vectorized exact Gauss*Box `erf`-ratio inversion for `sigma_opt` + analytical sensitivity `S_opt`.

    Model (exact peak gradient ratio of Gaussian(sigma_opt) * Box(L_perp) probed at scales se1, se2):
        R(sigma) = erf(L / (2*sqrt(2*(sigma^2 + se1^2)))) / erf(L / (2*sqrt(2*(sigma^2 + se2^2))))

    Strictly decreasing in `sigma >= 0` whenever `se1 >= L / sqrt(12)`.
    24 bisection steps reach `hi_bound / 2^24 < 1.5e-6 px` precision across all entries.
    """
    n = r_obs.shape[0]
    lo = np.zeros(n, dtype=np.float64)
    hi = np.full(n, hi_bound, dtype=np.float64)
    se1_sq = se1 * se1
    se2_sq = se2 * se2
    inv_2sqrt2 = 1.0 / (2.0 * _SQRT2)

    for _ in range(32):
        mid = 0.5 * (lo + hi)
        msq = mid * mid
        z1 = l_perp * inv_2sqrt2 / np.sqrt(msq + se1_sq)
        z2 = l_perp * inv_2sqrt2 / np.sqrt(msq + se2_sq)
        r_mid = _erf_vec(z1) / np.maximum(_erf_vec(z2), 1e-12)
        go_right = r_mid > r_obs
        lo = np.where(go_right, mid, lo)
        hi = np.where(go_right, hi, mid)

    sig = 0.5 * (lo + hi)
    sens = _erf_ratio_sens_vec(sig * sig, l_perp, se1_sq, se2_sq)
    return sig, sens


# ==============================================================================
# Structure-Respecting Edge-Stopping Dirichlet Area Diffusion
# ==============================================================================

def _run_dirichlet_diffusion(
    seed_mask: np.ndarray,
    seed_num: np.ndarray,
    seed_den: np.ndarray,
    w_n: np.ndarray,
    w_s: np.ndarray,
    w_e: np.ndarray,
    w_w: np.ndarray,
    n_iters: int,
) -> Tuple[np.ndarray, np.ndarray]:
    """In-place damped Jacobi Dirichlet edge-stopping diffusion.

    Strictly preserves the discrete maximum principle (`num / den` stays inside the convex hull
    of seed widths) and propagates normalized support `den in [0, max(c_seed)]` with zero
    thin-line 1/R collapse while decaying smoothly to `0` beyond the diffusion horizon.
    """
    gh, gw = seed_mask.shape
    num = np.where(seed_mask, seed_num, 0.0).astype(np.float32)
    den = np.where(seed_mask, seed_den, 0.0).astype(np.float32)
    if gh == 0 or gw == 0 or n_iters <= 0 or not np.any(seed_mask):
        return num, den

    # Self-weight 0.5 damps checkerboard modes while keeping positive convex weights everywhere:
    w_self = np.float32(0.5)
    inv_denom = (1.0 / (w_self + w_n + w_s + w_e + w_w)).astype(np.float32)
    s_idx = seed_mask
    s_num_v = seed_num[s_idx].astype(np.float32, copy=True)
    s_den_v = seed_den[s_idx].astype(np.float32, copy=True)

    acc_n = np.empty_like(num)
    acc_d = np.empty_like(den)
    has_v = gh > 1
    has_h = gw > 1
    if has_v:
        wn_v = w_n[1:, :]
        ws_v = w_s[:-1, :]
    if has_h:
        ww_h = w_w[:, 1:]
        we_h = w_e[:, :-1]

    for _ in range(n_iters):
        np.multiply(num, w_self, out=acc_n)
        np.multiply(den, w_self, out=acc_d)
        if has_v:
            acc_n[1:, :] += wn_v * num[:-1, :]
            acc_d[1:, :] += wn_v * den[:-1, :]
            acc_n[:-1, :] += ws_v * num[1:, :]
            acc_d[:-1, :] += ws_v * den[1:, :]
        if has_h:
            acc_n[:, 1:] += ww_h * num[:, :-1]
            acc_d[:, 1:] += ww_h * den[:, :-1]
            acc_n[:, :-1] += we_h * num[:, 1:]
            acc_d[:, :-1] += we_h * den[:, 1:]
        np.multiply(acc_n, inv_denom, out=num)
        np.multiply(acc_d, inv_denom, out=den)
        # Re-pin Dirichlet seeds:
        num[s_idx] = s_num_v
        den[s_idx] = s_den_v

    return num, den


def _compute_area_map_unlabeled(
    y10: np.ndarray,
    luma_finite: np.ndarray,
    seed_mask: np.ndarray,
    edge_width: np.ndarray,
    edge_conf: np.ndarray,
    sigma_r: float,
    spread_radius_px: float,
    min_confidence: float,
    block_px: int,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Structure-respecting edge-stopping spread when `piece_labels` is None."""
    h, w = y10.shape
    if not np.any(seed_mask):
        return (
            np.full((h, w), np.nan, dtype=np.float32),
            np.zeros((h, w), dtype=np.float32),
            np.zeros((h, w), dtype=bool),
        )

    # Derive diffusion grid stride from exact damped-Jacobi variance horizon (64 iters, var=4/9 per axis ->
    # max_grid_r = 16/3 ~= 5.33 cells), avoiding arbitrary resolution cliffs while capping stride at block_px // 4:
    max_grid_r = math.sqrt(64.0 * (4.0 / 9.0))
    if min(h, w) < 64 or spread_radius_px <= max_grid_r:
        stride = 1
    else:
        stride = max(1, min(max(2, block_px // 4), int(math.ceil(spread_radius_px / max_grid_r))))

    gh = (h + stride - 1) // stride
    gw = (w + stride - 1) // stride

    if stride == 1:
        y_g = np.where(luma_finite, y10, 0.0).astype(np.float32)
        fin_g = luma_finite
        s_mask_g = seed_mask & luma_finite
        w_clamped = np.maximum(np.where(s_mask_g, edge_width, _NYQUIST_HALF_PX), np.float32(_NYQUIST_HALF_PX)).astype(np.float32)
        inv_w2 = np.float32(1.0) / (w_clamped * w_clamped)
        s_den_g = np.where(s_mask_g, edge_conf, 0.0).astype(np.float32)
        s_num_g = np.where(s_mask_g, edge_conf * inv_w2, 0.0).astype(np.float32)
    else:
        ph, pw = gh * stride, gw * stride
        need_pad = (ph != h) or (pw != w)
        pad = ((0, ph - h), (0, pw - w))
        fin_f = luma_finite.astype(np.float32)
        y_f = np.where(luma_finite, y10, np.float32(0.0)) if not np.all(luma_finite) else y10
        sm = seed_mask & luma_finite
        w_clamped = np.maximum(np.where(sm, edge_width, _NYQUIST_HALF_PX), np.float32(_NYQUIST_HALF_PX)).astype(np.float32)
        inv_w2 = np.float32(1.0) / (w_clamped * w_clamped)
        c_f = np.where(sm, edge_conf, np.float32(0.0))
        n_f = np.where(sm, edge_conf * inv_w2, np.float32(0.0))
        cnt_f = sm.astype(np.float32)
        if need_pad:
            fin_f = np.pad(fin_f, pad, mode="constant", constant_values=0.0)
            y_f = np.pad(y_f, pad, mode="constant", constant_values=0.0)
            c_f = np.pad(c_f, pad, mode="constant", constant_values=0.0)
            n_f = np.pad(n_f, pad, mode="constant", constant_values=0.0)
            cnt_f = np.pad(cnt_f, pad, mode="constant", constant_values=0.0)

        fin_cnt = fin_f.reshape(gh, stride, gw, stride).sum(axis=(1, 3))
        fin_g = fin_cnt > 0.5
        y_g = np.where(fin_g, y_f.reshape(gh, stride, gw, stride).sum(axis=(1, 3)) / np.maximum(fin_cnt, 1.0), 0.0).astype(np.float32)

        c_sum = c_f.reshape(gh, stride, gw, stride).sum(axis=(1, 3))
        n_sum = n_f.reshape(gh, stride, gw, stride).sum(axis=(1, 3))
        s_cnt = cnt_f.reshape(gh, stride, gw, stride).sum(axis=(1, 3))
        s_mask_g = (s_cnt > 0.5) & (c_sum > 1e-12) & (n_sum > 1e-12) & fin_g
        # Average confidence & confidence-weighted optical sharpness-squared (p = -2) per seeded cell:
        s_den_g = np.where(s_mask_g, c_sum / np.maximum(s_cnt, 1.0), 0.0).astype(np.float32)
        inv_w2_cell = np.where(s_mask_g, n_sum / np.maximum(c_sum, 1e-12), 0.0).astype(np.float32)
        s_num_g = (inv_w2_cell * s_den_g).astype(np.float32)

    # Edge-stopping pairwise affinities:
    # Links touching a seed pixel use 2*sigma_r so edge crests transfer cleanly onto their immediate
    # adjacent plateaus (avoiding 1-px crest trapping), while non-seed links use exact sigma_r so
    # diffusion halts sharply across boundaries between distinct luminance regions!
    inv_2sr2 = np.float32(0.5 / max(sigma_r * sigma_r, 1e-6))
    inv_2sr2_seed = np.float32(0.5 / max((2.0 * sigma_r) ** 2, 1e-6))

    w_n = np.zeros((gh, gw), dtype=np.float32)
    w_s = np.zeros((gh, gw), dtype=np.float32)
    w_e = np.zeros((gh, gw), dtype=np.float32)
    w_w = np.zeros((gh, gw), dtype=np.float32)

    if gh > 1:
        dy = y_g[1:, :] - y_g[:-1, :]
        ok_v = fin_g[1:, :] & fin_g[:-1, :]
        touch_seed_v = s_mask_g[1:, :] | s_mask_g[:-1, :]
        k_v = np.where(touch_seed_v, inv_2sr2_seed, inv_2sr2)
        aff_v = np.where(ok_v, np.exp(-(dy * dy) * k_v), 0.0).astype(np.float32)
        w_n[1:, :] = aff_v
        w_s[:-1, :] = aff_v

    if gw > 1:
        dx = y_g[:, 1:] - y_g[:, :-1]
        ok_h = fin_g[:, 1:] & fin_g[:, :-1]
        touch_seed_h = s_mask_g[:, 1:] | s_mask_g[:, :-1]
        k_h = np.where(touch_seed_h, inv_2sr2_seed, inv_2sr2)
        aff_h = np.where(ok_h, np.exp(-(dx * dx) * k_h), 0.0).astype(np.float32)
        w_w[:, 1:] = aff_h
        w_e[:, :-1] = aff_h

    # Derive iteration count so damped-Jacobi diffusion std matches spread_radius_px:
    # For w_self = 0.5 and 4 unit neighbors (denom = 4.5), variance per axis per iter = 2 / 4.5 = 4/9.
    r_grid = spread_radius_px / float(stride)
    n_iters = max(8, min(64, int(round((r_grid * r_grid) / (4.0 / 9.0)))))
    num_g, den_g = _run_dirichlet_diffusion(s_mask_g, s_num_g, s_den_g, w_n, w_s, w_e, w_w, n_iters)

    if stride == 1:
        num_up = num_g
        den_up = den_g
    else:
        # Upsample to exact padded grid size `(gh*stride, gw*stride)` and slice `[:h, :w]`
        # so partial edge cells never cause interior cell-center drift!
        ph_u, pw_u = gh * stride, gw * stride
        num_up = cv2.resize(num_g, (pw_u, ph_u), interpolation=cv2.INTER_LINEAR)[:h, :w]
        den_up = cv2.resize(den_g, (pw_u, ph_u), interpolation=cv2.INTER_LINEAR)[:h, :w]

    # Hard unknown rule: anywhere den_up < min_confidence or non-finite luma -> valid=False, width=NaN, conf=0.0!
    valid = (den_up >= min_confidence) & luma_finite & (den_up > 1e-12) & (num_up > 1e-12)
    area_width = np.full((h, w), np.nan, dtype=np.float32)
    area_conf = np.zeros((h, w), dtype=np.float32)
    if np.any(valid):
        inv_w2_up = num_up[valid] / den_up[valid]
        area_width[valid] = (1.0 / np.sqrt(np.maximum(inv_w2_up, np.float32(1e-12)))).astype(np.float32)
        area_conf[valid] = np.clip(den_up[valid], 0.0, 1.0).astype(np.float32)
    return area_width, area_conf, valid


# ==============================================================================
# Main Entry Points: `compute_blur_width` & `compute_blur_width_sparse`
# ==============================================================================

def _build_tile_patches(
    tile_active: np.ndarray,
    sample_pad_px: int,
    h: int,
    w: int,
    *,
    super_tiles: int = 8,
) -> List[Tuple[int, int, int, int]]:
    """Partition dilated active 16-px tiles into disjoint tight pixel rectangles `(oy0, oy1, ox0, ox1)`.

    Every pixel within `+-sample_pad_px` of any active tile is strictly covered by exactly one
    rectangle so halo-cropped `cv2.sepFilter2D` is bit-identical to full-frame filtering on all
    needed pixels while skipping empty frame regions.
    """
    ch_t, cw_t = tile_active.shape
    pad_t = (max(0, int(sample_pad_px)) + TD_CELL_PX - 1) // TD_CELL_PX
    if pad_t > 0:
        k_t = 2 * pad_t + 1
        eval_t = cv2.dilate(tile_active.astype(np.uint8), np.ones((k_t, k_t), dtype=np.uint8)) > 0
    else:
        eval_t = tile_active

    patches: List[Tuple[int, int, int, int]] = []
    st = max(1, int(super_tiles))
    for sy0 in range(0, ch_t, st):
        sy1 = min(ch_t, sy0 + st)
        row_slice = eval_t[sy0:sy1, :]
        if not np.any(row_slice):
            continue
        for sx0 in range(0, cw_t, st):
            sx1 = min(cw_t, sx0 + st)
            sub = row_slice[:, sx0:sx1]
            if not np.any(sub):
                continue
            ys_s, xs_s = np.nonzero(sub)
            ty0 = sy0 + int(ys_s.min())
            ty1 = sy0 + int(ys_s.max()) + 1
            tx0 = sx0 + int(xs_s.min())
            tx1 = sx0 + int(xs_s.max()) + 1
            oy0 = ty0 * TD_CELL_PX
            oy1 = min(h, ty1 * TD_CELL_PX)
            ox0 = tx0 * TD_CELL_PX
            ox1 = min(w, tx1 * TD_CELL_PX)
            if oy1 > oy0 and ox1 > ox0:
                patches.append((oy0, oy1, ox0, ox1))
    return patches


def _compute_scale_grad(
    y_work: np.ndarray,
    bad_u8: Optional[np.ndarray],
    s_idx: int,
    tile_active: Optional[np.ndarray],
    sample_pad_px: int,
    *,
    patch_cache: Optional[Dict[int, List[Tuple[int, int, int, int]]]] = None,
) -> Tuple[np.ndarray, np.ndarray, Optional[np.ndarray], Optional[List[Tuple[int, int, int, int]]]]:
    """Evaluate separable Gaussian derivatives `(gx, gy, bad_s)` strictly on needed tile patches when sparse.

    Returns `(gx, gy, bad_s, patches_used)` where `patches_used` is `None` if full-frame filtering was
    faster (`cropped_px >= 0.70 * H * W` or `tile_active is None`). Inside every patch rectangle,
    `gx`, `gy`, and `bad_s` are bit-identical to full-frame `cv2.sepFilter2D` with `BORDER_REPLICATE`.
    """
    h, w = y_work.shape
    k0, k1, _c, _se, rad = _KERNEL_BANK[s_idx]
    if tile_active is not None:
        pad_key = (max(0, int(sample_pad_px)) + TD_CELL_PX - 1) // TD_CELL_PX
        if patch_cache is not None and pad_key in patch_cache:
            patches = patch_cache[pad_key]
        else:
            patches = _build_tile_patches(tile_active, sample_pad_px, h, w)
            if patch_cache is not None:
                patch_cache[pad_key] = patches
        if not patches:
            gx_z = np.zeros((h, w), dtype=np.float32)
            gy_z = np.zeros((h, w), dtype=np.float32)
            bad_z = np.zeros((h, w), dtype=bool) if bad_u8 is not None else None
            return gx_z, gy_z, bad_z, patches
        total_crop_px = 0
        for oy0, oy1, ox0, ox1 in patches:
            cy0 = max(0, oy0 - rad)
            cy1 = min(h, oy1 + rad)
            cx0 = max(0, ox0 - rad)
            cx1 = min(w, ox1 + rad)
            total_crop_px += (cy1 - cy0) * (cx1 - cx0)
        if total_crop_px < int(0.70 * h * w):
            gx = np.zeros((h, w), dtype=np.float32)
            gy = np.zeros((h, w), dtype=np.float32)
            bad_s = np.zeros((h, w), dtype=bool) if bad_u8 is not None else None
            for oy0, oy1, ox0, ox1 in patches:
                cy0 = max(0, oy0 - rad)
                cy1 = min(h, oy1 + rad)
                cx0 = max(0, ox0 - rad)
                cx1 = min(w, ox1 + rad)
                ry0, ry1 = oy0 - cy0, oy1 - cy0
                rx0, rx1 = ox0 - cx0, ox1 - cx0
                sub_y = y_work[cy0:cy1, cx0:cx1]
                gx_sub = cv2.sepFilter2D(sub_y, cv2.CV_32F, k1, k0, borderType=cv2.BORDER_REPLICATE)
                gy_sub = cv2.sepFilter2D(sub_y, cv2.CV_32F, k0, k1, borderType=cv2.BORDER_REPLICATE)
                gx[oy0:oy1, ox0:ox1] = gx_sub[ry0:ry1, rx0:rx1]
                gy[oy0:oy1, ox0:ox1] = gy_sub[ry0:ry1, rx0:rx1]
                if bad_u8 is not None and bad_s is not None:
                    b_sub = _dilate_bad_mask(bad_u8[cy0:cy1, cx0:cx1], rad)
                    bad_s[oy0:oy1, ox0:ox1] = b_sub[ry0:ry1, rx0:rx1]
            return gx, gy, bad_s, patches

    gx = cv2.sepFilter2D(y_work, cv2.CV_32F, k1, k0, borderType=cv2.BORDER_REPLICATE)
    gy = cv2.sepFilter2D(y_work, cv2.CV_32F, k0, k1, borderType=cv2.BORDER_REPLICATE)
    bad_s = _dilate_bad_mask(bad_u8, rad) if bad_u8 is not None else None
    return gx, gy, bad_s, None


def _compute_blur_width_impl(
    luma: np.ndarray,
    *,
    sigma_noise: Optional[Union[float, np.ndarray]] = None,
    grain_var_N: Optional[Union[float, np.ndarray]] = None,
    motion_xy: Optional[np.ndarray] = None,
    motion_trust: Optional[np.ndarray] = None,
    piece_labels: Optional[np.ndarray] = None,
    config: Optional[BlurWidthConfig] = None,
    bits: Optional[int] = None,
    shutter_duty: Optional[float] = None,
    sparse_outline_mask: Optional[np.ndarray] = None,
    active_mask: Optional[np.ndarray] = None,
    block_px: Optional[int] = None,
) -> BlurWidthResult:
    """Shared implementation for full and sparse outline-tile blur-width measurement."""
    # --------------------------------------------------------------------------
    # Stage 0: Fail-Closed Validation & Canonical 10-Bit Normalization
    # --------------------------------------------------------------------------
    cfg = BlurWidthConfig() if config is None else config
    eff_bits = cfg.bits if bits is None else bits
    if isinstance(eff_bits, bool) or not isinstance(eff_bits, (int, np.integer)) or int(eff_bits) not in (8, 10):
        raise ValueError(f"bits must be 8 or 10, got {eff_bits!r}")
    eff_bits = int(eff_bits)

    eff_shutter = cfg.shutter_duty if shutter_duty is None else shutter_duty
    if isinstance(eff_shutter, bool) or not isinstance(eff_shutter, (int, float, np.floating, np.integer)):
        raise ValueError(f"shutter_duty must be a positive finite float, got {eff_shutter!r}")
    eff_shutter = float(eff_shutter)
    if not math.isfinite(eff_shutter) or eff_shutter <= 0.0:
        raise ValueError(f"shutter_duty must be finite and > 0.0, got {eff_shutter!r}")

    min_conf = float(cfg.min_confidence)
    if not math.isfinite(min_conf) or min_conf < 0.0 or min_conf > 1.0:
        raise ValueError(f"config.min_confidence must be in [0, 1], got {cfg.min_confidence!r}")

    if cfg.max_width_px is None:
        max_width = float("inf")
    else:
        if isinstance(cfg.max_width_px, bool) or not isinstance(cfg.max_width_px, (int, float, np.integer, np.floating)):
            raise ValueError(f"config.max_width_px must be None, +inf, or a number >= {BLUR_WIDTH_MIN_SIGMA_PX}, got {cfg.max_width_px!r}")
        max_width = float(cfg.max_width_px)
        if math.isnan(max_width) or max_width < BLUR_WIDTH_MIN_SIGMA_PX:
            raise ValueError(f"config.max_width_px must be None, +inf, or >= {BLUR_WIDTH_MIN_SIGMA_PX}, got {cfg.max_width_px!r}")

    if cfg.spread_radius_px is not None:
        sr_val = float(cfg.spread_radius_px)
        if not math.isfinite(sr_val) or sr_val <= 0.0:
            raise ValueError(f"config.spread_radius_px must be finite and > 0, got {cfg.spread_radius_px!r}")
    else:
        sr_val = None

    if cfg.outline_exclude_px is not None:
        if isinstance(cfg.outline_exclude_px, bool) or not isinstance(cfg.outline_exclude_px, (int, np.integer)):
            raise ValueError(f"config.outline_exclude_px must be an integer >= 1, got {cfg.outline_exclude_px!r}")
        if int(cfg.outline_exclude_px) < 1:
            raise ValueError(f"config.outline_exclude_px must be >= 1, got {cfg.outline_exclude_px!r}")
        outline_excl_override: Optional[int] = int(cfg.outline_exclude_px)
    else:
        outline_excl_override = None

    luma_arr = np.asarray(luma)
    if luma_arr.ndim != 2 or luma_arr.shape[0] < 1 or luma_arr.shape[1] < 1:
        raise ValueError(f"luma must be a non-empty 2D array (H, W), got shape {luma_arr.shape}")
    h, w = int(luma_arr.shape[0]), int(luma_arr.shape[1])

    if (sigma_noise is None) == (grain_var_N is None):
        raise ValueError("Exactly one of sigma_noise or grain_var_N must be supplied")

    # Exact power-of-2 scaling (* 4.0 for 8-bit) in IEEE-754 float32 shifts ONLY the binary
    # exponent (zero mantissa rounding difference), guaranteeing bit-identical results between
    # (y8, bits=8, sigma_noise=s) and (y8 << 2, bits=10, sigma_noise=4*s) while halving 4K RAM:
    scale_factor = 4.0 if eff_bits == 8 else 1.0
    y10 = np.asarray(luma_arr, dtype=np.float32) * np.float32(scale_factor)
    luma_finite = np.isfinite(y10)

    if sigma_noise is not None:
        sig_n_scalar, sig_n_map, noise_finite = _parse_noise_input(sigma_noise, False, scale_factor, h, w)
    else:
        sig_n_scalar, sig_n_map, noise_finite = _parse_noise_input(grain_var_N, True, scale_factor, h, w)

    has_motion, vx_full, vy_full, motion_valid = _parse_motion_inputs(motion_xy, motion_trust, h, w)

    if piece_labels is not None:
        pl_arr = np.asarray(piece_labels)
        if pl_arr.ndim != 2 or pl_arr.shape != (h, w):
            raise ValueError(f"piece_labels must have shape ({h}, {w}), got {pl_arr.shape}")
        if not np.issubdtype(pl_arr.dtype, np.integer):
            raise ValueError(f"piece_labels must have an integer dtype, got {pl_arr.dtype}")
    else:
        pl_arr = None

    sparse_mode = sparse_outline_mask is not None
    tile_restricted = sparse_mode or (active_mask is not None)
    tile_active: Optional[np.ndarray] = None
    active_tile_px_mask: Optional[np.ndarray] = None
    active_tile_count = 0
    active_tile_fraction = 1.0
    if tile_restricted:
        raw_tmask = sparse_outline_mask if sparse_mode else active_mask
        assert raw_tmask is not None
        om_bool = _validate_bool_mask(raw_tmask, h, w, "outline_mask" if sparse_mode else "active_mask")
        ch_t = (h + TD_CELL_PX - 1) // TD_CELL_PX
        cw_t = (w + TD_CELL_PX - 1) // TD_CELL_PX
        ph_t, pw_t = ch_t * TD_CELL_PX, cw_t * TD_CELL_PX
        om_pad = (
            om_bool
            if (ph_t == h and pw_t == w)
            else np.pad(om_bool, ((0, ph_t - h), (0, pw_t - w)), mode="constant", constant_values=False)
        )
        tile_active = om_pad.reshape(ch_t, TD_CELL_PX, cw_t, TD_CELL_PX).any(axis=(1, 3))
        active_tile_count = int(np.count_nonzero(tile_active))
        active_tile_fraction = float(active_tile_count) / float(max(1, tile_active.size))
        active_tile_px_mask = np.repeat(np.repeat(tile_active, TD_CELL_PX, axis=0), TD_CELL_PX, axis=1)[:h, :w]

    active_scale_indices = _SPARSE_SCALE_INDICES if sparse_mode else tuple(range(len(_SCALES)))
    active_pairs = _SPARSE_OCTAVE_PAIRS if sparse_mode else _OCTAVE_PAIRS
    pair_i1_set = {i1 for i1, _ in active_pairs}
    tile_patch_cache: Dict[int, List[Tuple[int, int, int, int]]] = {}

    if block_px is not None:
        if isinstance(block_px, bool) or not isinstance(block_px, (int, np.integer)) or int(block_px) < 1:
            raise ValueError(f"block_px must be a positive integer, got {block_px!r}")
        eff_block_px: int = int(block_px)
    else:
        raw_noise = sigma_noise if sigma_noise is not None else grain_var_N
        detected_block: Optional[int] = None
        if raw_noise is not None and not isinstance(raw_noise, (int, float, np.integer, np.floating, bool)):
            nr_arr = np.asarray(raw_noise)
            if nr_arr.ndim == 2 and nr_arr.shape != (h, w):
                detected_block = _detect_block_grid_size(int(nr_arr.shape[0]), int(nr_arr.shape[1]), h, w)
        eff_block_px = detected_block if detected_block is not None else _block_size_for(h)
    block_px = eff_block_px
    spread_radius_px = float(1.5 * block_px) if sr_val is None else sr_val

    nonfinite_luma_px = int(np.count_nonzero(~luma_finite))
    nonfinite_noise_px = 0 if noise_finite is None else int(np.count_nonzero(~noise_finite))
    has_bad_luma = nonfinite_luma_px > 0

    # Prepare DC-centered float32 working plane (exact zero-mean derivative invariance with
    # zero float32 pedestal cancellation error):
    if nonfinite_luma_px == 0:
        y_dc = float(np.mean(y10, dtype=np.float64))
        max_abs_y = float(max(abs(float(y10.min())), abs(float(y10.max()))))
        y_work = (y10 - np.float32(y_dc)).astype(np.float32, copy=False)
    elif nonfinite_luma_px < h * w:
        y_fin_vals = y10[luma_finite]
        y_dc = float(np.mean(y_fin_vals, dtype=np.float64))
        max_abs_y = float(max(abs(float(y_fin_vals.min())), abs(float(y_fin_vals.max()))))
        y_work = np.where(luma_finite, y10 - np.float32(y_dc), np.float32(0.0)).astype(np.float32)
    else:
        y_dc = 0.0
        max_abs_y = 0.0
        y_work = np.zeros((h, w), dtype=np.float32)

    fp_floor = 16.0 * float(np.finfo(np.float32).eps) * max(max_abs_y, 1.0)
    floor_var = _QUANT_STD_10BIT * _QUANT_STD_10BIT + fp_floor * fp_floor

    if sig_n_scalar is not None:
        sig_n_eff_scalar: Optional[float] = math.sqrt(sig_n_scalar * sig_n_scalar + floor_var)
        sig_n_eff_map: Optional[np.ndarray] = None
    else:
        assert sig_n_map is not None
        sig_n_eff_scalar = None
        sig_n_eff_map = np.sqrt(sig_n_map * sig_n_map + floor_var).astype(np.float32)

    # --------------------------------------------------------------------------
    # Stage 1: Multi-Scale Detection (1, 2, 4, 8 px) with Elder-Zucker MRS + Lindeberg Scale Match
    # --------------------------------------------------------------------------
    bad_u8 = (~luma_finite).astype(np.uint8) if has_bad_luma else None
    det_cache: Dict[int, Tuple[np.ndarray, np.ndarray, Optional[np.ndarray]]] = {}
    det_mag: Dict[int, np.ndarray] = {}
    det_pre: Dict[int, np.ndarray] = {}

    sqrt_2pi = math.sqrt(2.0 * math.pi)
    a_lower_factor = 0.5 * _REGION_GRAIN_SPAN  # 3.0 * sigma_n_eff (exact s/sqrt(s^2+sigma^2) >= 1/sqrt(2) bound)
    any_pre = np.zeros((h, w), dtype=bool)

    run_stage1 = (not tile_restricted) or (active_tile_count > 0)
    active_core_patches: Optional[List[Tuple[int, int, int, int]]] = (
        _build_tile_patches(tile_active, 0, h, w) if (tile_active is not None and active_tile_count > 0) else None
    )
    for s_idx in (_DET_SCALE_INDICES if run_stage1 else ()):
        s_val = _SCALES[s_idx]
        _k0, _k1, c_d1, _se, _rad = _KERNEL_BANK[s_idx]
        pad_s = max(8, int(math.ceil(_GRADIENT_COURSE_PROBE_MULT * s_val)) + 3) if s_idx in pair_i1_set else 8
        gx, gy, bad_s, patches_s = _compute_scale_grad(
            y_work, bad_u8, s_idx, tile_active, pad_s, patch_cache=tile_patch_cache
        )
        det_cache[s_idx] = (gx, gy, bad_s)

        sqrt_c = math.sqrt(c_d1)
        inv_sqrt2pi_s = 1.0 / (sqrt_2pi * s_val)
        if patches_s is not None and active_core_patches is not None:
            mag = np.zeros((h, w), dtype=np.float32)
            for oy0, oy1, ox0, ox1 in patches_s:
                gx_p = gx[oy0:oy1, ox0:ox1]
                gy_p = gy[oy0:oy1, ox0:ox1]
                mag[oy0:oy1, ox0:ox1] = np.sqrt(gx_p * gx_p + gy_p * gy_p)
            det_mag[s_idx] = mag
            pre_s = np.zeros((h, w), dtype=bool)
            for oy0, oy1, ox0, ox1 in active_core_patches:
                m_sub = mag[oy0:oy1, ox0:ox1]
                if sig_n_eff_scalar is not None:
                    thr_sub: Union[np.float32, np.ndarray] = np.float32(
                        max(
                            _RAYLEIGH_Z_GATE * sqrt_c * sig_n_eff_scalar,
                            max(a_lower_factor * sig_n_eff_scalar, 0.5 * _MIN_STEP_CONTRAST_10BIT) * inv_sqrt2pi_s,
                        )
                    )
                else:
                    assert sig_n_eff_map is not None
                    sn_sub = sig_n_eff_map[oy0:oy1, ox0:ox1]
                    thr_ray = np.float32(_RAYLEIGH_Z_GATE * sqrt_c) * sn_sub
                    thr_alo = np.maximum(
                        np.float32(a_lower_factor) * sn_sub,
                        np.float32(0.5 * _MIN_STEP_CONTRAST_10BIT),
                    ) * np.float32(inv_sqrt2pi_s)
                    thr_sub = np.maximum(thr_ray, thr_alo)
                p_sub = m_sub >= thr_sub
                if bad_s is not None:
                    p_sub &= ~bad_s[oy0:oy1, ox0:ox1]
                if noise_finite is not None:
                    p_sub &= noise_finite[oy0:oy1, ox0:ox1]
                if active_tile_px_mask is not None:
                    p_sub &= active_tile_px_mask[oy0:oy1, ox0:ox1]
                pre_s[oy0:oy1, ox0:ox1] = p_sub
                if h >= 3 and w >= 3:
                    iy0 = max(1, oy0)
                    iy1 = min(h - 1, oy1)
                    ix0 = max(1, ox0)
                    ix1 = min(w - 1, ox1)
                    if iy1 > iy0 and ix1 > ix0:
                        mc = mag[iy0:iy1, ix0:ix1]
                        c_h = (mc >= mag[iy0:iy1, ix0 - 1 : ix1 - 1]) & (mc >= mag[iy0:iy1, ix0 + 1 : ix1 + 1]) & (
                            (mc > mag[iy0:iy1, ix0 - 1 : ix1 - 1]) | (mc > mag[iy0:iy1, ix0 + 1 : ix1 + 1])
                        )
                        c_v = (mc >= mag[iy0 - 1 : iy1 - 1, ix0:ix1]) & (mc >= mag[iy0 + 1 : iy1 + 1, ix0:ix1]) & (
                            (mc > mag[iy0 - 1 : iy1 - 1, ix0:ix1]) | (mc > mag[iy0 + 1 : iy1 + 1, ix0:ix1])
                        )
                        c_d1_m = (mc >= mag[iy0 - 1 : iy1 - 1, ix0 - 1 : ix1 - 1]) & (mc >= mag[iy0 + 1 : iy1 + 1, ix0 + 1 : ix1 + 1]) & (
                            (mc > mag[iy0 - 1 : iy1 - 1, ix0 - 1 : ix1 - 1]) | (mc > mag[iy0 + 1 : iy1 + 1, ix0 + 1 : ix1 + 1])
                        )
                        c_d2_m = (mc >= mag[iy0 - 1 : iy1 - 1, ix0 + 1 : ix1 + 1]) & (mc >= mag[iy0 + 1 : iy1 + 1, ix0 - 1 : ix1 - 1]) & (
                            (mc > mag[iy0 - 1 : iy1 - 1, ix0 + 1 : ix1 + 1]) | (mc > mag[iy0 + 1 : iy1 + 1, ix0 - 1 : ix1 - 1])
                        )
                        any_pre[iy0:iy1, ix0:ix1] |= pre_s[iy0:iy1, ix0:ix1] & (c_h | c_v | c_d1_m | c_d2_m)
                    if oy0 == 0:
                        any_pre[0, ox0:ox1] |= pre_s[0, ox0:ox1]
                    if oy1 == h:
                        any_pre[h - 1, ox0:ox1] |= pre_s[h - 1, ox0:ox1]
                    if ox0 == 0:
                        any_pre[oy0:oy1, 0] |= pre_s[oy0:oy1, 0]
                    if ox1 == w:
                        any_pre[oy0:oy1, w - 1] |= pre_s[oy0:oy1, w - 1]
                else:
                    any_pre[oy0:oy1, ox0:ox1] |= p_sub
            det_pre[s_idx] = pre_s
            continue

        # IEEE-754 bit-exact magnitude (eliminates OpenCV AVX2 heap-alignment ULP drift across crops & processes):
        mag = np.sqrt(gx * gx + gy * gy)
        det_mag[s_idx] = mag

        if sig_n_eff_scalar is not None:
            mag_thr_s: Union[np.float32, np.ndarray] = np.float32(
                max(
                    _RAYLEIGH_Z_GATE * sqrt_c * sig_n_eff_scalar,
                    max(a_lower_factor * sig_n_eff_scalar, 0.5 * _MIN_STEP_CONTRAST_10BIT) * inv_sqrt2pi_s,
                )
            )
        else:
            assert sig_n_eff_map is not None
            thr_ray = np.float32(_RAYLEIGH_Z_GATE * sqrt_c) * sig_n_eff_map
            thr_alo = np.maximum(
                np.float32(a_lower_factor) * sig_n_eff_map,
                np.float32(0.5 * _MIN_STEP_CONTRAST_10BIT),
            ) * np.float32(inv_sqrt2pi_s)
            mag_thr_s = np.maximum(thr_ray, thr_alo)

        if bad_s is None and noise_finite is None:
            pre_s = mag >= mag_thr_s
        else:
            if bad_s is not None and noise_finite is not None:
                valid_s = (~bad_s) & noise_finite
            elif bad_s is not None:
                valid_s = ~bad_s
            else:
                assert noise_finite is not None
                valid_s = noise_finite
            pre_s = valid_s & (mag >= mag_thr_s)

        if active_tile_px_mask is not None:
            pre_s = pre_s & active_tile_px_mask

        det_pre[s_idx] = pre_s
        # Exact geometric necessary condition for a 2D directional NMS crest at any angle/phase:
        # every crest pixel must be a local maximum along at least one of {H, V, D1, D2} (since
        # the closest diagonal/cardinal step has normal projection >= sqrt(2)*cos(22.5 deg) = 1.307 > 1.0).
        # Eliminates >90% of monotone blur-skirt pixels before sparse ownership indexing!
        if h >= 3 and w >= 3:
            mc = mag[1:-1, 1:-1]
            c_h = (mc >= mag[1:-1, :-2]) & (mc >= mag[1:-1, 2:]) & ((mc > mag[1:-1, :-2]) | (mc > mag[1:-1, 2:]))
            c_v = (mc >= mag[:-2, 1:-1]) & (mc >= mag[2:, 1:-1]) & ((mc > mag[:-2, 1:-1]) | (mc > mag[2:, 1:-1]))
            c_d1 = (mc >= mag[:-2, :-2]) & (mc >= mag[2:, 2:]) & ((mc > mag[:-2, :-2]) | (mc > mag[2:, 2:]))
            c_d2 = (mc >= mag[:-2, 2:]) & (mc >= mag[2:, :-2]) & ((mc > mag[:-2, 2:]) | (mc > mag[2:, :-2]))
            any_pre[1:-1, 1:-1] |= pre_s[1:-1, 1:-1] & (c_h | c_v | c_d1 | c_d2)
            any_pre[0, :] |= pre_s[0, :]
            any_pre[-1, :] |= pre_s[-1, :]
            any_pre[:, 0] |= pre_s[:, 0]
            any_pre[:, -1] |= pre_s[:, -1]
        else:
            any_pre |= pre_s

    # --------------------------------------------------------------------------
    # Stage 2: Sparse Scale-Ownership + Vectorized 2D Directional NMS
    # --------------------------------------------------------------------------
    cand_y_list = []
    cand_x_list = []
    cand_sidx_list = []
    cand_nx_list = []
    cand_ny_list = []
    cand_du_list = []

    ys_p, xs_p = np.nonzero(any_pre)
    if ys_p.size > 0:
        n_pre = ys_p.size
        n_det = len(_DET_SCALE_INDICES)
        pre_flags = np.empty((n_det, n_pre), dtype=bool)
        norm_grads = np.zeros((n_det, n_pre), dtype=np.float32)
        dog_resp = np.zeros((n_det, n_pre), dtype=np.float32)

        # Precompute top octave scale (s = 16.0, index 8) once here so Stage 2 computes exact
        # linear-ramp-invariant D(s) = s * ||grad_s - grad_{2s}|| across all 4 detection scales
        # and Stage 3 reuses det_cache[8] with zero extra convolutions:
        top_idx = _DET_SCALE_INDICES[-1] + 2
        if top_idx not in det_cache:
            gx_t, gy_t, bad_t, _ = _compute_scale_grad(
                y_work, bad_u8, top_idx, tile_active, 8, patch_cache=tile_patch_cache
            )
            det_cache[top_idx] = (gx_t, gy_t, bad_t)

        if sig_n_scalar is not None:
            sig_n_sq_p: Union[np.float32, np.ndarray] = np.float32(sig_n_scalar * sig_n_scalar)
            sig_n_eff_p: Union[np.float32, np.ndarray] = np.float32(sig_n_eff_scalar)
            nf_p: Optional[np.ndarray] = None
        else:
            assert sig_n_map is not None and sig_n_eff_map is not None and noise_finite is not None
            sn_p = sig_n_map[ys_p, xs_p].astype(np.float32)
            sig_n_sq_p = sn_p * sn_p
            sig_n_eff_p = sig_n_eff_map[ys_p, xs_p].astype(np.float32)
            nf_p = noise_finite[ys_p, xs_p]

        for k_i, s_idx in enumerate(_DET_SCALE_INDICES):
            s_val = np.float32(_SCALES[s_idx])
            s2_idx = s_idx + 2
            pf = det_pre[s_idx][ys_p, xs_p]
            pre_flags[k_i] = pf
            gx1, gy1, bad1 = det_cache[s_idx]
            gx2, gy2, bad2 = det_cache[s2_idx]

            g1x_p = gx1[ys_p, xs_p]
            g1y_p = gy1[ys_p, xs_p]
            g2x_p = gx2[ys_p, xs_p]
            g2y_p = gy2[ys_p, xs_p]
            m1_p = det_mag[s_idx][ys_p, xs_p]
            m2_p = det_mag[s2_idx][ys_p, xs_p] if s2_idx in det_mag else np.hypot(g2x_p, g2y_p)

            ok_s1: Optional[np.ndarray] = None
            if bad1 is not None or nf_p is not None:
                ok_s1 = np.ones(n_pre, dtype=bool)
                if bad1 is not None:
                    ok_s1 &= ~bad1[ys_p, xs_p]
                if nf_p is not None:
                    ok_s1 &= nf_p
                norm_grads[k_i] = np.where(ok_s1, s_val * m1_p, np.float32(0.0))
            else:
                norm_grads[k_i] = s_val * m1_p

            dx_p = g1x_p - g2x_p
            dy_p = g1y_p - g2y_p
            d2_raw = dx_p * dx_p + dy_p * dy_p
            d_mag = np.sqrt(d2_raw)
            d_gate = np.float32(_RAYLEIGH_Z_GATE * math.sqrt(_C_DIFF_DET[k_i])) * sig_n_eff_p
            # Strict isolated-step lower bound: ||grad_{2s}|| / ||grad_s|| = sqrt((sig^2+s^2)/(sig^2+4s^2)) >= 0.5
            # with non-reversed gradient direction; prevents opposite-edge stripe cancellation from inflating D(s):
            no_opp_cancel = (m2_p >= np.float32(0.5) * m1_p) & (
                (g1x_p * g2x_p + g1y_p * g2y_p) >= np.float32(0.0)
            )
            d2_clean = np.maximum(
                d2_raw - np.float32(2.0 * _C_DIFF_DET[k_i]) * sig_n_sq_p,
                np.float32(0.0),
            )
            ok_dog = (d_mag >= d_gate) & no_opp_cancel
            if ok_s1 is not None:
                ok_dog &= ok_s1
            if bad2 is not None:
                ok_dog &= ~bad2[ys_p, xs_p]
            dog_resp[k_i] = np.where(ok_dog, s_val * np.sqrt(d2_clean), np.float32(0.0))

        max_dog = np.max(dog_resp, axis=0)
        max_ng = np.max(norm_grads, axis=0)
        # 3-tier Matched Minimum Reliable Scale ownership:
        # 1) Ramp-invariant Rayleigh-gated D(s) = s * ||grad_s - grad_{2s}|| (immune to 3D shading domes & stripe cancel)
        # 2) Lindeberg s * ||grad_s|| >= 1/sqrt(2) * max (for smooth out-of-range ramps / near-NaN / high-freq bands)
        # 3) Coarsest passing scale fallback (descending order — never drops smooth ramps onto noisy fine s=1!)
        owner_k = np.full(n_pre, -1, dtype=np.int8)
        thr_dog = np.float32(_DOG_GRAD_MATCHED_RATIO) * max_dog
        has_dog = max_dog > np.float32(0.0)
        for k_i in range(n_det):
            matched = (owner_k < 0) & pre_flags[k_i] & has_dog & (dog_resp[k_i] >= thr_dog)
            owner_k[matched] = np.int8(k_i)
        thr_ng = np.float32(_HALF_POWER_RATIO) * max_ng
        has_ng = max_ng > np.float32(0.0)
        for k_i in range(n_det):
            matched = (owner_k < 0) & pre_flags[k_i] & has_ng & (norm_grads[k_i] >= thr_ng)
            owner_k[matched] = np.int8(k_i)
        for k_i in range(n_det - 1, -1, -1):
            unowned = (owner_k < 0) & pre_flags[k_i]
            owner_k[unowned] = np.int8(k_i)

        # If motion is present, prevent fine-scale plateau noise bumps inside wide motion ramps
        # (when sigma_mot_perp > 2 * s_det) from taking ownership over the matched coarse crest:
        if has_motion:
            assert vx_full is not None and vy_full is not None and motion_valid is not None
            mv_p = motion_valid[ys_p, xs_p]
            vx_p = vx_full[ys_p, xs_p]
            vy_p = vy_full[ys_p, xs_p]
            for k_i in range(n_det - 1):
                s_idx = _DET_SCALE_INDICES[k_i]
                s_val = _SCALES[s_idx]
                owned = (owner_k == k_i) & mv_p
                if not np.any(owned):
                    continue
                idx_o = np.nonzero(owned)[0]
                yo, xo = ys_p[idx_o], xs_p[idx_o]
                gx_o, gy_o, _ = det_cache[s_idx]
                m_o = det_mag[s_idx][yo, xo]
                inv_mo = 1.0 / np.maximum(m_o, np.float32(1e-12))
                nx_o = gx_o[yo, xo] * inv_mo
                ny_o = gy_o[yo, xo] * inv_mo
                smot_o = (eff_shutter / BOX_PSF_STD_DIVISOR) * np.abs(vx_p[idx_o] * nx_o + vy_p[idx_o] * ny_o)
                too_fine = smot_o > 2.0 * s_val
                if np.any(too_fine):
                    idx_tf = idx_o[too_fine]
                    sm_tf = smot_o[too_fine]
                    new_k = np.full(idx_tf.shape, -1, dtype=np.int8)
                    for ck in range(k_i + 1, n_det):
                        cs = _SCALES[_DET_SCALE_INDICES[ck]]
                        prom = (new_k < 0) & pre_flags[ck, idx_tf] & (cs >= 0.5 * sm_tf)
                        new_k[prom] = np.int8(ck)
                    still = (new_k < 0) & pre_flags[n_det - 1, idx_tf]
                    new_k[still] = np.int8(n_det - 1)
                    owner_k[idx_tf] = new_k

        # Sparse 2D Directional Non-Maximum Suppression per owned detection scale:
        for k_i, s_idx in enumerate(_DET_SCALE_INDICES):
            owned = owner_k == k_i
            if not np.any(owned):
                continue
            ys_o = ys_p[owned]
            xs_o = xs_p[owned]
            gx_s, gy_s, _ = det_cache[s_idx]
            mag_s = det_mag[s_idx]

            m0 = mag_s[ys_o, xs_o]
            inv_m = 1.0 / np.maximum(m0, np.float32(1e-12))
            nx_o = gx_s[ys_o, xs_o] * inv_m
            ny_o = gy_s[ys_o, xs_o] * inv_m

            yf = ys_o.astype(np.float32)
            xf = xs_o.astype(np.float32)
            xp = (xf + nx_o)[:, None]
            yp = (yf + ny_o)[:, None]
            xm = (xf - nx_o)[:, None]
            ym = (yf - ny_o)[:, None]

            m_plus = _remap_chunked(mag_s, xp, yp, cv2.INTER_LINEAR)[:, 0]
            m_minus = _remap_chunked(mag_s, xm, ym, cv2.INTER_LINEAR)[:, 0]

            # Strict directional NMS: picks exact 1-px crest on both integer and half-integer steps,
            # and rejects flat gradient ramps (m_minus == m0 == m_plus -> False):
            is_crest = (m0 > m_minus) & (m0 >= m_plus)
            if not np.any(is_crest):
                continue

            yc = ys_o[is_crest]
            xc = xs_o[is_crest]
            nxc = nx_o[is_crest]
            nyc = ny_o[is_crest]
            g0 = m0[is_crest].astype(np.float64)

            # Sub-pixel parabolic crest offset delta_u in [-0.5, +0.5] along (nx, ny):
            gp = (
                _remap_chunked(gx_s, xp[is_crest], yp[is_crest], cv2.INTER_LINEAR)[:, 0] * nxc
                + _remap_chunked(gy_s, xp[is_crest], yp[is_crest], cv2.INTER_LINEAR)[:, 0] * nyc
            ).astype(np.float64)
            gm = (
                _remap_chunked(gx_s, xm[is_crest], ym[is_crest], cv2.INTER_LINEAR)[:, 0] * nxc
                + _remap_chunked(gy_s, xm[is_crest], ym[is_crest], cv2.INTER_LINEAR)[:, 0] * nyc
            ).astype(np.float64)

            denom = gm - 2.0 * g0 + gp
            valid_parab = (denom < -1e-12) & (g0 > 0.0)
            du = np.where(valid_parab, np.clip(0.5 * (gm - gp) / np.where(valid_parab, denom, -1.0), -0.5, 0.5), 0.0)

            cand_y_list.append(yc)
            cand_x_list.append(xc)
            cand_sidx_list.append(np.full(yc.shape, s_idx, dtype=np.int8))
            cand_nx_list.append(nxc.astype(np.float32))
            cand_ny_list.append(nyc.astype(np.float32))
            cand_du_list.append(du.astype(np.float32))

    # Free detection magnitudes early to keep peak 4K RAM lean:
    det_mag.clear()
    det_pre.clear()

    # Allocate output edge maps:
    candidate_edge_mask = np.zeros((h, w), dtype=bool)
    edge_mask = np.zeros((h, w), dtype=bool)
    normal_x_map = np.zeros((h, w), dtype=np.float32)
    normal_y_map = np.zeros((h, w), dtype=np.float32)
    normal_angle_map = np.full((h, w), np.nan, dtype=np.float32)
    width_map = np.full((h, w), np.nan, dtype=np.float32)
    rel_width_map = np.full((h, w), np.nan, dtype=np.float32)
    exc_width_map = np.full((h, w), np.nan, dtype=np.float32)
    conf_map = np.zeros((h, w), dtype=np.float32)
    raw_width_map = np.full((h, w), np.nan, dtype=np.float32)
    raw_conf_map = np.zeros((h, w), dtype=np.float32)
    motion_sig_map = np.zeros((h, w), dtype=np.float32)
    motion_swamped_map = np.zeros((h, w), dtype=bool)

    untrusted_motion_edges = 0
    contrast_rejected_edges = 0
    out_of_range_rejected_edges = 0
    gradient_rejected_edges = 0
    selected_scale_map = np.zeros((h, w), dtype=np.float32)
    a_hat_valid_list = np.empty(0, dtype=np.float64)

    if len(cand_y_list) > 0:
        cand_y = np.concatenate(cand_y_list)
        cand_x = np.concatenate(cand_x_list)
        cand_sidx = np.concatenate(cand_sidx_list)
        cand_nx = np.concatenate(cand_nx_list)
        cand_ny = np.concatenate(cand_ny_list)
        cand_du = np.concatenate(cand_du_list)
        n_cand = cand_y.size

        candidate_edge_mask[cand_y, cand_x] = True
        normal_x_map[cand_y, cand_x] = cand_nx
        normal_y_map[cand_y, cand_x] = cand_ny
        normal_angle_map[cand_y, cand_x] = np.arctan2(cand_ny, cand_nx).astype(np.float32)

        # ----------------------------------------------------------------------
        # Stage 3: Sub-Pixel Crest Centering & Contiguous Tangent-Segment Extraction
        # ----------------------------------------------------------------------
        y_crest = cand_y.astype(np.float32) + cand_du * cand_ny
        x_crest = cand_x.astype(np.float32) + cand_du * cand_nx
        # Unit tangent (-ny, nx):
        tx = -cand_ny
        ty = cand_nx

        t_offsets = np.arange(-_TANGENT_HALF_LEN, _TANGENT_HALF_LEN + 1, dtype=np.float32)  # -4..+4 (M=9)
        m_taps = t_offsets.size
        c_tap = _TANGENT_HALF_LEN  # center index = 4

        x_pts = x_crest[:, None] + tx[:, None] * t_offsets[None, :]
        y_pts = y_crest[:, None] + ty[:, None] * t_offsets[None, :]

        in_bounds_k = (x_pts >= 0.0) & (x_pts <= float(w - 1)) & (y_pts >= 0.0) & (y_pts <= float(h - 1))
        x_pts_c = np.clip(x_pts, 0.0, float(w - 1)).astype(np.float32)
        y_pts_c = np.clip(y_pts, 0.0, float(h - 1)).astype(np.float32)

        # Determine contiguous aligned tangent samples using each candidate's own detection scale:
        ok_raw = np.zeros((n_cand, m_taps), dtype=bool)
        ok_raw[:, c_tap] = True
        for s_idx in _DET_SCALE_INDICES:
            sel = cand_sidx == s_idx
            if not np.any(sel):
                continue
            gx_s, gy_s, _ = det_cache[s_idx]
            gx_k = _remap_chunked(gx_s, x_pts_c[sel], y_pts_c[sel], cv2.INTER_LINEAR)
            gy_k = _remap_chunked(gy_s, x_pts_c[sel], y_pts_c[sel], cv2.INTER_LINEAR)
            m_k = np.hypot(gx_k, gy_k)
            dot_k = (gx_k * cand_nx[sel, None] + gy_k * cand_ny[sel, None]) / np.maximum(m_k, np.float32(1e-12))
            m_center = np.maximum(m_k[:, c_tap : c_tap + 1], np.float32(1e-12))
            ok_sel = (
                in_bounds_k[sel]
                & (dot_k >= np.float32(_TANGENT_COS_MIN))
                & (m_k >= np.float32(_HALF_POWER_RATIO) * m_center)
                & (m_k <= np.float32(_SQRT2) * m_center)
            )
            ok_sel[:, c_tap] = True
            ok_raw[sel] = ok_sel

        # Enforce strict outward contiguity from center k=0 (never jump across corners or gaps):
        seg_valid = np.zeros((n_cand, m_taps), dtype=bool)
        seg_valid[:, c_tap] = True
        for step in range(1, _TANGENT_HALF_LEN + 1):
            seg_valid[:, c_tap + step] = seg_valid[:, c_tap + step - 1] & ok_raw[:, c_tap + step]
            seg_valid[:, c_tap - step] = seg_valid[:, c_tap - step + 1] & ok_raw[:, c_tap - step]

        # Precompute integer rounded coords for fast bad-stencil checking when non-finite luma exists:
        if has_bad_luma:
            xi_pts = np.clip(np.rint(x_pts_c).astype(np.int32), 0, w - 1)
            yi_pts = np.clip(np.rint(y_pts_c).astype(np.int32), 0, h - 1)
        else:
            xi_pts = None
            yi_pts = None

        # Evaluate tangent-segment energy E_seg[s] & course-termination outer ratio across active scales
        # (streaming non-detection scales one at a time so 4K peak RAM stays lean!):
        e_seg_all = np.zeros((len(_SCALES), n_cand), dtype=np.float64)
        m_cnt_all = np.zeros((len(_SCALES), n_cand), dtype=np.float64)
        scale_ok_all = np.zeros((len(_SCALES), n_cand), dtype=bool)
        outer_ratio_all = np.zeros((len(_SCALES), n_cand), dtype=np.float64)

        for s_idx in active_scale_indices:
            if s_idx in det_cache:
                gx_s, gy_s, bad_s = det_cache[s_idx]
            else:
                pad_s = max(8, int(math.ceil(_GRADIENT_COURSE_PROBE_MULT * _SCALES[s_idx])) + 3) if s_idx in pair_i1_set else 8
                gx_s, gy_s, bad_s, _ = _compute_scale_grad(
                    y_work, bad_u8, s_idx, tile_active, pad_s, patch_cache=tile_patch_cache
                )

            gx_k = _remap_chunked(gx_s, x_pts_c, y_pts_c, cv2.INTER_CUBIC)
            gy_k = _remap_chunked(gy_s, x_pts_c, y_pts_c, cv2.INTER_CUBIC)
            gn_k = gx_k * cand_nx[:, None] + gy_k * cand_ny[:, None]

            if bad_s is not None:
                if xi_pts is None or yi_pts is None:
                    raise RuntimeError("Missing tap indices for non-finite luma exclusion")
                # Center pixel + full 4x4 bicubic support halo must NOT touch non-finite luma at scale s:
                center_bad = bad_s[cand_y, cand_x]
                h_b, w_b = bad_s.shape
                bx0 = np.floor(x_pts_c).astype(np.int32) - 1
                by0 = np.floor(y_pts_c).astype(np.int32) - 1
                halo_bad = np.zeros_like(seg_valid, dtype=bool)
                for dy_h in range(4):
                    yy_h = np.clip(by0 + dy_h, 0, h_b - 1)
                    for dx_h in range(4):
                        xx_h = np.clip(bx0 + dx_h, 0, w_b - 1)
                        halo_bad |= bad_s[yy_h, xx_h]
                tap_ok = seg_valid & (~bad_s[yi_pts, xi_pts]) & (~halo_bad) & (~center_bad[:, None])
                center_ok = (~center_bad) & tap_ok[:, c_tap] & (gn_k[:, c_tap] > 0.0)
            else:
                tap_ok = seg_valid
                center_ok = gn_k[:, c_tap] > 0.0

            cnt = np.sum(tap_ok, axis=1).astype(np.float64)
            gn_masked = np.where(tap_ok, gn_k.astype(np.float64), 0.0)
            e_mean = np.sum(gn_masked * gn_masked, axis=1) / np.maximum(cnt, 1.0)

            e_seg_all[s_idx] = e_mean
            m_cnt_all[s_idx] = np.maximum(cnt, 1.0)
            scale_ok_all[s_idx] = center_ok & (cnt >= 1.0)

            # Entry #39 #4a smooth light-gradient course-termination check (ZERO extra convolutions!):
            # Sample g_n at +-2*sqrt(2)*s_val along the edge normal while (gx_s, gy_s) is hot in cache.
            if s_idx in pair_i1_set:
                u_probe = np.float32(_GRADIENT_COURSE_PROBE_MULT * _SCALES[s_idx])
                xp_o = x_crest + u_probe * cand_nx
                yp_o = y_crest + u_probe * cand_ny
                xm_o = x_crest - u_probe * cand_nx
                ym_o = y_crest - u_probe * cand_ny

                in_p = (xp_o >= 0.0) & (xp_o <= float(w - 1)) & (yp_o >= 0.0) & (yp_o <= float(h - 1))
                in_m = (xm_o >= 0.0) & (xm_o <= float(w - 1)) & (ym_o >= 0.0) & (ym_o <= float(h - 1))

                xp_c = np.clip(xp_o, 0.0, float(w - 1)).astype(np.float32)
                yp_c = np.clip(yp_o, 0.0, float(h - 1)).astype(np.float32)
                xm_c = np.clip(xm_o, 0.0, float(w - 1)).astype(np.float32)
                ym_c = np.clip(ym_o, 0.0, float(h - 1)).astype(np.float32)

                if bad_s is not None:
                    xip = np.clip(np.rint(xp_c).astype(np.int32), 0, w - 1)
                    yip = np.clip(np.rint(yp_c).astype(np.int32), 0, h - 1)
                    xim = np.clip(np.rint(xm_c).astype(np.int32), 0, w - 1)
                    yim = np.clip(np.rint(ym_c).astype(np.int32), 0, h - 1)
                    in_p = in_p & (~bad_s[yip, xip])
                    in_m = in_m & (~bad_s[yim, xim])

                gp_o = (
                    _remap_chunked(gx_s, xp_c[:, None], yp_c[:, None], cv2.INTER_LINEAR)[:, 0] * cand_nx
                    + _remap_chunked(gy_s, xp_c[:, None], yp_c[:, None], cv2.INTER_LINEAR)[:, 0] * cand_ny
                ).astype(np.float64)
                gm_o = (
                    _remap_chunked(gx_s, xm_c[:, None], ym_c[:, None], cv2.INTER_LINEAR)[:, 0] * cand_nx
                    + _remap_chunked(gy_s, xm_c[:, None], ym_c[:, None], cv2.INTER_LINEAR)[:, 0] * cand_ny
                ).astype(np.float64)

                g0_mean = np.sum(gn_masked, axis=1) / np.maximum(cnt, 1.0)
                both_in = in_p & in_m
                only_p = in_p & (~in_m)
                only_m = (~in_p) & in_m
                any_in = both_in | only_p | only_m
                outer_g = np.where(
                    both_in,
                    0.5 * (gp_o + gm_o),
                    np.where(only_p, gp_o, np.where(only_m, gm_o, np.inf)),
                )
                outer_ratio_all[s_idx] = np.where(
                    any_in,
                    outer_g / np.maximum(g0_mean, 1e-12),
                    np.inf,
                )

            # Release cached detection scale arrays immediately after sampling:
            if s_idx in det_cache:
                del det_cache[s_idx]

        # ----------------------------------------------------------------------
        # Stage 4: Adaptive Multi-Scale Octave Zhuo-Sim + Exact erf-Ratio Motion Deconvolution
        # ----------------------------------------------------------------------
        if sig_n_scalar is not None:
            sig_n_c = np.full(n_cand, sig_n_scalar, dtype=np.float64)
            sig_n_eff_c = np.full(n_cand, sig_n_eff_scalar, dtype=np.float64)
            noise_ok_c = np.ones(n_cand, dtype=bool)
        else:
            assert sig_n_map is not None and sig_n_eff_map is not None and noise_finite is not None
            sig_n_c = sig_n_map[cand_y, cand_x].astype(np.float64)
            sig_n_eff_c = sig_n_eff_map[cand_y, cand_x].astype(np.float64)
            noise_ok_c = noise_finite[cand_y, cand_x]
        sig_n_sq_c = sig_n_c * sig_n_c

        # Per-candidate motion smear along edge normal:
        if has_motion:
            assert vx_full is not None and vy_full is not None and motion_valid is not None
            vx_c = vx_full[cand_y, cand_x]
            vy_c = vy_full[cand_y, cand_x]
            m_fin_c = np.isfinite(vx_c) & np.isfinite(vy_c)
            m_trust_c = motion_valid[cand_y, cand_x]
            l_perp_c = np.where(m_fin_c, eff_shutter * np.abs(vx_c * cand_nx + vy_c * cand_ny), np.nan)
            sig_mot_c = l_perp_c / BOX_PSF_STD_DIVISOR
            motion_sig_map[cand_y, cand_x] = sig_mot_c.astype(np.float32)
            untrusted_motion_edges = int(np.count_nonzero(~m_trust_c))
        else:
            m_trust_c = np.ones(n_cand, dtype=bool)
            l_perp_c = np.zeros(n_cand, dtype=np.float64)
            sig_mot_c = np.zeros(n_cand, dtype=np.float64)

        # Pass 4a: Pre-motion-compensation raw width (Gaussian octave Zhuo-Sim on all valid candidates):
        best_raw_sig = np.full(n_cand, np.nan, dtype=np.float64)
        best_raw_score = np.full(n_cand, -1.0, dtype=np.float64)
        best_raw_conf = np.zeros(n_cand, dtype=np.float64)

        # Pass 4b: Optical width (with exact directional Gauss*Box erf-ratio motion deconvolution):
        best_opt_sig = np.full(n_cand, np.nan, dtype=np.float64)
        best_opt_score = np.full(n_cand, -1.0, dtype=np.float64)
        best_opt_conf = np.zeros(n_cand, dtype=np.float64)
        best_opt_ahat = np.zeros(n_cand, dtype=np.float64)
        best_opt_s1 = np.zeros(n_cand, dtype=np.float64)
        best_opt_i1 = np.full(n_cand, -1, dtype=np.int8)

        is_macro_motion = m_trust_c & np.isfinite(l_perp_c) & (l_perp_c >= _SUBPIXEL_MOTION_SMEAR_PX)
        is_static_or_subpx = m_trust_c & (~is_macro_motion)
        any_swamped_pair = np.zeros(n_cand, dtype=bool)
        # If smear exceeds largest octave pair monotonicity limit (sigma_mot > SIGMA_EFF[8.0]):
        exceeds_pyramid = is_macro_motion & (sig_mot_c > _SIGMA_EFF[6])
        any_swamped_pair |= exceeds_pyramid

        # Elder-Zucker MRS + Lindeberg matched localization scale per candidate (computed once):
        scales_arr = np.asarray(_SCALES, dtype=np.float64)
        s_det_c = scales_arr[cand_sidx.astype(np.intp)]
        sig_mot_safe = np.where(np.isfinite(sig_mot_c), sig_mot_c, 0.0)

        _max_l_perp = float(np.nanmax(l_perp_c)) if (has_motion and l_perp_c.size > 0 and np.any(np.isfinite(l_perp_c))) else 0.0
        _hi_phys = max(8.0 * _SIGMA_EFF[-1], 4.0 * _max_l_perp, float(max(h, w)))
        hi_bisect = min(max_width, _hi_phys) if math.isfinite(max_width) else _hi_phys
        inv_2sqrt2 = 1.0 / (2.0 * _SQRT2)
        s_floor = BLUR_WIDTH_MIN_SIGMA_PX
        s_floor_sq = s_floor * s_floor

        for i1, i2 in active_pairs:
            s1, s2 = _SCALES[i1], _SCALES[i2]
            se1, se2 = _SIGMA_EFF[i1], _SIGMA_EFF[i2]
            se1_sq, se2_sq = se1 * se1, se2 * se2
            c1, c2 = _C_D1[i1], _C_D1[i2]
            sqrt_c1, sqrt_c2 = math.sqrt(c1), math.sqrt(c2)

            # Local Lindeberg scale band prevents coarse (4,8)/(8,16) pairs from hijacking fine
            # sharp edges (s_det = 1, 2) sitting inside wide 3D Lambertian shading domes:
            local_band_static = (s1 >= (s_det_c / _SQRT2) - 1e-6) & (s1 <= (s_det_c * _SQRT2) + 1e-6)
            local_band_mot = (s1 >= np.maximum(s_det_c / _SQRT2, sig_mot_safe * 0.5) - 1e-6) & (
                s1 <= np.maximum(s_det_c, sig_mot_safe) * 2.0 + 1e-6
            )
            local_band_raw = np.where(is_macro_motion, local_band_mot, local_band_static)

            e1_c = e_seg_all[i1] - c1 * sig_n_sq_c
            e2_c = e_seg_all[i2] - c2 * sig_n_sq_c

            snr1 = np.sqrt(np.maximum(e1_c, 0.0)) / np.maximum(sqrt_c1 * sig_n_eff_c, 1e-12)
            snr2 = np.sqrt(np.maximum(e2_c, 0.0)) / np.maximum(sqrt_c2 * sig_n_eff_c, 1e-12)

            pair_ok = (
                scale_ok_all[i1]
                & scale_ok_all[i2]
                & noise_ok_c
                & (snr1 >= _RAYLEIGH_Z_GATE)
                & (snr2 >= _RAYLEIGH_Z_GATE)
                & (e2_c > 1e-12)
                & (e1_c > e2_c)
            )
            if not np.any(pair_ok):
                continue

            r2_all = np.where(pair_ok, e1_c / np.maximum(e2_c, 1e-12), 1.0)
            # Reject isolated impulse / white-noise spikes (R^2 > (1 + changeThreshold) * (se2/se1)^2):
            r2_max_step = (1.0 + _FOCUS_CHANGE_THRESHOLD) * (se2_sq / se1_sq)
            pair_ok = pair_ok & (r2_all <= r2_max_step)
            if not np.any(pair_ok):
                continue

            # Effective independent tangent sample count accounting for 1D Gaussian correlation:
            m_eff = np.maximum(1.0, np.minimum(m_cnt_all[i1], m_cnt_all[i2]) / max(1.0, 2.0 * s1))
            snr_min = np.minimum(snr1, snr2)
            c_snr = snr_min / (snr_min + _RAYLEIGH_Z_GATE)
            delta_r_rel = np.hypot(1.0 / np.maximum(snr1, 1e-12), 1.0 / np.maximum(snr2, 1e-12)) / np.sqrt(m_eff)

            # ---- Raw Gaussian width (all pair_ok candidates in local band with R^2 >= _OCTAVE_MIN_R2) ----
            cond_raw = pair_ok & local_band_raw & (r2_all >= _OCTAVE_MIN_R2)
            if np.any(cond_raw):
                r2_sub = r2_all[cond_raw]
                sig_raw_p = np.sqrt(np.maximum((se2_sq - r2_sub * se1_sq) / np.maximum(r2_sub - 1.0, 1e-12), 0.0))
                ssq_r = np.maximum(sig_raw_p * sig_raw_p, 0.25)
                sens_r = (ssq_r * (se2_sq - se1_sq)) / ((ssq_r + se1_sq) * (ssq_r + se2_sq))
                score_r = sens_r * (snr1[cond_raw] / (snr1[cond_raw] + _RAYLEIGH_Z_GATE)) * (
                    snr2[cond_raw] / (snr2[cond_raw] + _RAYLEIGH_Z_GATE)
                )
                idx_r = np.nonzero(cond_raw)[0]
                eps_rel_r = delta_r_rel[idx_r] / np.maximum(sens_r, 1e-12)
                conf_r = c_snr[idx_r] * (1.0 / (1.0 + eps_rel_r))
                better_r = score_r > best_raw_score[idx_r]
                if np.any(better_r):
                    upd = idx_r[better_r]
                    best_raw_score[upd] = score_r[better_r]
                    best_raw_sig[upd] = sig_raw_p[better_r]
                    best_raw_conf[upd] = conf_r[better_r]

            # ---- Branch 1: Static, Along-Motion, or Sub-Pixel Smear (L_perp < 1.0 px) ----
            # Restricted to the exact half-octave local Lindeberg band around s_det so coarse scales
            # cannot hijack fine sharp edges; exact Gaussian quadrature handles sub-pixel smear.
            static_mask = pair_ok & is_static_or_subpx & local_band_static & (r2_all >= _OCTAVE_MIN_R2)
            if np.any(static_mask):
                idx_s = np.nonzero(static_mask)[0]
                r2_s = r2_all[idx_s]
                ssq_meas = np.maximum((se2_sq - r2_s * se1_sq) / np.maximum(r2_s - 1.0, 1e-12), 0.0)
                smot_s = sig_mot_safe[idx_s]
                smot_sq_s = smot_s * smot_s
                ssq_s = np.maximum(ssq_meas - smot_sq_s, 0.0)
                sig_s = np.sqrt(ssq_s)
                ssq_rank = np.maximum(ssq_meas, 0.25)
                sens_rank = (ssq_rank * (se2_sq - se1_sq)) / ((ssq_rank + se1_sq) * (ssq_rank + se2_sq))
                eps_rel_s = delta_r_rel[idx_s] / np.maximum(sens_rank, 1e-12)
                # Optical variance fraction (exact 1.0 when L_perp == 0; smooth < 1.0 for sub-pixel smear):
                ssq_f = np.maximum(ssq_s, _NYQUIST_HALF_PX * _NYQUIST_HALF_PX)
                f_opt_s = ssq_f / (ssq_f + smot_sq_s)
                conf_s = c_snr[idx_s] * f_opt_s * (1.0 / (1.0 + eps_rel_s))
                ahat_s = sqrt_2pi * np.sqrt(ssq_meas + se2_sq) * np.sqrt(e2_c[idx_s])
                score_s = sens_rank * (snr1[idx_s] / (snr1[idx_s] + _RAYLEIGH_Z_GATE)) * (
                    snr2[idx_s] / (snr2[idx_s] + _RAYLEIGH_Z_GATE)
                )
                better_s = score_s > best_opt_score[idx_s]
                if np.any(better_s):
                    upd = idx_s[better_s]
                    best_opt_score[upd] = score_s[better_s]
                    best_opt_sig[upd] = sig_s[better_s]
                    best_opt_conf[upd] = conf_s[better_s]
                    best_opt_ahat[upd] = ahat_s[better_s]
                    best_opt_s1[upd] = s1
                    best_opt_i1[upd] = np.int8(i1)

            # ---- Branch 2: Across-Motion edges (L_perp >= 1.0 px, exact Gauss*Box erf-ratio!) ----
            # Exact monotonicity condition: se1 >= sigma_mot_perp (= L_perp / sqrt(12)) guarantees
            # R(sigma_opt; L_perp, se1, se2) is strictly monotonically decreasing for all sigma_opt >= 0!
            mot_mask = pair_ok & is_macro_motion & local_band_mot & (se1 >= sig_mot_c)
            if np.any(mot_mask):
                idx_m = np.nonzero(mot_mask)[0]
                l_m = l_perp_c[idx_m]
                smot_m = sig_mot_c[idx_m]
                r_obs_m = np.sqrt(r2_all[idx_m])

                # Upper bound R_zero = R(sigma_opt = 0; L_perp, se1, se2):
                z1_0 = l_m * inv_2sqrt2 / se1
                z2_0 = l_m * inv_2sqrt2 / se2
                r_zero = _erf_vec(z1_0) / np.maximum(_erf_vec(z2_0), 1e-12)

                # Entry #39 #3 Nyquist/min-blur variance flooring at s_min = BLUR_WIDTH_MIN_SIGMA_PX (0.7 px):
                # Motion smear can hide defocus >= s_min ONLY when sigma_mot > 2 * s_min = 1.40 px
                # (L_perp > 4.85 px, exact f_opt_floor < _MOTION_MIN_OPTICAL_VAR_FRAC = 0.20).
                f_opt_floor_m = s_floor_sq / np.maximum(s_floor_sq + smot_m * smot_m, 1e-12)
                can_hide_defocus_m = f_opt_floor_m < _MOTION_MIN_OPTICAL_VAR_FRAC

                ge_zero = r_obs_m >= r_zero
                swamp_zero = ge_zero & can_hide_defocus_m
                if np.any(swamp_zero):
                    any_swamped_pair[idx_m[swamp_zero]] = True

                # Slow motion (sigma_mot <= 2*s_min) where observed edge is ALREADY sharper than the
                # 180-deg smear model: emit sharp sigma_opt = 0.0 with smoothly reduced confidence!
                sharp_zero = ge_zero & (~can_hide_defocus_m)
                if np.any(sharp_zero):
                    idx_sz = idx_m[sharp_zero]
                    l_sz = l_m[sharp_zero]
                    f_opt_sz = f_opt_floor_m[sharp_zero]
                    sens_sz = _erf_ratio_sens_vec(
                        np.full(idx_sz.shape, s_floor_sq, dtype=np.float64), l_sz, se1_sq, se2_sq
                    )
                    eps_sz = delta_r_rel[idx_sz] / np.maximum(sens_sz, 1e-12)
                    z2_sz = z2_0[sharp_zero]
                    ahat_sz = (l_sz / np.maximum(_erf_vec(z2_sz), 1e-12)) * np.sqrt(e2_c[idx_sz])
                    conf_sz = c_snr[idx_sz] * f_opt_sz * (1.0 / (1.0 + eps_sz))
                    score_sz = sens_sz * f_opt_sz * (snr1[idx_sz] / (snr1[idx_sz] + _RAYLEIGH_Z_GATE)) * (
                        snr2[idx_sz] / (snr2[idx_sz] + _RAYLEIGH_Z_GATE)
                    )
                    better_sz = score_sz > best_opt_score[idx_sz]
                    if np.any(better_sz):
                        upd = idx_sz[better_sz]
                        best_opt_score[upd] = score_sz[better_sz]
                        best_opt_sig[upd] = 0.0
                        best_opt_conf[upd] = conf_sz[better_sz]
                        best_opt_ahat[upd] = ahat_sz[better_sz]
                        best_opt_s1[upd] = s1
                        best_opt_i1[upd] = np.int8(i1)

                inv_sub = ~ge_zero
                if np.any(inv_sub):
                    idx_i = idx_m[inv_sub]
                    l_i = l_m[inv_sub]
                    smot_i = smot_m[inv_sub]
                    r_obs_i = r_obs_m[inv_sub]

                    sig_i, _sens_raw_i = _invert_erf_ratio_vec(r_obs_i, l_i, se1, se2, hi_bisect)
                    ssq_eff_i = np.maximum(sig_i * sig_i, s_floor_sq)
                    smot_sq_i = smot_i * smot_i
                    f_opt_i = ssq_eff_i / np.maximum(ssq_eff_i + smot_sq_i, 1e-12)
                    # Analytical sensitivity evaluated at floored optical variance ssq_eff_i = max(sig_i^2, s_min^2):
                    # exact |d(ln R)/d(ln sigma)| for sig_i >= s_min, strictly continuous & free of 0/0 blow-up as sig_i -> 0:
                    sens_eff_i = _erf_ratio_sens_vec(ssq_eff_i, l_i, se1_sq, se2_sq)
                    eps_rel_i = delta_r_rel[idx_i] / np.maximum(sens_eff_i, 1e-12)

                    # Motion-swamping abstention: optical variance fraction < 0.20 (sigma_mot > 2*max(sigma_opt, s_min))
                    # OR propagated optical width uncertainty > 50%:
                    swamp_i = (f_opt_i < _MOTION_MIN_OPTICAL_VAR_FRAC) | (eps_rel_i > _MOTION_MAX_REL_UNCERTAINTY)
                    if np.any(swamp_i):
                        any_swamped_pair[idx_i[swamp_i]] = True

                    ok_i = ~swamp_i
                    if np.any(ok_i):
                        idx_v = idx_i[ok_i]
                        sig_v = sig_i[ok_i]
                        sens_v = sens_eff_i[ok_i]
                        f_opt_v = f_opt_i[ok_i]
                        eps_v = eps_rel_i[ok_i]
                        l_v = l_i[ok_i]

                        # Exact Gauss*Box reconstructed step contrast A_hat at scale se2:
                        z2_v = l_v * inv_2sqrt2 / np.sqrt(sig_v * sig_v + se2_sq)
                        ahat_v = (l_v / np.maximum(_erf_vec(z2_v), 1e-12)) * np.sqrt(e2_c[idx_v])
                        conf_v = c_snr[idx_v] * f_opt_v * (1.0 / (1.0 + eps_v))
                        score_v = sens_v * f_opt_v * (snr1[idx_v] / (snr1[idx_v] + _RAYLEIGH_Z_GATE)) * (
                            snr2[idx_v] / (snr2[idx_v] + _RAYLEIGH_Z_GATE)
                        )
                        better_v = score_v > best_opt_score[idx_v]
                        if np.any(better_v):
                            upd = idx_v[better_v]
                            best_opt_score[upd] = score_v[better_v]
                            best_opt_sig[upd] = sig_v[better_v]
                            best_opt_conf[upd] = conf_v[better_v]
                            best_opt_ahat[upd] = ahat_v[better_v]
                            best_opt_s1[upd] = s1
                            best_opt_i1[upd] = np.int8(i1)

        # Reject out-of-range smooth illumination/shading ramps (best_opt_sig > max_width -> unknown,
        # NEVER silently clamped to max_width with high confidence — Rule 4!):
        has_opt = np.isfinite(best_opt_sig) & m_trust_c & noise_ok_c
        in_range = has_opt & (best_opt_sig <= max_width)
        out_of_range_rejected_edges = int(np.count_nonzero(has_opt & (~in_range)))

        # Reconstructed step-edge contrast gate (RegionEvidence.h:547 grainSpan = 6.0 & FocusMap.h:58 energyLo):
        a_min_c = np.maximum(_REGION_GRAIN_SPAN * sig_n_eff_c, _MIN_STEP_CONTRAST_10BIT)
        passes_contrast = in_range & (best_opt_ahat >= a_min_c)
        contrast_rejected_edges = int(np.count_nonzero(in_range & (~passes_contrast)))

        # Entry #39 #4a smooth light-gradient course-termination gate:
        grad_ratio_c = np.zeros(n_cand, dtype=np.float64)
        valid_i1 = passes_contrast & (best_opt_i1 >= 0)
        if np.any(valid_i1):
            idx_g = np.nonzero(valid_i1)[0]
            grad_ratio_c[idx_g] = outer_ratio_all[best_opt_i1[idx_g], idx_g]
        passes_course = passes_contrast & (grad_ratio_c <= _GRADIENT_COURSE_MAX_OUTER_RATIO)
        gradient_rejected_edges = int(np.count_nonzero(passes_contrast & (~passes_course)))

        # Motion-swamped edges: ONLY macro-motion candidates that actually hit a swamping condition
        # (exceeds_pyramid, R_obs >= R_zero with sigma_mot > 2*s_min, f_opt < 0.20, or eps_rel > 0.50)
        # and have no valid optical solution!
        swamped_c = is_macro_motion & (~has_opt) & any_swamped_pair

        # Adjacent-side motion-smear silhouette spill guard:
        # A moving occluder with smear length L = tau*|v.n| spills +-L/2 (= +-sqrt(3)*sigma_mot)
        # across its half-alpha boundary onto the slower/static side where pixel-local velocity is 0.
        # If a "static" candidate edge has raw width matching a swamping motion smear right beside
        # it along +-n (sigma_mot_nb / sqrt(2) <= raw_sig <= (sqrt(5)/2) * sigma_mot_nb, derived
        # directly from _HALF_POWER_RATIO and _MOTION_MIN_OPTICAL_VAR_FRAC = 1/5), flag it
        # motion-swamped so it never pollutes the static side's optical blur map (raw_width_map
        # remains intact for Point 7 total blur; sharp static occluders are 100% untouched).
        if has_motion and np.any(passes_course & is_static_or_subpx):
            assert vx_full is not None and vy_full is not None
            st_idx = np.nonzero(passes_course & is_static_or_subpx)[0]
            raw_st = best_raw_sig[st_idx]
            has_raw_st = np.isfinite(raw_st) & (raw_st >= _NYQUIST_HALF_PX)
            if np.any(has_raw_st):
                st_i = st_idx[has_raw_st]
                raw_s = raw_st[has_raw_st]
                ys_f = cand_y[st_i].astype(np.float64)
                xs_f = cand_x[st_i].astype(np.float64)
                nx_s = cand_nx[st_i].astype(np.float64)
                ny_s = cand_ny[st_i].astype(np.float64)
                r_sm = np.clip(np.ceil(math.sqrt(3.0) * raw_s), 2.0, float(max(h, w) - 1))
                max_lp_nb = np.zeros(st_i.shape, dtype=np.float64)
                for step_d in (-1.0, 1.0, -2.0, 2.0, -4.0, 4.0):
                    yp = np.clip(np.rint(ys_f + step_d * ny_s).astype(np.intp), 0, h - 1)
                    xp = np.clip(np.rint(xs_f + step_d * nx_s).astype(np.intp), 0, w - 1)
                    lp_p = eff_shutter * np.abs(vx_full[yp, xp] * nx_s + vy_full[yp, xp] * ny_s)
                    lp_p = np.where(np.isfinite(lp_p) & (abs(step_d) <= r_sm + 0.5), lp_p, 0.0)
                    max_lp_nb = np.maximum(max_lp_nb, lp_p)
                for sgn_d in (-1.0, 1.0):
                    yp = np.clip(np.rint(ys_f + sgn_d * r_sm * ny_s).astype(np.intp), 0, h - 1)
                    xp = np.clip(np.rint(xs_f + sgn_d * r_sm * nx_s).astype(np.intp), 0, w - 1)
                    lp_p = eff_shutter * np.abs(vx_full[yp, xp] * nx_s + vy_full[yp, xp] * ny_s)
                    lp_p = np.where(np.isfinite(lp_p), lp_p, 0.0)
                    max_lp_nb = np.maximum(max_lp_nb, lp_p)
                smot_nb = max_lp_nb / BOX_PSF_STD_DIVISOR
                swamp_hi_mult = math.sqrt(1.0 / (1.0 - _MOTION_MIN_OPTICAL_VAR_FRAC))
                f_opt_floor_nb = s_floor_sq / np.maximum(s_floor_sq + smot_nb * smot_nb, 1e-12)
                spill_swamp = (
                    (max_lp_nb >= _SUBPIXEL_MOTION_SMEAR_PX)
                    & (f_opt_floor_nb < _MOTION_MIN_OPTICAL_VAR_FRAC)
                    & (raw_s >= _HALF_POWER_RATIO * smot_nb)
                    & (raw_s <= swamp_hi_mult * smot_nb)
                )
                if np.any(spill_swamp):
                    sp_idx = st_i[spill_swamp]
                    passes_course[sp_idx] = False
                    swamped_c[sp_idx] = True

        # Populate output EdgeBlurMap arrays (raw_width_px populated only on valid or motion-swamped edges):
        raw_fin = np.isfinite(best_raw_sig) & (passes_course | swamped_c)
        if np.any(raw_fin):
            raw_width_map[cand_y[raw_fin], cand_x[raw_fin]] = np.clip(
                best_raw_sig[raw_fin], 0.0, max_width
            ).astype(np.float32)
            raw_conf_map[cand_y[raw_fin], cand_x[raw_fin]] = np.clip(
                best_raw_conf[raw_fin], 0.0, 1.0
            ).astype(np.float32)

        if np.any(swamped_c):
            motion_swamped_map[cand_y[swamped_c], cand_x[swamped_c]] = True

        if np.any(passes_course):
            yv = cand_y[passes_course]
            xv = cand_x[passes_course]
            edge_mask[yv, xv] = True
            width_map[yv, xv] = np.clip(best_opt_sig[passes_course], 0.0, max_width).astype(np.float32)
            conf_map[yv, xv] = np.clip(best_opt_conf[passes_course], 0.0, 1.0).astype(np.float32)
            selected_scale_map[yv, xv] = best_opt_s1[passes_course].astype(np.float32)
            a_hat_valid_list = best_opt_ahat[passes_course]
            _fine_yv = yv
            _fine_xv = xv
        else:
            _fine_yv = np.empty(0, dtype=np.int32)
            _fine_xv = np.empty(0, dtype=np.int32)

        # Record localization scale on candidate edges for outline exclusion width:
        no_sel = selected_scale_map[cand_y, cand_x] <= 0.0
        selected_scale_map[cand_y[no_sel], cand_x[no_sel]] = s_det_c[no_sel].astype(np.float32)
    else:
        _fine_yv = np.empty(0, dtype=np.int32)
        _fine_xv = np.empty(0, dtype=np.int32)


    # --------------------------------------------------------------------------
    # Change Log #63A: Coarse Half-Octave Pyramid Pass (L >= 3, s_eff >= 16.0 px)
    # --------------------------------------------------------------------------
    # L=0 (above) is 100% identical to ce5eec4. Coarse levels resolve wide blur
    # (20, 40, 75, 100, 200+ px) and boxpan smear (20..265+ px) without any cap.
    _dyn_bank: Optional[_DynamicScaleBank] = None
    if not sparse_mode and not tile_restricted and h >= 64 and w >= 64:
        coarse_entries = _build_scale_bank_for_shape(h, w)
        if coarse_entries:
            # Build 2x box-average pyramid levels 1..max_lv
            max_lv = max(e[0] for e in coarse_entries)
            pyr_y: Dict[int, np.ndarray] = {0: y_work}
            cur_y = y_work
            for lv in range(1, max_lv + 1):
                cur_y = _build_box_pyramid_down(cur_y)
                if cur_y.size == 0:
                    break
                pyr_y[lv] = cur_y

            # Compute coarse gradients (including s_idx=6 [8.0] & s_idx=8 [16.0] at L=3 for 3-tier DoG ownership)
            # Full scale list: 0..8 from _SCALES (1.0..16.0), 9.. from coarse_entries (22.6274..)
            all_scales: List[float] = list(_SCALES)
            all_levels: List[int] = [0] * len(_SCALES)
            c_grad_by_idx: Dict[int, Tuple[np.ndarray, np.ndarray, float, int]] = {}  # s_idx -> (gx, gy, c_d1, D)
            c_kern_by_idx: Dict[int, Tuple[np.ndarray, np.ndarray, int]] = {}  # s_idx -> (k0, k1, D)
            dyn_grads: Dict[float, Tuple[np.ndarray, np.ndarray, float, int]] = {}

            # L=2 (D=4): add s_idx=7 (11.3137 px) to bridge (7, 9) = (11.3137, 22.6274) [F1-Low-5 / F2-Med-1]
            if 2 in pyr_y and min(pyr_y[2].shape) >= 8:
                y2 = pyr_y[2]
                k0_4c, k1_4c, cd1_4c, _, rk_4c, _ = _calibrate_coarse_kernel(2, 1.0)
                if min(y2.shape) >= 8 and max(y2.shape) >= rk_4c + 4:
                    gx4c, gy4c = _compute_coarse_grad(y2, k0_4c, k1_4c, 4)
                    dyn_grads[4.0] = (gx4c, gy4c, cd1_4c, 4)
                k0_8c, k1_8c, cd1_8c, _, rk_8c, _ = _calibrate_coarse_kernel(2, 2.0)
                if min(y2.shape) >= 8 and max(y2.shape) >= rk_8c + 4:
                    gx8c, gy8c = _compute_coarse_grad(y2, k0_8c, k1_8c, 4)
                    dyn_grads[8.0] = (gx8c, gy8c, cd1_8c, 4)
                k0_11, k1_11, cd1_11, se_11, rk_11, _ = _calibrate_coarse_kernel(2, 2.0 * _SQRT2)
                if min(y2.shape) >= 8 and max(y2.shape) >= rk_11 + 4:
                    gx11, gy11 = _compute_coarse_grad(y2, k0_11, k1_11, 4)
                    c_grad_by_idx[7] = (gx11, gy11, cd1_11, 4)
                    c_kern_by_idx[7] = (k0_11, k1_11, 4)
                    dyn_grads[se_11] = (gx11, gy11, cd1_11, 4)
                k0_56, k1_56, cd1_56, _, rk_56, _ = _calibrate_coarse_kernel(2, _SQRT2)
                if min(y2.shape) >= 8 and max(y2.shape) >= rk_56 + 4:
                    gx56, gy56 = _compute_coarse_grad(y2, k0_56, k1_56, 4)
                    c_grad_by_idx[5] = (gx56, gy56, cd1_56, 4)
                    c_kern_by_idx[5] = (k0_56, k1_56, 4)

            if 3 in pyr_y and min(pyr_y[3].shape) >= 8:
                y3 = pyr_y[3]
                # s_idx=6 (8.0 px) at L=3 solely for dog(16,32) > dog(8,16) lower-tier gate on s_idx=8
                k0_8, k1_8, cd1_8, _, rk_8, _ = _calibrate_coarse_kernel(3, 1.0)
                if min(y3.shape) >= 8 and max(y3.shape) >= rk_8 + 4:
                    gx8, gy8 = _compute_coarse_grad(y3, k0_8, k1_8, 8)
                    c_grad_by_idx[6] = (gx8, gy8, cd1_8, 8)
                    c_kern_by_idx[6] = (k0_8, k1_8, 8)
                # s_idx=8 (16.0 px) at L=3
                k0_16, k1_16, cd1_16, se_16, rk_16, _ = _calibrate_coarse_kernel(3, 2.0)
                if min(y3.shape) >= 8 and max(y3.shape) >= rk_16 + 4:
                    gx16, gy16 = _compute_coarse_grad(y3, k0_16, k1_16, 8)
                    c_grad_by_idx[8] = (gx16, gy16, cd1_16, 8)
                    c_kern_by_idx[8] = (k0_16, k1_16, 8)
                    dyn_grads[float(_SCALES[8])] = (gx16, gy16, cd1_16, 8)

            for off_i, (lv, d, se, k0, k1, cd1, rk) in enumerate(coarse_entries):
                if lv not in pyr_y:
                    break
                yl = pyr_y[lv]
                if min(yl.shape) < 8 or max(yl.shape) < rk + 4:
                    break
                s_idx = len(_SCALES) + off_i
                all_scales.append(se)
                all_levels.append(lv)
                gxl, gyl = _compute_coarse_grad(yl, k0, k1, d)
                c_grad_by_idx[s_idx] = (gxl, gyl, cd1, d)
                c_kern_by_idx[s_idx] = (k0, k1, d)
                dyn_grads[se] = (gxl, gyl, cd1, d)

            if 3 in pyr_y and 6 in c_grad_by_idx:
                dyn_grads.setdefault(8.0, c_grad_by_idx[6])

            n_all_scales = len(all_scales)
            _dyn_bank = _DynamicScaleBank(
                scales=tuple(all_scales),
                grads=dyn_grads,
                levels=tuple(all_levels),
                height=h,
                width=w,
            )

            # Coarse octave pairs starting at (7, 9) = (11.3137, 22.6274) when available [F1-Low-5 / F2-Med-1]
            coarse_pairs: List[Tuple[int, int]] = []
            for i1_c in range(7, n_all_scales - 2):
                i2_c = i1_c + 2
                if i1_c in c_grad_by_idx and i2_c in c_grad_by_idx:
                    coarse_pairs.append((i1_c, i2_c))

            if coarse_pairs:
                # Snapshot L=0 fine state for overwrite guard & sharp-ghost suppression
                fine_width_snap = width_map.copy()
                fine_em_snap = edge_mask.copy()
                fine_nx_snap = normal_x_map.copy()
                fine_ny_snap = normal_y_map.copy()
                fine_ahat_snap = np.zeros((h, w), dtype=np.float32)
                if _fine_yv.size > 0 and a_hat_valid_list.size == _fine_yv.size:
                    fine_ahat_snap[_fine_yv, _fine_xv] = a_hat_valid_list.astype(np.float32)
                # Noise floor helper at coarse pixel coordinates (full-res y, x)
                def _noise_at_full(yf_in: np.ndarray, xf_in: np.ndarray) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
                    if sig_n_scalar is not None:
                        return (
                            np.full(yf_in.shape, sig_n_scalar, dtype=np.float64),
                            np.full(yf_in.shape, sig_n_eff_scalar, dtype=np.float64),
                            np.ones(yf_in.shape, dtype=bool),
                        )
                    assert sig_n_map is not None and sig_n_eff_map is not None and noise_finite is not None
                    yi_n = np.clip(np.rint(yf_in).astype(np.intp), 0, h - 1)
                    xi_n = np.clip(np.rint(xf_in).astype(np.intp), 0, w - 1)
                    return (
                        sig_n_map[yi_n, xi_n].astype(np.float64),
                        sig_n_eff_map[yi_n, xi_n].astype(np.float64),
                        noise_finite[yi_n, xi_n],
                    )

                # Per-scale coarse candidate detection using exact DoG ownership + NMS + parabolic crest
                # Precompute mag for each coarse scale
                c_mag_by_idx: Dict[int, np.ndarray] = {}
                for s_k, (gx_k, gy_k, _, _) in sorted(c_grad_by_idx.items()):
                    c_mag_by_idx[s_k] = np.hypot(gx_k, gy_k).astype(np.float32)

                coarse_cand_y: List[np.ndarray] = []
                coarse_cand_x: List[np.ndarray] = []
                coarse_cand_nx: List[np.ndarray] = []
                coarse_cand_ny: List[np.ndarray] = []
                coarse_cand_w: List[np.ndarray] = []
                coarse_cand_rw: List[np.ndarray] = []
                coarse_cand_c: List[np.ndarray] = []
                coarse_cand_rc: List[np.ndarray] = []
                coarse_cand_sens: List[np.ndarray] = []
                coarse_cand_s1: List[np.ndarray] = []
                coarse_cand_ah: List[np.ndarray] = []
                coarse_cand_sw: List[np.ndarray] = []
                coarse_cand_ms: List[np.ndarray] = []

                sqrt_2pi_c = math.sqrt(2.0 * math.pi)
                inv_2sqrt2_c = 1.0 / (2.0 * _SQRT2)
                s_floor_sq_c = float(BLUR_WIDTH_MIN_SIGMA_PX * BLUR_WIDTH_MIN_SIGMA_PX)
                sharp_guard_w = float(_SCALES[4] * _SQRT2)  # 4.0 * sqrt(2) = 5.6569 px [F3-Crit-3]
                ghost_pol_min = 0.5  # cos(60 deg) [F3-Crit-3]
                ghost_ah_min = 1.0 / _SQRT2  # -3 dB [F3-Crit-3]
                n_cp = len(coarse_pairs)

                for cp_pos, (i1_c, i2_c) in enumerate(coarse_pairs):
                    gx1, gy1, c1, d1 = c_grad_by_idx[i1_c]
                    gx2, gy2, c2, d2 = c_grad_by_idx[i2_c]
                    k0_1c, k1_1c, d1_k = c_kern_by_idx[i1_c]
                    k0_2c, k1_2c, d2_k = c_kern_by_idx[i2_c]
                    m1 = c_mag_by_idx[i1_c]
                    s1_val = float(all_scales[i1_c])
                    s2_val = float(all_scales[i2_c])
                    s1_sq = s1_val * s1_val
                    s2_sq = s2_val * s2_val
                    is_top_cp = (cp_pos == n_cp - 1)
                    gh1, gw1 = gx1.shape

                    # Pre-filter candidate pixels on level grid using Rayleigh noise gate
                    if sig_n_scalar is not None:
                        m_gate = float(_RAYLEIGH_Z_GATE * math.sqrt(c1) * sig_n_eff_scalar)
                        pre_c = m1 >= np.float32(m_gate)
                    else:
                        yi_g = np.clip((np.arange(gh1) * d1 + d1 // 2), 0, h - 1)
                        xi_g = np.clip((np.arange(gw1) * d1 + d1 // 2), 0, w - 1)
                        assert sig_n_eff_map is not None
                        pre_c = m1 >= (_RAYLEIGH_Z_GATE * math.sqrt(c1) * sig_n_eff_map[np.ix_(yi_g, xi_g)])
                    if not np.any(pre_c):
                        continue

                    ys_l, xs_l = np.nonzero(pre_c)
                    # Directional NMS on level grid
                    m0_l = m1[ys_l, xs_l]
                    inv_m_l = 1.0 / np.maximum(m0_l, np.float32(1e-12))
                    nx_l = gx1[ys_l, xs_l] * inv_m_l
                    ny_l = gy1[ys_l, xs_l] * inv_m_l
                    yf_l = ys_l.astype(np.float64)
                    xf_l = xs_l.astype(np.float64)
                    m0_f64 = m0_l.astype(np.float64)
                    mp_l = _bilinear_at_pts(m1, yf_l + ny_l, xf_l + nx_l)
                    mm_l = _bilinear_at_pts(m1, yf_l - ny_l, xf_l - nx_l)
                    tol_cr = 1e-6 * np.maximum(m0_f64, 1e-12)
                    is_cr = (m0_f64 > mm_l + tol_cr) & (m0_f64 + tol_cr >= mp_l)
                    if not np.any(is_cr):
                        continue

                    ys_l = ys_l[is_cr]
                    xs_l = xs_l[is_cr]
                    nx_l = nx_l[is_cr].astype(np.float64)
                    ny_l = ny_l[is_cr].astype(np.float64)
                    m0_l = m0_l[is_cr].astype(np.float64)
                    yf_l = ys_l.astype(np.float64)
                    xf_l = xs_l.astype(np.float64)

                    # Parabolic sub-pixel crest offset in level coordinates
                    gp_l = _bilinear_at_pts(gx1, yf_l + ny_l, xf_l + nx_l) * nx_l + _bilinear_at_pts(gy1, yf_l + ny_l, xf_l + nx_l) * ny_l
                    gm_l = _bilinear_at_pts(gx1, yf_l - ny_l, xf_l - nx_l) * nx_l + _bilinear_at_pts(gy1, yf_l - ny_l, xf_l - nx_l) * ny_l
                    den_l = gm_l - 2.0 * m0_l + gp_l
                    vp_l = (den_l < -1e-12) & (m0_l > 0.0)
                    du_l = np.where(vp_l, np.clip(0.5 * (gm_l - gp_l) / np.where(vp_l, den_l, -1.0), -0.5, 0.5), 0.0)

                    # Full-res coordinates of crest centers (box-downsample cell center offset = (d1-1)/2)
                    off_d1 = 0.5 * float(d1 - 1)
                    yf_full = (yf_l + du_l * ny_l) * float(d1) + off_d1
                    xf_full = (xf_l + du_l * nx_l) * float(d1) + off_d1
                    in_img = (yf_full >= 0.0) & (yf_full <= float(h - 1)) & (xf_full >= 0.0) & (xf_full <= float(w - 1))
                    if not np.any(in_img):
                        continue

                    yf_full = yf_full[in_img]
                    xf_full = xf_full[in_img]
                    nx_l = nx_l[in_img]
                    ny_l = ny_l[in_img]
                    m0_l = m0_l[in_img]
                    sn_c, sne_c, nok_c = _noise_at_full(yf_full, xf_full)

                    # Sample gx2, gy2 at full-res crest (scaled to level d2)
                    off_d2 = 0.5 * float(d2 - 1)
                    y2_c = (yf_full - off_d2) / float(d2)
                    x2_c = (xf_full - off_d2) / float(d2)
                    g2x = _bilinear_at_pts(gx2, y2_c, x2_c)
                    g2y = _bilinear_at_pts(gy2, y2_c, x2_c)
                    g1x = m0_l * nx_l
                    g1y = m0_l * ny_l
                    g1n = g1x * nx_l + g1y * ny_l
                    g2n = g2x * nx_l + g2y * ny_l
                    m2_c = np.hypot(g2x, g2y)

                    # DoG response for this pair (exact discrete impulse difference variance [F1-Med-3])
                    cdiff = _calibrate_coarse_diff_var_gain(
                        s1_val, s2_val, c1, c2, k0_1c, k1_1c, d1_k, k0_2c, k1_2c, d2_k
                    )
                    d_raw = np.hypot(g1x - g2x, g1y - g2y)
                    d_gate_c = _RAYLEIGH_Z_GATE * math.sqrt(cdiff) * sne_c
                    no_cancel = (m2_c >= 0.5 * m0_l) & (g2n >= 0.0)
                    d_clean = np.sqrt(np.maximum(d_raw * d_raw - 2.0 * cdiff * sn_c * sn_c, 0.0))
                    dog_here = np.where((d_raw >= d_gate_c) & no_cancel, s1_val * d_clean, 0.0)

                    # Lower-octave DoG check only (s1*DoG is monotonically increasing in s1 for a Gaussian step,
                    # so dog_here > dog_lo is true for genuine wide blurs while dog_here >= dog_hi falsely
                    # killed intermediate octaves 20/40 px).
                    own_ok = dog_here > 0.0
                    if (i1_c - 2) in c_grad_by_idx and i1_c in c_grad_by_idx:
                        gxl_o, gyl_o, c_lo, d_lo = c_grad_by_idx[i1_c - 2]
                        k0_lo, k1_lo, d_lo_k = c_kern_by_idx[i1_c - 2]
                        off_lo = 0.5 * float(d_lo - 1)
                        gx_lo = _bilinear_at_pts(gxl_o, (yf_full - off_lo) / float(d_lo), (xf_full - off_lo) / float(d_lo))
                        gy_lo = _bilinear_at_pts(gyl_o, (yf_full - off_lo) / float(d_lo), (xf_full - off_lo) / float(d_lo))
                        s_lo = float(all_scales[i1_c - 2])
                        cdiff_lo = _calibrate_coarse_diff_var_gain(
                            s_lo, s1_val, c_lo, c1, k0_lo, k1_lo, d_lo_k, k0_1c, k1_1c, d1_k
                        )
                        d_lo_c = np.sqrt(np.maximum((gx_lo - g1x) ** 2 + (gy_lo - g1y) ** 2 - 2.0 * cdiff_lo * sn_c * sn_c, 0.0))
                        dog_lo = s_lo * d_lo_c
                        own_ok &= (dog_here > dog_lo)

                    if not np.any(own_ok):
                        continue

                    # Zhuo-Sim noise-debiased gradient-energy ratio using normal-projected g1n & g2n [F1-Low-6]
                    e1_c = g1n * g1n - c1 * sn_c * sn_c
                    e2_c = g2n * g2n - c2 * sn_c * sn_c
                    snr1_c = np.sqrt(np.maximum(e1_c, 0.0)) / np.maximum(math.sqrt(c1) * sne_c, 1e-12)
                    snr2_c = np.sqrt(np.maximum(e2_c, 0.0)) / np.maximum(math.sqrt(c2) * sne_c, 1e-12)
                    r2_c = np.where((e2_c > 1e-12) & (e1_c > e2_c), e1_c / np.maximum(e2_c, 1e-12), 1.0)
                    r2_max_c = (1.0 + _FOCUS_CHANGE_THRESHOLD) * (s2_sq / s1_sq)
                    ok_pair = (
                        own_ok
                        & nok_c
                        & (snr1_c >= _RAYLEIGH_Z_GATE)
                        & (snr2_c >= _RAYLEIGH_Z_GATE)
                        & (e2_c > 1e-12)
                        & (e1_c > e2_c)
                        & (r2_c <= r2_max_c)
                        & (r2_c >= _OCTAVE_MIN_R2)
                    )
                    if not np.any(ok_pair):
                        continue

                    sig_raw_c = np.sqrt(np.maximum((s2_sq - r2_c * s1_sq) / np.maximum(r2_c - 1.0, 1e-12), 0.0))
                    # Exact half-octave handoff: bridge pair i1_c==7 starts at s1; others span [s1/sqrt(2), 1.5*s1]
                    sig_lo_c = s1_val if i1_c == 7 else (s1_val / _SQRT2)
                    cond_ok = ok_pair & (sig_raw_c >= sig_lo_c) & (True if is_top_cp else (sig_raw_c <= 1.5 * s1_val))
                    cond_ok &= (sig_raw_c <= max_width)
                    if not np.any(cond_ok):
                        continue

                    # Step-contrast gate (grainSpan * sig_n_eff, 8.0)
                    ahat_c = sqrt_2pi_c * np.sqrt(sig_raw_c * sig_raw_c + s2_sq) * np.sqrt(np.maximum(e2_c, 0.0))
                    a_min_cc = np.maximum(_REGION_GRAIN_SPAN * sne_c, _MIN_STEP_CONTRAST_10BIT)
                    cond_ok &= (ahat_c >= a_min_cc)
                    if not np.any(cond_ok):
                        continue

                    # Smooth gradient course-termination gate at +-2*sqrt(2)*s1 (or max(s1, sig_raw_c) on top pair) [F2-High-1]
                    idx_cc = np.nonzero(cond_ok)[0]
                    yf_cc, xf_cc = yf_full[idx_cc], xf_full[idx_cc]
                    nx_cc, ny_cc = nx_l[idx_cc], ny_l[idx_cc]
                    u_pr = _GRADIENT_COURSE_PROBE_MULT * (
                        np.maximum(s1_val, sig_raw_c[idx_cc]) if is_top_cp else s1_val
                    )
                    xp_cc, yp_cc = xf_cc + u_pr * nx_cc, yf_cc + u_pr * ny_cc
                    xm_cc, ym_cc = xf_cc - u_pr * nx_cc, yf_cc - u_pr * ny_cc
                    in_p_c = (xp_cc >= 0.0) & (xp_cc <= float(w - 1)) & (yp_cc >= 0.0) & (yp_cc <= float(h - 1))
                    in_m_c = (xm_cc >= 0.0) & (xm_cc <= float(w - 1)) & (ym_cc >= 0.0) & (ym_cc <= float(h - 1))
                    both_c = in_p_c & in_m_c
                    gp_cc = (
                        _bilinear_at_pts(gx1, (yp_cc - off_d1) / float(d1), (xp_cc - off_d1) / float(d1)) * nx_cc
                        + _bilinear_at_pts(gy1, (yp_cc - off_d1) / float(d1), (xp_cc - off_d1) / float(d1)) * ny_cc
                    )
                    gm_cc = (
                        _bilinear_at_pts(gx1, (ym_cc - off_d1) / float(d1), (xm_cc - off_d1) / float(d1)) * nx_cc
                        + _bilinear_at_pts(gy1, (ym_cc - off_d1) / float(d1), (xm_cc - off_d1) / float(d1)) * ny_cc
                    )
                    outer_gc = np.where(both_c, 0.5 * (gp_cc + gm_cc), np.inf)
                    outer_rc = outer_gc / np.maximum(m0_l[idx_cc], 1e-12)
                    pass_cc = both_c & (outer_rc <= _GRADIENT_COURSE_MAX_OUTER_RATIO)
                    if not np.any(pass_cc):
                        continue

                    idx_fin = idx_cc[pass_cc]
                    raw_sig_fin = sig_raw_c[idx_fin]
                    ssq_fin = np.maximum(raw_sig_fin * raw_sig_fin, 0.25)
                    sens_fin = (ssq_fin * (s2_sq - s1_sq)) / ((ssq_fin + s1_sq) * (ssq_fin + s2_sq))
                    snr_min_f = np.minimum(snr1_c[idx_fin], snr2_c[idx_fin])
                    c_snr_f = snr_min_f / (snr_min_f + _RAYLEIGH_Z_GATE)
                    d_r_rel = np.hypot(1.0 / np.maximum(snr1_c[idx_fin], 1e-12), 1.0 / np.maximum(snr2_c[idx_fin], 1e-12))
                    raw_conf_fin = np.clip(c_snr_f * (1.0 / (1.0 + d_r_rel / np.maximum(sens_fin, 1e-12))), 0.0, 1.0)

                    # Default optical estimate == raw estimate (overridden below when motion_xy is present)
                    opt_sig_fin = raw_sig_fin.copy()
                    opt_conf_fin = raw_conf_fin.copy()
                    swamped_fin = np.zeros(idx_fin.shape, dtype=bool)
                    msig_fin = np.zeros(idx_fin.shape, dtype=np.float64)
                    ah_fin = ahat_c[idx_fin].copy()

                    # [F1-Crit-1] Full Gauss*Box motion deconvolution in coarse pass (s_idx >= 7)
                    yf_fin = yf_full[idx_fin]
                    xf_fin = xf_full[idx_fin]
                    nx_fin = nx_l[idx_fin]
                    ny_fin = ny_l[idx_fin]
                    if has_motion:
                        assert vx_full is not None and vy_full is not None
                        yi_m = np.clip(np.rint(yf_fin).astype(np.intp), 0, h - 1)
                        xi_m = np.clip(np.rint(xf_fin).astype(np.intp), 0, w - 1)
                        vx_m = vx_full[yi_m, xi_m].astype(np.float64)
                        vy_m = vy_full[yi_m, xi_m].astype(np.float64)
                        lp_m = eff_shutter * np.abs(vx_m * nx_fin + vy_m * ny_fin)
                        m_trust_f = (
                            np.isfinite(lp_m)
                            & (lp_m >= _SUBPIXEL_MOTION_SMEAR_PX)
                        )
                        if motion_valid is not None:
                            m_trust_f &= motion_valid[yi_m, xi_m]
                        if np.any(m_trust_f):
                            mi = np.nonzero(m_trust_f)[0]
                            l_m = lp_m[mi]
                            smot_m = l_m / BOX_PSF_STD_DIVISOR
                            msig_fin[mi] = smot_m
                            r_obs_m = np.sqrt(np.maximum(r2_c[idx_fin[mi]], 1e-12))
                            z1_0 = l_m * inv_2sqrt2_c / s1_val
                            z2_0 = l_m * inv_2sqrt2_c / s2_val
                            r_zero = _erf_vec(z1_0) / np.maximum(_erf_vec(z2_0), 1e-12)
                            f_opt_floor_m = s_floor_sq_c / np.maximum(s_floor_sq_c + smot_m * smot_m, 1e-12)
                            can_hide_m = f_opt_floor_m < _MOTION_MIN_OPTICAL_VAR_FRAC

                            ge_zero = r_obs_m >= r_zero
                            swamp_z = ge_zero & can_hide_m
                            if np.any(swamp_z):
                                sz_i = mi[swamp_z]
                                swamped_fin[sz_i] = True
                                opt_sig_fin[sz_i] = np.nan
                                opt_conf_fin[sz_i] = 0.0

                            sharp_z = ge_zero & (~can_hide_m)
                            if np.any(sharp_z):
                                sh_i = mi[sharp_z]
                                l_sh = l_m[sharp_z]
                                f_sh = f_opt_floor_m[sharp_z]
                                sens_sh = _erf_ratio_sens_vec(
                                    np.full(sh_i.shape, s_floor_sq_c, dtype=np.float64), l_sh, s1_sq, s2_sq
                                )
                                eps_sh = d_r_rel[sh_i] / np.maximum(sens_sh, 1e-12)
                                z2_sh = z2_0[sharp_z]
                                ah_fin[sh_i] = (l_sh / np.maximum(_erf_vec(z2_sh), 1e-12)) * np.sqrt(np.maximum(e2_c[idx_fin[sh_i]], 0.0))
                                opt_sig_fin[sh_i] = 0.0
                                opt_conf_fin[sh_i] = np.clip(c_snr_f[sh_i] * f_sh * (1.0 / (1.0 + eps_sh)), 0.0, 1.0)

                            inv_s = ~ge_zero
                            if np.any(inv_s):
                                iv_i = mi[inv_s]
                                l_iv = l_m[inv_s]
                                smot_iv = smot_m[inv_s]
                                r_iv = r_obs_m[inv_s]
                                hi_phys_c = max(8.0 * s2_val, 4.0 * float(np.nanmax(l_m)), float(max(h, w)))
                                hi_b_c = min(float(max_width), hi_phys_c) if math.isfinite(max_width) else hi_phys_c
                                sig_iv, _ = _invert_erf_ratio_vec(r_iv, l_iv, s1_val, s2_val, hi_b_c)
                                ssq_iv = np.maximum(sig_iv * sig_iv, s_floor_sq_c)
                                f_opt_iv = ssq_iv / np.maximum(ssq_iv + smot_iv * smot_iv, 1e-12)
                                sens_iv = _erf_ratio_sens_vec(ssq_iv, l_iv, s1_sq, s2_sq)
                                eps_iv = d_r_rel[iv_i] / np.maximum(sens_iv, 1e-12)
                                sw_iv = (f_opt_iv < _MOTION_MIN_OPTICAL_VAR_FRAC) | (eps_iv > _MOTION_MAX_REL_UNCERTAINTY)
                                if np.any(sw_iv):
                                    sww = iv_i[sw_iv]
                                    swamped_fin[sww] = True
                                    opt_sig_fin[sww] = np.nan
                                    opt_conf_fin[sww] = 0.0
                                ok_iv = ~sw_iv
                                if np.any(ok_iv):
                                    okw = iv_i[ok_iv]
                                    sig_v = sig_iv[ok_iv]
                                    l_v = l_iv[ok_iv]
                                    z2_v = l_v * inv_2sqrt2_c / np.sqrt(sig_v * sig_v + s2_sq)
                                    ah_fin[okw] = (l_v / np.maximum(_erf_vec(z2_v), 1e-12)) * np.sqrt(np.maximum(e2_c[idx_fin[okw]], 0.0))
                                    opt_sig_fin[okw] = sig_v
                                    opt_conf_fin[okw] = np.clip(
                                        c_snr_f[okw] * f_opt_iv[ok_iv] * (1.0 / (1.0 + eps_iv[ok_iv])), 0.0, 1.0
                                    )

                    # Sharp-ghost suppression along normal u_chk in [-d1, +d1]:
                    # Skip coarse crests that are duplicate halos around sharp L=0 edges (<= 4.0*sqrt(2) px). [F3-Crit-3]
                    u_chk = np.arange(-d1, d1 + 1, dtype=np.float64)
                    uy = np.clip(np.rint(yf_fin[:, None] + ny_fin[:, None] * u_chk[None, :]).astype(np.int32), 0, h - 1)
                    ux = np.clip(np.rint(xf_fin[:, None] + nx_fin[:, None] * u_chk[None, :]).astype(np.int32), 0, w - 1)
                    pol_dot = fine_nx_snap[uy, ux] * nx_fin[:, None] + fine_ny_snap[uy, ux] * ny_fin[:, None]
                    is_ghost = np.any(
                        fine_em_snap[uy, ux]
                        & np.isfinite(fine_width_snap[uy, ux])
                        & (fine_width_snap[uy, ux] <= sharp_guard_w)
                        & (pol_dot >= ghost_pol_min)
                        & (fine_ahat_snap[uy, ux] >= (ghost_ah_min * ah_fin[:, None])),
                        axis=1,
                    )
                    keep_ng = ~is_ghost
                    if not np.any(keep_ng):
                        continue
                    yf_fin = yf_fin[keep_ng]
                    xf_fin = xf_fin[keep_ng]
                    nx_fin = nx_fin[keep_ng]
                    ny_fin = ny_fin[keep_ng]
                    opt_sig_fin = opt_sig_fin[keep_ng]
                    raw_sig_fin = raw_sig_fin[keep_ng]
                    opt_conf_fin = opt_conf_fin[keep_ng]
                    raw_conf_fin = raw_conf_fin[keep_ng]
                    sens_fin = sens_fin[keep_ng]
                    swamped_fin = swamped_fin[keep_ng]
                    msig_fin = msig_fin[keep_ng]
                    ah_fin = ah_fin[keep_ng]

                    # Expand each surviving coarse crest along its unit tangent (tx=-ny, ty=nx)
                    # over a contiguous d1-pixel segment so side_integral_bank cnt_3x3 >= 2 passes.
                    taus = np.arange(d1, dtype=np.float64) - 0.5 * float(d1 - 1)
                    n_tau = int(taus.size)
                    tx_fin = -ny_fin
                    ty_fin = nx_fin
                    fys = np.clip(np.floor(yf_fin[:, None] + ty_fin[:, None] * taus[None, :] + 0.5).astype(np.int32), 0, h - 1).ravel()
                    fxs = np.clip(np.floor(xf_fin[:, None] + tx_fin[:, None] * taus[None, :] + 0.5).astype(np.int32), 0, w - 1).ravel()
                    seg_ok = np.ones(fys.shape, dtype=bool)
                    if active_tile_px_mask is not None:
                        seg_ok &= active_tile_px_mask[fys, fxs]
                    if has_bad_luma:
                        seg_ok &= luma_finite[fys, fxs]
                    if not np.any(seg_ok):
                        continue
                    rep_nx = np.repeat(nx_fin.astype(np.float32), n_tau)[seg_ok]
                    rep_ny = np.repeat(ny_fin.astype(np.float32), n_tau)[seg_ok]
                    rep_w = np.repeat(opt_sig_fin.astype(np.float32), n_tau)[seg_ok]
                    rep_rw = np.repeat(raw_sig_fin.astype(np.float32), n_tau)[seg_ok]
                    rep_c = np.repeat(opt_conf_fin.astype(np.float32), n_tau)[seg_ok]
                    rep_rc = np.repeat(raw_conf_fin.astype(np.float32), n_tau)[seg_ok]
                    rep_sens = np.repeat(sens_fin.astype(np.float32), n_tau)[seg_ok]
                    rep_s1 = np.full(rep_w.shape, s1_val, dtype=np.float32)
                    rep_ah = np.repeat(ah_fin.astype(np.float64), n_tau)[seg_ok]
                    rep_sw = np.repeat(swamped_fin, n_tau)[seg_ok]
                    rep_ms = np.repeat(msig_fin.astype(np.float32), n_tau)[seg_ok]
                    coarse_cand_y.append(fys[seg_ok])
                    coarse_cand_x.append(fxs[seg_ok])
                    coarse_cand_nx.append(rep_nx)
                    coarse_cand_ny.append(rep_ny)
                    coarse_cand_w.append(rep_w)
                    coarse_cand_rw.append(rep_rw)
                    coarse_cand_c.append(rep_c)
                    coarse_cand_rc.append(rep_rc)
                    coarse_cand_sens.append(rep_sens)
                    coarse_cand_s1.append(rep_s1)
                    coarse_cand_ah.append(rep_ah)
                    coarse_cand_sw.append(rep_sw)
                    coarse_cand_ms.append(rep_ms)

                if coarse_cand_y:
                    cy_all = np.concatenate(coarse_cand_y)
                    cx_all = np.concatenate(coarse_cand_x)
                    cnx_all = np.concatenate(coarse_cand_nx)
                    cny_all = np.concatenate(coarse_cand_ny)
                    cw_all = np.concatenate(coarse_cand_w)
                    crw_all = np.concatenate(coarse_cand_rw)
                    cc_all = np.concatenate(coarse_cand_c)
                    crc_all = np.concatenate(coarse_cand_rc)
                    csens_all = np.concatenate(coarse_cand_sens)
                    cs1_all = np.concatenate(coarse_cand_s1)
                    cah_all = np.concatenate(coarse_cand_ah)
                    csw_all = np.concatenate(coarse_cand_sw)
                    cms_all = np.concatenate(coarse_cand_ms)

                    # Protect sharp fine edges (L=0 <= 4.0*sqrt(2) px); overwrite empty or wide pixels [F3-Crit-3]
                    existing_w = fine_width_snap[cy_all, cx_all]
                    can_write = (~np.isfinite(existing_w)) | (existing_w > sharp_guard_w)
                    if np.any(can_write):
                        cy_w = cy_all[can_write]
                        cx_w = cx_all[can_write]
                        # Keep highest matched-octave Fisher-weighted confidence per pixel (ties favor non-swamped)
                        sort_key = csens_all[can_write] * crc_all[can_write] + np.where(csw_all[can_write], 0.0, 1e-6)
                        order_c = np.argsort(sort_key, kind="stable")
                        cy_w = cy_w[order_c]
                        cx_w = cx_w[order_c]
                        cw_w = cw_all[can_write][order_c]
                        crw_w = crw_all[can_write][order_c]
                        cc_w = cc_all[can_write][order_c]
                        crc_w = crc_all[can_write][order_c]
                        csw_w = csw_all[can_write][order_c]
                        cms_w = cms_all[can_write][order_c]
                        cnx_w = cnx_all[can_write][order_c]
                        cny_w = cny_all[can_write][order_c]
                        cs1_w = cs1_all[can_write][order_c]
                        cah_w = cah_all[can_write][order_c]

                        candidate_edge_mask[cy_w, cx_w] = True
                        normal_x_map[cy_w, cx_w] = cnx_w
                        normal_y_map[cy_w, cx_w] = cny_w
                        normal_angle_map[cy_w, cx_w] = np.arctan2(cny_w, cnx_w).astype(np.float32)
                        raw_width_map[cy_w, cx_w] = crw_w
                        raw_conf_map[cy_w, cx_w] = crc_w
                        selected_scale_map[cy_w, cx_w] = cs1_w
                        motion_sig_map[cy_w, cx_w] = np.where(cms_w > 0.0, cms_w, motion_sig_map[cy_w, cx_w])
                        motion_swamped_map[cy_w, cx_w] = csw_w
                        edge_mask[cy_w, cx_w] = ~csw_w
                        width_map[cy_w, cx_w] = np.where(csw_w, np.nan, cw_w)
                        conf_map[cy_w, cx_w] = np.where(csw_w, 0.0, cc_w)
                        if np.any(~csw_w):
                            a_hat_valid_list = (
                                np.concatenate([a_hat_valid_list, cah_w[~csw_w]])
                                if a_hat_valid_list.size > 0
                                else cah_w[~csw_w]
                            )
                del fine_width_snap, fine_em_snap, fine_nx_snap, fine_ny_snap, fine_ahat_snap

    # Strict hard invariant on non-finite luma pixels: NEVER valid or finite width:
    if has_bad_luma:
        edge_mask[~luma_finite] = False
        width_map[~luma_finite] = np.nan
        conf_map[~luma_finite] = 0.0

    # --------------------------------------------------------------------------
    # Stage 5: Frame-Relative Optical Width (`frame_sharpest_width_px`, `relative_width`, `excess_width_px`)
    # --------------------------------------------------------------------------
    conf_edge_mask = edge_mask & (conf_map >= min_conf) & np.isfinite(width_map)
    if np.any(conf_edge_mask):
        frame_sharpest_width_px = _weighted_quantile(
            width_map[conf_edge_mask], conf_map[conf_edge_mask], 0.10
        )
    else:
        frame_sharpest_width_px = float("nan")

    if math.isfinite(frame_sharpest_width_px) and np.any(edge_mask):
        denom_rel = max(frame_sharpest_width_px, _NYQUIST_HALF_PX)
        w_e = width_map[edge_mask]
        rel_width_map[edge_mask] = (w_e / denom_rel).astype(np.float32)
        exc_width_map[edge_mask] = np.sqrt(
            np.maximum(w_e * w_e - frame_sharpest_width_px * frame_sharpest_width_px, 0.0)
        ).astype(np.float32)

    edges = EdgeBlurMap(
        edge_mask=edge_mask,
        candidate_edge_mask=candidate_edge_mask,
        normal_x=normal_x_map,
        normal_y=normal_y_map,
        normal_angle_rad=normal_angle_map,
        width_px=width_map,
        relative_width=rel_width_map,
        excess_width_px=exc_width_map,
        confidence=conf_map,
        raw_width_px=raw_width_map,
        motion_sigma_perp_px=motion_sig_map,
        motion_swamped_mask=motion_swamped_map,
        raw_confidence_px=raw_conf_map,
    )

    # --------------------------------------------------------------------------
    # Stage 6: Areas — Inner Edges ONLY, Piece Summaries, Structure-Respecting Spread
    # --------------------------------------------------------------------------
    piece_stats: Dict[int, PieceBlurSummary] = {}
    excluded_outline_total = 0

    if pl_arr is not None:
        # Identify 8-connected label boundary pixels cleanly for any integer dtype:
        bnd = np.zeros((h, w), dtype=bool)
        if h > 1:
            dv = pl_arr[:-1, :] != pl_arr[1:, :]
            bnd[:-1, :] |= dv
            bnd[1:, :] |= dv
        if w > 1:
            dh = pl_arr[:, :-1] != pl_arr[:, 1:]
            bnd[:, :-1] |= dh
            bnd[:, 1:] |= dh
        if h > 1 and w > 1:
            dd1 = pl_arr[:-1, :-1] != pl_arr[1:, 1:]
            bnd[:-1, :-1] |= dd1
            bnd[1:, 1:] |= dd1
            dd2 = pl_arr[:-1, 1:] != pl_arr[1:, :-1]
            bnd[:-1, 1:] |= dd2
            bnd[1:, :-1] |= dd2

        if np.any(bnd):
            dist_to_bnd = cv2.distanceTransform((~bnd).astype(np.uint8), cv2.DIST_L2, 5)
            if outline_excl_override is not None:
                is_outline = dist_to_bnd <= float(outline_excl_override)
            else:
                # Derived from edge scale: >= 3 px for sharp/medium edges, up to 6 px for wide blurred outlines:
                excl_rad = np.clip(np.ceil(1.5 * selected_scale_map), 3.0, 6.0)
                is_outline = dist_to_bnd <= excl_rad
        else:
            is_outline = np.zeros((h, w), dtype=bool)

        inner_candidate_mask = candidate_edge_mask & (~is_outline)
        excluded_outline_mask = candidate_edge_mask & is_outline
        inner_edge_mask = conf_edge_mask & (~is_outline)
        excluded_outline_total = int(np.count_nonzero(excluded_outline_mask))

        # Fast O(H*W) per-piece aggregation via sorted bucket indexing:
        unique_pids, inv_idx = np.unique(pl_arr, return_inverse=True)
        n_pieces = unique_pids.size
        inv_2d = inv_idx.reshape(h, w)

        excl_counts = np.bincount(inv_2d[excluded_outline_mask], minlength=n_pieces)
        swamp_counts = np.bincount(inv_2d[motion_swamped_map & inner_candidate_mask], minlength=n_pieces)

        ie_y, ie_x = np.nonzero(inner_edge_mask)
        ie_pidx = inv_2d[ie_y, ie_x]
        ie_w = width_map[ie_y, ie_x]
        ie_c = conf_map[ie_y, ie_x]

        # Group inner edges by piece index using stable mergesort:
        if ie_pidx.size > 0:
            order_p = np.argsort(ie_pidx, kind="mergesort")
            ie_pidx_s = ie_pidx[order_p]
            ie_w_s = ie_w[order_p]
            ie_c_s = ie_c[order_p]
            starts = np.searchsorted(ie_pidx_s, np.arange(n_pieces), side="left")
            ends = np.searchsorted(ie_pidx_s, np.arange(n_pieces), side="right")
        else:
            ie_w_s = np.empty(0, dtype=np.float32)
            ie_c_s = np.empty(0, dtype=np.float32)
            starts = np.zeros(n_pieces, dtype=np.int64)
            ends = np.zeros(n_pieces, dtype=np.int64)

        for idx_p in range(n_pieces):
            pid = int(unique_pids[idx_p])
            s0, s1 = int(starts[idx_p]), int(ends[idx_p])
            cnt_in = s1 - s0
            cnt_ex = int(excl_counts[idx_p])
            cnt_sw = int(swamp_counts[idx_p])
            if cnt_in == 0:
                piece_stats[pid] = PieceBlurSummary(
                    piece_id=pid,
                    valid=False,
                    width_px=float("nan"),
                    relative_width=float("nan"),
                    excess_width_px=float("nan"),
                    spread_px=float("nan"),
                    confidence=0.0,
                    inner_edge_count=0,
                    excluded_outline_edge_count=cnt_ex,
                    motion_swamped_edge_count=cnt_sw,
                )
            else:
                # Entry #39 #4: confidence-weighted median + robust spread + inner edge count per piece:
                w_p = _weighted_quantile(ie_w_s[s0:s1], ie_c_s[s0:s1], 0.50)
                sp_p = _weighted_spread(ie_w_s[s0:s1], ie_c_s[s0:s1], w_p)
                c_p = float(np.clip(np.mean(ie_c_s[s0:s1]), 0.0, 1.0))
                if math.isfinite(frame_sharpest_width_px):
                    rel_p = w_p / max(frame_sharpest_width_px, _NYQUIST_HALF_PX)
                    exc_p = math.sqrt(max(w_p * w_p - frame_sharpest_width_px * frame_sharpest_width_px, 0.0))
                else:
                    rel_p = float("nan")
                    exc_p = float("nan")
                piece_stats[pid] = PieceBlurSummary(
                    piece_id=pid,
                    valid=True,
                    width_px=w_p,
                    relative_width=rel_p,
                    excess_width_px=exc_p,
                    spread_px=sp_p,
                    confidence=c_p,
                    inner_edge_count=cnt_in,
                    excluded_outline_edge_count=cnt_ex,
                    motion_swamped_edge_count=cnt_sw,
                )

        # Entry #39 #4: one clean figure per piece (no per-pixel color diffusion speckling):
        p_valid_lut = np.array([piece_stats[int(pid)].valid for pid in unique_pids], dtype=bool)
        p_width_lut = np.array([piece_stats[int(pid)].width_px for pid in unique_pids], dtype=np.float32)
        p_conf_lut = np.array([piece_stats[int(pid)].confidence for pid in unique_pids], dtype=np.float32)
        area_valid = p_valid_lut[inv_2d] & luma_finite
        if active_tile_px_mask is not None:
            area_valid = area_valid & active_tile_px_mask
        area_width = np.where(area_valid, p_width_lut[inv_2d], np.nan).astype(np.float32)
        area_conf = np.where(area_valid, p_conf_lut[inv_2d], 0.0).astype(np.float32)
    else:
        inner_edge_mask = conf_edge_mask
        # Derive structure-stopping range sigma from frame's own edge contrast & noise floor (Rule 1):
        base_noise_ref = (
            sig_n_eff_scalar
            if sig_n_eff_scalar is not None
            else (float(np.median(sig_n_eff_map[noise_finite])) if (noise_finite is not None and np.any(noise_finite)) else _QUANT_STD_10BIT)
        )
        a_med = float(np.median(a_hat_valid_list)) if a_hat_valid_list.size > 0 else 0.0
        sigma_r = max(2.0 * base_noise_ref, 0.25 * a_med, 2.0 * _MIN_STEP_CONTRAST_10BIT)

        area_fin_mask = (luma_finite & active_tile_px_mask) if active_tile_px_mask is not None else luma_finite
        area_width, area_conf, area_valid = _compute_area_map_unlabeled(
            y10,
            area_fin_mask,
            inner_edge_mask,
            width_map,
            conf_map,
            sigma_r,
            spread_radius_px,
            min_conf,
            block_px,
        )

    # Strict hard invariant on AreaBlurMap: ~valid -> width=NaN, rel=NaN, exc=NaN, conf=0.0!
    area_valid = area_valid & luma_finite & np.isfinite(area_width) & np.isfinite(area_conf)
    if active_tile_px_mask is not None:
        area_valid = area_valid & active_tile_px_mask
    area_width = np.where(area_valid, area_width, np.nan).astype(np.float32)
    area_conf = np.where(area_valid, np.clip(area_conf, 0.0, 1.0), 0.0).astype(np.float32)
    area_rel = np.full((h, w), np.nan, dtype=np.float32)
    area_exc = np.full((h, w), np.nan, dtype=np.float32)
    if math.isfinite(frame_sharpest_width_px) and np.any(area_valid):
        denom_rel = max(frame_sharpest_width_px, _NYQUIST_HALF_PX)
        aw_v = area_width[area_valid]
        area_rel[area_valid] = (aw_v / denom_rel).astype(np.float32)
        area_exc[area_valid] = np.sqrt(
            np.maximum(aw_v * aw_v - frame_sharpest_width_px * frame_sharpest_width_px, 0.0)
        ).astype(np.float32)

    areas = AreaBlurMap(
        width_px=area_width,
        relative_width=area_rel,
        excess_width_px=area_exc,
        confidence=area_conf,
        valid=area_valid,
        inner_edge_mask=inner_edge_mask,
        piece_stats=piece_stats,
    )

    if pl_arr is not None:
        cells_16px = _build_piece_cell_grid(
            pl_arr,
            piece_stats,
            area_valid,
            TD_CELL_PX,
            min_conf,
        )
    else:
        cells_16px = _compute_cells_from_edges(
            width_map,
            conf_map,
            inner_edge_mask,
            TD_CELL_PX,
            frame_sharpest_width_px,
            min_conf,
            luma_finite=luma_finite,
            cell_allowed=tile_active,
        )

    diagnostics: Dict[str, Any] = {
        "min_confidence": min_conf,
        "shutter_duty": eff_shutter,
        "spread_radius_px": spread_radius_px,
        "sparse_mode": sparse_mode,
        "candidate_edge_count": int(np.count_nonzero(candidate_edge_mask)),
        "valid_edge_count": int(np.count_nonzero(edge_mask)),
        "confident_edge_count": int(np.count_nonzero(conf_edge_mask)),
        "inner_edge_count": int(np.count_nonzero(inner_edge_mask)),
        "excluded_outline_edge_count": excluded_outline_total,
        "motion_swamped_edge_count": int(np.count_nonzero(motion_swamped_map)),
        "untrusted_motion_edge_count": untrusted_motion_edges,
        "contrast_rejected_edge_count": contrast_rejected_edges,
        "out_of_range_rejected_edge_count": out_of_range_rejected_edges,
        "gradient_rejected_edge_count": gradient_rejected_edges,
        "nonfinite_luma_px": nonfinite_luma_px,
        "nonfinite_noise_px": nonfinite_noise_px,
        "area_valid_fraction": float(np.count_nonzero(area_valid)) / float(h * w),
        "cells_16px_valid_fraction": float(np.count_nonzero(cells_16px.valid)) / float(max(1, cells_16px.valid.size)),
    }
    if tile_restricted:
        diagnostics["tile_restricted"] = True
        diagnostics["active_tile_count"] = active_tile_count
        diagnostics["active_tile_fraction"] = active_tile_fraction
        diagnostics["sparse_implementation_note"] = (
            "Pure-CPU tile-local halo-cropped cv2.sepFilter2D strictly on active 16x16 tiles "
            "(bit-identical to full-frame filtering on every active tile; falls back to full-frame "
            "only when cropped active area >= 70% of the frame)."
        )

    result = BlurWidthResult(
        edges=edges,
        areas=areas,
        cells_16px=cells_16px,
        frame_sharpest_width_px=frame_sharpest_width_px,
        width=w,
        height=h,
        bits=eff_bits,
        block_px=block_px,
        card_spec=BLUR_WIDTH_SPARSE_CARD_SPEC if sparse_mode else BLUR_WIDTH_CARD_SPEC,
        diagnostics=diagnostics,
    )
    if pl_arr is not None:
        result._piece_labels = pl_arr
    if _dyn_bank is not None:
        result._dyn_bank = _dyn_bank
    return result


def compute_blur_width(
    luma: np.ndarray,
    *,
    sigma_noise: Optional[Union[float, np.ndarray]] = None,
    grain_var_N: Optional[Union[float, np.ndarray]] = None,
    motion_xy: Optional[np.ndarray] = None,
    motion_trust: Optional[np.ndarray] = None,
    piece_labels: Optional[np.ndarray] = None,
    config: Optional[BlurWidthConfig] = None,
    bits: Optional[int] = None,
    shutter_duty: Optional[float] = None,
    active_mask: Optional[np.ndarray] = None,
    block_px: Optional[int] = None,
) -> BlurWidthResult:
    """Measure full-resolution optical edge blur width (px) and piece/cell summaries.

    When `active_mask` is supplied (2D bool `(H, W)`), evaluates ALL 9 half-octave scales strictly
    inside active 16x16 tiles overlapping `active_mask` via exact halo-cropped tile convolutions
    (bit-identical to full-frame on every active tile, skipping inactive tiles).
    Pure CPU (`numpy` + `cv2` + stdlib). Fail-closed input validation (Rule 4).
    """
    return _compute_blur_width_impl(
        luma,
        sigma_noise=sigma_noise,
        grain_var_N=grain_var_N,
        motion_xy=motion_xy,
        motion_trust=motion_trust,
        piece_labels=piece_labels,
        config=config,
        bits=bits,
        shutter_duty=shutter_duty,
        sparse_outline_mask=None,
        active_mask=active_mask,
        block_px=block_px,
    )


def compute_blur_width_sparse(
    luma: np.ndarray,
    *,
    outline_mask: np.ndarray,
    sigma_noise: Optional[Union[float, np.ndarray]] = None,
    grain_var_N: Optional[Union[float, np.ndarray]] = None,
    motion_xy: Optional[np.ndarray] = None,
    motion_trust: Optional[np.ndarray] = None,
    piece_labels: Optional[np.ndarray] = None,
    config: Optional[BlurWidthConfig] = None,
    bits: Optional[int] = None,
    shutter_duty: Optional[float] = None,
    block_px: Optional[int] = None,
) -> BlurWidthResult:
    """Entry #39 #5 sparse outline-tile optical blur-width measurement (5 integer-octave scales, active 16-px tiles only).

    Evaluates edges strictly inside active 16x16 tiles overlapping `outline_mask` using the 5-scale
    integer-octave subset (1, 2, 4, 8, 16 px). Pixels outside active tiles emit `edge_mask = False` and
    `unknown` (`valid = False, width_px = NaN, confidence = 0.0`). Pure CPU only.

    Implementation note: this pure-CPU NumPy/OpenCV reference evaluates `cv2.sepFilter2D` full-frame
    across the 5 integer-octave scales (skipping the 4 half-octave scales and masking Stages 1-6
    strictly to active outline tiles), while the 0.45 ms / 12.5 MB 4K RTX 3050 Ti GPU HLSL design
    runs tile-local shared-memory indirect dispatch touching ONLY active outline tiles.
    """
    if outline_mask is None:
        raise ValueError("outline_mask must be a 2D boolean array (H, W), got None")
    return _compute_blur_width_impl(
        luma,
        sigma_noise=sigma_noise,
        grain_var_N=grain_var_N,
        motion_xy=motion_xy,
        motion_trust=motion_trust,
        piece_labels=piece_labels,
        config=config,
        bits=bits,
        shutter_duty=shutter_duty,
        sparse_outline_mask=outline_mask,
        block_px=block_px,
    )


__all__ = [
    "DEFAULT_SHUTTER_DUTY",
    "BOX_PSF_STD_DIVISOR",
    "FOCUS_MIN_CONFIDENCE",
    "RIM_ALPHA_97_Z",
    "MAX_RIM_HALF_WIDTH_PX",
    "BLUR_WIDTH_MIN_SIGMA_PX",
    "BLUR_WIDTH_MAX_SIGMA_PX",
    "TD_CELL_PX",
    "BLUR_WIDTH_CARD_SPEC",
    "BLUR_WIDTH_SPARSE_CARD_SPEC",
    "BlurWidthCardSpec",
    "BlurWidthConfig",
    "PieceBlurSummary",
    "EdgeBlurMap",
    "AreaBlurMap",
    "CellBlurGrid",
    "FocusSplitInput",
    "EdgeBlurOrderInput",
    "SharpPixelInput",
    "RimRampInput",
    "BlurWidthResult",
    "pieces_differ_significantly",
    "compute_blur_width",
    "compute_blur_width_sparse",
]
