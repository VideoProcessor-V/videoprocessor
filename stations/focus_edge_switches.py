"""focus_edge_switches.py: Station 3 focus & edge-blur switches (Items 11, 11b, 11c; Entries #32, #33 & #34).

Implements four GPU-friendly pure-PyTorch units with ZERO clip names, ZERO place IDs,
and ZERO hardcoded frame sizes:
  1. `probe_focus_motion_blur_leakage`: Objective diagnostic measuring whether a `kFocusMap`
     (ProductId 32) separates optical defocus blur from directional motion blur along a known
     velocity vector `v`, returning `motion_blur_leaks` and a physics-derived motion-speed gate.
  2. Item 11 — `focus_split` (`card_form="cells"`): Extra Station 3 vote using shared `kFocusMap`
     (never alone, never outputs front/behind order, strictly 0 where confidence is low, auto-gated
     down where motion blur leaks in), outputting cell-level `split_vote`, `dual_owner_boundary`,
     and front-object `optical_blur_rim_width` for `rim_ramp`.
  3. Item 11b — `edge_blur_order` (`card_form="outline tiles"`): Full-res sparse outline-tile-only
     front/behind order vote beside `6f` (no motion or matching required). Supports BOTH shared
     `kFocusMap` AND Entry #34 standalone mode (`focus_map=None`, measuring both sides directly
     beside the outline with explicit Rule 4 diagnostics). Measures edge blur width normal to short
     outline segments via Zhuo & Sim (2011) Gaussian-derivative gradient ratio AND Elder & Zucker
     (1998) second-derivative extrema distance, with all 4 mandatory abstention gates:
       (1) both sides equally sharp;
       (2) edge contrast near shared `sigma_grain` noise floor;
       (3) either side plain / low confidence;
       (4) motion blur across edge (`tau * |v . n|`) wider than the optical blur difference tested
           (known slow motion blur subtracted in quadrature first; fast motion abstains).
  4. Item 11c — `sharp_pixel` (`card_form="outline tiles"`): Fine-structure pixel-owner vote inside
     sharp-vs-blurred outline strips using Steger (1998) curvilinear Hessian + two-sided ridge
     prominence + tangent-aligned strand integration + pure-PyTorch 8-connected structure gating
     (`>= k` connected pixels above the shared `sigma_grain` floor; isolated pixels, grain, and
     fast race motion blur rejected).

Literature & primary-text disclosure (per 2026-12-29 literature governance):
  - Marshall, Burbeck, Ariely, Rolland & Martin (1996), JOSA A 13(4):681-688 ("Occlusion edge blur:
    a cue to relative visual depth"): Appendix A optical formation `I = (G*B)*T_fg + (G*B')*T_bg`
    verified from indexed primary equations.
  - Mather (1996), Proc. R. Soc. B 263:169-172; Mather (1997), Perception 26(9):1147-1158;
    Mather & Smith (2002), Perception 31(10):1211-1219: summary-verified psychophysics of border blur
    and blur-discrimination Weber margins.
  - Asada, Fujiwara & Matsuyama (1998), IEEE TPAMI 20(2):155-167 (doi:10.1109/34.655649,
    "Edge and depth from focus"): summary-verified.
  - Elder & Zucker (1998), IEEE TPAMI 20(7):699-716 ("Local scale control for edge detection and blur
    estimation"): 2nd-derivative extrema distance `sigma = sqrt(max((d/2)^2 - s^2, 0))` verified;
    discrete kernel zero-blur self-calibration is our exact reconstruction.
  - Zhuo & Sim (2011), Pattern Recognition 44(9):1852-1858 ("Defocus map estimation from a single
    image"): Gaussian gradient ratio `sigma = sqrt(max(sigma_r^2 / (R^2 - 1) - sigma_1^2, 0))` verified.
  - Steger (1998), IEEE TPAMI 20(2):113-125 ("An unbiased detector of curvilinear structures") &
    McGuire, Matusik, Pfister, Hughes & Durand (2005), ACM TOG / SIGGRAPH ("Defocus video matting"):
    Hessian ridge width condition `sigma >= w / sqrt(3)` and defocus-matte physics verified; the
    combined two-sided prominence + tangent-coherent strand + pure-PyTorch connected-component gate
    is our reconstruction derived from exact white-noise filter variance norms.
  - VP-V `kFocusMap` (ProductId 32, unit v2): inspected directly from `FocusMap.h` & `FocusMapFill.h`.
"""
from __future__ import annotations

from dataclasses import dataclass, field
from enum import IntEnum, IntFlag
import json
import math
import os
import struct
from typing import Any, Callable, Dict, Mapping, Optional, Sequence, Tuple, Union

import cv2
import numpy as np
import torch
import torch.nn.functional as Fn

try:
    from stations.blur_width import BlurWidthResult, CellBlurGrid, _build_tile_patches, compute_blur_width
except ImportError:  # pragma: no cover
    from blur_width import BlurWidthResult, CellBlurGrid, _build_tile_patches, compute_blur_width


# ==============================================================================
# Derived Physical & Product Contract Constants (Rule 1: zero invented numbers)
# ==============================================================================
# Exact VP-V kFocusMap (ProductId 32, unit v2) contract constants from FocusMap.h:
FOCUS_MAP_PRODUCT_ID: int = 32
FOCUS_MAP_UNIT_VERSION: int = 2
FOCUS_MAP_BYTES_PER_BLOCK: int = 8
FOCUS_MAP_CELL_PX: int = 16  # Canonical 16-px cell grid (Entry #32; note RegionEvidence::BlockSizeFor(h) uses cell_px=32 at 4K UHD)
SOBEL_PEAK_NOISE_GAIN: float = 48.0  # FocusMap.h:69 (3x3 Sobel: E|G|^4 / E|G|^2 = 48 * s^2)
FOCUS_EDGE_LO: float = 0.05  # FocusMap.h:64 (Params::edgeLo; ratio ~ 0.6 / b^2 at b = sqrt(12) px)
FOCUS_EDGE_HI: float = 0.6  # FocusMap.h:64 (Params::edgeHi; ratio ~ 0.6 / b^2 at b = 1.0 px)
FOCUS_ENERGY_LO: float = 2.0  # FocusMap.h:58 (Params::energyLo, 10-bit code^2)
FOCUS_ENERGY_HI: float = 30.0  # FocusMap.h:58 (Params::energyHi, 10-bit code^2)
FOCUS_MIN_CONFIDENCE: float = 0.3  # FocusMap.h:60 (Params::minConfidence)
FOCUS_CHANGE_THRESHOLD: float = 0.25  # FocusMap.h:59 (Params::changeThreshold)
FOCUS_MIN_COVERAGE: float = 0.5  # FocusMap.h:61 (Params::minCoverage)
FOCUS_RATIO_EPS: float = 1e-3  # FocusMap.h:57 (Params::eps)
FOCUS_SHARP_SIGMA_PX: float = math.sqrt(FOCUS_EDGE_HI / FOCUS_EDGE_HI)  # 1.0 px sharp onset
FOCUS_BLUR_SAT_SIGMA_PX: float = math.sqrt(FOCUS_EDGE_HI / FOCUS_EDGE_LO)  # sqrt(12) ~= 3.464 px
# Exact 10-bit full-scale code ceiling (2^10 - 1 = 1023.0; FocusMap.h:5,58 10-bit luminance contract):
FOCUS_10BIT_FULL_SCALE: float = float((1 << 10) - 1)

# Shared de-judder & optics physics constants:
DEFAULT_SHUTTER_DUTY: float = 0.5  # ops.PLAIN_D0["shut"] (180-degree cinema shutter)
BOX_PSF_STD_DIVISOR: float = math.sqrt(12.0)  # Exact std of uniform box of length L: L / sqrt(12)
# Gaussian quantile Phi^-1(0.97) matching station6_drawing.py:213 soft-rim clamp [0.03, 0.97]:
RIM_ALPHA_97_Z: float = 1.8807936081512509
MAX_RIM_HALF_WIDTH_PX: float = 16.0  # station6_drawing.py:191 (.clamp(max=16.0))
CONTRAST_SNR_GATE: float = 4.0  # station6_drawing.py:59,210 (4 * sc contrast floor)

# Edge blur measurement constants (Zhuo & Sim 2011; Elder & Zucker 1998):
OUTLINE_TILE_PX: int = 16  # Canonical full-res outline tile edge (matches kFocusMap cell grid)
ZHUO_SIM_SIGMA_1: float = FOCUS_SHARP_SIGMA_PX  # 1.0 px sampling-safe fine derivative scale
ZHUO_SIM_SIGMA_R: float = 2.0 * ZHUO_SIM_SIGMA_1  # 2.0 px re-blur probe (sigma_2 = sqrt(5) px)
ZHUO_SIM_SIGMA_2: float = math.sqrt(ZHUO_SIM_SIGMA_1 ** 2 + ZHUO_SIM_SIGMA_R ** 2)
# Octave variance-ratio floor R^2(sigma = 5 * s1; s1, 2 * s1) = (5^2 + 4) / (5^2 + 1) = 29 / 26 (~= 1.1154),
# matching stations/blur_width.py (_OCTAVE_MIN_R2) where Fisher sensitivity drops below 10%:
_OCTAVE_MIN_R2: float = (5.0 * 5.0 + 4.0) / (5.0 * 5.0 + 1.0)
# 1D outline-profile probe scale (3/2 * FOCUS_SHARP_SIGMA_PX = 1.5 px): suppresses 4-px surface
# texture carriers by exp(-0.5 * (1.5 * pi/2)^2) ~= 0.062 (vs 0.29 at 1.0 px) while preserving
# exact zero-blur discrete self-calibration across sigma in [0, 4] px (Zhuo & Sim 2011):
EDGE_PROFILE_SIGMA_1: float = 1.5 * ZHUO_SIM_SIGMA_1
EDGE_PROFILE_SIGMA_R: float = 2.0 * EDGE_PROFILE_SIGMA_1
# Minimum absolute & relative optical sigma gap to test (derived from FocusMap changeThreshold=0.25):
_NYQUIST_HALF_PX: float = 0.5  # Half-pixel Nyquist floor matching stations/blur_width.py (_NYQUIST_HALF_PX)
MIN_OPTICAL_SIGMA_DIFF_PX: float = _NYQUIST_HALF_PX * FOCUS_SHARP_SIGMA_PX  # 0.5 px
MIN_OPTICAL_SIGMA_REL: float = FOCUS_CHANGE_THRESHOLD / (1.0 - FOCUS_CHANGE_THRESHOLD)  # 1/3 ~= 0.333
# Normalized midpoint ambiguity dead-zone |d_B - d_A| / gap < 1/5 (within 10% of exact midpoint):
EDGE_ORDER_AMBIGUITY_MARGIN: float = 0.2
# Minimum valid pixels in an outline segment/tile before casting a pooled vote (2 define a line, 3 pool):
EDGE_ORDER_MIN_SEGMENT_PX: int = 3
# 5-tap discrete Laplacian L = 0.25 * (N+S+E+W) - C exact white-noise variance gain: 1 + 4*(1/4)^2 = 5/4
LAPLACIAN_5TAP_NOISE_VAR: float = 1.25
# Exact period-4 trigonometric quadrature weight: for sin(pi/2 * x), gx^2 = cos^2 and L^2 = 0.25 * sin^2,
# so weight = 1 / 0.25 = 4.0 makes E_q^2 = gx^2 + gy^2 + 4 * L^2 satisfy exact cos^2 + sin^2 = 1!
QUADRATURE_LAP_WEIGHT: float = 4.0
# Exact white-noise expectation of E_q^2 = gx^2 + gy^2 + 4 * L^2:
# Var(gx) + Var(gy) + 4 * Var(L) = 0.5 + 0.5 + 4 * 1.25 = 6.0 * sigma_g^2
QUADRATURE_TEX_NOISE_VAR: float = 0.5 + 0.5 + QUADRATURE_LAP_WEIGHT * LAPLACIAN_5TAP_NOISE_VAR  # Exact 6.0
# Exact white-noise variance of E_q^2 (gx, gy, 2*L are mutually uncorrelated via disjoint/orthogonal stencils,
# so Var(Z_1^2 + Z_2^2 + Z_3^2) = 2 * (0.5^2 + 0.5^2 + 5.0^2) * sigma_g^4 = 51.0 * sigma_g^4):
QUADRATURE_TEX_ENERGY_VAR_GAIN: float = 2.0 * (
    0.5 ** 2 + 0.5 ** 2 + (QUADRATURE_LAP_WEIGHT * LAPLACIAN_5TAP_NOISE_VAR) ** 2
)  # Exact 51.0
# Exact 1D spatial footprint variance of sqrt(E_q^2) across a crisp 0/1 step of white texture:
# On u = -1, 0, +1, normalized E_q^2 = [0.5/6, 5.5/6, 1.0] = [1/12, 11/12, 1.0], giving exact step
# differences d = [sqrt(1/12), sqrt(11/12) - sqrt(1/12), 1 - sqrt(11/12)] with variance ~= 0.2708 px^2:
_Q_STEP_M1: float = math.sqrt(1.0 / 12.0)
_Q_STEP_0: float = math.sqrt(11.0 / 12.0)
_Q_STEP_D: Tuple[float, float, float] = (_Q_STEP_M1, _Q_STEP_0 - _Q_STEP_M1, 1.0 - _Q_STEP_0)
_Q_STEP_MU: float = -1.0 * _Q_STEP_D[0] + 0.0 * _Q_STEP_D[1] + 1.0 * _Q_STEP_D[2]
QUADRATURE_TEX_SPATIAL_VAR: float = (
    _Q_STEP_D[0] * (-1.0 - _Q_STEP_MU) ** 2
    + _Q_STEP_D[1] * (0.0 - _Q_STEP_MU) ** 2
    + _Q_STEP_D[2] * (1.0 - _Q_STEP_MU) ** 2
)
# Peak search half-window around 1-px boundary contour (exact +-1 px contour discretization offset):
EDGE_PEAK_SEARCH_RADIUS_PX: int = 1
# Standalone side-measurement edge-bleed exclusion offset: beyond 3 * FOCUS_BLUR_SAT_SIGMA_PX (~10.4 px)
# plus 1 px boundary discretization offset => 12 px, where 3.5-px Gaussian edge tail drops < 0.03%:
STANDALONE_SIDE_U_MIN_PX: int = int(math.ceil(3.0 * FOCUS_BLUR_SAT_SIGMA_PX)) + EDGE_PEAK_SEARCH_RADIUS_PX
# Normal depth span for standalone side strip (24 px = 1.5 * OUTLINE_TILE_PX, covering > 6 * sigma_sat):
STANDALONE_SIDE_U_SPAN_PX: int = (3 * OUTLINE_TILE_PX) // 2
# Minimum valid pixels per standalone side strip before falling back to inner strip or marking invalid:
STANDALONE_SIDE_MIN_PX: int = OUTLINE_TILE_PX

# Sharp-pixel fine-structure constants (Steger 1998):
# Steger unbiased bound sigma >= w / sqrt(3) for 1..2 px strands (midpoint w = 1.5 px -> sqrt(3)/2 ~= 0.866 px):
STEGER_STRAND_SIGMA: float = math.sqrt(3.0) / 2.0
SHARP_PIXEL_MIN_CONNECTED: int = 5  # Connected strand support matching 5-tap tangent window [-2..+2]
SHARP_PIXEL_Z_PX: float = 3.5  # Per-pixel Gaussian tail quantile (2*(1-Phi(3.5)) ~= 4.65e-4)
SHARP_PIXEL_Z_STRAND: float = 4.5  # Tangent-averaged strand quantile (2*(1-Phi(4.5)) ~= 6.8e-6)
SHARP_PIXEL_ORIENT_COS_MIN: float = math.sqrt(0.5)  # cos(pi/4): tangent alignment within +-45 deg
# Exact cos(pi/6) = sqrt(3)/2: boundary-edge normal alignment within +-30 deg (rejects 45-deg interior grid edges!):
EDGE_NORMAL_ALIGN_COS_MIN: float = math.sqrt(3.0) / 2.0
# Exact cos(pi/12): strict +-15 deg normal alignment for local equal-mean coarse-region seam steps (rejects 22.5-deg stripes!):
EDGE_NORMAL_ALIGN_STRICT_COS_MIN: float = math.cos(math.pi / 12.0)

# Exact 1-LSB uniform quantization std ([-0.5, +0.5] -> 1 / sqrt(12) ~= 0.2887 LSBs); applied ONLY
# when `quantization_step > 0.0` is specified or inferred for integer dtypes (never on [0, 1] floats!):
QUANTIZATION_NOISE_FLOOR: float = 1.0 / BOX_PSF_STD_DIVISOR

# Scale-invariant IEEE-754 float32 rounding guard (16 * eps_f32 ~= 1.9e-6 * max(|Y|); prevents
# float32 ULP residual from triggering false detections at sigma_grain == 0.0 while remaining
# strictly invariant across [0, 1], [0, 255], [0, 1023], and invisible for any real noise floor):
_F32_ROUNDING_GUARD: float = 16.0 * float(torch.finfo(torch.float32).eps)

# Pure numerical singularity guards (never physical thresholds):
_NUM_EPS: float = 1e-12
_NUM_EPS_F64: float = 1e-30


def _det_index_add(n_out: int, idx: torch.Tensor, src: torch.Tensor) -> torch.Tensor:
    """Bit-repeatable index_add across CPU & CUDA (Change Log #52 Point 8: zero GPU atomicAdd drift).

    Accumulates sequentially in exact `0..N-1` index order using CPU `float64` (for floats) or
    `int64` (for integers), guaranteeing identical sums to the last ULP across devices and runs.
    """
    out_shape = (int(n_out),) + tuple(src.shape[1:])
    if int(n_out) <= 0 or src.numel() == 0:
        return torch.zeros(out_shape, dtype=src.dtype, device=src.device)
    idx_np = idx.detach().cpu().numpy().astype(np.intp, copy=False)
    src_np = src.detach().cpu().numpy()
    if src.ndim == 1:
        if src.is_floating_point():
            out_np = np.bincount(idx_np, weights=src_np.astype(np.float64, copy=False), minlength=int(n_out)).astype(
                src_np.dtype, copy=False
            )
        else:
            out_np = np.rint(
                np.bincount(idx_np, weights=src_np.astype(np.float64, copy=False), minlength=int(n_out))
            ).astype(src_np.dtype, copy=False)
    elif src.ndim == 2 and src.is_floating_point():
        c_dim = int(src_np.shape[1])
        src_t = np.ascontiguousarray(src_np.T, dtype=np.float64)
        out_t = np.empty((c_dim, int(n_out)), dtype=np.float64)
        for ci in range(c_dim):
            out_t[ci] = np.bincount(idx_np, weights=src_t[ci], minlength=int(n_out))
        out_np = out_t.T.astype(src_np.dtype, copy=False)
    else:
        acc_dtype = np.float64 if src.is_floating_point() else np.int64
        out_acc = np.zeros(out_shape, dtype=acc_dtype)
        np.add.at(out_acc, idx_np, src_np.astype(acc_dtype, copy=False))
        out_np = out_acc.astype(src_np.dtype, copy=False)
    return torch.from_numpy(np.ascontiguousarray(out_np)).to(device=src.device, dtype=src.dtype)


def _det_matmul(a: torch.Tensor, b: torch.Tensor) -> torch.Tensor:
    """Bit-repeatable float64 CPU matrix product for small contour-pooling blocks (Point 8)."""
    a_np = a.detach().cpu().numpy().astype(np.float64, copy=False)
    b_np = b.detach().cpu().numpy().astype(np.float64, copy=False)
    out_np = (a_np @ b_np).astype(np.float32, copy=False)
    return torch.from_numpy(np.ascontiguousarray(out_np)).to(device=a.device, dtype=torch.float32)


# ==============================================================================
# Entry #23 Card Form & Honest Cost Declarations
# ==============================================================================
@dataclass(frozen=True)
class SwitchCardSpec:
    """Entry #23 card metadata for one Station 3 focus/edge switch."""

    name: str
    station: int
    card_form: str
    card_ms_est: float
    card_ms_basis: str
    literature_sources: Tuple[str, ...]
    primary_text_status: str


SWITCH_CARDS: Dict[str, SwitchCardSpec] = {
    "focus_split": SwitchCardSpec(
        name="focus_split",
        station=3,
        card_form="cells",
        card_ms_est=0.08,
        card_ms_basis=(
            "Cell-grid pass over shared 16-px kFocusMap cells (8 B/cell) and 8-px owner-map "
            "neighbor edges (~2.5 MB read/write at 192 GB/s on RTX 3050 Ti -> ~0.05 ms BW+ALU + "
            "~0.03 ms motion-blur gate & optical rim-width export = ~0.08 ms/frame, ~0.03 ms/sh "
            "amortized at 24->60; reuses existing kFocusMap id 32 without recomputing it)."
        ),
        literature_sources=("VP-V FocusMap.h (ProductId 32, unit v2)",),
        primary_text_status="Primary C++ implementation inspected in full (FocusMap.h, FocusMapFill.h).",
    ),
    "edge_blur_order": SwitchCardSpec(
        name="edge_blur_order",
        station=3,
        card_form="outline tiles",
        card_ms_est=0.12,
        card_ms_basis=(
            "Full-res sparse active outline tiles only (~5-10% of frame area, 16x16 tiles): "
            "normal-tangent strip sampling + Zhuo-Sim (2011) Gaussian-derivative gradient ratio + "
            "Elder-Zucker (1998) 2nd-derivative extrema + 4 abstention gates (~12-18 MB sparse tile "
            "traffic at 192 GB/s on RTX 3050 Ti -> ~0.12 ms/frame, ~0.05 ms/sh amortized at 24->60)."
        ),
        literature_sources=(
            "Marshall et al. (1996) JOSA A 13(4):681-688",
            "Mather (1996) Proc. R. Soc. B 263:169-172",
            "Mather (1997) Perception 26(9):1147-1158",
            "Mather & Smith (2002) Perception 31(10):1211-1219",
            "Asada, Fujiwara & Matsuyama (1998) IEEE TPAMI 20(2):155-167 (doi:10.1109/34.655649)",
            "Elder & Zucker (1998) IEEE TPAMI 20(7):699-716",
            "Zhuo & Sim (2011) Pattern Recognition 44(9):1852-1858",
        ),
        primary_text_status=(
            "Indexed primary equations verified for Marshall 1996 (Appendix A), Zhuo-Sim 2011, and "
            "Elder-Zucker 1998; Mather 1996/97/02 & Asada 1998 summary-verified; equal-mean-colour "
            "Laplacian texture-envelope profiling and discrete kernel zero-blur self-calibration are "
            "our first-principles reconstruction."
        ),
    ),
    "sharp_pixel": SwitchCardSpec(
        name="sharp_pixel",
        station=3,
        card_form="outline tiles",
        card_ms_est=0.14,
        card_ms_basis=(
            "Full-res sparse sharp-vs-blurred outline strip only (~3-8% of frame area, 16x16 tiles): "
            "separable Gaussian Hessian (sigma=sqrt(3)/2 px) + two-sided ridge prominence + 5-tap "
            "tangent integration + fixed-pass pure-GPU 8-connected size filter (>=5 px) above shared "
            "sigma_grain floor (~14-20 MB sparse tile traffic at 192 GB/s on RTX 3050 Ti -> "
            "~0.14 ms/frame, ~0.06 ms/sh amortized at 24->60)."
        ),
        literature_sources=(
            "Steger (1998) IEEE TPAMI 20(2):113-125",
            "McGuire et al. (2005) ACM TOG / SIGGRAPH (Defocus Video Matting)",
        ),
        primary_text_status=(
            "Indexed primary concepts/equations verified for Steger 1998 & McGuire 2005; combined "
            "two-sided ridge prominence + tangent-coherent strand SNR + fixed-pass connected-component "
            "grain rejection is our first-principles reconstruction."
        ),
    ),
}


def get_switch_card(name: str) -> SwitchCardSpec:
    """Return the Entry #23 card metadata for a focus/edge switch."""
    if name not in SWITCH_CARDS:
        raise KeyError(f"Unknown focus/edge switch {name!r}; expected one of {tuple(SWITCH_CARDS)}")
    return SWITCH_CARDS[name]


# ==============================================================================
# Shared `kFocusMap` (ProductId 32) Contract, Loader & VP-V v2 Reference
# ==============================================================================
class FocusMapFlag(IntFlag):
    """Exact bitmask of VP-V `FocusMap::Flag` (FocusMap.h:40-53)."""

    NONE = 0
    VALID = 1
    NO_SPLIT = 2
    NO_MOTION = 4
    CAMERA_MOTION = 8
    NO_PREVIOUS = 16
    CHANGED = 32
    SHARPER = 64
    LOW_CONFIDENCE = 128
    NO_PREVIOUS_RETAINED = 256


def _is_cell_blur_grid(obj: Any) -> bool:
    """Recognize `CellBlurGrid` structurally even when loaded via `importlib` under an alternate module name."""
    return isinstance(obj, CellBlurGrid) or (
        type(obj).__name__ == "CellBlurGrid"
        and all(hasattr(obj, a) for a in ("cell_px", "width_px", "confidence", "valid"))
    )


def _is_blur_width_result(obj: Any) -> bool:
    """Recognize `BlurWidthResult` structurally even when loaded via `importlib` under an alternate module name."""
    return isinstance(obj, BlurWidthResult) or (
        type(obj).__name__ == "BlurWidthResult"
        and all(hasattr(obj, a) for a in ("edges", "areas", "cells_16px", "frame_sharpest_width_px"))
    )


@dataclass
class FocusMapData:
    """Normalized read-only view of VP-V `kFocusMap` (ProductId 32) on a cell grid `(CH, CW)`."""

    in_focus: torch.Tensor  # (CH, CW) float32 in [0, 1], 1 = sharp, 0 = defocused
    confidence: torch.Tensor  # (CH, CW) float32 in [0, 1], 0 = plain / unmeasurable
    valid: torch.Tensor  # (CH, CW) bool, True where block carries valid evidence
    cell_px: int = FOCUS_MAP_CELL_PX
    delta: Optional[torch.Tensor] = None  # (CH, CW) float32 in [-1, 1]
    flags: Optional[torch.Tensor] = None  # (CH, CW) int32 bitmask of FocusMapFlag
    sigma_px: Optional[torch.Tensor] = None  # (CH, CW) float32 optional explicit optical blur sigma (full-res px, NaN on ~valid)
    source_format: str = "tensor"
    motion_compensated: bool = False  # True when produced by directionally motion-compensated blur_width
    blur_width_result: Optional[Any] = None  # Full-res BlurWidthResult when loaded directly from blur_width
    spread_px: Optional[torch.Tensor] = None  # (CH, CW) float32 optional robust optical width spread (full-res px, NaN on ~valid)

    def to(self, device: torch.device) -> "FocusMapData":
        return FocusMapData(
            in_focus=self.in_focus.to(device=device, dtype=torch.float32),
            confidence=self.confidence.to(device=device, dtype=torch.float32),
            valid=self.valid.to(device=device, dtype=torch.bool),
            cell_px=int(self.cell_px),
            delta=self.delta.to(device=device, dtype=torch.float32) if self.delta is not None else None,
            flags=self.flags.to(device=device, dtype=torch.int32) if self.flags is not None else None,
            sigma_px=self.sigma_px.to(device=device, dtype=torch.float32) if self.sigma_px is not None else None,
            source_format=self.source_format,
            motion_compensated=bool(self.motion_compensated),
            blur_width_result=self.blur_width_result,
            spread_px=self.spread_px.to(device=device, dtype=torch.float32) if self.spread_px is not None else None,
        )


def _linear_ramp(x: torch.Tensor, lo: float, hi: float) -> torch.Tensor:
    """Exact VP-V `RampMath::Ramp(x, lo, hi)` linear clamp ramp in [0, 1]."""
    denom = max(float(hi) - float(lo), _NUM_EPS)
    return ((x - float(lo)) / denom).clamp(0.0, 1.0)


def focus_score_to_sigma_px(in_focus: torch.Tensor) -> torch.Tensor:
    """Invert `FocusMap.h:18` edge law (`ratio ~ edgeHi / sigma^2`) from `in_focus` in [0, 1] to full-res px."""
    f = in_focus.float().clamp(0.0, 1.0)
    ratio = FOCUS_EDGE_LO + f * (FOCUS_EDGE_HI - FOCUS_EDGE_LO)
    return torch.sqrt((FOCUS_EDGE_HI / ratio.clamp(min=FOCUS_EDGE_LO)).clamp(min=0.0))


def sigma_px_to_focus_score(sigma_px: torch.Tensor) -> torch.Tensor:
    """Forward `FocusMap.h:18` edge law mapping Gaussian blur sigma (full-res px) to `in_focus` in [0, 1]."""
    s2 = sigma_px.float().clamp(min=_NUM_EPS) ** 2
    ratio = FOCUS_EDGE_HI / s2
    return _linear_ramp(ratio, FOCUS_EDGE_LO, FOCUS_EDGE_HI)


def _infer_focus_map_device(source: Any) -> Optional[torch.device]:
    """Return the torch.device of a tensor-backed focus-map source, or None if non-tensor."""
    if isinstance(source, FocusMapData):
        return source.in_focus.device
    if torch.is_tensor(source):
        return source.device
    if isinstance(source, Mapping):
        for key in ("in_focus", "defocus", "confidence", "valid", "delta", "flags", "sigma_px", "spread_px"):
            val = source.get(key)
            if torch.is_tensor(val):
                return val.device
    return None


def _infer_target_device(device: Optional[torch.device], *objs: Any) -> torch.device:
    """Resolve explicit `device`, else infer from the first tensor-backed input, else CPU."""
    if device is not None:
        return torch.device(device)
    for obj in objs:
        if obj is None:
            continue
        if torch.is_tensor(obj):
            return obj.device
        fm_dev = _infer_focus_map_device(obj)
        if fm_dev is not None:
            return fm_dev
    return torch.device("cpu")


def _validate_focus_map(fm: FocusMapData) -> FocusMapData:
    """Strictly validate shape, finiteness, and physical domain of every FocusMapData field."""
    if int(fm.cell_px) <= 0:
        raise ValueError(f"kFocusMap cell_px must be positive, got {fm.cell_px}")
    if fm.in_focus.ndim != 2 or fm.in_focus.shape[0] <= 0 or fm.in_focus.shape[1] <= 0:
        raise ValueError(f"kFocusMap in_focus must be non-empty 2D (CH, CW), got shape {tuple(fm.in_focus.shape)}")
    shape = tuple(fm.in_focus.shape)
    if tuple(fm.confidence.shape) != shape:
        raise ValueError(f"kFocusMap confidence shape {tuple(fm.confidence.shape)} != in_focus shape {shape}")
    if tuple(fm.valid.shape) != shape:
        raise ValueError(f"kFocusMap valid shape {tuple(fm.valid.shape)} != in_focus shape {shape}")
    if fm.delta is not None and tuple(fm.delta.shape) != shape:
        raise ValueError(f"kFocusMap delta shape {tuple(fm.delta.shape)} != in_focus shape {shape}")
    if fm.flags is not None and tuple(fm.flags.shape) != shape:
        raise ValueError(f"kFocusMap flags shape {tuple(fm.flags.shape)} != in_focus shape {shape}")
    if fm.sigma_px is not None and tuple(fm.sigma_px.shape) != shape:
        raise ValueError(f"kFocusMap sigma_px shape {tuple(fm.sigma_px.shape)} != in_focus shape {shape}")
    if fm.spread_px is not None and tuple(fm.spread_px.shape) != shape:
        raise ValueError(f"kFocusMap spread_px shape {tuple(fm.spread_px.shape)} != in_focus shape {shape}")

    if fm.in_focus.device.type != "meta":
        if not (bool(torch.isfinite(fm.in_focus).all().item()) and bool(torch.isfinite(fm.confidence).all().item())):
            raise ValueError("kFocusMap contains non-finite in_focus or confidence values")
        if fm.delta is not None and not bool(torch.isfinite(fm.delta).all().item()):
            raise ValueError("kFocusMap contains non-finite delta values")
        if fm.sigma_px is not None:
            if bool(torch.isinf(fm.sigma_px).any().item()):
                raise ValueError("kFocusMap contains non-finite (±Inf) sigma_px values")
            if bool((fm.valid & (~torch.isfinite(fm.sigma_px))).any().item()):
                raise ValueError("kFocusMap contains non-finite sigma_px values on valid cells")
            if bool((torch.isfinite(fm.sigma_px) & (fm.sigma_px < 0.0)).any().item()):
                raise ValueError("kFocusMap sigma_px must be non-negative")
        if fm.spread_px is not None:
            if bool(torch.isinf(fm.spread_px).any().item()):
                raise ValueError("kFocusMap contains non-finite (±Inf) spread_px values")
            if bool((fm.valid & (~torch.isfinite(fm.spread_px))).any().item()):
                raise ValueError("kFocusMap contains non-finite spread_px values on valid cells")
            if bool((torch.isfinite(fm.spread_px) & (fm.spread_px < 0.0)).any().item()):
                raise ValueError("kFocusMap spread_px must be non-negative")
    return fm


def _cell_blur_grid_to_focus_map(
    grid: CellBlurGrid,
    device: torch.device,
    source_format: str,
    blur_width_result: Optional[BlurWidthResult] = None,
) -> FocusMapData:
    """Convert a `stations.blur_width.CellBlurGrid` (Entry #35/#36) into a validated `FocusMapData`.

    Preserves the hard `unknown` invariant (`valid=False, sigma_px=NaN, confidence=0.0, in_focus=0.0`)
    and marks `motion_compensated=True` so consumers do not double-gate directional motion blur.
    """
    c_px = int(grid.cell_px)
    if c_px <= 0:
        raise ValueError(f"CellBlurGrid cell_px must be positive, got {grid.cell_px}")
    w_arr = np.asarray(grid.width_px, dtype=np.float32)
    c_arr = np.asarray(grid.confidence, dtype=np.float32)
    v_arr = np.asarray(grid.valid, dtype=np.bool_)
    if w_arr.ndim != 2 or c_arr.shape != w_arr.shape or v_arr.shape != w_arr.shape:
        raise ValueError(
            f"CellBlurGrid shape mismatch: width_px={w_arr.shape}, confidence={c_arr.shape}, valid={v_arr.shape}"
        )
    raw_w = torch.from_numpy(np.ascontiguousarray(w_arr)).to(device=device, dtype=torch.float32)
    raw_c = torch.from_numpy(np.ascontiguousarray(c_arr)).to(device=device, dtype=torch.float32)
    raw_v = torch.from_numpy(np.ascontiguousarray(v_arr)).to(device=device, dtype=torch.bool)
    if device.type != "meta":
        if bool(torch.isinf(raw_w).any().item()):
            raise ValueError("CellBlurGrid contains ±Inf width_px values")
        if bool((raw_v & (~torch.isfinite(raw_w))).any().item()):
            raise ValueError("CellBlurGrid contains non-finite width_px on valid cells")
        if bool((torch.isfinite(raw_w) & (raw_w < 0.0)).any().item()):
            raise ValueError("CellBlurGrid width_px must be non-negative")
        if not bool(torch.isfinite(raw_c).all().item()):
            raise ValueError("CellBlurGrid contains non-finite confidence values")
    valid = raw_v & torch.isfinite(raw_w) & (raw_w >= 0.0)
    sigma_px = torch.where(valid, raw_w, torch.full_like(raw_w, float("nan")))
    conf = torch.where(valid, raw_c.clamp(0.0, 1.0), torch.zeros_like(raw_c))
    w_safe = torch.where(valid, sigma_px, torch.ones_like(sigma_px))
    in_focus = torch.where(valid, sigma_px_to_focus_score(w_safe), torch.zeros_like(w_safe))
    spread_px: Optional[torch.Tensor] = None
    raw_sp_attr = getattr(grid, "spread_px", None)
    if raw_sp_attr is not None:
        sp_arr = np.asarray(raw_sp_attr, dtype=np.float32)
        if sp_arr.shape != w_arr.shape:
            raise ValueError(
                f"CellBlurGrid spread_px shape mismatch: spread_px={sp_arr.shape}, width_px={w_arr.shape}"
            )
        raw_sp = torch.from_numpy(np.ascontiguousarray(sp_arr)).to(device=device, dtype=torch.float32)
        if device.type != "meta":
            if bool(torch.isinf(raw_sp).any().item()):
                raise ValueError("CellBlurGrid contains ±Inf spread_px values")
            if bool((raw_v & (~torch.isfinite(raw_sp))).any().item()):
                raise ValueError("CellBlurGrid contains non-finite spread_px on valid cells")
            if bool((torch.isfinite(raw_sp) & (raw_sp < 0.0)).any().item()):
                raise ValueError("CellBlurGrid spread_px must be non-negative")
        spread_px = torch.where(valid, raw_sp, torch.full_like(raw_sp, float("nan")))
    return _validate_focus_map(
        FocusMapData(
            in_focus=in_focus,
            confidence=conf,
            valid=valid,
            cell_px=c_px,
            sigma_px=sigma_px,
            source_format=source_format,
            motion_compensated=True,
            blur_width_result=blur_width_result,
            spread_px=spread_px,
        )
    )


def _unpack_focus_map_bytes(
    raw_bytes: bytes,
    grid_hw: Tuple[int, int],
    cell_px: int,
    device: torch.device,
    source_format: str,
) -> FocusMapData:
    """Unpack VP-V 8-byte-per-block `FocusMap::Pack` CPU payload (`<HhHH` per block)."""
    ch, cw = int(grid_hw[0]), int(grid_hw[1])
    if ch <= 0 or cw <= 0:
        raise ValueError(f"kFocusMap grid_hw dimensions must be positive, got ({ch}, {cw})")
    if int(cell_px) <= 0:
        raise ValueError(f"kFocusMap cell_px must be positive, got {cell_px}")
    expected = ch * cw * FOCUS_MAP_BYTES_PER_BLOCK
    if len(raw_bytes) != expected:
        raise ValueError(
            f"kFocusMap packed byte length {len(raw_bytes)} != expected {expected} for grid ({ch}, {cw})"
        )
    dt = np.dtype([("defocus", "<u2"), ("delta", "<i2"), ("confidence", "<u2"), ("flags", "<u2")])
    arr = np.frombuffer(raw_bytes, dtype=dt).reshape(ch, cw)
    defocus = torch.from_numpy((arr["defocus"].astype(np.float32)) / 65535.0).to(device)
    delta = torch.from_numpy((arr["delta"].astype(np.float32)) / 32767.0).to(device)
    confidence = torch.from_numpy((arr["confidence"].astype(np.float32)) / 65535.0).to(device)
    flags = torch.from_numpy(arr["flags"].astype(np.int32)).to(device)
    valid = (flags & int(FocusMapFlag.VALID)) != 0
    in_focus = (1.0 - defocus).clamp(0.0, 1.0)
    return _validate_focus_map(
        FocusMapData(
            in_focus=in_focus,
            confidence=confidence.clamp(0.0, 1.0),
            valid=valid,
            cell_px=int(cell_px),
            delta=delta.clamp(-1.0, 1.0),
            flags=flags,
            sigma_px=None,
            source_format=source_format,
        )
    )


def load_focus_map(
    source: Union[
        BlurWidthResult, CellBlurGrid, FocusMapData, Mapping[str, Any], torch.Tensor, np.ndarray, bytes, bytearray, str, os.PathLike
    ],
    *,
    device: Optional[torch.device] = None,
    cell_px: int = FOCUS_MAP_CELL_PX,
    grid_hw: Optional[Tuple[int, int]] = None,
    is_defocus: bool = False,
) -> FocusMapData:
    """Load and validate a shared focus/blur-width map (`BlurWidthResult`, `CellBlurGrid`, or `kFocusMap`).

    When `device is None`, infers the target device from tensor-backed `source`, defaulting to CPU
    only for non-tensor inputs (BlurWidthResult, CellBlurGrid, files, numpy arrays, raw bytes).
    Fails loudly on missing/corrupt/shape-mismatched/non-finite inputs (never silently invents a fallback).
    """
    dev = _infer_target_device(device, source)

    if _is_blur_width_result(source):
        return _cell_blur_grid_to_focus_map(source.cells_16px, dev, "blur_width", blur_width_result=source)

    if _is_cell_blur_grid(source):
        return _cell_blur_grid_to_focus_map(source, dev, "blur_width_cells", blur_width_result=None)

    if isinstance(source, FocusMapData):
        fm = source.to(dev)
        return _validate_focus_map(fm)

    if isinstance(source, (bytes, bytearray, memoryview)):
        if grid_hw is None:
            raise ValueError("grid_hw=(CH, CW) is required to unpack raw kFocusMap 8-byte blocks")
        return _unpack_focus_map_bytes(bytes(source), grid_hw, cell_px, dev, "packed_bytes")

    if isinstance(source, (str, os.PathLike)):
        path_str = os.fspath(source)
        if not os.path.isfile(path_str):
            raise FileNotFoundError(f"kFocusMap file not found: {path_str}")
        ext = os.path.splitext(path_str)[1].lower()
        meta_path = os.path.splitext(path_str)[0] + "_meta.json"
        meta: Dict[str, Any] = {}
        if os.path.isfile(meta_path):
            with open(meta_path, "r", encoding="utf-8") as fh:
                meta = json.load(fh)
        eff_cell_px = int(meta.get("cell_px", cell_px))
        eff_is_defocus = bool(meta.get("is_defocus", is_defocus))
        eff_grid_hw = tuple(meta["grid_hw"]) if ("grid_hw" in meta and grid_hw is None) else grid_hw
        if ext in (".bin", ".raw"):
            if eff_grid_hw is None:
                raise ValueError(f"grid_hw or sibling _meta.json required to read packed {path_str}")
            with open(path_str, "rb") as fh:
                raw_b = fh.read()
            return _unpack_focus_map_bytes(raw_b, eff_grid_hw, eff_cell_px, dev, "file_bin")
        if ext == ".npz":
            with np.load(path_str, allow_pickle=False) as z:
                d = {k: z[k] for k in z.files}
            if "cell_px" not in d:
                d["cell_px"] = eff_cell_px
            fm = load_focus_map(d, device=dev, cell_px=eff_cell_px, grid_hw=eff_grid_hw, is_defocus=eff_is_defocus)
            fm.source_format = "file_npz"
            return fm
        if ext == ".npy":
            arr = np.load(path_str, allow_pickle=False)
            fm = load_focus_map(arr, device=dev, cell_px=eff_cell_px, grid_hw=eff_grid_hw, is_defocus=eff_is_defocus)
            fm.source_format = "file_npy"
            return fm
        raise ValueError(f"Unsupported kFocusMap file extension {ext!r} for {path_str}")

    if isinstance(source, Mapping):
        if "in_focus" in source:
            in_f = torch.as_tensor(source["in_focus"], dtype=torch.float32, device=dev)
        elif "defocus" in source:
            in_f = 1.0 - torch.as_tensor(source["defocus"], dtype=torch.float32, device=dev)
        else:
            raise KeyError("kFocusMap mapping must contain either 'in_focus' or 'defocus'")
        if "confidence" not in source:
            raise KeyError("kFocusMap mapping must contain 'confidence'")
        conf = torch.as_tensor(source["confidence"], dtype=torch.float32, device=dev)
        if in_f.ndim != 2 or conf.shape != in_f.shape:
            raise ValueError(f"kFocusMap shape mismatch: in_focus={tuple(in_f.shape)}, confidence={tuple(conf.shape)}")
        flags = (
            torch.as_tensor(source["flags"], dtype=torch.int32, device=dev)
            if source.get("flags") is not None
            else None
        )
        if source.get("valid") is not None:
            valid = torch.as_tensor(source["valid"], dtype=torch.bool, device=dev)
        elif flags is not None:
            valid = (flags & int(FocusMapFlag.VALID)) != 0
        else:
            valid = torch.isfinite(in_f) & torch.isfinite(conf) & (conf > 0.0)
        delta = (
            torch.as_tensor(source["delta"], dtype=torch.float32, device=dev)
            if source.get("delta") is not None
            else None
        )
        sigma_px = (
            torch.as_tensor(source["sigma_px"], dtype=torch.float32, device=dev)
            if source.get("sigma_px") is not None
            else None
        )
        spread_px = (
            torch.as_tensor(source["spread_px"], dtype=torch.float32, device=dev)
            if source.get("spread_px") is not None
            else None
        )
        c_px = int(np.asarray(source["cell_px"]).item()) if "cell_px" in source else int(cell_px)
        fm_map = FocusMapData(
            in_focus=in_f,
            confidence=conf,
            valid=valid,
            cell_px=c_px,
            delta=delta,
            flags=flags,
            sigma_px=sigma_px,
            source_format="mapping",
            motion_compensated=bool(source.get("motion_compensated", False)),
            spread_px=spread_px,
        )
        _validate_focus_map(fm_map)
        fm_map.in_focus = fm_map.in_focus.clamp(0.0, 1.0)
        fm_map.confidence = fm_map.confidence.clamp(0.0, 1.0)
        return fm_map

    if isinstance(source, np.ndarray):
        if source.dtype == np.uint8:
            if source.ndim == 3 and source.shape[-1] == FOCUS_MAP_BYTES_PER_BLOCK:
                return _unpack_focus_map_bytes(
                    source.tobytes(), (source.shape[0], source.shape[1]), cell_px, dev, "packed_uint8"
                )
            if source.ndim == 1 and grid_hw is not None:
                return _unpack_focus_map_bytes(source.tobytes(), grid_hw, cell_px, dev, "packed_uint8")
        t = torch.from_numpy(np.ascontiguousarray(source)).to(device=dev, dtype=torch.float32)
    elif torch.is_tensor(source):
        if source.dtype == torch.uint8 and source.ndim == 3 and source.shape[-1] == FOCUS_MAP_BYTES_PER_BLOCK:
            return _unpack_focus_map_bytes(
                source.detach().cpu().numpy().tobytes(), (source.shape[0], source.shape[1]), cell_px, dev, "packed_uint8"
            )
        t = source.to(device=dev, dtype=torch.float32)
    else:
        raise TypeError(f"Unsupported kFocusMap source type: {type(source).__name__}")

    if t.device.type != "meta" and not bool(torch.isfinite(t).all().item()):
        raise ValueError("kFocusMap tensor contains non-finite values")
    if t.ndim != 3:
        raise ValueError(f"Expected 3D kFocusMap tensor (CH, CW, 2|4) or (2, CH, CW), got shape {tuple(t.shape)}")
    if t.shape[-1] == 2:
        ch0, conf = t[..., 0], t[..., 1]
        in_f = (1.0 - ch0) if is_defocus else ch0
        valid = conf > 0.0
        return _validate_focus_map(
            FocusMapData(
                in_focus=in_f.clamp(0.0, 1.0),
                confidence=conf.clamp(0.0, 1.0),
                valid=valid,
                cell_px=int(cell_px),
                source_format="tensor_hwc2",
            )
        )
    if t.shape[0] == 2:
        ch0, conf = t[0], t[1]
        in_f = (1.0 - ch0) if is_defocus else ch0
        valid = conf > 0.0
        return _validate_focus_map(
            FocusMapData(
                in_focus=in_f.clamp(0.0, 1.0),
                confidence=conf.clamp(0.0, 1.0),
                valid=valid,
                cell_px=int(cell_px),
                source_format="tensor_chw2",
            )
        )
    if t.shape[-1] == 4:
        defocus, delta, conf, fl_f = t[..., 0], t[..., 1], t[..., 2], t[..., 3]
        flags = fl_f.round().to(torch.int32)
        valid = (flags & int(FocusMapFlag.VALID)) != 0
        return _validate_focus_map(
            FocusMapData(
                in_focus=(1.0 - defocus).clamp(0.0, 1.0),
                confidence=conf.clamp(0.0, 1.0),
                valid=valid,
                cell_px=int(cell_px),
                delta=delta.clamp(-1.0, 1.0),
                flags=flags,
                source_format="tensor_hwc4",
            )
        )
    raise ValueError(f"Unrecognized kFocusMap tensor shape {tuple(t.shape)}")


# ==============================================================================
# Separable Gaussian & Filter Helpers (Pure GPU-Friendly PyTorch)
# ==============================================================================
def _gaussian_1d(sigma: float, device: torch.device, radius: Optional[int] = None) -> torch.Tensor:
    s = float(sigma)
    if s <= _NUM_EPS:
        return torch.ones(1, dtype=torch.float32, device=device)
    r = int(math.ceil(3.0 * s)) if radius is None else int(radius)
    x = torch.arange(-r, r + 1, dtype=torch.float32, device=device)
    k = torch.exp(-0.5 * (x / s) ** 2)
    return k / k.sum().clamp(min=_NUM_EPS)


def _gaussian_deriv1_1d(sigma: float, device: torch.device, radius: Optional[int] = None) -> torch.Tensor:
    """Exact 1D Gaussian first derivative `d/dx G_sigma(x)` (continuous normalized)."""
    s = max(float(sigma), _NUM_EPS)
    r = int(math.ceil(3.0 * s)) if radius is None else int(radius)
    x = torch.arange(-r, r + 1, dtype=torch.float32, device=device)
    g = torch.exp(-0.5 * (x / s) ** 2)
    g = g / g.sum().clamp(min=_NUM_EPS)
    k = -(x / (s * s)) * g
    # Enforce exact zero DC response (antisymmetric around 0)
    k = k - k.mean()
    return k


def _gaussian_deriv2_1d(sigma: float, device: torch.device, radius: Optional[int] = None) -> torch.Tensor:
    """Exact 1D Gaussian second derivative `d^2/dx^2 G_sigma(x)` with zero DC response."""
    s = max(float(sigma), _NUM_EPS)
    r = int(math.ceil(3.0 * s)) if radius is None else int(radius)
    x = torch.arange(-r, r + 1, dtype=torch.float32, device=device)
    g = torch.exp(-0.5 * (x / s) ** 2)
    g = g / g.sum().clamp(min=_NUM_EPS)
    k = ((x * x) / (s ** 4) - 1.0 / (s * s)) * g
    k = k - k.mean()
    return k


def _conv_sep_2d(img_bchw: torch.Tensor, kx: torch.Tensor, ky: torch.Tensor) -> torch.Tensor:
    """Separable 2D convolution on `(B, C, H, W)` with replicate border padding."""
    rx = kx.numel() // 2
    ry = ky.numel() // 2
    c = img_bchw.shape[1]
    out = Fn.pad(img_bchw, (rx, rx, ry, ry), mode="replicate")
    wx = kx.view(1, 1, 1, -1).expand(c, 1, 1, -1)
    wy = ky.view(1, 1, -1, 1).expand(c, 1, -1, 1)
    out = Fn.conv2d(out, wx, groups=c)
    out = Fn.conv2d(out, wy, groups=c)
    return out


def _gaussian_blur_2d(img_hw: torch.Tensor, sigma: float) -> torch.Tensor:
    if sigma <= _NUM_EPS:
        return img_hw
    k = _gaussian_1d(sigma, img_hw.device)
    return _conv_sep_2d(img_hw[None, None], k, k)[0, 0]


def _motion_blur_2d(img_hw: torch.Tensor, vx: float, vy: float, shutter_duty: float = DEFAULT_SHUTTER_DUTY) -> torch.Tensor:
    """Apply an exact 1D directional box shutter blur of length `tau * |v|` along `v = (vx, vy)`."""
    lx = float(shutter_duty) * float(vx)
    ly = float(shutter_duty) * float(vy)
    length = math.hypot(lx, ly)
    if length <= _NUM_EPS:
        return img_hw
    H, W = img_hw.shape[-2:]
    dev = img_hw.device
    # Use >= 2*ceil(length)+1 quadrature taps so box variance L^2/12 is accurately represented
    n_taps = max(5, 2 * int(math.ceil(length)) + 1)
    if n_taps % 2 == 0:
        n_taps += 1
    # Midpoint rule over [-0.5, +0.5] matches continuous box variance (L^2/12) to O(1/n_taps^2)
    u = (torch.arange(n_taps, dtype=torch.float32, device=dev) + 0.5) / float(n_taps) - 0.5
    yy, xx = torch.meshgrid(
        torch.arange(H, dtype=torch.float32, device=dev) + 0.5,
        torch.arange(W, dtype=torch.float32, device=dev) + 0.5,
        indexing="ij",
    )
    acc = torch.zeros_like(img_hw, dtype=torch.float32)
    src = img_hw.float()[None, None]
    for k_i in range(n_taps):
        uk = float(u[k_i].item())
        gx = ((xx + uk * lx) * 2.0 / float(W)) - 1.0
        gy = ((yy + uk * ly) * 2.0 / float(H)) - 1.0
        grid = torch.stack([gx, gy], dim=-1)[None]
        acc = acc + Fn.grid_sample(src, grid, mode="bilinear", padding_mode="border", align_corners=False)[0, 0]
    return acc / float(n_taps)


def _sobel_3x3(img_hw: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
    """Exact 3x3 Sobel gradients `(gx, gy)` matching `FocusMap.h:67` (weights 1, 2, 1)."""
    dev = img_hw.device
    dt = torch.float64 if img_hw.dtype == torch.float64 else torch.float32
    d1 = torch.tensor([-1.0, 0.0, 1.0], dtype=dt, device=dev)
    s1 = torch.tensor([1.0, 2.0, 1.0], dtype=dt, device=dev)
    x = img_hw.to(dtype=dt)[None, None]
    gx = _conv_sep_2d(x, d1, s1)[0, 0]
    gy = _conv_sep_2d(x, s1, d1)[0, 0]
    return gx, gy


def _dilate_4conn(mask_hw: torch.Tensor) -> torch.Tensor:
    """Strict 4-connected cross dilation (center | up | down | left | right) for crisp 1-px boundaries."""
    p = Fn.pad(mask_hw[None, None].float(), (1, 1, 1, 1), mode="constant", value=0.0)[0, 0] > 0.5
    return p[1:-1, 1:-1] | p[:-2, 1:-1] | p[2:, 1:-1] | p[1:-1, :-2] | p[1:-1, 2:]


def compute_vpv_focus_map_v2_ref(
    Y_full: torch.Tensor,
    *,
    sigma_grain: float = 0.0,
    cell_px: int = FOCUS_MAP_CELL_PX,
) -> FocusMapData:
    """Pure-PyTorch reference of VP-V `kFocusMap` v2 edge law (`FocusMap.h:76-101`).

    Provided for the motion-blur leakage diagnostic probe and unit tests. Production
    Station 3 switches consume the precomputed shared `kFocusMap` product read-only.

    - Exact `FocusMap.h:272,278` pixel-to-block mapping `(y // cell_px, x // cell_px)` with
      partial-block coverage measured against each block's active in-frame area.
    - Centered float64 block variance & float64 Sobel accumulation (immune to high-DC HDR
      cancellation).
    - Strict NaN/Inf isolation: any block containing non-finite pixels is invalidated (never
      trusted, matching `FocusMap.h:83`), while clean blocks exclude tainted border Sobel
      stencils and remain strictly finite.
    - Normalized float `[0, 1]` inputs (`min >= 0.0`, `max <= 1.0`, `max > min`, `sigma_grain <= 1.0`)
      are scaled cleanly to the `FocusMap.h` 10-bit code contract (`* 1023.0`) and marked in
      `source_format`.
    """
    if Y_full.ndim != 2:
        raise ValueError(f"Expected 2D full-res luma Y_full (H4, W4), got shape {tuple(Y_full.shape)}")
    sg_val = float(sigma_grain)
    if not math.isfinite(sg_val) or sg_val < 0.0:
        raise ValueError(f"sigma_grain must be finite and >= 0.0, got {sigma_grain!r}")
    b = int(cell_px)
    if b <= 0:
        raise ValueError(f"cell_px must be positive, got {cell_px}")
    dev = Y_full.device
    H4, W4 = Y_full.shape
    ch = (H4 + b - 1) // b
    cw = (W4 + b - 1) // b
    pad_h = ch * b - H4
    pad_w = cw * b - W4

    Y_d = Y_full.to(dtype=torch.float64)
    y_fin = torch.isfinite(Y_d)
    Y_safe = torch.where(y_fin, Y_d, torch.zeros_like(Y_d))

    # Detect normalized [0, 1] float luminance under exact unit-interval contract bounds and convert
    # to FocusMap.h's 10-bit [0, 1023] contract (flat [0, 1], 10-bit [0, 1023], and HDR stay unscaled).
    is_unit_float = False
    if Y_full.is_floating_point() and bool(y_fin.any()):
        y_fin_vals = Y_d[y_fin]
        y_min = float(y_fin_vals.min().item())
        y_max = float(y_fin_vals.max().item())
        if y_min >= 0.0 and y_max <= 1.0 and (y_max - y_min) > 0.0 and sg_val <= 1.0:
            is_unit_float = True
            Y_safe = Y_safe * FOCUS_10BIT_FULL_SCALE
            sg_eff = sg_val * FOCUS_10BIT_FULL_SCALE
        else:
            sg_eff = sg_val
    else:
        sg_eff = sg_val

    # Track 3x3 Sobel stencil finiteness so localized NaN/Inf never leaks into neighbor blocks
    sobel_fin = Fn.max_pool2d((~y_fin)[None, None].float(), 3, 1, 1)[0, 0] < 0.5

    # Exact 3x3 Sobel |G|^2 and |G|^4 in float64 (FocusMap.h:67-69,266)
    gx, gy = _sobel_3x3(Y_safe)
    g2 = torch.where(sobel_fin, gx * gx + gy * gy, torch.zeros_like(gx))
    g4 = g2 * g2

    def _pad_blk(t: torch.Tensor) -> torch.Tensor:
        if pad_h > 0 or pad_w > 0:
            t = Fn.pad(t[None, None], (0, pad_w, 0, pad_h), mode="constant", value=0.0)[0, 0]
        return t.view(ch, b, cw, b)

    in_frame_blk = _pad_blk(torch.ones((H4, W4), dtype=torch.float64, device=dev))
    fin_blk = _pad_blk(y_fin.to(torch.float64))
    y_blk = _pad_blk(Y_safe)

    in_frame_cnt = in_frame_blk.sum(dim=(1, 3))
    valid_cnt = fin_blk.sum(dim=(1, 3))
    # Per FocusMap.h: coverage is valid pixels divided by the block's active in-frame area (NOT b*b!)
    coverage = valid_cnt / in_frame_cnt.clamp(min=1.0)
    # Any block containing non-finite source pixels is invalidated (matching FocusMap.h:83)
    blk_all_finite = (in_frame_cnt - valid_cnt) < 0.5

    sum2 = _pad_blk(g2).sum(dim=(1, 3))
    sum4 = _pad_blk(g4).sum(dim=(1, 3))

    # Centered float64 block variance: mean((Y - y_mean)^2) — zero float32 HDR cancellation!
    y_mean = (y_blk * fin_blk).sum(dim=(1, 3)) / valid_cnt.clamp(min=1.0)
    y_centered = (y_blk - y_mean[:, None, :, None]) * fin_blk
    var_blk = (y_centered * y_centered).sum(dim=(1, 3)) / valid_cnt.clamp(min=1.0)

    n_var = sg_eff * sg_eff
    total = (var_blk - n_var).clamp(min=0.0)
    peak = torch.where(sum2 > 0.0, sum4 / sum2.clamp(min=_NUM_EPS_F64), torch.zeros_like(sum2))
    sharp = (peak - SOBEL_PEAK_NOISE_GAIN * n_var).clamp(min=0.0)
    ratio = sharp / (SOBEL_PEAK_NOISE_GAIN * total + FOCUS_RATIO_EPS)

    valid = blk_all_finite & (coverage >= FOCUS_MIN_COVERAGE) & torch.isfinite(ratio) & torch.isfinite(total)
    in_focus = torch.where(
        valid,
        _linear_ramp(ratio.float(), FOCUS_EDGE_LO, FOCUS_EDGE_HI),
        torch.zeros((ch, cw), dtype=torch.float32, device=dev),
    )
    confidence = torch.where(
        valid,
        _linear_ramp(total.float(), FOCUS_ENERGY_LO, FOCUS_ENERGY_HI),
        torch.zeros((ch, cw), dtype=torch.float32, device=dev),
    )
    flags = torch.where(
        valid,
        torch.full((ch, cw), int(FocusMapFlag.VALID), dtype=torch.int32, device=dev),
        torch.zeros((ch, cw), dtype=torch.int32, device=dev),
    )
    return FocusMapData(
        in_focus=in_focus,
        confidence=confidence,
        valid=valid,
        cell_px=b,
        flags=flags,
        source_format="vpv_v2_ref_unit_to_10bit" if is_unit_float else "vpv_v2_ref",
    )


# ==============================================================================
# 1. Motion-Blur Leakage Diagnostic (`probe_focus_motion_blur_leakage`)
# ==============================================================================
@dataclass
class MotionBlurLeakageReport:
    """Objective result of probing whether a `kFocusMap` separates optical vs directional motion blur."""

    motion_blur_leaks: bool
    leakage_ratio: float
    in_focus_sharp: float
    in_focus_optical: float
    in_focus_motion: float
    conf_sharp: float
    conf_optical: float
    conf_motion: float
    test_sigma_opt_px: float
    test_motion_vec_px: Tuple[float, float]
    test_blur_len_px: float
    shutter_duty: float
    recommended_motion_speed_gate_px: float  # Full-res px/frame; inf if map separates motion blur
    gradient_anisotropy_optical: float  # |G_par|^2 / (|G_par|^2 + |G_perp|^2), ~0.5 for optical
    gradient_anisotropy_motion: float  # << 0.5 for directional motion blur along v
    summary: str


def _make_dual_orientation_probe_target(
    size_px: int,
    cell_px: int,
    motion_angle_rad: float,
    device: torch.device,
) -> torch.Tensor:
    """Create a deterministic dual-orientation step-edge target (period `2 * cell_px`):
      - Half the blocks carry crisp step edges perpendicular to `v` (smeared by motion along `v`);
      - Half the blocks carry crisp step edges parallel to `v` (preserved by motion along `v`).

    An isotropic focus map (such as VP-V `kFocusMap` v2) leaks motion blur across the perpendicular
    blocks (~50% leakage ratio), whereas a motion-aware map that scores strictly perpendicular to `v`
    (marking smeared blocks low-confidence) cleanly passes with ~0% leakage.
    """
    n = int(size_px)
    yy, xx = torch.meshgrid(
        torch.arange(n, dtype=torch.float32, device=device),
        torch.arange(n, dtype=torch.float32, device=device),
        indexing="ij",
    )
    ux = math.cos(float(motion_angle_rad))
    uy = math.sin(float(motion_angle_rad))
    px = -uy
    py = ux
    period = float(max(2 * int(cell_px), 16))
    s_par = xx * ux + yy * uy
    s_perp = xx * px + yy * py
    # Edges perpendicular to `v` (vary along `v_hat`) vs edges parallel to `v` (vary along `v_perp`)
    pat_perp_to_v = (torch.sin(2.0 * math.pi * (s_par + 0.25 * period) / period) >= 0.0).float()
    pat_par_to_v = (torch.sin(2.0 * math.pi * (s_perp + 0.25 * period) / period) >= 0.0).float()
    top_half = yy < (n // 2)
    pat = torch.where(top_half, pat_perp_to_v, pat_par_to_v)
    return 320.0 + 360.0 * pat


def _gradient_anisotropy_along_v(Y_full: torch.Tensor, vx: float, vy: float) -> float:
    """Fraction of gradient energy parallel to `v` (`~0.5` isotropic, `<< 0.5` under motion blur along `v`)."""
    gx, gy = _sobel_3x3(Y_full)
    # Exclude outer border halo from boundary padding
    h, w = Y_full.shape[-2:]
    m = max(4, min(h, w) // 8)
    gx_i = gx[m : h - m, m : w - m]
    gy_i = gy[m : h - m, m : w - m]
    vmag = max(math.hypot(vx, vy), _NUM_EPS)
    ux, uy = vx / vmag, vy / vmag
    g_par = gx_i * ux + gy_i * uy
    g_perp = -gx_i * uy + gy_i * ux
    e_par = float((g_par * g_par).mean().item())
    e_perp = float((g_perp * g_perp).mean().item())
    return e_par / max(e_par + e_perp, _NUM_EPS)


def probe_focus_motion_blur_leakage(
    *,
    focus_map_fn: Optional[Callable[[torch.Tensor, float], FocusMapData]] = None,
    fm_sharp: Optional[FocusMapData] = None,
    fm_optical: Optional[FocusMapData] = None,
    fm_motion: Optional[FocusMapData] = None,
    test_sigma_opt_px: float = 2.5,
    motion_angle_rad: float = 0.0,
    shutter_duty: float = DEFAULT_SHUTTER_DUTY,
    sigma_grain: float = 0.0,
    cell_px: int = FOCUS_MAP_CELL_PX,
    probe_cells: int = 8,
    device: Optional[torch.device] = None,
) -> MotionBlurLeakageReport:
    """Measure objectively whether a `kFocusMap` separates optical defocus from directional motion blur.

    Compares three matched physical conditions:
      1. Sharp static target (`sigma_opt = 0`, `v = 0`);
      2. Isotropic optical Gaussian defocus (`sigma_opt = test_sigma_opt_px`, `v = 0`);
      3. Variance-matched directional motion blur (`L = sqrt(12) * test_sigma_opt_px` along `v`,
         so 1D box PSF variance `L^2/12 == test_sigma_opt_px^2`).

    If directional motion blur drops `in_focus` by `>= 0.5 * FOCUS_CHANGE_THRESHOLD` or
    `>= 0.25` of the optical blur drop, `motion_blur_leaks` is flagged `True` and a shutter-physics
    safe motion-speed gate `v_gate = sqrt(3) / tau` (where `sigma_mot = 0.5 * FOCUS_SHARP_SIGMA_PX`)
    is recommended.
    """
    dev = _infer_target_device(device, fm_sharp, fm_optical, fm_motion)
    tau = float(shutter_duty)
    if not math.isfinite(tau) or tau <= 0.0:
        raise ValueError(f"shutter_duty must be finite and > 0.0, got {shutter_duty!r}")
    sg_val = float(sigma_grain)
    if not math.isfinite(sg_val) or sg_val < 0.0:
        raise ValueError(f"sigma_grain must be finite and >= 0.0, got {sigma_grain!r}")
    sig_opt_in = float(test_sigma_opt_px)
    if not math.isfinite(sig_opt_in) or sig_opt_in <= 0.0:
        raise ValueError(f"test_sigma_opt_px must be finite and > 0.0, got {test_sigma_opt_px!r}")
    if int(cell_px) <= 0:
        raise ValueError(f"cell_px must be positive, got {cell_px}")
    sig_opt = max(sig_opt_in, 1.0)
    blur_len = BOX_PSF_STD_DIVISOR * sig_opt
    speed_px = blur_len / tau
    vx = speed_px * math.cos(float(motion_angle_rad))
    vy = speed_px * math.sin(float(motion_angle_rad))

    grad_aniso_opt = 0.5
    grad_aniso_mot = 0.5
    if fm_sharp is None or fm_optical is None or fm_motion is None:
        size_px = max(4, int(probe_cells)) * int(cell_px)
        y_sharp = _make_dual_orientation_probe_target(size_px, cell_px, motion_angle_rad, dev)
        y_opt = _gaussian_blur_2d(y_sharp, sig_opt)
        y_mot = _motion_blur_2d(y_sharp, vx, vy, shutter_duty=tau)
        grad_aniso_opt = _gradient_anisotropy_along_v(y_opt, vx, vy)
        grad_aniso_mot = _gradient_anisotropy_along_v(y_mot, vx, vy)
        fn = focus_map_fn if focus_map_fn is not None else (
            lambda y, sg: compute_vpv_focus_map_v2_ref(y, sigma_grain=sg, cell_px=cell_px)
        )
        fm_sharp = load_focus_map(fn(y_sharp, float(sigma_grain)), device=dev, cell_px=cell_px)
        fm_optical = load_focus_map(fn(y_opt, float(sigma_grain)), device=dev, cell_px=cell_px)
        fm_motion = load_focus_map(fn(y_mot, float(sigma_grain)), device=dev, cell_px=cell_px)
    else:
        fm_sharp = load_focus_map(fm_sharp, device=dev, cell_px=cell_px)
        fm_optical = load_focus_map(fm_optical, device=dev, cell_px=cell_px)
        fm_motion = load_focus_map(fm_motion, device=dev, cell_px=cell_px)

    def _interior_mean(fm: FocusMapData) -> Tuple[float, float]:
        ch, cw = fm.in_focus.shape
        m_y = 1 if ch >= 4 else 0
        m_x = 1 if cw >= 4 else 0
        inf = fm.in_focus[m_y : ch - m_y, m_x : cw - m_x]
        cnf = fm.confidence[m_y : ch - m_y, m_x : cw - m_x]
        vld = fm.valid[m_y : ch - m_y, m_x : cw - m_x] & (cnf >= FOCUS_MIN_CONFIDENCE)
        if bool(vld.any()):
            return float(inf[vld].mean().item()), float(cnf[vld].mean().item())
        return float(inf.mean().item()), float(cnf.mean().item())

    f_sharp, c_sharp = _interior_mean(fm_sharp)
    f_opt, c_opt = _interior_mean(fm_optical)
    f_mot, c_mot = _interior_mean(fm_motion)

    opt_drop = max(f_sharp - f_opt, 0.0)
    mot_drop = max(f_sharp - f_mot, 0.0)
    leakage_ratio = mot_drop / max(opt_drop, _NUM_EPS) if opt_drop > _NUM_EPS else (1.0 if mot_drop > 0.0 else 0.0)
    leaks = bool(mot_drop >= 0.5 * FOCUS_CHANGE_THRESHOLD or leakage_ratio >= FOCUS_CHANGE_THRESHOLD)

    # Derived motion-speed gate: keep motion-blur std <= 0.5 * FOCUS_SHARP_SIGMA_PX (0.5 px)
    # sigma_mot = tau * |v| / sqrt(12) <= 0.5  ==>  |v| <= sqrt(3) / tau
    v_gate = (0.5 * FOCUS_SHARP_SIGMA_PX * BOX_PSF_STD_DIVISOR) / tau if leaks else float("inf")
    summary = (
        f"motion_blur_leaks={leaks} (leakage_ratio={leakage_ratio:.3f}, "
        f"in_focus sharp={f_sharp:.3f} -> optical={f_opt:.3f} vs motion={f_mot:.3f}, "
        f"grad_aniso opt={grad_aniso_opt:.3f} vs mot={grad_aniso_mot:.3f}, "
        f"recommended_v_gate={v_gate:.2f} full-res px/frame at tau={tau:.2f})"
    )
    return MotionBlurLeakageReport(
        motion_blur_leaks=leaks,
        leakage_ratio=leakage_ratio,
        in_focus_sharp=f_sharp,
        in_focus_optical=f_opt,
        in_focus_motion=f_mot,
        conf_sharp=c_sharp,
        conf_optical=c_opt,
        conf_motion=c_mot,
        test_sigma_opt_px=sig_opt,
        test_motion_vec_px=(vx, vy),
        test_blur_len_px=blur_len,
        shutter_duty=tau,
        recommended_motion_speed_gate_px=v_gate,
        gradient_anisotropy_optical=grad_aniso_opt,
        gradient_anisotropy_motion=grad_aniso_mot,
        summary=summary,
    )


# ==============================================================================
# Shared Resampling & Motion Helpers
# ==============================================================================
def _motion_to_full_px(v: torch.Tensor, motion_unit: str) -> torch.Tensor:
    if motion_unit == "full_px":
        return v.float()
    if motion_unit == "half_px":
        return v.float() * 2.0
    raise ValueError(f"Unknown motion_unit {motion_unit!r}; expected 'full_px' or 'half_px'")


def _resample_scalar_nearest_or_area(t_hw: torch.Tensor, target_hw: Tuple[int, int]) -> torch.Tensor:
    th, tw = int(target_hw[0]), int(target_hw[1])
    if tuple(t_hw.shape[-2:]) == (th, tw):
        return t_hw
    if t_hw.dtype == torch.bool:
        return Fn.interpolate(t_hw[None, None].float(), size=(th, tw), mode="nearest")[0, 0] > 0.5
    if t_hw.dtype in (torch.int8, torch.int16, torch.int32, torch.int64, torch.uint8):
        return Fn.interpolate(t_hw[None, None].float(), size=(th, tw), mode="nearest")[0, 0].to(t_hw.dtype)
    mode = "area" if (t_hw.shape[-2] >= th and t_hw.shape[-1] >= tw) else "bilinear"
    if mode == "bilinear":
        return Fn.interpolate(t_hw[None, None].float(), size=(th, tw), mode="bilinear", align_corners=False)[0, 0]
    return Fn.interpolate(t_hw[None, None].float(), size=(th, tw), mode="area")[0, 0]


def _resample_flow_2hw(v_2hw: torch.Tensor, target_hw: Tuple[int, int]) -> torch.Tensor:
    th, tw = int(target_hw[0]), int(target_hw[1])
    if v_2hw.ndim != 3 or v_2hw.shape[0] < 2:
        raise ValueError(f"Expected motion field shape (2+, H, W), got {tuple(v_2hw.shape)}")
    v2 = v_2hw[:2].float()
    if tuple(v2.shape[-2:]) == (th, tw):
        return v2
    mode = "area" if (v2.shape[-2] >= th and v2.shape[-1] >= tw) else "bilinear"
    if mode == "bilinear":
        return Fn.interpolate(v2[None], size=(th, tw), mode="bilinear", align_corners=False)[0]
    return Fn.interpolate(v2[None], size=(th, tw), mode="area")[0]


def _downsample_labels_to_cells(
    labels_hw: torch.Tensor,
    ch: int,
    cw: int,
    cell_px: int,
) -> torch.Tensor:
    """Map 2D integer/bool grid `labels_hw` to `(ch, cw)` using exact `floor(y / cell_px)` blocks.

    Whenever `(ceil(H / cell_px), ceil(W / cell_px)) == (ch, cw)` (including non-multiples such as
    `135/32 -> 5` or `108/16 -> 7`), picks the exact in-bounds block midpoint `y_mid = (y0 + y1 - 1) // 2`
    strictly inside `[cy*b, min((cy+1)*b, H))`, eliminating nearest-neighbor stretch drift across
    interior and partial edge cells.
    """
    th, tw = int(ch), int(cw)
    lh, lw = int(labels_hw.shape[-2]), int(labels_hw.shape[-1])
    if (lh, lw) == (th, tw):
        return labels_hw
    b = int(cell_px)
    dev = labels_hw.device
    if b > 0 and ((lh + b - 1) // b == th) and ((lw + b - 1) // b == tw):
        cy = torch.arange(th, dtype=torch.int64, device=dev)
        cx = torch.arange(tw, dtype=torch.int64, device=dev)
        y0 = cy * b
        y1 = (y0 + b).clamp(max=lh)
        x0 = cx * b
        x1 = (x0 + b).clamp(max=lw)
        y_mid = torch.div(y0 + y1 - 1, 2, rounding_mode="floor").clamp(0, lh - 1)
        x_mid = torch.div(x0 + x1 - 1, 2, rounding_mode="floor").clamp(0, lw - 1)
        return labels_hw[y_mid[:, None], x_mid[None, :]]
    return _resample_scalar_nearest_or_area(labels_hw, (th, tw))


def _downsample_bool_any_to_cells(
    mask_hw: torch.Tensor,
    ch: int,
    cw: int,
    cell_px: int,
) -> torch.Tensor:
    """Exact `floor(y / cell_px)` block OR-pooling of a 2D boolean mask onto `(ch, cw)`."""
    th, tw = int(ch), int(cw)
    lh, lw = int(mask_hw.shape[-2]), int(mask_hw.shape[-1])
    if (lh, lw) == (th, tw):
        return mask_hw.bool()
    b = int(cell_px)
    if b > 0 and ((lh + b - 1) // b == th) and ((lw + b - 1) // b == tw):
        pad_h = th * b - lh
        pad_w = tw * b - lw
        m = mask_hw.bool().float()
        if pad_h > 0 or pad_w > 0:
            m = Fn.pad(m[None, None], (0, pad_w, 0, pad_h), mode="constant", value=0.0)[0, 0]
        return m.view(th, b, tw, b).amax(dim=(1, 3)) > 0.5
    return _resample_scalar_nearest_or_area(mask_hw.bool(), (th, tw))


def _downsample_flow_to_cells(
    v_2hw: torch.Tensor,
    ch: int,
    cw: int,
    cell_px: int,
) -> torch.Tensor:
    """Downsample `(2, H, W)` motion field to `(2, ch, cw)` using exact `floor(y / cell_px)` blocks.

    Sibling fix to `_downsample_labels_to_cells` (Rule 2): prevents non-multiple area-interpolation
    drift AND isolates any non-finite pixel strictly to its owning `(y // cell_px, x // cell_px)` cell.
    """
    th, tw = int(ch), int(cw)
    if v_2hw.ndim != 3 or v_2hw.shape[0] < 2:
        raise ValueError(f"Expected motion field shape (2+, H, W), got {tuple(v_2hw.shape)}")
    v2 = v_2hw[:2].float()
    fh, fw = int(v2.shape[-2]), int(v2.shape[-1])
    if (fh, fw) == (th, tw):
        return v2
    b = int(cell_px)
    if b > 0 and ((fh + b - 1) // b == th) and ((fw + b - 1) // b == tw):
        dev = v2.device
        pad_h = th * b - fh
        pad_w = tw * b - fw
        px_fin = torch.isfinite(v2[0]) & torch.isfinite(v2[1])
        v_safe = torch.where(px_fin[None], v2, torch.zeros_like(v2))
        in_f = torch.ones((fh, fw), dtype=torch.float32, device=dev)
        bad_f = (~px_fin).float()
        if pad_h > 0 or pad_w > 0:
            v_safe = Fn.pad(v_safe[None], (0, pad_w, 0, pad_h), mode="constant", value=0.0)[0]
            in_f = Fn.pad(in_f[None, None], (0, pad_w, 0, pad_h), mode="constant", value=0.0)[0, 0]
            bad_f = Fn.pad(bad_f[None, None], (0, pad_w, 0, pad_h), mode="constant", value=0.0)[0, 0]
        cnt = in_f.view(th, b, tw, b).sum(dim=(1, 3)).clamp(min=1.0)
        any_bad = bad_f.view(th, b, tw, b).amax(dim=(1, 3)) > 0.5
        v_mean = v_safe.view(2, th, b, tw, b).sum(dim=(2, 4)) / cnt[None]
        return torch.where(any_bad[None], torch.full_like(v_mean, float("nan")), v_mean)
    return _resample_flow_2hw(v2, (th, tw))


def _focus_sigma_grid(fm: FocusMapData) -> torch.Tensor:
    """Return optical blur width sigma (full-res px) on the `kFocusMap` cell grid (NaN preserved on ~valid)."""
    if fm.sigma_px is not None:
        s = fm.sigma_px.float()
        return torch.where(torch.isfinite(s), s.clamp(min=0.0), s)
    return focus_score_to_sigma_px(fm.in_focus)


def _has_motion_compensated_blur_side(fm: FocusMapData) -> bool:
    """Return True when `fm` carries motion-compensated or independent optical `sigma_px`
    (not merely the legacy `kFocusMap` v2 `focus_score_to_sigma_px(in_focus)` bijection)."""
    if bool(fm.motion_compensated):
        return True
    if fm.sigma_px is None:
        return False
    if fm.sigma_px.device.type == "meta":
        return True
    vf = fm.valid & torch.isfinite(fm.sigma_px)
    if not bool(vf.any()):
        return False
    v2_sig = focus_score_to_sigma_px(fm.in_focus)
    return bool(((fm.sigma_px[vf] - v2_sig[vf]).abs() > 1e-3).any().item())


# ==============================================================================
# 2. Item 11 — `focus_split` (Station 3 Extra Vote + `optical_blur_rim_width`)
# ==============================================================================
@dataclass
class FocusSplitOutput:
    """Output of Item 11 (`focus_split`): extra separation vote & front optical rim width.

    HARD RULES (Entry #32):
      - `front_behind_opinion` is ALWAYS `None` (never claims who is in front).
      - `vote_role` is ALWAYS `"extra_vote_only"` (never stands alone).
      - Low-confidence / plain cells strictly receive `0.0` vote.
    """

    split_vote: torch.Tensor  # (CH, CW) float32 in [0, 1]
    split_vote_h: torch.Tensor  # (CH, CW-1) float32 in [0, 1] across horizontal cell borders
    split_vote_v: torch.Tensor  # (CH-1, CW) float32 in [0, 1] across vertical cell borders
    dual_owner_boundary: torch.Tensor  # (CH, CW) bool: offer both owners on boundary cells
    dual_owner_ids: Optional[torch.Tensor]  # (2, CH, CW) int64 when owner_labels supplied, else None
    piece_split_votes: Dict[Tuple[int, int], float]
    motion_gate: torch.Tensor  # (CH, CW) float32 in [0, 1]
    optical_blur_rim_width: torch.Tensor  # (H_out, W_out) float32 half-width in full-res px for rim_ramp
    front_behind_opinion: None = None
    vote_role: str = "extra_vote_only"
    card_form: str = SWITCH_CARDS["focus_split"].card_form
    card_ms_est: float = SWITCH_CARDS["focus_split"].card_ms_est
    card_ms_basis: str = SWITCH_CARDS["focus_split"].card_ms_basis
    diagnostics: Dict[str, Any] = field(default_factory=dict)


def export_front_optical_rim_width(
    focus_map: Union[BlurWidthResult, CellBlurGrid, FocusMapData],
    *,
    front_mask: Optional[torch.Tensor] = None,
    boundary_mask: Optional[torch.Tensor] = None,
    out_hw: Optional[Tuple[int, int]] = None,
) -> torch.Tensor:
    """Export optical-blur rim half-width (full-res px) of the FRONT object for Item 7 (`rim_ramp`).

    Accepts `BlurWidthResult`, `CellBlurGrid`, or `FocusMapData` (single shared `blur_width` measure,
    zero `3.464 px` saturation ceiling).

    Derivation (Rule 1): for a Gaussian occluding PSF of std `sigma_front`, the soft-share transition
    between `alpha = 0.03` and `alpha = 0.97` (matching `station6_drawing.py:213`) has exact
    half-width `Phi^-1(0.97) * sigma_front ~= 1.8808 * sigma_front`, clamped to `MAX_RIM_HALF_WIDTH_PX`
    (16.0 px, matching `station6_drawing.py:191`). Unknown / low-confidence front regions strictly emit `0.0`.
    """
    if front_mask is not None and front_mask.ndim != 2:
        raise ValueError(f"Expected 2D front_mask, got shape {tuple(front_mask.shape)}")
    if boundary_mask is not None and boundary_mask.ndim != 2:
        raise ValueError(f"Expected 2D boundary_mask, got shape {tuple(boundary_mask.shape)}")
    if out_hw is not None:
        if len(out_hw) != 2 or int(out_hw[0]) <= 0 or int(out_hw[1]) <= 0:
            raise ValueError(f"Expected positive 2-tuple out_hw=(H, W), got {out_hw!r}")

    dev = _infer_target_device(None, focus_map, front_mask, boundary_mask)
    bw_res: Optional[BlurWidthResult] = None
    if _is_blur_width_result(focus_map):
        bw_res = focus_map
        fm_data = load_focus_map(focus_map, device=dev)
    elif _is_cell_blur_grid(focus_map):
        fm_data = load_focus_map(focus_map, device=dev)
    elif isinstance(focus_map, FocusMapData):
        fm_data = _validate_focus_map(focus_map)
        dev = fm_data.in_focus.device
        if _is_blur_width_result(fm_data.blur_width_result):
            bw_res = fm_data.blur_width_result
    else:
        fm_data = load_focus_map(focus_map, device=dev)
        if _is_blur_width_result(fm_data.blur_width_result):
            bw_res = fm_data.blur_width_result

    # Full-resolution single-measure path when BlurWidthResult is available:
    if bw_res is not None:
        h_bw, w_bw = int(bw_res.height), int(bw_res.width)
        if out_hw is None:
            if front_mask is not None:
                th, tw = int(front_mask.shape[-2]), int(front_mask.shape[-1])
            elif boundary_mask is not None:
                th, tw = int(boundary_mask.shape[-2]), int(boundary_mask.shape[-1])
            else:
                th, tw = h_bw, w_bw
        else:
            th, tw = int(out_hw[0]), int(out_hw[1])

        fm_np: Optional[np.ndarray] = None
        if front_mask is not None:
            fm_bw = _resample_scalar_nearest_or_area(front_mask.to(dev).bool(), (h_bw, w_bw))
            fm_np = fm_bw.detach().cpu().numpy().astype(np.bool_, copy=False)
        bm_np: Optional[np.ndarray] = None
        if boundary_mask is not None:
            bm_bw = _resample_scalar_nearest_or_area(boundary_mask.to(dev).bool(), (h_bw, w_bw))
            bm_np = bm_bw.detach().cpu().numpy().astype(np.bool_, copy=False)

        # When front_mask is supplied without boundary_mask, fill within front_mask from confident
        # interior front pixels while keeping unknown front regions and ~front_mask strictly 0.0.
        eff_bm_np = bm_np if bm_np is not None else fm_np
        rim_in = bw_res.for_rim_ramp(front_mask=fm_np, boundary_mask=eff_bm_np)
        rim_t = torch.from_numpy(np.ascontiguousarray(rim_in.rim_half_width_px, dtype=np.float32)).to(device=dev)
        val_t = torch.from_numpy(np.ascontiguousarray(rim_in.valid, dtype=np.bool_)).to(device=dev)
        ok_t = val_t & torch.isfinite(rim_t)
        rim_bw = torch.where(
            ok_t,
            rim_t.clamp(min=0.0, max=MAX_RIM_HALF_WIDTH_PX),
            torch.zeros_like(rim_t),
        )
        if (th, tw) == (h_bw, w_bw):
            return rim_bw
        b = int(fm_data.cell_px)
        if b > 0 and ((h_bw + b - 1) // b == th) and ((w_bw + b - 1) // b == tw):
            pad_h = th * b - h_bw
            pad_w = tw * b - w_bw
            r_p = rim_bw
            v_p = ok_t.float()
            if pad_h > 0 or pad_w > 0:
                r_p = Fn.pad(r_p[None, None], (0, pad_w, 0, pad_h), mode="constant", value=0.0)[0, 0]
                v_p = Fn.pad(v_p[None, None], (0, pad_w, 0, pad_h), mode="constant", value=0.0)[0, 0]
            v_sum = v_p.view(th, b, tw, b).sum(dim=(1, 3))
            r_sum = r_p.view(th, b, tw, b).sum(dim=(1, 3))
            rim_out = torch.where(v_sum > 0.5, r_sum / v_sum.clamp(min=1.0), torch.zeros_like(v_sum))
        else:
            rim_out = _resample_scalar_nearest_or_area(rim_bw, (th, tw))
        if boundary_mask is not None:
            bm_out = _downsample_bool_any_to_cells(boundary_mask.to(dev).bool(), th, tw, int(fm_data.cell_px))
            rim_out = torch.where(bm_out, rim_out, torch.zeros_like(rim_out))
        return rim_out.clamp(min=0.0, max=MAX_RIM_HALF_WIDTH_PX)

    sigma_c = _focus_sigma_grid(fm_data)
    sig_fin_c = torch.isfinite(sigma_c)
    conf_ok_c = fm_data.valid & sig_fin_c & (fm_data.confidence >= FOCUS_MIN_CONFIDENCE)
    sig_safe_c = torch.where(conf_ok_c, sigma_c, torch.zeros_like(sigma_c))
    rim_c = torch.where(
        conf_ok_c,
        (RIM_ALPHA_97_Z * sig_safe_c).clamp(min=0.0, max=MAX_RIM_HALF_WIDTH_PX),
        torch.zeros_like(sig_safe_c),
    )

    ch, cw = rim_c.shape
    b = int(fm_data.cell_px)
    if out_hw is None:
        if front_mask is not None:
            out_hw = (int(front_mask.shape[-2]), int(front_mask.shape[-1]))
        elif boundary_mask is not None:
            out_hw = (int(boundary_mask.shape[-2]), int(boundary_mask.shape[-1]))
        else:
            out_hw = (int(ch), int(cw))

    th, tw = int(out_hw[0]), int(out_hw[1])
    exact_block_grid = ((th + b - 1) // b == ch) and ((tw + b - 1) // b == cw)

    def _cells_to_out(grid_c: torch.Tensor) -> torch.Tensor:
        if (th, tw) == (ch, cw):
            return grid_c
        if exact_block_grid:
            cy = torch.div(torch.arange(th, device=dev), b, rounding_mode="floor").clamp(0, ch - 1)
            cx = torch.div(torch.arange(tw, device=dev), b, rounding_mode="floor").clamp(0, cw - 1)
            return grid_c[cy[:, None], cx[None, :]]
        return Fn.interpolate(grid_c[None, None], size=(th, tw), mode="nearest")[0, 0]

    if front_mask is None:
        rim_out = _cells_to_out(rim_c)
        if boundary_mask is not None:
            bm = _downsample_bool_any_to_cells(boundary_mask.to(dev).bool(), th, tw, b)
            rim_out = torch.where(bm, rim_out, torch.zeros_like(rim_out))
        return rim_out

    # Sample strictly from confident interior cells of the FRONT object, propagating outward to boundary.
    fm_full = _resample_scalar_nearest_or_area(front_mask.to(dev).bool(), (th, tw))
    if exact_block_grid:
        pad_h = ch * b - th
        pad_w = cw * b - tw
        fm_i = fm_full.to(torch.int64)
        in_i = torch.ones((th, tw), dtype=torch.int64, device=dev)
        if pad_h > 0 or pad_w > 0:
            fm_i = Fn.pad(fm_i[None, None], (0, pad_w, 0, pad_h), mode="constant", value=0)[0, 0]
            in_i = Fn.pad(in_i[None, None], (0, pad_w, 0, pad_h), mode="constant", value=0)[0, 0]
        fm_cnt = fm_i.view(ch, b, cw, b).sum(dim=(1, 3))
        in_cnt = in_i.view(ch, b, cw, b).sum(dim=(1, 3))
        # Exact integer count check: strictly interior iff 100% of in-frame pixels belong to front_mask (any b!)
        strictly_interior_c = (in_cnt > 0) & (fm_cnt == in_cnt)
        front_frac_c = fm_cnt.float() / in_cnt.clamp(min=1).float()
    else:
        front_frac_c = Fn.interpolate(fm_full[None, None].float(), size=(ch, cw), mode="area")[0, 0]
        strictly_interior_c = Fn.adaptive_max_pool2d((~fm_full)[None, None].float(), (ch, cw))[0, 0] < 0.5

    # Seed strictly interior cells (100% of in-frame pixels inside front_mask) first so mixed boundary
    # cells containing sharp background never poison a blurred foreground rim! Fall back to >= 50% and
    # then > 0% ONLY when the front object has zero strictly interior confident cells.
    front_seed = strictly_interior_c & conf_ok_c
    if not bool(front_seed.any()):
        front_seed = (front_frac_c >= 0.5) & conf_ok_c
    if not bool(front_seed.any()):
        front_seed = (front_frac_c > 0.0) & conf_ok_c

    val = torch.where(front_seed, rim_c, torch.zeros_like(rim_c))
    wt = front_seed.float()
    # Fixed-pass masked 3x3 diffusion outward from confident front cells (zero Python pixel loops)
    k3 = torch.ones((1, 1, 3, 3), dtype=torch.float32, device=dev)
    for _ in range(4):
        nv = Fn.conv2d(Fn.pad(val[None, None], (1, 1, 1, 1), mode="replicate"), k3)[0, 0]
        nw = Fn.conv2d(Fn.pad(wt[None, None], (1, 1, 1, 1), mode="replicate"), k3)[0, 0]
        fill_v = torch.where(nw > _NUM_EPS, nv / nw.clamp(min=_NUM_EPS), val)
        has_new = (wt <= 0.0) & (nw > _NUM_EPS)
        val = torch.where(has_new, fill_v, val)
        wt = torch.where(has_new, torch.ones_like(wt), wt)

    rim_out = _cells_to_out(val)
    if boundary_mask is not None:
        bm = _downsample_bool_any_to_cells(boundary_mask.to(dev).bool(), th, tw, b)
        rim_out = torch.where(bm, rim_out, torch.zeros_like(rim_out))
    return rim_out


def run_focus_split(
    focus_map: Union[
        BlurWidthResult, CellBlurGrid, FocusMapData, Mapping[str, Any], torch.Tensor, np.ndarray, bytes, str, os.PathLike
    ],
    *,
    owner_labels: Optional[torch.Tensor] = None,
    motion_field: Optional[torch.Tensor] = None,
    motion_unit: str = "full_px",
    shutter_duty: float = DEFAULT_SHUTTER_DUTY,
    motion_blur_leaks: Optional[bool] = None,
    motion_speed_gate_px: Optional[float] = None,
    front_mask: Optional[torch.Tensor] = None,
    boundary_mask: Optional[torch.Tensor] = None,
    out_hw: Optional[Tuple[int, int]] = None,
    device: Optional[torch.device] = None,
) -> FocusSplitOutput:
    """Item 11 (`focus_split`): Station 3 extra separation vote from shared `blur_width` or `kFocusMap`.

    - Accepts `BlurWidthResult`, `CellBlurGrid`, or legacy `kFocusMap` v2 seamlessly.
    - When `motion_blur_leaks is None`: automatically resolves to `False` for directionally
      motion-compensated `BlurWidthResult`/`CellBlurGrid` (preventing double isotropic gating)
      and `True` for legacy `kFocusMap` v2.
    - When optical `sigma_px` is available, compares `(s1, s2)` directly via absolute & relative
      optical width separation with NO `3.464 px` saturation ceiling (`3.6 vs 7.5 px` & `0.5 vs 1.0 px`).
    - Outputs NO front/behind opinion (`front_behind_opinion = None`).
    - Exports `optical_blur_rim_width` for Item 7 (`rim_ramp`).
    """
    if owner_labels is not None and owner_labels.ndim != 2:
        raise ValueError(f"Expected 2D owner_labels, got shape {tuple(owner_labels.shape)}")
    if front_mask is not None and front_mask.ndim != 2:
        raise ValueError(f"Expected 2D front_mask, got shape {tuple(front_mask.shape)}")
    if boundary_mask is not None and boundary_mask.ndim != 2:
        raise ValueError(f"Expected 2D boundary_mask, got shape {tuple(boundary_mask.shape)}")
    if motion_field is not None and (motion_field.ndim != 3 or motion_field.shape[0] < 2):
        raise ValueError(f"Expected motion_field shape (2+, H, W), got {tuple(motion_field.shape)}")
    tau = float(shutter_duty)
    if not math.isfinite(tau) or tau <= 0.0:
        raise ValueError(f"shutter_duty must be finite and > 0.0, got {shutter_duty!r}")
    if motion_speed_gate_px is not None:
        v_gate_in = float(motion_speed_gate_px)
        if math.isnan(v_gate_in) or v_gate_in < 0.0:
            raise ValueError(f"motion_speed_gate_px must be non-NaN and >= 0.0, got {motion_speed_gate_px!r}")

    target_dev = _infer_target_device(device, focus_map, owner_labels, motion_field, front_mask, boundary_mask)
    fm = load_focus_map(focus_map, device=target_dev)
    dev = fm.in_focus.device
    ch, cw = fm.in_focus.shape
    eff_motion_blur_leaks = (not bool(fm.motion_compensated)) if motion_blur_leaks is None else bool(motion_blur_leaks)

    # Motion-blur leakage gate per cell (1.0 when static or when map separates motion blur;
    # non-finite motion entries strictly gate to 0.0 so NaN/Inf never poisons split_vote!)
    motion_field_provided = motion_field is not None
    if eff_motion_blur_leaks and motion_field is not None:
        v_full = _motion_to_full_px(motion_field.to(dev), motion_unit)
        v_cell = _downsample_flow_to_cells(v_full, ch, cw, fm.cell_px)
        v_fin = torch.isfinite(v_cell[0]) & torch.isfinite(v_cell[1])
        vx_safe = torch.where(v_fin, v_cell[0], torch.zeros_like(v_cell[0]))
        vy_safe = torch.where(v_fin, v_cell[1], torch.zeros_like(v_cell[1]))
        speed_c = torch.hypot(vx_safe, vy_safe)
        speed_fin = v_fin & torch.isfinite(speed_c)
        v_gate = (
            float(motion_speed_gate_px)
            if motion_speed_gate_px is not None
            else (0.5 * FOCUS_SHARP_SIGMA_PX * BOX_PSF_STD_DIVISOR) / tau
        )
        if math.isinf(v_gate):
            motion_gate = torch.where(speed_fin, torch.ones_like(speed_c), torch.zeros_like(speed_c))
        elif v_gate <= _NUM_EPS:
            # Strict zero/sub-eps gate: open (1.0) ONLY where speed <= v_gate (for 0.0: strictly static),
            # strictly 0.0 for ANY non-zero motion speed (never silently disabled!).
            motion_gate = torch.where(
                speed_fin & (speed_c <= v_gate),
                torch.ones_like(speed_c),
                torch.zeros_like(speed_c),
            )
        else:
            # Linear ramp: 1.0 for speed <= v_gate, 0.0 for speed >= 2 * v_gate; non-finite speed -> 0.0
            ramp_gate = 1.0 - _linear_ramp(
                torch.where(speed_fin, speed_c, torch.zeros_like(speed_c)),
                v_gate,
                2.0 * v_gate,
            )
            motion_gate = torch.where(speed_fin, ramp_gate, torch.zeros_like(speed_c))
        motion_gate_status = "active_gated_by_motion_field"
    elif not eff_motion_blur_leaks:
        v_gate = float(motion_speed_gate_px) if motion_speed_gate_px is not None else float("inf")
        motion_gate = torch.ones((ch, cw), dtype=torch.float32, device=dev)
        motion_gate_status = (
            "disabled_blur_width_directional_deconv"
            if fm.motion_compensated
            else "disabled_motion_invariant_map"
        )
    else:
        v_gate = (
            float(motion_speed_gate_px)
            if motion_speed_gate_px is not None
            else (0.5 * FOCUS_SHARP_SIGMA_PX * BOX_PSF_STD_DIVISOR) / tau
        )
        motion_gate = torch.ones((ch, cw), dtype=torch.float32, device=dev)
        motion_gate_status = "missing_motion_field_ungated_assumed_static"

    # Per-cell validity, confidence & optical measure (direct sigma_px when available, else legacy in_focus)
    in_f = fm.in_focus
    conf = fm.confidence
    valid = fm.valid
    use_sigma_direct = fm.sigma_px is not None
    use_spread = use_sigma_direct and (fm.spread_px is not None)
    sig_c = _focus_sigma_grid(fm) if use_sigma_direct else in_f
    val_grid = sig_c if use_sigma_direct else in_f
    sp_grid: Optional[torch.Tensor] = fm.spread_px.float() if use_spread and fm.spread_px is not None else None

    def _pair_vote(
        x1: torch.Tensor,
        x2: torch.Tensor,
        c1: torch.Tensor,
        c2: torch.Tensor,
        v1: torch.Tensor,
        v2: torch.Tensor,
        m1: torch.Tensor,
        m2: torch.Tensor,
        sp1: Optional[torch.Tensor] = None,
        sp2: Optional[torch.Tensor] = None,
    ) -> torch.Tensor:
        c_min = torch.minimum(c1, c2)
        pair_fin = (
            torch.isfinite(x1)
            & torch.isfinite(x2)
            & torch.isfinite(c1)
            & torch.isfinite(c2)
            & torch.isfinite(m1)
            & torch.isfinite(m2)
        )
        if use_spread and sp1 is not None and sp2 is not None:
            pair_fin = pair_fin & torch.isfinite(sp1) & torch.isfinite(sp2)
        # Strictly 0.0 via torch.where (NEVER 0.0 * NaN!) whenever either cell is invalid, plain (<0.3), or non-finite
        elig = v1 & v2 & pair_fin & (c_min >= FOCUS_MIN_CONFIDENCE)
        if use_sigma_direct:
            s1_safe = torch.where(elig, x1, torch.ones_like(x1))
            s2_safe = torch.where(elig, x2, torch.ones_like(x2))
            delta_s = (s1_safe - s2_safe).abs()
            rel_s = delta_s / torch.minimum(s1_safe, s2_safe).clamp(min=_NYQUIST_HALF_PX)
            abs_w = _linear_ramp(delta_s, 0.5 * MIN_OPTICAL_SIGMA_DIFF_PX, 2.0 * MIN_OPTICAL_SIGMA_DIFF_PX)
            rel_w = _linear_ramp(rel_s, 0.5 * MIN_OPTICAL_SIGMA_REL, 2.0 * MIN_OPTICAL_SIGMA_REL)
            if use_spread and sp1 is not None and sp2 is not None:
                sp1_safe = torch.where(elig, sp1.clamp(min=0.0), torch.zeros_like(sp1))
                sp2_safe = torch.where(elig, sp2.clamp(min=0.0), torch.zeros_like(sp2))
                # Entry #39 Item 4 spread-significance rule: gap must strictly exceed 2 * hypot(sp1, sp2)
                spread_ok = delta_s > (2.0 * torch.hypot(sp1_safe, sp2_safe))
            else:
                spread_ok = torch.ones_like(delta_s, dtype=torch.bool)
            clear_opt = (delta_s >= MIN_OPTICAL_SIGMA_DIFF_PX) & (rel_s >= MIN_OPTICAL_SIGMA_REL) & spread_ok
            diff_w = torch.where(clear_opt, abs_w * rel_w, torch.zeros_like(delta_s))
        else:
            f1_safe = torch.where(elig, x1, torch.zeros_like(x1))
            f2_safe = torch.where(elig, x2, torch.zeros_like(x2))
            df = (f1_safe - f2_safe).abs()
            diff_w = _linear_ramp(df, FOCUS_CHANGE_THRESHOLD, 2.0 * FOCUS_CHANGE_THRESHOLD)
        c_safe = torch.where(elig, c_min, torch.zeros_like(c_min))
        m_safe = torch.where(elig, torch.minimum(m1, m2).clamp(0.0, 1.0), torch.zeros_like(m1))
        raw_vote = (c_safe * diff_w * m_safe).clamp(0.0, 1.0)
        return torch.where(elig, raw_vote, torch.zeros_like(raw_vote))

    if cw > 1:
        split_h = _pair_vote(
            val_grid[:, :-1], val_grid[:, 1:], conf[:, :-1], conf[:, 1:],
            valid[:, :-1], valid[:, 1:], motion_gate[:, :-1], motion_gate[:, 1:],
            sp_grid[:, :-1] if sp_grid is not None else None,
            sp_grid[:, 1:] if sp_grid is not None else None,
        )
    else:
        split_h = torch.zeros((ch, 0), dtype=torch.float32, device=dev)

    if ch > 1:
        split_v = _pair_vote(
            val_grid[:-1, :], val_grid[1:, :], conf[:-1, :], conf[1:, :],
            valid[:-1, :], valid[1:, :], motion_gate[:-1, :], motion_gate[1:, :],
            sp_grid[:-1, :] if sp_grid is not None else None,
            sp_grid[1:, :] if sp_grid is not None else None,
        )
    else:
        split_v = torch.zeros((0, cw), dtype=torch.float32, device=dev)

    # When owner_labels are supplied, also compare 1-cell-deeper interior cells across cross-owner seams:
    # kFocusMap's 3x3 Sobel |G|^4 peak bleeds 1 cell across a sharp foreground border into the adjacent
    # blurred piece's boundary cell; stepping 1 cell deeper inside each owner resolves that bleed while
    # STRICTLY requiring BOTH boundary cells AND both stepped interior cells to pass validity,
    # confidence (>= FOCUS_MIN_CONFIDENCE), and motion-blur gates (plain boundary cells ALWAYS get 0.0!).
    lbl_c: Optional[torch.Tensor] = None
    if owner_labels is not None:
        lbl_c = _downsample_labels_to_cells(owner_labels.to(dev).long(), ch, cw, fm.cell_px)
        val_fin = torch.isfinite(val_grid) & (torch.isfinite(sp_grid) if sp_grid is not None else torch.ones_like(valid))
        if cw > 2:
            # Seam between col c (left owner) and col c+1 (right owner):
            # interior left = c-1 (if same owner as c, else c); interior right = c+2 (if same owner as c+1, else c+1)
            l_id = lbl_c[:, :-1]
            r_id = lbl_c[:, 1:]
            cross_h = l_id != r_id
            bnd_h_ok = (
                valid[:, :-1]
                & valid[:, 1:]
                & val_fin[:, :-1]
                & val_fin[:, 1:]
                & (conf[:, :-1] >= FOCUS_MIN_CONFIDENCE)
                & (conf[:, 1:] >= FOCUS_MIN_CONFIDENCE)
            )
            col_idx = torch.arange(cw - 1, device=dev)[None, :].expand(ch, cw - 1)
            row_idx = torch.arange(ch, device=dev)[:, None].expand(ch, cw - 1)
            l_prev = (col_idx - 1).clamp(min=0)
            r_next = (col_idx + 2).clamp(max=cw - 1)
            l_in_idx = torch.where((col_idx > 0) & (lbl_c[row_idx, l_prev] == l_id), l_prev, col_idx)
            r_in_idx = torch.where((col_idx + 2 < cw) & (lbl_c[row_idx, r_next] == r_id), r_next, col_idx + 1)
            # Require BOTH boundary cells AND stepped interior cells to pass confidence, validity & motion gates
            c_l = torch.minimum(conf[:, :-1], conf[row_idx, l_in_idx])
            c_r = torch.minimum(conf[:, 1:], conf[row_idx, r_in_idx])
            v_l = valid[:, :-1] & valid[row_idx, l_in_idx]
            v_r = valid[:, 1:] & valid[row_idx, r_in_idx]
            m_l = torch.minimum(motion_gate[:, :-1], motion_gate[row_idx, l_in_idx])
            m_r = torch.minimum(motion_gate[:, 1:], motion_gate[row_idx, r_in_idx])
            split_h_in = _pair_vote(
                val_grid[row_idx, l_in_idx], val_grid[row_idx, r_in_idx],
                c_l, c_r,
                v_l, v_r,
                m_l, m_r,
                sp_grid[row_idx, l_in_idx] if sp_grid is not None else None,
                sp_grid[row_idx, r_in_idx] if sp_grid is not None else None,
            )
            split_h = torch.where(cross_h & bnd_h_ok, torch.maximum(split_h, split_h_in), split_h)
        if ch > 2:
            u_id = lbl_c[:-1, :]
            d_id = lbl_c[1:, :]
            cross_v = u_id != d_id
            bnd_v_ok = (
                valid[:-1, :]
                & valid[1:, :]
                & val_fin[:-1, :]
                & val_fin[1:, :]
                & (conf[:-1, :] >= FOCUS_MIN_CONFIDENCE)
                & (conf[1:, :] >= FOCUS_MIN_CONFIDENCE)
            )
            r_idx = torch.arange(ch - 1, device=dev)[:, None].expand(ch - 1, cw)
            c_idx = torch.arange(cw, device=dev)[None, :].expand(ch - 1, cw)
            u_prev = (r_idx - 1).clamp(min=0)
            d_next = (r_idx + 2).clamp(max=ch - 1)
            u_in_idx = torch.where((r_idx > 0) & (lbl_c[u_prev, c_idx] == u_id), u_prev, r_idx)
            d_in_idx = torch.where((r_idx + 2 < ch) & (lbl_c[d_next, c_idx] == d_id), d_next, r_idx + 1)
            c_u = torch.minimum(conf[:-1, :], conf[u_in_idx, c_idx])
            c_d = torch.minimum(conf[1:, :], conf[d_in_idx, c_idx])
            v_u = valid[:-1, :] & valid[u_in_idx, c_idx]
            v_d = valid[1:, :] & valid[d_in_idx, c_idx]
            m_u = torch.minimum(motion_gate[:-1, :], motion_gate[u_in_idx, c_idx])
            m_d = torch.minimum(motion_gate[1:, :], motion_gate[d_in_idx, c_idx])
            split_v_in = _pair_vote(
                val_grid[u_in_idx, c_idx], val_grid[d_in_idx, c_idx],
                c_u, c_d,
                v_u, v_d,
                m_u, m_d,
                sp_grid[u_in_idx, c_idx] if sp_grid is not None else None,
                sp_grid[d_in_idx, c_idx] if sp_grid is not None else None,
            )
            split_v = torch.where(cross_v & bnd_v_ok, torch.maximum(split_v, split_v_in), split_v)

    # Aggregate directional edge votes onto boundary cells
    split_vote = torch.zeros((ch, cw), dtype=torch.float32, device=dev)
    if cw > 1:
        split_vote[:, :-1] = torch.maximum(split_vote[:, :-1], split_h)
        split_vote[:, 1:] = torch.maximum(split_vote[:, 1:], split_h)
    if ch > 1:
        split_vote[:-1, :] = torch.maximum(split_vote[:-1, :], split_v)
        split_vote[1:, :] = torch.maximum(split_vote[1:, :], split_v)

    dual_owner_boundary = split_vote > 0.0

    # Optional piece-pair split votes & dual-owner candidate IDs on boundary cells
    piece_split_votes: Dict[Tuple[int, int], float] = {}
    dual_owner_ids: Optional[torch.Tensor] = None
    if lbl_c is not None:
        dual_owner_ids = torch.stack([lbl_c.clone(), lbl_c.clone()], dim=0)
        best_nb_vote = torch.zeros((ch, cw), dtype=torch.float32, device=dev)

        def _accum_edges(l1: torch.Tensor, l2: torch.Tensor, sv: torch.Tensor) -> None:
            active = sv > 0.0
            if not bool(active.any()):
                return
            a_v = l1[active]
            b_v = l2[active]
            w_v = sv[active]
            lo_id = torch.minimum(a_v, b_v)
            hi_id = torch.maximum(a_v, b_v)
            diff_pair = lo_id != hi_id
            if bool(diff_pair.any()):
                pairs = torch.stack([lo_id[diff_pair], hi_id[diff_pair]], dim=1)
                uniq, inv = torch.unique(pairs, dim=0, return_inverse=True)
                w_dp = w_v[diff_pair]
                sums = _det_index_add(int(uniq.shape[0]), inv, w_dp)
                cnts = _det_index_add(int(uniq.shape[0]), inv, torch.ones_like(w_dp))
                for idx_p in range(uniq.shape[0]):
                    key = (int(uniq[idx_p, 0].item()), int(uniq[idx_p, 1].item()))
                    mean_w = float((sums[idx_p] / cnts[idx_p].clamp(min=1.0)).item())
                    piece_split_votes[key] = max(piece_split_votes.get(key, 0.0), mean_w)

        if cw > 1:
            _accum_edges(lbl_c[:, :-1], lbl_c[:, 1:], split_h)
            better_l = split_h > best_nb_vote[:, :-1]
            dual_owner_ids[1, :, :-1] = torch.where(better_l, lbl_c[:, 1:], dual_owner_ids[1, :, :-1])
            best_nb_vote[:, :-1] = torch.where(better_l, split_h, best_nb_vote[:, :-1])
            better_r = split_h > best_nb_vote[:, 1:]
            dual_owner_ids[1, :, 1:] = torch.where(better_r, lbl_c[:, :-1], dual_owner_ids[1, :, 1:])
            best_nb_vote[:, 1:] = torch.where(better_r, split_h, best_nb_vote[:, 1:])
        if ch > 1:
            _accum_edges(lbl_c[:-1, :], lbl_c[1:, :], split_v)
            better_u = split_v > best_nb_vote[:-1, :]
            dual_owner_ids[1, :-1, :] = torch.where(better_u, lbl_c[1:, :], dual_owner_ids[1, :-1, :])
            best_nb_vote[:-1, :] = torch.where(better_u, split_v, best_nb_vote[:-1, :])
            better_d = split_v > best_nb_vote[1:, :]
            dual_owner_ids[1, 1:, :] = torch.where(better_d, lbl_c[:-1, :], dual_owner_ids[1, 1:, :])
            best_nb_vote[1:, :] = torch.where(better_d, split_v, best_nb_vote[1:, :])

    rim_width = export_front_optical_rim_width(
        fm, front_mask=front_mask, boundary_mask=boundary_mask, out_hw=out_hw
    )

    active_frac = float(dual_owner_boundary.float().mean().item())
    mean_motion_gate = float(motion_gate.mean().item())
    return FocusSplitOutput(
        split_vote=split_vote,
        split_vote_h=split_h,
        split_vote_v=split_v,
        dual_owner_boundary=dual_owner_boundary,
        dual_owner_ids=dual_owner_ids,
        piece_split_votes=piece_split_votes,
        motion_gate=motion_gate,
        optical_blur_rim_width=rim_width,
        front_behind_opinion=None,
        vote_role="extra_vote_only",
        diagnostics={
            "grid_hw": (ch, cw),
            "cell_px": fm.cell_px,
            "source_format": fm.source_format,
            "motion_compensated": bool(fm.motion_compensated),
            "direct_sigma_comparison": bool(use_sigma_direct),
            "spread_significance_gate": bool(use_spread),
            "motion_blur_leaks": bool(eff_motion_blur_leaks),
            "motion_field_provided": bool(motion_field_provided),
            "motion_field_missing_assumed_static": bool(eff_motion_blur_leaks and not motion_field_provided),
            "motion_gate_status": motion_gate_status,
            "motion_speed_gate_px": v_gate,
            "mean_motion_gate": mean_motion_gate,
            "dual_owner_cell_frac": active_frac,
            "max_split_vote": float(split_vote.max().item()) if split_vote.numel() > 0 else 0.0,
            "n_piece_pairs_split": len(piece_split_votes),
        },
    )


# ==============================================================================
# 3. Item 11b — `edge_blur_order` (Outline-Tile-Only Front/Behind Order Vote)
# ==============================================================================
@dataclass
class EdgeBlurOrderOutput:
    """Output of Item 11b (`edge_blur_order`): full-res outline-tile depth-order vote beside `6f`."""

    order_vote: torch.Tensor  # (H4, W4) int8: +1 = A in front, -1 = B in front, 0 = abstain
    order_confidence: torch.Tensor  # (H4, W4) float32 in [0, 1]
    sigma_edge: torch.Tensor  # (H4, W4) float32 measured edge blur sigma (full-res px, NaN outside boundary)
    sigma_edge_zs: torch.Tensor  # (H4, W4) float32 Zhuo & Sim (2011) estimate
    sigma_edge_ez: torch.Tensor  # (H4, W4) float32 Elder & Zucker (1998) estimate
    boundary_mask: torch.Tensor  # (H4, W4) bool active boundary pixels
    active_tiles: torch.Tensor  # (TH, TW) bool sparse active outline tiles
    vote_share: float  # Fraction of boundary pixels casting a non-zero order vote
    abstain_reasons: Dict[str, int]  # Breakdown of boundary abstentions across all gates
    tile_votes: Dict[Tuple[int, int], Tuple[int, float]]  # (ty, tx) -> (pooled_vote, confidence)
    card_form: str = SWITCH_CARDS["edge_blur_order"].card_form
    card_ms_est: float = SWITCH_CARDS["edge_blur_order"].card_ms_est
    card_ms_basis: str = SWITCH_CARDS["edge_blur_order"].card_ms_basis
    diagnostics: Dict[str, Any] = field(default_factory=dict)


def _calibrate_discrete_ez_scale(sigma_s: float, device: torch.device) -> float:
    """Exact zero-blur parabolic extremum half-distance of the discrete `G'_s` kernel (Rule 1)."""
    k1 = _gaussian_deriv1_1d(sigma_s, device)
    r = k1.numel() // 2
    # Impulse response on a zero-blur step has peak at +idx_p and -idx_p
    pos_half = k1[r:]
    idx_p = int(torch.argmax(pos_half.abs()).item())
    if 0 < idx_p < pos_half.numel() - 1:
        y_m = float(pos_half[idx_p - 1].abs().item())
        y_0 = float(pos_half[idx_p].abs().item())
        y_p = float(pos_half[idx_p + 1].abs().item())
        denom = 2.0 * (y_m - 2.0 * y_0 + y_p)
        delta = (y_m - y_p) / denom if abs(denom) > _NUM_EPS else 0.0
        delta = max(-0.5, min(0.5, delta))
        return float(idx_p) + delta
    return float(sigma_s)


def _measure_1d_edge_blur(
    profiles: torch.Tensor,
    sigma_profile_noise: torch.Tensor,
    *,
    sigma_1: float = ZHUO_SIM_SIGMA_1,
    sigma_r: float = ZHUO_SIM_SIGMA_R,
    method: str = "both",
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Measure 1D edge blur width `sigma_edge` on batched profiles `(N, L)` via multi-scale Zhuo-Sim & Elder-Zucker.

    For standard short profiles (`L <= 25`), evaluates the single scale pair `(sigma_1, sigma_r)`.
    For wider multi-scale profiles (`L > 25`, e.g. supporting `[0.7, 8.0] px` blur widths), evaluates
    octave-spaced scale pairs `(sigma_1, sigma_r)`, `(2*sigma_1, 2*sigma_r)` (and `(3*sigma_1, 3*sigma_r)`
    when `L >= 43`) and selects per profile the pair maximizing Zhuo-Sim Fisher sensitivity * SNR score,
    evaluating Elder-Zucker at the matched scale.

    Returns `(sigma_comb, sigma_zs, sigma_ez, g1_peak, g2_peak, snr_ok)` each `(N,)`.
    """
    if profiles.ndim != 2:
        raise ValueError(f"Expected 2D batched profiles (N, L), got shape {tuple(profiles.shape)}")
    if method not in ("both", "zhuo_sim", "elder_zucker"):
        raise ValueError(f"Unknown edge blur method {method!r}; expected 'both', 'zhuo_sim', or 'elder_zucker'")
    dev = profiles.device
    N, L = profiles.shape
    if L < 5:
        raise ValueError(f"Profile length L must be >= 5 (profile_half_len >= 2), got L={L}")
    center_d = (L - 1) // 2  # Center index of 1st-diff array `d` of length L-1
    sigma_max = 0.5 * float(L - 1)

    # Exact 1-step forward difference `d[u] = f[u+1] - f[u]`; zero outside the step!
    d = profiles[:, 1:] - profiles[:, :-1]  # (N, L-1)

    def _diff_kernel_l2(k: torch.Tensor) -> float:
        kp = Fn.pad(k, (1, 1), mode="constant", value=0.0)
        h = kp[1:] - kp[:-1]
        return float(torch.linalg.vector_norm(h).item())

    # Known macro step direction from left/right plateaus prevents fine noise ripples from hijacking sign!
    n_plat = max(1, min((L - 1) // 2 - 2, max(1, (L - 1) // 4)))
    step_sign = torch.where(
        profiles[:, -n_plat:].mean(dim=1) >= profiles[:, :n_plat].mean(dim=1),
        torch.ones(N, dtype=torch.float32, device=dev),
        -torch.ones(N, dtype=torch.float32, device=dev),
    )
    row_arange = torch.arange(N, device=dev)
    u_coords = torch.arange(L - 1, device=dev)[None, :].expand(N, L - 1)
    r_search = max(3, (L - 1) // 2 - 1)

    def _parabolic_refine(vals: torch.Tensor, idx: torch.Tensor) -> torch.Tensor:
        idx_c = idx.clamp(1, vals.shape[1] - 2)
        ym = vals[row_arange, idx_c - 1]
        y0 = vals[row_arange, idx_c]
        yp = vals[row_arange, idx_c + 1]
        denom = 2.0 * (ym - 2.0 * y0 + yp)
        safe_denom = torch.where(denom.abs() > _NUM_EPS, denom, torch.ones_like(denom))
        delta = torch.where(denom.abs() > _NUM_EPS, (ym - yp) / safe_denom, torch.zeros_like(denom))
        return idx_c.float() + delta.clamp(-0.5, 0.5)

    def _eval_pair(
        s1_p: float, sr_p: float, peak_r: int
    ) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
        s2_p = math.sqrt(s1_p * s1_p + sr_p * sr_p)
        k1 = _gaussian_1d(s1_p, dev)
        k2 = _gaussian_1d(s2_p, dev)
        r1 = k1.numel() // 2
        r2 = k2.numel() // 2
        g1 = Fn.conv1d(d[:, None, :], k1.view(1, 1, -1), padding=r1)[:, 0, :]
        g2 = Fn.conv1d(d[:, None, :], k2.view(1, 1, -1), padding=r2)[:, 0, :]
        norm_h1 = _diff_kernel_l2(k1)
        norm_h2 = _diff_kernel_l2(k2)

        win_lo = max(0, center_d - peak_r)
        win_hi = min(L - 1, center_d + peak_r + 1)
        g2_dir_win = g2[:, win_lo:win_hi] * step_sign[:, None]
        local_idx = torch.argmax(g2_dir_win, dim=1)
        peak_idx = win_lo + local_idx
        g1_peak = (g1[row_arange, peak_idx] * step_sign).clamp(min=0.0)
        g2_peak = (g2[row_arange, peak_idx] * step_sign).clamp(min=0.0)

        n1_std = (norm_h1 * sigma_profile_noise).clamp(min=_NUM_EPS)
        n2_std = (norm_h2 * sigma_profile_noise).clamp(min=_NUM_EPS)
        snr1 = g1_peak / n1_std
        snr2 = g2_peak / n2_std
        snr_ok_p = (g1_peak >= CONTRAST_SNR_GATE * norm_h1 * sigma_profile_noise) & (
            g2_peak >= 0.75 * CONTRAST_SNR_GATE * norm_h2 * sigma_profile_noise
        )

        # ---- 1. Zhuo & Sim (2011) Gaussian-derivative gradient ratio ----
        r0_disc = float((k1[r1] / k2[r2].clamp(min=_NUM_EPS)).item())
        sigma_1_eff_sq = (sr_p * sr_p) / max(r0_disc * r0_disc - 1.0, _NUM_EPS)
        R = g1_peak / g2_peak.clamp(min=_NUM_EPS)
        r2_m1 = (R * R - 1.0).clamp(min=_NUM_EPS)
        sigma_zs_sq = (sr_p * sr_p) / r2_m1 - sigma_1_eff_sq
        sigma_zs_p = torch.sqrt(sigma_zs_sq.clamp(min=0.0)).clamp(max=sigma_max)

        # ---- 2. Elder & Zucker (1998) nearest 2nd-derivative extrema flanking the edge inflection ----
        rel_u = u_coords - peak_idx[:, None]
        left_mask = (rel_u >= -r_search) & (rel_u <= -1) & (u_coords >= 1) & (u_coords <= L - 3)
        right_mask = (rel_u >= 1) & (rel_u <= r_search) & (u_coords >= 1) & (u_coords <= L - 3)

        s_ez = max(min(float(s2_p), 0.5 * float(r_search)), float(s1_p))
        kd1 = _gaussian_deriv1_1d(s_ez, dev)
        rd1 = kd1.numel() // 2
        d2 = Fn.conv1d(d[:, None, :], kd1.view(1, 1, -1), padding=rd1)[:, 0, :]
        d2_or = d2 * step_sign[:, None]

        neg_d2 = -d2_or
        is_lmax_in = (neg_d2[:, 1:-1] >= neg_d2[:, :-2]) & (neg_d2[:, 1:-1] >= neg_d2[:, 2:]) & (neg_d2[:, 1:-1] > 0.0)
        is_lmax = Fn.pad(is_lmax_in, (1, 1), mode="constant", value=False)
        is_rmax_in = (d2_or[:, 1:-1] >= d2_or[:, :-2]) & (d2_or[:, 1:-1] >= d2_or[:, 2:]) & (d2_or[:, 1:-1] > 0.0)
        is_rmax = Fn.pad(is_rmax_in, (1, 1), mode="constant", value=False)

        l_sc = torch.where(left_mask, neg_d2, torch.full_like(neg_d2, -1e30))
        r_sc = torch.where(right_mask, d2_or, torch.full_like(d2_or, -1e30))
        l_min_amp = 0.5 * l_sc.amax(dim=1, keepdim=True).clamp(min=0.0)
        r_min_amp = 0.5 * r_sc.amax(dim=1, keepdim=True).clamp(min=0.0)
        l_cand = left_mask & is_lmax & (neg_d2 >= l_min_amp)
        r_cand = right_mask & is_rmax & (d2_or >= r_min_amp)
        l_dist = torch.where(l_cand, (-rel_u).float(), torch.full_like(rel_u, 1e6, dtype=torch.float32))
        r_dist = torch.where(r_cand, rel_u.float(), torch.full_like(rel_u, 1e6, dtype=torch.float32))
        i_l = torch.where(l_cand.any(dim=1), torch.argmin(l_dist, dim=1), torch.argmax(l_sc, dim=1))
        i_r = torch.where(r_cand.any(dim=1), torch.argmin(r_dist, dim=1), torch.argmax(r_sc, dim=1))

        u_l = _parabolic_refine(neg_d2, i_l)
        u_r = _parabolic_refine(d2_or, i_r)
        half_d = 0.5 * (u_r - u_l).clamp(min=0.0)
        s_eff = _calibrate_discrete_ez_scale(s_ez, dev)
        sigma_ez_p = torch.sqrt((half_d * half_d - s_eff * s_eff).clamp(min=0.0)).clamp(max=sigma_max)

        # Fisher sensitivity * SNR score (exact Zhuo-Sim / blur_width.py optimal scale selection):
        s1_sq = s1_p * s1_p
        s2_sq = s2_p * s2_p
        ssq_r = (sigma_zs_p * sigma_zs_p).clamp(min=_NYQUIST_HALF_PX * _NYQUIST_HALF_PX)
        sens = (ssq_r * (s2_sq - s1_sq)) / ((ssq_r + s1_sq) * (ssq_r + s2_sq))
        r_valid = snr_ok_p & (R * R >= _OCTAVE_MIN_R2)
        score_p = torch.where(
            r_valid,
            sens * (snr1 / (snr1 + CONTRAST_SNR_GATE)) * (snr2 / (snr2 + CONTRAST_SNR_GATE)),
            torch.full_like(sens, -1.0),
        )
        return sigma_zs_p, sigma_ez_p, g1_peak, g2_peak, snr_ok_p, score_p

    if L <= 25:
        sigma_zs, sigma_ez, g1_peak, g2_peak, snr_ok, _ = _eval_pair(
            float(sigma_1), float(sigma_r), EDGE_PEAK_SEARCH_RADIUS_PX
        )
    else:
        scale_pairs = [(float(sigma_1), float(sigma_r)), (2.0 * float(sigma_1), 2.0 * float(sigma_r))]
        if L >= 43:
            scale_pairs.append((3.0 * float(sigma_1), 3.0 * float(sigma_r)))
        sigma_zs, sigma_ez, g1_peak, g2_peak, snr_ok, best_score = _eval_pair(
            scale_pairs[0][0], scale_pairs[0][1], EDGE_PEAK_SEARCH_RADIUS_PX
        )
        for s1_p, sr_p in scale_pairs[1:]:
            peak_r_p = max(EDGE_PEAK_SEARCH_RADIUS_PX, int(round(s1_p)))
            sz_p, se_p, g1_p, g2_p, ok_p, sc_p = _eval_pair(s1_p, sr_p, peak_r_p)
            better = sc_p > best_score
            best_score = torch.where(better, sc_p, best_score)
            sigma_zs = torch.where(better, sz_p, sigma_zs)
            sigma_ez = torch.where(better, se_p, sigma_ez)
            g1_peak = torch.where(better, g1_p, g1_peak)
            g2_peak = torch.where(better, g2_p, g2_peak)
            snr_ok = torch.where(better, ok_p, snr_ok)

    if method == "zhuo_sim":
        sigma_comb = sigma_zs
    elif method == "elder_zucker":
        sigma_comb = sigma_ez
    else:
        sigma_comb = 0.5 * (sigma_zs + sigma_ez)
    return sigma_comb, sigma_zs, sigma_ez, g1_peak, g2_peak, snr_ok


def _sample_focus_on_side(
    fm: FocusMapData,
    y_coords: torch.Tensor,
    x_coords: torch.Tensor,
    H4: int,
    W4: int,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Exact `FocusMap.h:272,278` cell lookup `(floor(y / cell_px), floor(x / cell_px))` at continuous coords."""
    ch, cw = fm.in_focus.shape
    b = int(fm.cell_px)
    if (H4 + b - 1) // b == ch and (W4 + b - 1) // b == cw:
        cy = torch.floor(y_coords / float(b)).long().clamp(0, ch - 1)
        cx = torch.floor(x_coords / float(b)).long().clamp(0, cw - 1)
    else:
        cy = torch.floor(y_coords * (float(ch) / float(H4))).long().clamp(0, ch - 1)
        cx = torch.floor(x_coords * (float(cw) / float(W4))).long().clamp(0, cw - 1)
    sigma_c = _focus_sigma_grid(fm)
    return fm.in_focus[cy, cx], fm.confidence[cy, cx], fm.valid[cy, cx], sigma_c[cy, cx]


def _sample_focus_spread_on_side(
    fm: FocusMapData,
    y_coords: torch.Tensor,
    x_coords: torch.Tensor,
    H4: int,
    W4: int,
) -> torch.Tensor:
    """Exact cell lookup of `fm.spread_px` at `(floor(y / cell_px), floor(x / cell_px))`, or NaN if absent."""
    if fm.spread_px is None:
        return torch.full_like(y_coords, float("nan"), dtype=torch.float32)
    ch, cw = fm.spread_px.shape
    b = int(fm.cell_px)
    if (H4 + b - 1) // b == ch and (W4 + b - 1) // b == cw:
        cy = torch.floor(y_coords / float(b)).long().clamp(0, ch - 1)
        cx = torch.floor(x_coords / float(b)).long().clamp(0, cw - 1)
    else:
        cy = torch.floor(y_coords * (float(ch) / float(H4))).long().clamp(0, ch - 1)
        cx = torch.floor(x_coords * (float(cw) / float(W4))).long().clamp(0, cw - 1)
    return torch.where(fm.valid[cy, cx], fm.spread_px[cy, cx], torch.full_like(y_coords, float("nan"), dtype=torch.float32))


def _step_inside_sides(
    y0: torch.Tensor,
    x0: torch.Tensor,
    ny: torch.Tensor,
    nx: torch.Tensor,
    mask_a: torch.Tensor,
    mask_b: torch.Tensor,
    step_primary: float,
    step_fallback: float,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Step along `-n` into side A and `+n` into side B by `step_primary` (leaving any mixed cell),
    falling back per-pixel to `step_fallback` ONLY if `step_primary` overshoots a narrow region."""
    H4, W4 = mask_a.shape
    ya_1 = (y0 - step_primary * ny).clamp(0.5, float(H4) - 0.5)
    xa_1 = (x0 - step_primary * nx).clamp(0.5, float(W4) - 0.5)
    yb_1 = (y0 + step_primary * ny).clamp(0.5, float(H4) - 0.5)
    xb_1 = (x0 + step_primary * nx).clamp(0.5, float(W4) - 0.5)

    in_a1 = mask_a[torch.floor(ya_1).long().clamp(0, H4 - 1), torch.floor(xa_1).long().clamp(0, W4 - 1)]
    in_b1 = mask_b[torch.floor(yb_1).long().clamp(0, H4 - 1), torch.floor(xb_1).long().clamp(0, W4 - 1)]

    ya_2 = (y0 - step_fallback * ny).clamp(0.5, float(H4) - 0.5)
    xa_2 = (x0 - step_fallback * nx).clamp(0.5, float(W4) - 0.5)
    yb_2 = (y0 + step_fallback * ny).clamp(0.5, float(H4) - 0.5)
    xb_2 = (x0 + step_fallback * nx).clamp(0.5, float(W4) - 0.5)

    ya_in = torch.where(in_a1, ya_1, ya_2)
    xa_in = torch.where(in_a1, xa_1, xa_2)
    yb_in = torch.where(in_b1, yb_1, yb_2)
    xb_in = torch.where(in_b1, xb_1, xb_2)
    return ya_in, xa_in, yb_in, xb_in


def _sample_flow_at_coords(
    v_2hw: Optional[torch.Tensor],
    y_coords: torch.Tensor,
    x_coords: torch.Tensor,
    H4: int,
    W4: int,
    motion_unit: str,
    device: torch.device,
    cell_px: Optional[int] = None,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Return `(vx_full, vy_full)` sampled at continuous full-res coordinates `(y_coords, x_coords)`."""
    if v_2hw is None:
        z = torch.zeros_like(y_coords, dtype=torch.float32, device=device)
        return z, z
    if v_2hw.ndim != 3 or v_2hw.shape[0] < 2:
        raise ValueError(f"Expected motion field shape (2+, H, W), got {tuple(v_2hw.shape)}")
    vf = _motion_to_full_px(v_2hw.to(device), motion_unit)
    fh, fw = vf.shape[-2:]
    if (
        cell_px is not None
        and int(cell_px) > 0
        and (fh, fw) != (H4, W4)
        and (H4 + int(cell_px) - 1) // int(cell_px) == fh
        and (W4 + int(cell_px) - 1) // int(cell_px) == fw
    ):
        b = float(int(cell_px))
        gx = (x_coords / (float(fw) * b)) * 2.0 - 1.0
        gy = (y_coords / (float(fh) * b)) * 2.0 - 1.0
    else:
        gx = (x_coords * (float(fw) / float(W4))) * 2.0 / float(fw) - 1.0
        gy = (y_coords * (float(fh) / float(H4))) * 2.0 / float(fh) - 1.0
    grid = torch.stack([gx, gy], dim=-1).view(1, -1, 1, 2)
    samp = Fn.grid_sample(vf[:2][None], grid, mode="bilinear", padding_mode="border", align_corners=False)[0, :, :, 0]
    return samp[0], samp[1]


def _masked_box_pool_inv_rms_torch(
    width_hw: torch.Tensor,
    conf_hw: torch.Tensor,
    seed_mask: torch.Tensor,
    radius: int,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Confidence-weighted sharpness-squared (`p = -2`) masked box pool matching `blur_width.py`.

    Uses O(1)-per-pixel `cv2.boxFilter` on CPU (~150x faster than non-separable 2D avg_pool2d at
    4K r=32) and separable 1D `avg_pool2d((1, k))` + `avg_pool2d((k, 1))` on GPU (zero 65x65 2D
    inner-loop stalls and low peak VRAM).
    """
    r = max(1, int(radius))
    k = 2 * r + 1
    m = seed_mask & torch.isfinite(width_hw) & torch.isfinite(conf_hw) & (conf_hw > 0.0) & (width_hw >= 0.0)
    if not bool(m.any()):
        return (
            torch.full_like(width_hw, float("nan")),
            torch.zeros_like(conf_hw),
            torch.zeros_like(seed_mask, dtype=torch.bool),
        )
    w_clamped = torch.where(m, width_hw.clamp(min=_NYQUIST_HALF_PX), torch.ones_like(width_hw))
    c_f = torch.where(m, conf_hw, torch.zeros_like(conf_hw))
    num_f = torch.where(m, c_f / (w_clamped * w_clamped), torch.zeros_like(c_f))
    cnt_f = m.float()

    if width_hw.device.type == "cpu":
        c_np = c_f.detach().numpy()
        n_np = num_f.detach().numpy()
        k_np = cnt_f.detach().numpy()
        sum_c = torch.from_numpy(cv2.boxFilter(c_np, cv2.CV_32F, (k, k), normalize=False, borderType=cv2.BORDER_CONSTANT))
        sum_num = torch.from_numpy(cv2.boxFilter(n_np, cv2.CV_32F, (k, k), normalize=False, borderType=cv2.BORDER_CONSTANT))
        sum_cnt = torch.from_numpy(cv2.boxFilter(k_np, cv2.CV_32F, (k, k), normalize=False, borderType=cv2.BORDER_CONSTANT))
    else:
        area = float(k * k)
        stack = torch.stack([c_f, num_f, cnt_f], dim=0)[None]
        sx = Fn.avg_pool2d(stack, kernel_size=(1, k), stride=1, padding=(0, r), count_include_pad=True)
        sums = Fn.avg_pool2d(sx, kernel_size=(k, 1), stride=1, padding=(r, 0), count_include_pad=True)[0] * area
        sum_c, sum_num, sum_cnt = sums[0], sums[1], sums[2]

    ok = (sum_cnt > 0.5) & (sum_c > _NUM_EPS) & (sum_num > _NUM_EPS)
    inv_w2 = torch.where(ok, sum_num / sum_c.clamp(min=_NUM_EPS), torch.ones_like(sum_num))
    out_w = torch.where(ok, torch.rsqrt(inv_w2.clamp(min=_NUM_EPS)), torch.full_like(inv_w2, float("nan")))
    out_c = torch.where(ok, (sum_c / sum_cnt.clamp(min=1.0)).clamp(0.0, 1.0), torch.zeros_like(sum_c))
    return out_w, out_c, ok


def _get_bw_torch_areas(
    bw_res: BlurWidthResult,
    device: torch.device,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Return device-resident `(width_px, confidence, valid)` views of `bw_res.areas`.

    Only CPU views are cached on `bw_res._torch_view_cache` (NEVER pins full-4K CUDA tensors
    across frames on 4 GB GPUs!).
    """
    cache = getattr(bw_res, "_torch_view_cache", None)
    if cache is None:
        cache = {}
        bw_res._torch_view_cache = cache
    cpu_key = (
        "areas_cpu",
        id(bw_res.areas.width_px),
        id(bw_res.areas.confidence),
        id(bw_res.areas.valid),
    )
    cached = cache.get(cpu_key)
    if cached is None:
        cached = (
            torch.from_numpy(np.ascontiguousarray(bw_res.areas.width_px, dtype=np.float32)),
            torch.from_numpy(np.ascontiguousarray(bw_res.areas.confidence, dtype=np.float32)),
            torch.from_numpy(np.ascontiguousarray(bw_res.areas.valid, dtype=np.bool_)),
        )
        cache[cpu_key] = cached
    if device.type == "cpu":
        return cached
    return (cached[0].to(device), cached[1].to(device), cached[2].to(device))


def _get_bw_torch_edges(
    bw_res: BlurWidthResult,
    device: torch.device,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Return tensor views of `bw_res.edges` (caches CPU views only — NEVER pins CUDA VRAM!)."""
    cache = getattr(bw_res, "_torch_view_cache", None)
    if cache is None:
        cache = {}
        bw_res._torch_view_cache = cache
    ed = bw_res.edges
    cpu_key = (
        "edges_cpu",
        id(ed.edge_mask),
        id(ed.width_px),
        id(ed.confidence),
        id(ed.normal_x),
        id(ed.normal_y),
        id(ed.motion_sigma_perp_px),
        id(ed.motion_swamped_mask),
    )
    cached = cache.get(cpu_key)
    if cached is None:
        cached = (
            torch.from_numpy(np.ascontiguousarray(ed.edge_mask, dtype=np.bool_)),
            torch.from_numpy(np.ascontiguousarray(ed.width_px, dtype=np.float32)),
            torch.from_numpy(np.ascontiguousarray(ed.confidence, dtype=np.float32)),
            torch.from_numpy(np.ascontiguousarray(ed.normal_x, dtype=np.float32)),
            torch.from_numpy(np.ascontiguousarray(ed.normal_y, dtype=np.float32)),
            torch.from_numpy(np.ascontiguousarray(ed.motion_sigma_perp_px, dtype=np.float32)),
            torch.from_numpy(np.ascontiguousarray(ed.motion_swamped_mask, dtype=np.bool_)),
        )
        cache[cpu_key] = cached
    if device.type == "cpu":
        return cached
    return tuple(t.to(device) for t in cached)  # type: ignore[return-value]


def _sample_bw_areas_on_sides(
    bw_res: BlurWidthResult,
    mask_a: torch.Tensor,
    mask_b: torch.Tensor,
    y0: torch.Tensor,
    x0: torch.Tensor,
    ya_in: torch.Tensor,
    xa_in: torch.Tensor,
    yb_in: torch.Tensor,
    xb_in: torch.Tensor,
    device: torch.device,
) -> Tuple[
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
]:
    """Read full-res optical blur widths for Side A & Side B directly from `BlurWidthResult.areas`.

    Zero `3.464 px` ceiling. Any `unknown` side (`~areas.valid`, `NaN` width, `conf == 0.0`) strictly
    returns `val=False, conf=0.0, sig=NaN, in_focus=0.0`.
    """
    H4, W4 = mask_a.shape
    aw, ac, av = _get_bw_torch_areas(bw_res, device)
    a_ok = av & torch.isfinite(aw) & (aw >= 0.0) & torch.isfinite(ac) & (ac >= 0.0)

    has_pieces = bool(bw_res.areas.piece_stats)
    excl = 0 if has_pieces else max(4, int(bw_res.block_px) // 2)
    r_pool = max(8, int(bw_res.block_px))
    iy0 = torch.floor(y0).long().clamp(0, H4 - 1)
    ix0 = torch.floor(x0).long().clamp(0, W4 - 1)

    def _read_side(
        side_mask: torch.Tensor, ys: torch.Tensor, xs: torch.Tensor
    ) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
        m_seed = (_erode_chebyshev(side_mask, excl) & a_ok) if excl > 0 else (side_mask & a_ok)
        if not bool(m_seed.any()):
            m_seed = side_mask & a_ok
        if not bool(m_seed.any()):
            n = int(ys.numel())
            return (
                torch.zeros(n, dtype=torch.float32, device=device),
                torch.zeros(n, dtype=torch.float32, device=device),
                torch.zeros(n, dtype=torch.bool, device=device),
                torch.full((n,), float("nan"), dtype=torch.float32, device=device),
            )
        iy = torch.floor(ys).long().clamp(0, H4 - 1)
        ix = torch.floor(xs).long().clamp(0, W4 - 1)
        d_ok = m_seed[iy, ix]
        d_w = aw[iy, ix]
        d_c = ac[iy, ix]

        if bool(d_ok.all()):
            sig = d_w
            conf = d_c.clamp(0.0, 1.0)
            val = d_ok
        else:
            pw, pc, pv = _masked_box_pool_inv_rms_torch(aw, ac, m_seed, r_pool)
            # Priority: direct stepped interior -> local pool at stepped interior -> local pool at boundary locus
            p1_ok = pv[iy, ix]
            p0_ok = pv[iy0, ix0]
            val = d_ok | p1_ok | p0_ok
            sig = torch.where(d_ok, d_w, torch.where(p1_ok, pw[iy, ix], pw[iy0, ix0]))
            conf = torch.where(d_ok, d_c, torch.where(p1_ok, pc[iy, ix], pc[iy0, ix0])).clamp(0.0, 1.0)
            sig = torch.where(val, sig, torch.full_like(sig, float("nan")))
            conf = torch.where(val, conf, torch.zeros_like(conf))
        sig_safe = torch.where(val, sig, torch.ones_like(sig))
        inf = torch.where(val, sigma_px_to_focus_score(sig_safe), torch.zeros_like(sig_safe))
        return inf, conf, val, sig

    inf_a, conf_a, val_a, sig_a = _read_side(mask_a, ya_in, xa_in)
    inf_b, conf_b, val_b, sig_b = _read_side(mask_b, yb_in, xb_in)
    return inf_a, conf_a, val_a, sig_a, inf_b, conf_b, val_b, sig_b


def _sample_bw_edges_on_boundary(
    bw_res: BlurWidthResult,
    by_idx: torch.Tensor,
    bx_idx: torch.Tensor,
    ny: torch.Tensor,
    nx: torch.Tensor,
    inv_t: torch.Tensor,
    n_ut: int,
    device: torch.device,
    *,
    search_radius: int = EDGE_PEAK_SEARCH_RADIUS_PX,
    min_cos: float = EDGE_NORMAL_ALIGN_COS_MIN,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Read normal-aligned optical edge blur widths & motion-swamp flags from `BlurWidthResult.edges`
    pooled per active `16x16` outline tile.

    Requires `|e_normal . n_boundary| >= cos(pi/6) = sqrt(3)/2` (rejecting 45-deg interior texture edges!)
    and bounds normal offset strictly to `+-search_radius` (`|k| <= 1` by default, widening to `|k| <= 2`
    only for wide `> 3.464 px` edges) so neighboring interior texture edges never hijack the boundary crest.
    Returns `(sig_bw, conf_bw, mot_sig_bw, bw_edge_ok, bw_edge_swamped)` per boundary pixel.
    """
    H4, W4 = int(bw_res.height), int(bw_res.width)
    n_bnd = int(by_idx.numel())
    # Index directly from CPU NumPy edge arrays (0 MB GPU VRAM upload, ~2 ms at 4K!)
    ed = bw_res.edges
    by_np = by_idx.detach().cpu().numpy().astype(np.float32, copy=False)
    bx_np = bx_idx.detach().cpu().numpy().astype(np.float32, copy=False)
    ny_np = ny.detach().cpu().numpy().astype(np.float32, copy=False)
    nx_np = nx.detach().cpu().numpy().astype(np.float32, copy=False)

    hit_v_np = np.zeros(n_bnd, dtype=bool)
    w_px_np = np.full(n_bnd, np.nan, dtype=np.float32)
    c_px_np = np.zeros(n_bnd, dtype=np.float32)
    m_px_np = np.zeros(n_bnd, dtype=np.float32)
    sw_px_np = np.zeros(n_bnd, dtype=bool)

    # Boundary locus `mask_a & dilate(mask_b)` sits on A-side; search 0, +1 (B-side), -1 strictly first.
    k_offsets: Tuple[int, ...] = (0, 1, -1) if int(search_radius) <= 1 else (0, 1, -1, 2, -2)
    min_c_f = np.float32(min_cos)
    min_conf_f = np.float32(FOCUS_MIN_CONFIDENCE)
    for k_off in k_offsets:
        yk = np.clip(np.rint(by_np + np.float32(k_off) * ny_np).astype(np.intp), 0, H4 - 1)
        xk = np.clip(np.rint(bx_np + np.float32(k_off) * nx_np).astype(np.intp), 0, W4 - 1)
        cos_a = np.abs(ed.normal_x[yk, xk] * nx_np + ed.normal_y[yk, xk] * ny_np)
        aligned = cos_a >= min_c_f
        ew_k = ed.width_px[yk, xk]
        ec_k = ed.confidence[yk, xk]
        cand_ok = (~hit_v_np) & aligned & ed.edge_mask[yk, xk] & np.isfinite(ew_k) & (ec_k >= min_conf_f)
        if np.any(cand_ok):
            w_px_np[cand_ok] = ew_k[cand_ok]
            c_px_np[cand_ok] = ec_k[cand_ok]
            em_k = ed.motion_sigma_perp_px[yk, xk][cand_ok]
            m_px_np[cand_ok] = np.where(np.isfinite(em_k), em_k, np.float32(0.0))
            hit_v_np |= cand_ok
        sw_px_np |= aligned & ed.motion_swamped_mask[yk, xk]

    hit_v = torch.from_numpy(hit_v_np).to(device)
    w_px = torch.from_numpy(w_px_np).to(device)
    c_px = torch.from_numpy(c_px_np).to(device)
    m_px = torch.from_numpy(m_px_np).to(device)
    sw_px = torch.from_numpy(sw_px_np).to(device)

    # Pool across active outline tiles using deterministic float64 reductions (Point 8: 0 CUDA atomicAdd drift!)
    t_cnt = _det_index_add(n_ut, inv_t, hit_v.float())
    t_sw_cnt = _det_index_add(n_ut, inv_t, sw_px.float())
    t_c_sum = _det_index_add(n_ut, inv_t, torch.where(hit_v, c_px, torch.zeros_like(c_px)))
    t_m_sum = _det_index_add(n_ut, inv_t, torch.where(hit_v, m_px, torch.zeros_like(m_px)))
    t_ok = t_cnt >= float(EDGE_ORDER_MIN_SEGMENT_PX)
    t_w = torch.full((n_ut,), float("nan"), dtype=torch.float32, device=device)
    if bool(t_ok.any()):
        # Vectorized segmented median per tile (zero Python loop / per-tile .item() GPU sync stalls!)
        v_idx = torch.nonzero(hit_v, as_tuple=True)[0]
        v_tiles = inv_t[v_idx]
        v_widths = w_px[v_idx]
        ord_w = torch.argsort(v_widths, stable=True)
        vt_w = v_tiles[ord_w]
        vw_w = v_widths[ord_w]
        ord_t = torch.argsort(vt_w, stable=True)
        vt_s = vt_w[ord_t]
        vw_s = vw_w[ord_t]
        if vw_s.numel() > 0:
            t_ids = torch.arange(n_ut, device=device)
            starts = torch.searchsorted(vt_s, t_ids, right=False)
            ends = torch.searchsorted(vt_s, t_ids, right=True)
            cnt_i = (ends - starts).clamp(min=1)
            n_el = int(vw_s.numel())
            mid_lo = (starts + ((cnt_i - 1) // 2)).clamp(0, n_el - 1)
            mid_hi = (starts + (cnt_i // 2)).clamp(0, n_el - 1)
            t_med = 0.5 * (vw_s[mid_lo] + vw_s[mid_hi])
            t_w = torch.where(t_ok, t_med, t_w)

    t_c = torch.where(t_ok, (t_c_sum / t_cnt.clamp(min=1.0)).clamp(0.0, 1.0), torch.zeros_like(t_c_sum))
    t_m = torch.where(t_ok, t_m_sum / t_cnt.clamp(min=1.0), torch.zeros_like(t_m_sum))
    t_swamped = (~t_ok) & (t_sw_cnt >= 1.0)
    return t_w[inv_t], t_c[inv_t], t_m[inv_t], t_ok[inv_t], t_swamped[inv_t]


def _run_standalone_blur_width(
    Y_full: torch.Tensor,
    Y_f32: torch.Tensor,
    y_finite: torch.Tensor,
    mask_a: torch.Tensor,
    mask_b: torch.Tensor,
    sg_valid: Union[float, torch.Tensor],
    v_a: Optional[torch.Tensor],
    v_b: Optional[torch.Tensor],
    motion_unit: str,
    tau: float,
    apply_motion_gate: bool,
    quantization_step: float,
    intensity_range: Optional[float] = None,
) -> Tuple[BlurWidthResult, float, str]:
    """Delegate Entry #34 standalone optical blur measurement to `stations.blur_width.compute_blur_width`
    using fixed canonical range buckets (ZERO dynamic min-max dark-frame stretch) and NaN isolation."""
    H4, W4 = Y_f32.shape
    q_step = float(quantization_step)
    if intensity_range is not None:
        scale_10 = FOCUS_10BIT_FULL_SCALE / float(intensity_range)
        bucket = "explicit_intensity_range"
    elif q_step > 0.0:
        scale_10 = 1.0 / q_step
        bucket = "quantization_step"
    elif not Y_full.is_floating_point():
        if Y_full.dtype == torch.uint8:
            scale_10 = 4.0
            bucket = "integer_uint8"
        else:
            scale_10 = 1.0
            bucket = "integer_10bit"
    else:
        abs_fin = Y_f32[y_finite].abs()
        if abs_fin.numel() == 0:
            scale_10 = 1.0
            bucket = "float_10bit_0_1023"
        else:
            if abs_fin.numel() >= 16:
                y_ref = float(torch.quantile(abs_fin, 0.999).item())
            else:
                y_ref = float(abs_fin.max().item())
            if y_ref <= 1.5:
                scale_10 = FOCUS_10BIT_FULL_SCALE
                bucket = "float_unit_0_1"
            elif y_ref <= 255.5:
                scale_10 = FOCUS_10BIT_FULL_SCALE / 255.0
                bucket = "float_8bit_0_255"
            else:
                scale_10 = 1.0
                bucket = "float_10bit_0_1023"

    y_np = Y_f32.detach().cpu().numpy().astype(np.float64, copy=False)
    fin_np = y_finite.detach().cpu().numpy()
    y10_np = np.where(fin_np, y_np * scale_10, np.nan).astype(np.float32)

    if torch.is_tensor(sg_valid):
        if sg_valid.ndim == 0:
            sg10: Union[float, np.ndarray] = max(0.0, float(sg_valid.item()) * scale_10)
        else:
            sg10 = np.maximum(sg_valid.detach().cpu().numpy().astype(np.float64, copy=False) * scale_10, 0.0)
    else:
        sg10 = max(0.0, float(sg_valid) * scale_10)

    ma_np = mask_a.detach().cpu().numpy()
    mb_np = mask_b.detach().cpu().numpy()
    piece_labels = np.zeros((H4, W4), dtype=np.int32)
    piece_labels[ma_np] = 1
    piece_labels[mb_np & (~ma_np)] = 2

    mxy_np: Optional[np.ndarray] = None
    if apply_motion_gate and (v_a is not None or v_b is not None):
        va_full = (
            _resample_flow_2hw(_motion_to_full_px(v_a.detach().cpu(), motion_unit), (H4, W4)).numpy()
            if v_a is not None
            else np.zeros((2, H4, W4), dtype=np.float32)
        )
        vb_full = (
            _resample_flow_2hw(_motion_to_full_px(v_b.detach().cpu(), motion_unit), (H4, W4)).numpy()
            if v_b is not None
            else np.zeros((2, H4, W4), dtype=np.float32)
        )
        mxy_np = np.zeros((2, H4, W4), dtype=np.float32)
        mxy_np[:, ma_np] = va_full[:, ma_np]
        mxy_np[:, mb_np & (~ma_np)] = vb_full[:, mb_np & (~ma_np)]

    bw_res = compute_blur_width(
        y10_np,
        sigma_noise=sg10,
        motion_xy=mxy_np,
        piece_labels=piece_labels,
        bits=10,
        shutter_duty=tau,
    )
    return bw_res, float(scale_10), str(bucket)


def _extract_piece_spread_px(piece_stats: Optional[Mapping[Any, Any]], pid: int) -> float:
    """Extract finite non-negative piece blur spread in pixels; fail closed to `+inf` when missing/invalid."""
    st_p = piece_stats.get(pid) if piece_stats else None
    if st_p is None:
        return float("inf")
    sp_raw = getattr(st_p, "spread_px", None)
    if sp_raw is None:
        return float("inf")
    sp_v = float(sp_raw)
    return sp_v if (math.isfinite(sp_v) and sp_v >= 0.0) else float("inf")


def _validate_sigma_grain(sigma_grain: Union[float, torch.Tensor], device: torch.device) -> Union[float, torch.Tensor]:
    """Validate scalar or 2D `sigma_grain` eagerly: must be strictly finite and >= 0.0."""
    if not torch.is_tensor(sigma_grain):
        sg_val = float(sigma_grain)
        if not math.isfinite(sg_val) or sg_val < 0.0:
            raise ValueError(f"sigma_grain must be finite and >= 0.0, got {sigma_grain!r}")
        return sg_val
    sg = sigma_grain.to(device=device, dtype=torch.float32)
    if sg.ndim not in (0, 2):
        raise ValueError(f"Expected scalar or 2D sigma_grain tensor, got shape {tuple(sg.shape)}")
    if sg.ndim == 2 and (sg.shape[0] <= 0 or sg.shape[1] <= 0):
        raise ValueError(f"sigma_grain tensor has empty spatial shape {tuple(sg.shape)}")
    if sg.device.type != "meta":
        if not bool(torch.isfinite(sg).all().item()) or bool((sg < 0.0).any().item()):
            raise ValueError("sigma_grain tensor must contain only finite values >= 0.0")
    return sg


def _effective_noise_floor(
    Y_orig: torch.Tensor,
    Y_finite_vals: torch.Tensor,
    quantization_step: float,
) -> float:
    """Compute scale-invariant noise floor from explicit `quantization_step` or integer dtype.

    - When `quantization_step > 0.0`: exact uniform quantization std `quantization_step / sqrt(12)`.
    - When `quantization_step == 0.0` on an integer dtype: exact 1-LSB std `1 / sqrt(12)`.
    - When `quantization_step == 0.0` on a floating-point dtype: purely numerical guard
      `max(_NUM_EPS, 16 * eps_f32 * max(|Y_finite|))` (strictly scale-invariant across [0, 1],
      [0, 255], and [0, 1023] while preventing float32 ULP rounding artifacts at sigma_grain == 0).
    """
    q_step = float(quantization_step)
    if not math.isfinite(q_step) or q_step < 0.0:
        raise ValueError(f"quantization_step must be finite and >= 0.0, got {quantization_step!r}")
    if q_step > 0.0:
        q_floor = q_step / BOX_PSF_STD_DIVISOR
    elif not Y_orig.is_floating_point():
        q_floor = QUANTIZATION_NOISE_FLOOR
    else:
        q_floor = _NUM_EPS

    if Y_finite_vals.numel() > 0:
        y_abs_max = float(Y_finite_vals.abs().max().item())
        f32_floor = _F32_ROUNDING_GUARD * y_abs_max if math.isfinite(y_abs_max) else 0.0
    else:
        f32_floor = 0.0
    return max(q_floor, f32_floor, _NUM_EPS)


def _sample_sigma_grain_at_coords(
    sigma_grain: Union[float, torch.Tensor],
    y_coords: torch.Tensor,
    x_coords: torch.Tensor,
    H4: int,
    W4: int,
    device: torch.device,
    cell_px: Optional[int] = None,
) -> torch.Tensor:
    sg_v = _validate_sigma_grain(sigma_grain, device)
    if not torch.is_tensor(sg_v):
        return torch.full_like(y_coords, sg_v, dtype=torch.float32, device=device)
    if sg_v.ndim == 0:
        return torch.full_like(y_coords, float(sg_v.item()), dtype=torch.float32, device=device)
    gh, gw = sg_v.shape[-2:]
    if (gh, gw) == (H4, W4):
        cy = torch.floor(y_coords).long().clamp(0, gh - 1)
        cx = torch.floor(x_coords).long().clamp(0, gw - 1)
    elif cell_px is not None and int(cell_px) > 0 and (H4 + int(cell_px) - 1) // int(cell_px) == gh and (W4 + int(cell_px) - 1) // int(cell_px) == gw:
        b = float(int(cell_px))
        cy = torch.floor(y_coords / b).long().clamp(0, gh - 1)
        cx = torch.floor(x_coords / b).long().clamp(0, gw - 1)
    else:
        cy = torch.floor(y_coords * (float(gh) / float(H4))).long().clamp(0, gh - 1)
        cx = torch.floor(x_coords * (float(gw) / float(W4))).long().clamp(0, gw - 1)
    return sg_v[cy, cx]


def _corr_area_1d_sq(k: torch.Tensor) -> float:
    """Exact 1D white-noise squared-autocorrelation sum `sum_d (R_k[d])^2` for chi-square DOF derivation."""
    n2 = float(torch.dot(k, k).item())
    if n2 <= _NUM_EPS:
        return 1.0
    ac = Fn.conv1d(k[None, None], k[None, None], padding=k.numel() - 1)[0, 0] / n2
    return max(float(torch.dot(ac, ac).item()), 1.0)


def _wilson_hilferty_chi2_ratio(dof: torch.Tensor, z: float = CONTRAST_SNR_GATE) -> torch.Tensor:
    """Exact Wilson-Hilferty upper `z`-sigma quantile of `chi^2(dof) / dof` (Rule 1 noise gate)."""
    d = dof.clamp(min=1.0)
    a = 2.0 / (9.0 * d)
    return torch.pow(1.0 - a + float(z) * torch.sqrt(a), 3)


def _erode_chebyshev(mask_hw: torch.Tensor, radius: int) -> torch.Tensor:
    """Exact separable `L_inf` (Chebyshev) erosion by `radius` px matching separable 2D filter support.

    Pixels surviving erosion have zero overlap with `~mask_hw` inside any `(2*radius+1) x (2*radius+1)`
    separable convolution stencil (frame-border replicate padding stays strictly inside `mask_hw`).
    """
    r = int(radius)
    if r <= 0:
        return mask_hw
    other = (~mask_hw)[None, None].float()
    k = 2 * r + 1
    dil_x = Fn.max_pool2d(other, kernel_size=(1, k), stride=1, padding=(0, r))
    dil_xy = Fn.max_pool2d(dil_x, kernel_size=(k, 1), stride=1, padding=(r, 0))[0, 0]
    return mask_hw & (dil_xy < 0.5)


def _measure_sides_beside_outline(
    Y_safe: torch.Tensor,
    y_finite: torch.Tensor,
    mask_a: torch.Tensor,
    mask_b: torch.Tensor,
    y0: torch.Tensor,
    x0: torch.Tensor,
    ny: torch.Tensor,
    nx: torch.Tensor,
    inv_t: torch.Tensor,
    n_ut: int,
    t_sg_all: torch.Tensor,
    tile_size: int,
    t_sig_edge: Optional[torch.Tensor] = None,
    t_luma_step: Optional[torch.Tensor] = None,
) -> Tuple[
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
]:
    """Entry #34 standalone side sharpness & texture-confidence measurement directly beside the outline.

    Pure PyTorch, strictly homogeneous of degree 0 in `(Y, sigma_grain)` (exact scale invariance
    across `[0, 1]`, `[0, 255]`, `[0, 1023]`), edge-bleed-isolated, NaN/Inf-quarantined, and
    directional-motion-blur-resilient:
      - Multi-scale Gaussian derivatives at contract scales `s1 = ZHUO_SIM_SIGMA_1 (1.0 px)` and
        `s2 = ZHUO_SIM_SIGMA_2 (sqrt(5) px)` plus coarse low-pass `G_{s2}` (matching VP-V P11).
      - Exact Chebyshev filter-support exclusion on primary strips (`u >= u_min + r1` for `s1`,
        `u >= u_min + r2` for `s2`), plus stencil-pure fallback strips (`r1`, `r2`) on narrow regions.
      - Plain-side rejection combines 3 bleed-free channels:
          * tangent-centered fine normal derivative `Var_t(gn1)` (cancels ANY normal-only step-edge
            bleed `d_t alpha(u) == 0` identically to 0.0 at all `u` and all `sigma_grain >= 0.0`),
          * fine tangent gradient `E1_t` (zero normal step bleed), and
          * tangent-centered low-pass variance `Var_t(G_{s2} * Y)` (detects blurred texture even
            under heavy grain),
        each gated by the exact Wilson-Hilferty 4-sigma `chi^2(dof)/dof` upper quantile for BOTH
        white film grain AND the exact Marshall (1996) cross-boundary optical bleed bound on narrow
        fallback strips (with Kish effective DOF).
      - Optical blur width per side evaluates `e1 / e2` on matched stencil-pure support (`m2`) and
        takes `min(sig_n, sig_t)` across normal & tangent directions so isotropic optical defocus is
        recovered accurately while directional motion blur along either axis never leaks in.
    """
    dev = Y_safe.device
    H4, W4 = Y_safe.shape
    n_bnd = int(y0.numel())

    s1 = ZHUO_SIM_SIGMA_1
    s2 = ZHUO_SIM_SIGMA_2
    g0_1, g1_1 = _gaussian_1d(s1, dev), _gaussian_deriv1_1d(s1, dev)
    g0_2, g1_2 = _gaussian_1d(s2, dev), _gaussian_deriv1_1d(s2, dev)
    r1 = int(g0_1.numel() // 2)
    r2 = int(g0_2.numel() // 2)

    # Exact white-noise variance gains & autocorrelation areas (Rule 1)
    n1 = float((torch.dot(g1_1, g1_1) * torch.dot(g0_1, g0_1)).item())
    n2 = float((torch.dot(g1_2, g1_2) * torch.dot(g0_2, g0_2)).item())
    n_lp = float((torch.dot(g0_2, g0_2) ** 2).item())
    ac1 = _corr_area_1d_sq(g1_1) * _corr_area_1d_sq(g0_1)
    ac_lp = _corr_area_1d_sq(g0_2) ** 2

    # Exact discrete zero-blur calibration for 2D broadband texture (E[g^2] ~ (sigma^2 + s^2)^-2)
    sr2 = s2 * s2 - s1 * s1
    r0_sq = math.sqrt(n1 / max(n2, _NUM_EPS_F64))
    s1_eff2 = sr2 / max(r0_sq - 1.0, _NUM_EPS_F64)
    sat_sig = FOCUS_BLUR_SAT_SIGMA_PX

    # Filter sanitized luma & quarantine any pixel whose s1 / s2 stencil touches non-finite Y_full
    side_fin_r1 = _erode_chebyshev(y_finite, r1)
    side_fin_r2 = _erode_chebyshev(y_finite, r2)
    y4d = Y_safe[None, None]
    gx1 = _conv_sep_2d(y4d, g1_1, g0_1)[0, 0]
    gy1 = _conv_sep_2d(y4d, g0_1, g1_1)[0, 0]
    gx2 = _conv_sep_2d(y4d, g1_2, g0_2)[0, 0]
    gy2 = _conv_sep_2d(y4d, g0_2, g1_2)[0, 0]
    lp1 = _conv_sep_2d(y4d, g0_1, g0_1)[0, 0]
    lp2 = _conv_sep_2d(y4d, g0_2, g0_2)[0, 0]

    # Representative boundary centroid and unit frame (n, t) per unique active outline tile
    t_cnt_all = _det_index_add(n_ut, inv_t, torch.ones(n_bnd, dtype=torch.float32, device=dev))
    tx0 = _det_index_add(n_ut, inv_t, x0) / t_cnt_all.clamp(min=1.0)
    ty0 = _det_index_add(n_ut, inv_t, y0) / t_cnt_all.clamp(min=1.0)
    tnx_s = _det_index_add(n_ut, inv_t, nx)
    tny_s = _det_index_add(n_ut, inv_t, ny)
    tn_norm = torch.sqrt(tnx_s * tnx_s + tny_s * tny_s).clamp(min=_NUM_EPS)
    tnx = tnx_s / tn_norm
    tny = tny_s / tn_norm
    ttx = -tny
    tty = tnx

    # 3*tile_size tangent neighborhood (spanning > 4 correlation lengths of sigma_sat) x normal depth strip
    t_half = max(tile_size, (3 * tile_size) // 2)
    t_vec = torch.arange(-t_half, t_half, dtype=torch.float32, device=dev)  # (Nt_s,)
    # Primary exclusion adds exact separable filter radii (r1, r2) to STANDALONE_SIDE_U_MIN_PX so
    # convolved edge tails drop to exact 0.0 across 0/45/90/135 deg and curved boundaries!
    u_min_1 = STANDALONE_SIDE_U_MIN_PX + r1
    u_min_2 = STANDALONE_SIDE_U_MIN_PX + r2
    u_primary = torch.arange(u_min_1, u_min_2 + STANDALONE_SIDE_U_SPAN_PX, dtype=torch.float32, device=dev)
    u_fb_max = int(math.ceil(math.sqrt(2.0) * float(u_min_2))) + 1
    u_fallback = torch.arange(r1 + 1, u_fb_max, dtype=torch.float32, device=dev)

    nv = (t_sg_all.double() ** 2).clamp(min=_NUM_EPS_F64)  # (n_ut,) float64
    sig_e_d = (
        t_sig_edge.double().clamp(min=0.0)
        if t_sig_edge is not None
        else torch.zeros(n_ut, dtype=torch.float64, device=dev)
    )
    step_d = (
        t_luma_step.double().clamp(min=0.0)
        if t_luma_step is not None
        else torch.zeros(n_ut, dtype=torch.float64, device=dev)
    )

    def _tan_ac_var(
        arr: torch.Tensor, m: torch.Tensor
    ) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
        """Bessel-corrected tangent-centered variance at each normal offset u (exact zero normal step bleed!)."""
        cnt_u = m.sum(dim=1)  # (n_ut, Nu)
        mu_u = (arr * m).sum(dim=1) / cnt_u.clamp(min=1.0)
        u_ok = (cnt_u >= 2.0).to(torch.float64)
        m_u = m * u_ok[:, None, :]
        dof_raw = ((cnt_u - 1.0).clamp(min=0.0) * u_ok).sum(dim=1)
        m_cnt = (cnt_u * u_ok).sum(dim=1)
        var_ac = (((arr - mu_u[:, None, :]) ** 2) * m_u).sum(dim=(1, 2)) / dof_raw.clamp(min=1.0)
        return var_ac, dof_raw, m_cnt, cnt_u * u_ok

    def _collect_strip(
        sign_u: float,
        mask_s: torch.Tensor,
        u_vec_s: torch.Tensor,
        is_primary: bool,
    ) -> Dict[str, torch.Tensor]:
        # Exact Chebyshev erosion matching separable 2D filter support (zero cross-boundary stencil overlap!)
        pure_r1 = _erode_chebyshev(mask_s, u_min_1 if is_primary else r1)
        pure_r2 = _erode_chebyshev(mask_s, u_min_2 if is_primary else r2)
        u_s = sign_u * u_vec_s  # (Nu,)
        # Broadcast (n_ut, Nt_s, Nu) using exact integer pixel indexing (zero diagonal bilinear attenuation!)
        sx = tx0[:, None, None] + u_s[None, None, :] * tnx[:, None, None] + t_vec[None, :, None] * ttx[:, None, None]
        sy = ty0[:, None, None] + u_s[None, None, :] * tny[:, None, None] + t_vec[None, :, None] * tty[:, None, None]
        in_f = (sx >= 0.0) & (sx < float(W4)) & (sy >= 0.0) & (sy < float(H4))
        ix = torch.floor(sx).long().clamp(0, W4 - 1)
        iy = torch.floor(sy).long().clamp(0, H4 - 1)
        m1 = (in_f & pure_r1[iy, ix] & side_fin_r1[iy, ix]).to(torch.float64)
        m2 = (in_f & pure_r2[iy, ix] & side_fin_r2[iy, ix]).to(torch.float64)
        cnt1 = m1.sum(dim=(1, 2))
        cnt2 = m2.sum(dim=(1, 2))

        tnx_d = tnx.double()[:, None, None]
        tny_d = tny.double()[:, None, None]
        ttx_d = ttx.double()[:, None, None]
        tty_d = tty.double()[:, None, None]

        gx1_v = gx1[iy, ix].double()
        gy1_v = gy1[iy, ix].double()
        gx2_v = gx2[iy, ix].double()
        gy2_v = gy2[iy, ix].double()
        lp1_v = lp1[iy, ix].double()
        lp2_v = lp2[iy, ix].double()

        gn1 = gx1_v * tnx_d + gy1_v * tny_d
        gt1 = gx1_v * ttx_d + gy1_v * tty_d
        gn2 = gx2_v * tnx_d + gy2_v * tny_d
        gt2 = gx2_v * ttx_d + gy2_v * tty_d

        # Tangent-centered AC energies for normal derivatives & low-pass (cancels any normal-only step bleed!)
        e1n, dof1n, cnt1n, _ = _tan_ac_var(gn1, m1)
        e1n_m2, _, _, _ = _tan_ac_var(gn1, m2)
        e2n, _, _, _ = _tan_ac_var(gn2, m2)
        var_lp1, _, _, _ = _tan_ac_var(lp1_v, m1)
        var_lp2, dof_lp, cnt_lp, w_u2 = _tan_ac_var(lp2_v, m2)
        e1t = ((gt1 * gt1) * m1).sum(dim=(1, 2)) / cnt1.clamp(min=1.0)
        e1t_m2 = ((gt1 * gt1) * m2).sum(dim=(1, 2)) / cnt2.clamp(min=1.0)
        e2t = ((gt2 * gt2) * m2).sum(dim=(1, 2)) / cnt2.clamp(min=1.0)

        # Exact Marshall (1996) Appendix A optical cross-boundary bleed weights at each normal depth u:
        #   I = alpha(u) * T_other + (1 - alpha(u)) * T_self,  alpha(u) = 0.5 * erfc(u_eff / (sqrt(2) * sig_eff))
        # Plus exact normal pixel-quantization step-jitter variance Var(du)=1/12 * (u/se1^2 * step * alpha')^2.
        u_eff = (u_vec_s.double() - float(EDGE_PEAK_SEARCH_RADIUS_PX)).clamp(min=0.0)[None, :]
        se1 = torch.sqrt(sig_e_d * sig_e_d + s1 * s1)[:, None]
        se2 = torch.sqrt(sig_e_d * sig_e_d + s2 * s2)[:, None]
        has_eb = (sig_e_d > _NUM_EPS_F64)[:, None].to(torch.float64)
        a1 = has_eb * 0.5 * torch.erfc(u_eff / (math.sqrt(2.0) * se1))
        a2 = has_eb * 0.5 * torch.erfc(u_eff / (math.sqrt(2.0) * se2))
        ap1 = has_eb * torch.exp(-0.5 * (u_eff / se1) ** 2) / (math.sqrt(2.0 * math.pi) * se1)
        ap2 = has_eb * torch.exp(-0.5 * (u_eff / se2) ** 2) / (math.sqrt(2.0 * math.pi) * se2)
        step_jit_u = (1.0 / 12.0) * ((u_eff / (se1 * se1)) * step_d[:, None] * ap1) ** 2

        w1_raw = m1.sum(dim=1)  # (n_ut, Nu)
        w2_raw = m2.sum(dim=1)
        w1_sum = w1_raw.sum(dim=1).clamp(min=1.0)
        w2_raw_sum = w2_raw.sum(dim=1).clamp(min=1.0)
        w2_sum = w_u2.sum(dim=1).clamp(min=1.0)

        a1_sq_u = a1 * a1
        a2_sq_u = a2 * a2
        ap1_sq_u = ap1 * ap1
        ap2_sq_u = ap2 * ap2
        a1_sq_m = (a1_sq_u * w1_raw).sum(dim=1) / w1_sum
        ap1_sq_m = (ap1_sq_u * w1_raw).sum(dim=1) / w1_sum
        a1_sq_m2 = (a1_sq_u * w2_raw).sum(dim=1) / w2_raw_sum
        ap1_sq_m2 = (ap1_sq_u * w2_raw).sum(dim=1) / w2_raw_sum
        a2_sq_m = (a2_sq_u * w_u2).sum(dim=1) / w2_sum
        a2_sq_m2 = (a2_sq_u * w2_raw).sum(dim=1) / w2_raw_sum
        ap2_sq_m2 = (ap2_sq_u * w2_raw).sum(dim=1) / w2_raw_sum
        step_jit_m = (step_jit_u * w1_raw).sum(dim=1) / w1_sum

        # Exact Kish effective sample size for the exponentially decaying cross-boundary bleed tail
        # divided by the 2D Gaussian correlation area of the blurred cross-boundary signal
        n_eff_1 = ((a1_sq_u * w1_raw).sum(dim=1) ** 2) / (
            (a1_sq_u * a1_sq_u * w1_raw).sum(dim=1).clamp(min=_NUM_EPS_F64)
        )
        n_eff_2 = ((a2_sq_u * w_u2).sum(dim=1) ** 2) / (
            (a2_sq_u * a2_sq_u * w_u2).sum(dim=1).clamp(min=_NUM_EPS_F64)
        )
        ac_bleed_1 = (4.0 * math.pi) * se1[:, 0] * s1
        ac_bleed_2 = (4.0 * math.pi) * (se2[:, 0] ** 2)
        dof_bleed_1 = (n_eff_1 / ac_bleed_1.clamp(min=1.0)).clamp(min=1.0)
        dof_bleed_2 = (n_eff_2 / ac_bleed_2.clamp(min=1.0)).clamp(min=1.0)

        # Require sufficient pure pixels at BOTH s1 and s2 so blur ratio e1/e2 never guesses without s2!
        valid_s = (cnt1 >= float(STANDALONE_SIDE_MIN_PX)) & (cnt2 >= float(STANDALONE_SIDE_MIN_PX))
        return {
            "e1n": e1n,
            "e1t": e1t,
            "e1n_m2": e1n_m2,
            "e1t_m2": e1t_m2,
            "e2n": e2n,
            "e2t": e2t,
            "var_lp1": var_lp1,
            "var_lp2": var_lp2,
            "cnt1": cnt1,
            "cnt2": cnt2,
            "dof1n": dof1n,
            "cnt1n": cnt1n,
            "dof_lp": dof_lp,
            "cnt_lp": cnt_lp,
            "a1_sq_m": a1_sq_m,
            "ap1_sq_m": ap1_sq_m,
            "a1_sq_m2": a1_sq_m2,
            "ap1_sq_m2": ap1_sq_m2,
            "a2_sq_m": a2_sq_m,
            "a2_sq_m2": a2_sq_m2,
            "ap2_sq_m2": ap2_sq_m2,
            "step_jit_m": step_jit_m,
            "dof_bleed_1": dof_bleed_1,
            "dof_bleed_2": dof_bleed_2,
            "valid_s": valid_s,
        }

    def _pick_strip(sign_u: float, mask_s: torch.Tensor) -> Dict[str, torch.Tensor]:
        st_p = _collect_strip(sign_u, mask_s, u_primary, True)
        if not bool(st_p["valid_s"].all()):
            st_f = _collect_strip(sign_u, mask_s, u_fallback, False)
            vp = st_p["valid_s"]
            return {
                k: (vp | st_f[k]) if k == "valid_s" else torch.where(vp, st_p[k], st_f[k])
                for k in st_p
            }
        return st_p

    st_a = _pick_strip(-1.0, mask_a)
    st_b = _pick_strip(+1.0, mask_b)

    def _finalize_side(
        st: Dict[str, torch.Tensor], st_other: Dict[str, torch.Tensor]
    ) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
        n1_nv = (n1 * nv).clamp(min=_NUM_EPS_F64)
        n2_nv = (n2 * nv).clamp(min=_NUM_EPS_F64)
        nlp_nv = (n_lp * nv).clamp(min=_NUM_EPS_F64)

        th1_t = _wilson_hilferty_chi2_ratio(st["cnt1"] / ac1, z=CONTRAST_SNR_GATE)
        th1_n = _wilson_hilferty_chi2_ratio(st["cnt1n"] / ac1, z=CONTRAST_SNR_GATE)
        th_lp = _wilson_hilferty_chi2_ratio(st["cnt_lp"] / ac_lp, z=CONTRAST_SNR_GATE)
        th_b1 = _wilson_hilferty_chi2_ratio(st["dof_bleed_1"], z=CONTRAST_SNR_GATE)
        th_b2 = _wilson_hilferty_chi2_ratio(st["dof_bleed_2"], z=CONTRAST_SNR_GATE)

        # Exact Marshall cross-boundary texture bleed + normal step-jitter variance floors (0 on primary!)
        bleed_1t = st["a1_sq_m"] * st_other["e1t"]
        bleed_1n = (
            2.0 * (st["a1_sq_m"] * st_other["e1n"] + st["ap1_sq_m"] * st_other["var_lp1"])
            + st["step_jit_m"]
        )
        bleed_lp = st["a2_sq_m"] * st_other["var_lp2"]

        thr_1n = (th1_n * n1_nv + th_b1 * bleed_1n).clamp(min=_NUM_EPS_F64)
        thr_1t = (th1_t * n1_nv + th_b1 * bleed_1t).clamp(min=_NUM_EPS_F64)
        thr_lp = (th_lp * nlp_nv + th_b2 * bleed_lp).clamp(min=_NUM_EPS_F64)

        q1n = torch.where(st["dof1n"] >= 1.0, st["e1n"] / thr_1n, torch.zeros_like(st["e1n"]))
        q1t = st["e1t"] / thr_1t
        q_lp = torch.where(st["dof_lp"] >= 1.0, st["var_lp2"] / thr_lp, torch.zeros_like(st["var_lp2"]))

        ex_max = torch.maximum(torch.maximum(q1n - 1.0, q1t - 1.0), q_lp - 1.0)
        valid_s = st["valid_s"]
        conf_raw = FOCUS_MIN_CONFIDENCE + (1.0 - FOCUS_MIN_CONFIDENCE) * (
            ex_max.clamp(min=0.0) / (1.0 + ex_max.clamp(min=0.0))
        )
        conf_s = torch.where(valid_s & (ex_max > 0.0), conf_raw, torch.zeros_like(conf_raw)).float()

        # Matched-support blur-width ratio on `m2` (exact same pixels for s1 & s2, subtracting noise + bleed)
        bleed_1t_m2 = st["a1_sq_m2"] * st_other["e1t_m2"]
        bleed_2t_m2 = st["a2_sq_m2"] * st_other["e2t"]
        bleed_1n_m2 = 2.0 * (st["a1_sq_m2"] * st_other["e1n_m2"] + st["ap1_sq_m2"] * st_other["var_lp1"])
        bleed_2n_m2 = 2.0 * (st["a2_sq_m2"] * st_other["e2n"] + st["ap2_sq_m2"] * st_other["var_lp2"])

        def _dir_sigma(
            e1_d: torch.Tensor,
            e2_d: torch.Tensor,
            q1_d: torch.Tensor,
            b1_d: torch.Tensor,
            b2_d: torch.Tensor,
        ) -> torch.Tensor:
            s1_sig = (e1_d - n1_nv - b1_d).clamp(min=0.0)
            s2_sig = (e2_d - n2_nv - b2_d).clamp(min=0.0)
            has_s2 = s2_sig > (_NUM_EPS * torch.maximum(e2_d, n2_nv))
            ratio_r = torch.sqrt((s1_sig / s2_sig.clamp(min=_NUM_EPS_F64)).clamp(min=0.0))
            sig_from_r = torch.where(
                ratio_r > (1.0 + _NUM_EPS),
                torch.sqrt((sr2 / (ratio_r - 1.0).clamp(min=_NUM_EPS) - s1_eff2).clamp(min=0.0)),
                torch.full_like(ratio_r, sat_sig),
            )
            sig_fine = torch.where(has_s2, sig_from_r, torch.zeros_like(sig_from_r))
            return torch.where(q1_d > 1.0, sig_fine, torch.full_like(sig_fine, sat_sig)).clamp(0.0, sat_sig)

        sig_n = _dir_sigma(st["e1n_m2"], st["e2n"], q1n, bleed_1n_m2, bleed_2n_m2)
        sig_t = _dir_sigma(st["e1t_m2"], st["e2t"], q1t, bleed_1t_m2, bleed_2t_m2)
        # Sharpest orthogonal axis recovers isotropic optical defocus while resisting directional motion blur
        sig_s = torch.minimum(sig_n, sig_t).float()
        inf_s = sigma_px_to_focus_score(sig_s)
        q1_act = (q1n > 1.0) | (q1t > 1.0)
        return inf_s[inv_t], conf_s[inv_t], valid_s[inv_t], sig_s[inv_t], q1_act[inv_t]

    inf_a, conf_a, val_a, sig_a, q1_a = _finalize_side(st_a, st_b)
    inf_b, conf_b, val_b, sig_b, q1_b = _finalize_side(st_b, st_a)
    return inf_a, conf_a, val_a, sig_a, inf_b, conf_b, val_b, sig_b, q1_a, q1_b


def _active_tile_mask_from_pixels(pixel_mask: torch.Tensor, tile_size: int) -> torch.Tensor:
    """Compute `(TH, TW)` bool mask of `tile_size x tile_size` tiles containing >= 1 active pixel."""
    H4, W4 = pixel_mask.shape[-2:]
    ts = int(tile_size)
    th = (H4 + ts - 1) // ts
    tw = (W4 + ts - 1) // ts
    pad_h = th * ts - H4
    pad_w = tw * ts - W4
    m = pixel_mask.float()
    if pad_h > 0 or pad_w > 0:
        m = Fn.pad(m[None, None], (0, pad_w, 0, pad_h), mode="constant", value=0.0)[0, 0]
    return m.view(th, ts, tw, ts).amax(dim=(1, 3)) > 0.5


def run_edge_blur_order(
    Y_full: torch.Tensor,
    region_a_mask: torch.Tensor,
    focus_map: Optional[
        Union[BlurWidthResult, CellBlurGrid, FocusMapData, Mapping[str, Any], torch.Tensor, np.ndarray, bytes, str, os.PathLike]
    ] = None,
    sigma_grain: Union[float, torch.Tensor] = 0.0,
    *,
    region_b_mask: Optional[torch.Tensor] = None,
    v_a: Optional[torch.Tensor] = None,
    v_b: Optional[torch.Tensor] = None,
    motion_unit: str = "full_px",
    shutter_duty: float = DEFAULT_SHUTTER_DUTY,
    method: str = "both",
    tile_size: int = OUTLINE_TILE_PX,
    segment_half_len: int = 4,
    profile_half_len: int = 10,
    apply_motion_gate: bool = True,
    quantization_step: float = 0.0,
    intensity_range: Optional[float] = None,
) -> EdgeBlurOrderOutput:
    """Item 11b (`edge_blur_order`): outline-tile-only front/behind depth-order vote beside `6f`.

    Optical law (Marshall et al. 1996, Mather 1996/97, Asada et al. 1998):
      The occluding boundary inherits the optical blur width of whichever surface is IN FRONT.

    Single-measure rewiring (Entry #35):
      - Natively accepts `BlurWidthResult` (reading full-res `areas` for side optical widths and
        `edges` for luminance-step boundary optical widths with directional Gauss*Box deconvolution
        and `motion_swamped_mask` abstention, zero `3.464 px` saturation ceiling), `CellBlurGrid`,
        legacy `kFocusMap`, OR standalone mode (`focus_map=None`, delegating to `compute_blur_width`
        with scale-invariant canonical 10-bit normalization and beside-outline micro-texture fusion).
      - Multi-scale `[0.7, 8.0] px` support across all 4 orientations (`0/45/90/135 deg`) for both
        luminance-step boundaries and equal-mean-colour textured boundaries (via matched quadrature /
        Gaussian-gradient energy envelope + 16x16 outline-tile pooling).
    """
    Y = Y_full.float()
    if Y.ndim != 2:
        raise ValueError(f"Expected 2D full-res luma Y_full (H4, W4), got shape {tuple(Y.shape)}")
    dev = Y.device
    H4, W4 = Y.shape
    mask_a = region_a_mask.to(dev).bool()
    if mask_a.shape != (H4, W4):
        raise ValueError(f"region_a_mask shape {tuple(mask_a.shape)} != Y_full shape {(H4, W4)}")
    mask_b = (~mask_a) if region_b_mask is None else region_b_mask.to(dev).bool()
    if mask_b.shape != (H4, W4):
        raise ValueError(f"region_b_mask shape {tuple(mask_b.shape)} != Y_full shape {(H4, W4)}")
    if v_a is not None and (v_a.ndim != 3 or v_a.shape[0] < 2):
        raise ValueError(f"Expected v_a motion field shape (2+, H, W), got {tuple(v_a.shape)}")
    if v_b is not None and (v_b.ndim != 3 or v_b.shape[0] < 2):
        raise ValueError(f"Expected v_b motion field shape (2+, H, W), got {tuple(v_b.shape)}")
    tau = float(shutter_duty)
    if not math.isfinite(tau) or tau <= 0.0:
        raise ValueError(f"shutter_duty must be finite and > 0.0, got {shutter_duty!r}")
    rn = int(profile_half_len)
    if rn < 2:
        raise ValueError(f"profile_half_len must be >= 2, got {profile_half_len}")
    rt = int(segment_half_len)
    if rt < 0:
        raise ValueError(f"segment_half_len must be >= 0, got {segment_half_len}")
    ts = int(tile_size)
    if ts < 1:
        raise ValueError(f"tile_size must be >= 1, got {tile_size}")
    if method not in ("both", "zhuo_sim", "elder_zucker"):
        raise ValueError(f"Unknown edge blur method {method!r}; expected 'both', 'zhuo_sim', or 'elder_zucker'")
    if intensity_range is not None:
        if isinstance(intensity_range, bool) or not isinstance(intensity_range, (int, float, np.integer, np.floating)):
            raise ValueError(f"intensity_range must be a positive finite float, got {intensity_range!r}")
        ir_val = float(intensity_range)
        if not math.isfinite(ir_val) or ir_val <= 0.0:
            raise ValueError(f"intensity_range must be finite and > 0.0, got {intensity_range!r}")
    else:
        ir_val = None
    sg_valid = _validate_sigma_grain(sigma_grain, dev)
    y_finite = torch.isfinite(Y)
    noise_floor = _effective_noise_floor(Y_full, Y[y_finite], quantization_step)

    standalone_mode = focus_map is None
    fm: Optional[FocusMapData] = None if standalone_mode else load_focus_map(focus_map, device=dev)
    bw_res: Optional[BlurWidthResult] = (
        fm.blur_width_result
        if (fm is not None and _is_blur_width_result(fm.blur_width_result))
        else None
    )

    motion_fields_provided = (v_a is not None) or (v_b is not None)
    if not apply_motion_gate:
        edge_motion_gate_status = "disabled_by_caller"
    elif bw_res is not None:
        edge_motion_gate_status = (
            "active_blur_width_directional_deconv_and_flow"
            if motion_fields_provided
            else "active_blur_width_directional_deconv"
        )
    elif motion_fields_provided:
        edge_motion_gate_status = "active_gated_by_motion_fields"
    else:
        edge_motion_gate_status = "missing_motion_fields_ungated_assumed_static"

    fm_diag: Dict[str, Any] = {
        "focus_map_provided": not standalone_mode,
        "focus_map_mode": (
            "standalone_blur_width_beside_outline"
            if standalone_mode
            else ("shared_blur_width" if bw_res is not None else "shared_kfocus_map")
        ),
        "standalone_side_measurement": bool(standalone_mode),
        "blur_width_delegated": bool(standalone_mode or bw_res is not None),
        "motion_fields_provided": bool(motion_fields_provided),
        "motion_gate_status": edge_motion_gate_status,
    }

    # Identify strict 4-connected 1-px boundary locus between region A and region B
    # (crisp 1-px locus across 0, 45, 90, 135 deg without diagonal staircase doubling)
    dil_b = _dilate_4conn(mask_b)
    dil_a = _dilate_4conn(mask_a)
    boundary_mask = mask_a & dil_b
    if not bool(boundary_mask.any()):
        boundary_mask = mask_b & dil_a

    active_tiles = _active_tile_mask_from_pixels(boundary_mask, ts)
    order_vote = torch.zeros((H4, W4), dtype=torch.int8, device=dev)
    order_conf = torch.zeros((H4, W4), dtype=torch.float32, device=dev)
    sigma_edge_map = torch.full((H4, W4), float("nan"), dtype=torch.float32, device=dev)
    sigma_zs_map = torch.full((H4, W4), float("nan"), dtype=torch.float32, device=dev)
    sigma_ez_map = torch.full((H4, W4), float("nan"), dtype=torch.float32, device=dev)
    abstain_reasons: Dict[str, int] = {
        "plain_side": 0,
        "equal_sharpness": 0,
        "motion_blur_across_edge": 0,
        "low_contrast": 0,
        "ambiguous_width": 0,
        "insufficient_segment": 0,
    }
    tile_votes: Dict[Tuple[int, int], Tuple[int, float]] = {}

    by_idx, bx_idx = torch.nonzero(boundary_mask, as_tuple=True)
    n_bnd = int(by_idx.numel())
    if n_bnd == 0:
        return EdgeBlurOrderOutput(
            order_vote=order_vote,
            order_confidence=order_conf,
            sigma_edge=sigma_edge_map,
            sigma_edge_zs=sigma_zs_map,
            sigma_edge_ez=sigma_ez_map,
            boundary_mask=boundary_mask,
            active_tiles=active_tiles,
            vote_share=0.0,
            abstain_reasons=abstain_reasons,
            tile_votes=tile_votes,
            diagnostics={
                **fm_diag,
                "n_boundary_px": 0,
                "active_tile_count": 0,
                "total_tile_count": int(active_tiles.numel()),
            },
        )

    # Smooth signed indicator `M = +1 (B) - 1 (A)` to extract unit normal pointing from A (-) toward B (+)
    signed_m = mask_b.float() - mask_a.float()
    smooth_m = _gaussian_blur_2d(signed_m, 2.0)
    gx_m, gy_m = _sobel_3x3(smooth_m)
    nx_raw = gx_m[by_idx, bx_idx]
    ny_raw = gy_m[by_idx, bx_idx]
    n_norm = torch.sqrt(nx_raw * nx_raw + ny_raw * ny_raw).clamp(min=_NUM_EPS)
    nx = nx_raw / n_norm
    ny = ny_raw / n_norm
    tx = -ny  # Unit tangent along the outline
    ty = nx

    # Center coordinates (pixel centers at x + 0.5, y + 0.5 for align_corners=False)
    x0 = bx_idx.float() + 0.5  # (N_bnd,)
    y0 = by_idx.float() + 0.5

    # Active outline tile indexing & shared grain std at boundary pixels
    tile_y = torch.div(by_idx, ts, rounding_mode="floor")
    tile_x = torch.div(bx_idx, ts, rounding_mode="floor")
    tw = active_tiles.shape[1]
    tile_flat = tile_y * tw + tile_x
    uniq_tiles, inv_t = torch.unique(tile_flat, return_inverse=True)
    n_ut = int(uniq_tiles.numel())

    eff_cell_px = fm.cell_px if fm is not None else ts
    sg_px = _sample_sigma_grain_at_coords(sg_valid, y0, x0, H4, W4, dev, cell_px=eff_cell_px).clamp(min=noise_floor)

    # Step cleanly inside side A (-n) and side B (+n) by 1 full cell width (leaving any mixed boundary cell,
    # including 45/135 deg diagonals & non-multiple frame widths), falling back to 0.5*cell only on thin regions.
    ya_in, xa_in, yb_in, xb_in = _step_inside_sides(
        y0, x0, ny, nx, mask_a, mask_b,
        step_primary=float(eff_cell_px),
        step_fallback=max(2.0, 0.5 * float(eff_cell_px)),
    )

    # Obtain side optical widths (and standalone blur_width delegation) BEFORE 1D profile sampling so
    # profile half-length `rn_eff` and texture-envelope scale automatically adapt across `[0.7, 8.0] px`!
    Y_safe = torch.where(y_finite, Y, torch.zeros_like(Y))
    bw_standalone: Optional[BlurWidthResult] = None
    bw_active: Optional[BlurWidthResult] = None
    if standalone_mode:
        bw_standalone, standalone_scale, standalone_bucket = _run_standalone_blur_width(
            Y_full, Y, y_finite, mask_a, mask_b, sg_valid, v_a, v_b,
            motion_unit, tau, apply_motion_gate, quantization_step, intensity_range=ir_val,
        )
        fm_diag["standalone_intensity_scale"] = float(standalone_scale)
        fm_diag["standalone_range_bucket"] = str(standalone_bucket)
        bw_active = bw_standalone
        inf_a_bw, conf_a_bw, val_a_bw, sig_a_bw, inf_b_bw, conf_b_bw, val_b_bw, sig_b_bw = _sample_bw_areas_on_sides(
            bw_standalone, mask_a, mask_b, y0, x0, ya_in, xa_in, yb_in, xb_in, dev
        )
        side_probe_ok = (
            val_a_bw & val_b_bw & torch.isfinite(sig_a_bw) & torch.isfinite(sig_b_bw)
            & (conf_a_bw >= FOCUS_MIN_CONFIDENCE) & (conf_b_bw >= FOCUS_MIN_CONFIDENCE)
        )
        max_side_sig_est = (
            float(torch.maximum(sig_a_bw[side_probe_ok], sig_b_bw[side_probe_ok]).max().item())
            if bool(side_probe_ok.any())
            else 0.0
        )
        min_side_sig_est = (
            float(torch.minimum(sig_a_bw[side_probe_ok], sig_b_bw[side_probe_ok]).median().item())
            if bool(side_probe_ok.any())
            else 0.0
        )
        ps_sa = getattr(bw_standalone.areas, "piece_stats", {}) or {}
        sp_a_bw_val = _extract_piece_spread_px(ps_sa, 1)
        sp_b_bw_val = _extract_piece_spread_px(ps_sa, 2)
        # Verify against beside-outline fine-scale detector whenever standalone areas report > 1.5 px on
        # both sides (prevents periodic fine-texture beat ripples from falsely triggering coarse envelope).
        if min_side_sig_est > EDGE_PROFILE_SIGMA_1 or max_side_sig_est > FOCUS_BLUR_SAT_SIGMA_PX:
            t_all_cnt_pre = _det_index_add(n_ut, inv_t, torch.ones(n_bnd, dtype=torch.float32, device=dev))
            t_sg_pre = (_det_index_add(n_ut, inv_t, sg_px) / t_all_cnt_pre.clamp(min=1.0)).clamp(min=noise_floor)
            _, ca_p, va_p, sa_p, _, cb_p, vb_p, sb_p, q1a_p, q1b_p = _measure_sides_beside_outline(
                Y_safe, y_finite, mask_a, mask_b, y0, x0, ny, nx, inv_t, n_ut, t_sg_pre, ts,
                t_sig_edge=None, t_luma_step=None,
            )
            def _pre_fuse(vb: torch.Tensor, cb: torch.Tensor, sb: torch.Tensor, vt: torch.Tensor, ct: torch.Tensor, st: torch.Tensor, q1: torch.Tensor, sp_bw: float) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
                ob = vb & torch.isfinite(sb) & (cb >= FOCUS_MIN_CONFIDENCE)
                ot = vt & torch.isfinite(st) & (ct >= FOCUS_MIN_CONFIDENCE)
                sb_s = torch.where(ob, sb, torch.zeros_like(sb))
                st_s = torch.where(ot, st, torch.zeros_like(st))
                tx_proves_sharp = ot & q1 & (st_s < (FOCUS_BLUR_SAT_SIGMA_PX - MIN_OPTICAL_SIGMA_DIFF_PX))
                bw_tight = ob & (sp_bw <= (_NYQUIST_HALF_PX * sb_s.clamp(min=_NYQUIST_HALF_PX)))
                bw_auth = bw_tight & ((sb_s <= EDGE_PROFILE_SIGMA_1) | (sb_s > FOCUS_BLUR_SAT_SIGMA_PX))
                s_b = torch.where(tx_proves_sharp, torch.minimum(sb_s, st_s), torch.where(bw_auth, sb_s, torch.maximum(sb_s, st_s)))
                s_out = torch.where(ob & ot, s_b, torch.where(ob, sb_s, torch.where(ot, st_s, torch.full_like(sb, float("nan")))))
                return (ob | ot) & torch.isfinite(s_out), s_out, tx_proves_sharp, bw_tight
            ok_ap, sig_ap, tx_sh_ap, bwt_ap = _pre_fuse(val_a_bw, conf_a_bw, sig_a_bw, va_p, ca_p, sa_p, q1a_p, sp_a_bw_val)
            ok_bp, sig_bp, tx_sh_bp, bwt_bp = _pre_fuse(val_b_bw, conf_b_bw, sig_b_bw, vb_p, cb_p, sb_p, q1b_p, sp_b_bw_val)
            both_bw_tight_p = bwt_ap & bwt_bp
            sig_ap = torch.where(both_bw_tight_p & (~tx_sh_ap), sig_a_bw, sig_ap)
            sig_bp = torch.where(both_bw_tight_p & (~tx_sh_bp), sig_b_bw, sig_bp)
            ok_abp = ok_ap & ok_bp
            if bool(ok_abp.any()):
                max_side_sig_est = float(torch.maximum(sig_ap[ok_abp], sig_bp[ok_abp]).max().item())
                min_side_sig_est = float(torch.minimum(sig_ap[ok_abp], sig_bp[ok_abp]).median().item())
    else:
        assert fm is not None
        if bw_res is not None and (int(bw_res.height), int(bw_res.width)) == (H4, W4):
            bw_active = bw_res
            inf_a, conf_a, val_a, sig_a, inf_b, conf_b, val_b, sig_b = _sample_bw_areas_on_sides(
                bw_res, mask_a, mask_b, y0, x0, ya_in, xa_in, yb_in, xb_in, dev
            )
        else:
            inf_a, conf_a, val_a, sig_a = _sample_focus_on_side(fm, ya_in, xa_in, H4, W4)
            inf_b, conf_b, val_b, sig_b = _sample_focus_on_side(fm, yb_in, xb_in, H4, W4)
        side_probe_ok = (
            val_a & val_b & torch.isfinite(sig_a) & torch.isfinite(sig_b)
            & (conf_a >= FOCUS_MIN_CONFIDENCE) & (conf_b >= FOCUS_MIN_CONFIDENCE)
        )
        max_side_sig_est = (
            float(torch.maximum(sig_a[side_probe_ok], sig_b[side_probe_ok]).max().item())
            if bool(side_probe_ok.any())
            else 0.0
        )
        min_side_sig_est = (
            float(torch.minimum(sig_a[side_probe_ok], sig_b[side_probe_ok]).median().item())
            if bool(side_probe_ok.any())
            else 0.0
        )

    # Derived adaptive normal profile half-length (Rule 1): default `rn` covers >= 2.5*sigma for sigma <= rn/2.5;
    # when either side's optical blur exceeds rn/2.5 (e.g. 7.5 px > 4.0 px), widen to 3*sigma (capped at 28 px)
    # so wide Gaussian edge tails fit cleanly without truncation while leaving all <=4 px scenes unchanged!
    if max_side_sig_est > (float(rn) / 2.5):
        rn_need = int(math.ceil(3.0 * max_side_sig_est))
        rn_eff = max(rn, min(28, rn_need, max(rn, min(H4, W4) // 4)))
    else:
        rn_eff = rn

    # Sample normal-tangent strip `(N_bnd, Nt, Nn)` around every active boundary pixel via single vectorized grid_sample
    u_vec = torch.arange(-rn_eff, rn_eff + 1, dtype=torch.float32, device=dev)  # (Nn,)
    v_vec = torch.arange(-rt, rt + 1, dtype=torch.float32, device=dev)  # (Nt,)
    Nn = int(u_vec.numel())
    Nt = int(v_vec.numel())

    # Broadcast: (N_bnd, Nt, Nn)
    sx = x0[:, None, None] + u_vec[None, None, :] * nx[:, None, None] + v_vec[None, :, None] * tx[:, None, None]
    sy = y0[:, None, None] + u_vec[None, None, :] * ny[:, None, None] + v_vec[None, :, None] * ty[:, None, None]

    in_bounds = (sx >= 0.5) & (sx <= float(W4) - 0.5) & (sy >= 0.5) & (sy <= float(H4) - 0.5)
    grid_x = sx * (2.0 / float(W4)) - 1.0
    grid_y = sy * (2.0 / float(H4)) - 1.0
    sample_grid = torch.stack([grid_x, grid_y], dim=-1).view(1, n_bnd * Nt, Nn, 2)

    # Sample full-res luma AND matched multi-scale texture-energy envelope on sanitized Y_safe while
    # tracking exact stencil finiteness so localized NaN/Inf in Y_full NEVER contaminates healthy tiles!
    #   - Sharp-vs-blurred (`min_side_sig_est <= EDGE_PROFILE_SIGMA_1 = 1.5 px`, covering 0.0..1.0 vs 3.5 px):
    #     exact 5-tap quadrature energy `gx^2 + gy^2 + 4 * L^2` (spatial std 0.52 px, zero over-blurring
    #     of 0.0..0.7 px sharp occlusion edges across 0/45/90/135 deg).
    #   - Mid-vs-heavy defocus (`min_side_sig_est > EDGE_PROFILE_SIGMA_1`, e.g. 3.5 vs 7.5 px):
    #     Rayleigh-matched Gaussian gradient + Hessian quadrature `||grad_{s_env}||^2 + w_h * ||Hess_{s_env}||_F^2`
    #     at matched scale `s_env = min(4.0, max(1.0, 0.5 * min_side_sig_est))` (avoids 1/s^4 5-tap collapse
    #     and cancels 1D/2D carrier phase beat across any period/orientation).
    use_coarse_tex_env = min_side_sig_est > EDGE_PROFILE_SIGMA_1
    if use_coarse_tex_env:
        s_env = min(4.0 * ZHUO_SIM_SIGMA_1, max(ZHUO_SIM_SIGMA_1, _NYQUIST_HALF_PX * min_side_sig_est))
        g0_e = _gaussian_1d(s_env, dev)
        g1_e = _gaussian_deriv1_1d(s_env, dev)
        g2_e = _gaussian_deriv2_1d(s_env, dev)
        r_env = int(g0_e.numel() // 2)
        g0_n2 = float(torch.dot(g0_e, g0_e).item())
        g1_n2 = float(torch.dot(g1_e, g1_e).item())
        g2_n2 = float(torch.dot(g2_e, g2_e).item())
        c20_e = float(torch.dot(g2_e, g0_e).item()) ** 2
        n_g1_e = g1_n2 * g0_n2
        n_h2_e = g2_n2 * g0_n2
        n_h11_e = g1_n2 * g1_n2
        # Exact white-noise expectations & variances (Rule 1: (gx,gy), (hxx,hyy), hxy are orthogonal groups!)
        grad_noise_gain = 2.0 * n_g1_e
        hess_noise_gain = 2.0 * (n_h2_e + n_h11_e)
        grad_var_gain = 4.0 * n_g1_e * n_g1_e
        hess_var_gain = 4.0 * n_h2_e * n_h2_e + 4.0 * c20_e * c20_e + 8.0 * n_h11_e * n_h11_e
        tex_spatial_var = s_env * s_env

        y_stencil_ok = _erode_chebyshev(y_finite, r_env)
        y4d_e = Y_safe[None, None]
        gx_e = _conv_sep_2d(y4d_e, g1_e, g0_e)[0, 0]
        gy_e = _conv_sep_2d(y4d_e, g0_e, g1_e)[0, 0]
        hxx_e = _conv_sep_2d(y4d_e, g2_e, g0_e)[0, 0]
        hyy_e = _conv_sep_2d(y4d_e, g0_e, g2_e)[0, 0]
        hxy_e = _conv_sep_2d(y4d_e, g1_e, g1_e)[0, 0]
        grad2_y = gx_e * gx_e + gy_e * gy_e
        hess2_y = hxx_e * hxx_e + 2.0 * hxy_e * hxy_e + hyy_e * hyy_e
        tan_grad_noise_gain = n_g1_e
        tan_hess_noise_gain = n_h2_e
        tan_grad_var_gain = 2.0 * n_g1_e * n_g1_e
        tan_hess_var_gain = 2.0 * n_h2_e * n_h2_e
        tan_spatial_var = s_env * s_env
        stack_in = torch.stack(
            [Y_safe, grad2_y, hess2_y, mask_a.float(), mask_b.float(), y_stencil_ok.float(),
             gx_e, gy_e, hxx_e, hxy_e, hyy_e],
            dim=0,
        )[None]
        sampled = Fn.grid_sample(
            stack_in, sample_grid, mode="bilinear", padding_mode="border", align_corners=False
        )[0].view(11, n_bnd, Nt, Nn)
        y_strip = sampled[0]
        g2_strip = sampled[1]
        h2_strip = sampled[2]
        ma_strip = sampled[3]
        mb_strip = sampled[4]
        fin_strip = sampled[5]
        tx_b = tx[:, None, None]
        ty_b = ty[:, None, None]
        gt_strip = sampled[6] * tx_b + sampled[7] * ty_b
        htt_strip = (
            sampled[8] * (tx_b * tx_b)
            + 2.0 * sampled[9] * (tx_b * ty_b)
            + sampled[10] * (ty_b * ty_b)
        )
        gt2_strip = gt_strip * gt_strip
        htt2_strip = htt_strip * htt_strip
    else:
        y_stencil_ok = Fn.max_pool2d((~y_finite)[None, None].float(), 3, 1, 1)[0, 0] < 0.5
        y_pad_x = Fn.pad(Y_safe[None, None], (1, 1, 0, 0), mode="replicate")[0, 0]
        y_pad_y = Fn.pad(Y_safe[None, None], (0, 0, 1, 1), mode="replicate")[0, 0]
        gx_c = 0.5 * (y_pad_x[:, 2:] - y_pad_x[:, :-2])
        gy_c = 0.5 * (y_pad_y[2:, :] - y_pad_y[:-2, :])
        lap_k = torch.tensor([[0.0, 0.25, 0.0], [0.25, -1.0, 0.25], [0.0, 0.25, 0.0]], dtype=torch.float32, device=dev)
        lap_y = Fn.conv2d(Fn.pad(Y_safe[None, None], (1, 1, 1, 1), mode="replicate"), lap_k.view(1, 1, 3, 3))[0, 0]
        grad2_y = gx_c * gx_c + gy_c * gy_c + QUADRATURE_LAP_WEIGHT * lap_y * lap_y
        hess2_y = torch.zeros_like(grad2_y)
        grad_noise_gain = QUADRATURE_TEX_NOISE_VAR
        hess_noise_gain = 0.0
        grad_var_gain = QUADRATURE_TEX_ENERGY_VAR_GAIN
        hess_var_gain = 0.0
        tex_spatial_var = QUADRATURE_TEX_SPATIAL_VAR
        # Pure tangent 3-tap finite differences along `dim=1` (`v`): exact 0.0 normal-direction spatial blur,
        # exact zero `alpha'(u)*(I_A - I_B)` step-edge spike, orthogonal white-noise kernels `[-0.5, 0, 0.5]` & `[1, -2, 1]`!
        tan_grad_noise_gain = 0.5
        tan_hess_noise_gain = 6.0
        tan_grad_var_gain = 0.5
        tan_hess_var_gain = 72.0
        tan_spatial_var = 0.0
        stack_in = torch.stack([Y_safe, grad2_y, hess2_y, mask_a.float(), mask_b.float(), y_stencil_ok.float()], dim=0)[None]
        sampled = Fn.grid_sample(
            stack_in, sample_grid, mode="bilinear", padding_mode="border", align_corners=False
        )[0].view(6, n_bnd, Nt, Nn)
        y_strip = sampled[0]
        g2_strip = sampled[1]
        h2_strip = sampled[2]
        ma_strip = sampled[3]
        mb_strip = sampled[4]
        fin_strip = sampled[5]
        gt2_strip = torch.zeros_like(y_strip)
        htt2_strip = torch.zeros_like(y_strip)
        if Nt >= 3:
            gt_1d = 0.5 * (y_strip[:, 2:, :] - y_strip[:, :-2, :])
            htt_1d = y_strip[:, 2:, :] - 2.0 * y_strip[:, 1:-1, :] + y_strip[:, :-2, :]
            gt2_strip[:, 1:-1, :] = gt_1d * gt_1d
            htt2_strip[:, 1:-1, :] = htt_1d * htt_1d

    # Tangent row weight: keep rows that cleanly straddle A (on u < -1) and B (on u > +1) inside frame
    # AND whose luminance stencil is 100% finite across the core normal profile
    core_lo = rn_eff - rn
    core_hi = rn_eff + rn + 1
    left_a = (ma_strip[:, :, : rn_eff - 1].mean(dim=2) > 0.5) & in_bounds[:, :, core_lo : rn_eff - 1].all(dim=2)
    right_b = (mb_strip[:, :, rn_eff + 2 :].mean(dim=2) > 0.5) & in_bounds[:, :, rn_eff + 2 : core_hi].all(dim=2)
    row_finite = (fin_strip > (1.0 - _F32_ROUNDING_GUARD)).all(dim=2)
    row_ok = left_a & right_b & row_finite  # (N_bnd, Nt)
    n_rows_ok = row_ok.float().sum(dim=1)  # (N_bnd,)
    # Require >= EDGE_ORDER_MIN_SEGMENT_PX finite straddling rows AND that this pixel's own center normal profile is finite
    seg_ok = (n_rows_ok >= float(EDGE_ORDER_MIN_SEGMENT_PX)) & row_finite[:, rt]

    row_w = row_ok.float() / n_rows_ok.clamp(min=1.0)[:, None]  # (N_bnd, Nt)
    prof_luma = (y_strip * row_w[:, :, None]).sum(dim=1)  # (N_bnd, Nn)
    # Tangent-direction texture variance at outer plateaus (100% invariant to ANY normal-direction blur ramp,
    # since d_t alpha(u) == 0!): separates true luminance steps from equal-mean-colour textured fluctuations!
    y_dev_sq = ((y_strip - prof_luma[:, None, :]) ** 2 * row_w[:, :, None]).sum(dim=1)  # (N_bnd, Nn)
    outer_n = max(1, min(3, rn_eff - 2))
    tex_tan_var_px = 0.5 * (y_dev_sq[:, :outer_n].mean(dim=1) + y_dev_sq[:, -outer_n:].mean(dim=1))

    # Pool normal-aligned 1D profiles along the short outline segment inside each active 16x16 outline tile
    # BEFORE running Zhuo-Sim & Elder-Zucker (Entry #33: "along a short piece of outline, not per pixel").
    seg_w = seg_ok.float()
    t_seg_cnt = _det_index_add(n_ut, inv_t, seg_w)
    t_all_cnt = _det_index_add(n_ut, inv_t, torch.ones(n_bnd, dtype=torch.float32, device=dev))
    t_luma_sum = _det_index_add(n_ut, inv_t, prof_luma * seg_w[:, None])
    g2_mean_px = (g2_strip * row_w[:, :, None]).sum(dim=1)  # (N_bnd, Nn)
    h2_mean_px = (h2_strip * row_w[:, :, None]).sum(dim=1)  # (N_bnd, Nn)
    if use_coarse_tex_env:
        tan_row_ok = row_ok
    else:
        tan_row_ok = torch.zeros_like(row_ok)
        if Nt >= 3:
            tan_row_ok[:, 1:-1] = row_ok[:, :-2] & row_ok[:, 1:-1] & row_ok[:, 2:]
    n_tan_rows = tan_row_ok.float().sum(dim=1)
    tan_row_w = tan_row_ok.float() / n_tan_rows.clamp(min=1.0)[:, None]
    tan_seg_ok = seg_ok & (n_tan_rows >= 1.0)
    tan_seg_w = tan_seg_ok.float()
    gt2_mean_px = (gt2_strip * tan_row_w[:, :, None]).sum(dim=1)
    htt2_mean_px = (htt2_strip * tan_row_w[:, :, None]).sum(dim=1)

    t_g2_sum = _det_index_add(n_ut, inv_t, g2_mean_px * seg_w[:, None])
    t_h2_sum = _det_index_add(n_ut, inv_t, h2_mean_px * seg_w[:, None])
    t_tan_cnt = _det_index_add(n_ut, inv_t, tan_seg_w)
    t_gt2_sum = _det_index_add(n_ut, inv_t, gt2_mean_px * tan_seg_w[:, None])
    t_htt2_sum = _det_index_add(n_ut, inv_t, htt2_mean_px * tan_seg_w[:, None])
    t_tan_var_sum = _det_index_add(n_ut, inv_t, tex_tan_var_px * seg_w)
    t_rows_sum = _det_index_add(n_ut, inv_t, n_rows_ok * seg_w)
    t_sg_sum = _det_index_add(n_ut, inv_t, sg_px * seg_w)
    t_sg_all_sum = _det_index_add(n_ut, inv_t, sg_px)
    t_nx_sum = _det_index_add(n_ut, inv_t, nx)
    t_ny_sum = _det_index_add(n_ut, inv_t, ny)
    t_n_norm = torch.sqrt(t_nx_sum * t_nx_sum + t_ny_sum * t_ny_sum).clamp(min=_NUM_EPS)
    t_nx_u = t_nx_sum / t_n_norm
    t_ny_u = t_ny_sum / t_n_norm

    t_has_seg = t_seg_cnt >= float(EDGE_ORDER_MIN_SEGMENT_PX)
    t_has_tan = t_tan_cnt >= float(EDGE_ORDER_MIN_SEGMENT_PX)
    t_prof_luma = t_luma_sum / t_seg_cnt.clamp(min=1.0)[:, None]
    t_g2_mean = t_g2_sum / t_seg_cnt.clamp(min=1.0)[:, None]
    t_h2_mean = t_h2_sum / t_seg_cnt.clamp(min=1.0)[:, None]
    t_gt2_mean = t_gt2_sum / t_tan_cnt.clamp(min=1.0)[:, None]
    t_htt2_mean = t_htt2_sum / t_tan_cnt.clamp(min=1.0)[:, None]
    t_tan_var = t_tan_var_sum / t_seg_cnt.clamp(min=1.0)
    t_sg = t_sg_sum / t_seg_cnt.clamp(min=1.0)
    t_sg_all = (t_sg_all_sum / t_all_cnt.clamp(min=1.0)).clamp(min=noise_floor)
    # Effective independent sample count along the tile segment (accounts for overlapping tangent windows)
    t_mean_rows = t_rows_sum / t_seg_cnt.clamp(min=1.0)
    t_n_indep = torch.maximum(t_seg_cnt, t_mean_rows).clamp(min=1.0)
    # Standard error of the tangent-averaged luminance profile from BOTH grain and side texture
    t_luma_tan_se = torch.sqrt(t_tan_var.clamp(min=0.0) / t_n_indep)
    t_sg_luma_prof = torch.maximum(t_sg / torch.sqrt(t_n_indep), t_luma_tan_se)

    # Normal-aligned active outline-tile contour pooling (radius `max(3*ts, 8*rn_eff)`):
    #   (1) Distinguishes genuine macro luminance steps from coarse (32..64 px) equal-mean-colour texture phase crossings;
    #   (2) Pools gradient & Hessian energies along the smooth contour to eliminate carrier phase beat
    #       across multiple texture periods while strictly isolating any invalid/NaN tile (`~t_has_seg` gets weight 0.0!)
    #       and preserving curved-contour locality via `n_i . n_j >= cos(pi/4)`.
    th_grid, tw_grid = active_tiles.shape
    ut_y = torch.div(uniq_tiles, tw_grid, rounding_mode="floor").float()
    ut_x = (uniq_tiles % tw_grid).float()
    r_pool_px = float(max(3 * ts, 8 * rn_eff))
    r_pool_t2 = (r_pool_px / float(max(ts, 1))) ** 2

    t_luma_l = t_prof_luma[:, :outer_n].mean(dim=1)
    t_luma_r = t_prof_luma[:, -outer_n:].mean(dim=1)
    m_w_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
    m_l_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
    m_r_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
    m_l2_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
    m_r2_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
    m_tv_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
    m_luma_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev)
    m_g2_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev)
    m_h2_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev)
    m_tw_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
    m_gt2_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev)
    m_htt2_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev)
    m_n_indep_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
    m_sg_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)

    t_seg_valid_w = torch.where(t_has_seg, t_seg_cnt, torch.zeros_like(t_seg_cnt))
    t_tan_valid_w = torch.where(t_has_tan, t_tan_cnt, torch.zeros_like(t_tan_cnt))
    t_n_indep_valid = torch.where(t_has_seg, t_n_indep, torch.zeros_like(t_n_indep))
    chunk_sz = 256
    for i0 in range(0, n_ut, chunk_sz):
        i1 = min(n_ut, i0 + chunk_sz)
        dy_c = ut_y[i0:i1, None] - ut_y[None, :]
        dx_c = ut_x[i0:i1, None] - ut_x[None, :]
        dist2_c = dy_c * dy_c + dx_c * dx_c
        cos_c = t_nx_u[i0:i1, None] * t_nx_u[None, :] + t_ny_u[i0:i1, None] * t_ny_u[None, :]
        nb_ok_c = (dist2_c <= r_pool_t2) & (cos_c >= SHARP_PIXEL_ORIENT_COS_MIN) & t_has_seg[None, :]
        w_mat = nb_ok_c.float() * t_seg_valid_w[None, :]  # (C, n_ut)
        wt_mat = nb_ok_c.float() * t_tan_valid_w[None, :]
        m_w_sum[i0:i1] = _det_matmul(w_mat, torch.ones((n_ut, 1), dtype=torch.float32, device=dev))[:, 0]
        m_l_sum[i0:i1] = _det_matmul(w_mat, t_luma_l[:, None])[:, 0]
        m_r_sum[i0:i1] = _det_matmul(w_mat, t_luma_r[:, None])[:, 0]
        m_l2_sum[i0:i1] = _det_matmul(w_mat, (t_luma_l * t_luma_l)[:, None])[:, 0]
        m_r2_sum[i0:i1] = _det_matmul(w_mat, (t_luma_r * t_luma_r)[:, None])[:, 0]
        m_tv_sum[i0:i1] = _det_matmul(w_mat, t_tan_var[:, None])[:, 0]
        m_luma_sum[i0:i1] = _det_matmul(w_mat, t_prof_luma)
        m_g2_sum[i0:i1] = _det_matmul(w_mat, t_g2_mean)
        m_h2_sum[i0:i1] = _det_matmul(w_mat, t_h2_mean)
        m_tw_sum[i0:i1] = _det_matmul(wt_mat, torch.ones((n_ut, 1), dtype=torch.float32, device=dev))[:, 0]
        m_gt2_sum[i0:i1] = _det_matmul(wt_mat, t_gt2_mean)
        m_htt2_sum[i0:i1] = _det_matmul(wt_mat, t_htt2_mean)
        m_n_indep_sum[i0:i1] = _det_matmul(nb_ok_c.float(), t_n_indep_valid[:, None])[:, 0]
        m_sg_sum[i0:i1] = _det_matmul(w_mat, t_sg[:, None])[:, 0]

    m_w_safe = m_w_sum.clamp(min=1.0)
    macro_l = m_l_sum / m_w_safe
    macro_r = m_r_sum / m_w_safe
    macro_step = (macro_r - macro_l).abs()
    macro_tile_var = (
        (m_l2_sum / m_w_safe - macro_l * macro_l).clamp(min=0.0)
        + (m_r2_sum / m_w_safe - macro_r * macro_r).clamp(min=0.0)
    )
    macro_tan_var = 2.0 * (m_tv_sum / m_w_safe).clamp(min=0.0)
    macro_tile_std = torch.sqrt(macro_tile_var)
    macro_total_std = torch.sqrt(macro_tile_var + macro_tan_var)
    t_macro_luma_ok = (macro_step >= macro_tile_std) & (macro_step >= _NYQUIST_HALF_PX * macro_total_std)
    # When strong coarse texture rides on top of a distinct luminance step (`macro_tile_std > 0.25 * macro_step`),
    # individual 16 px tiles suffer phase cancellation; contour-averaging `t_prof_luma` cancels zero-mean surface
    # texture to recover the pure optical occlusion step `alpha(u)` while leaving untextured edges 100% per-tile local!
    t_prof_luma_pooled = m_luma_sum / m_w_safe[:, None]
    t_luma_textured = (macro_tile_std > (FOCUS_CHANGE_THRESHOLD * macro_step)) & (m_w_sum > t_seg_cnt)

    # Rayleigh-matched multi-scale quadrature texture-energy envelope (computed BOTH isotropically
    # AND along the boundary tangent `gt^2 + w_t * htt^2`, where `d_t alpha(u) == 0` eliminates the
    # `alpha'(u)*(I_A - I_B)` step-edge spike on equal-mean coarse textures while falling back to
    # isotropic quadrature whenever sharp-side 1D stripes run nearly parallel to the boundary!).
    t_g2_p = m_g2_sum / m_w_safe[:, None]
    t_h2_p = m_h2_sum / m_w_safe[:, None]
    m_tw_safe = m_tw_sum.clamp(min=1.0)
    t_gt2_p = m_gt2_sum / m_tw_safe[:, None]
    t_htt2_p = m_htt2_sum / m_tw_safe[:, None]
    t_sg_p = (m_sg_sum / m_w_safe).clamp(min=noise_floor)
    t_n_indep_p = m_n_indep_sum.clamp(min=1.0)
    n_pl = max(outer_n, min(Nn // 4, 6))
    c_u = (Nn - 1) // 2
    r_dip = max(3, min(c_u - 1, Nn // 3))
    lo_dip = c_u - r_dip
    hi_dip = c_u + r_dip + 1
    u_idx_t = torch.arange(Nn, dtype=torch.float32, device=dev)[None, :]

    def _build_rayleigh_env(
        g2_p: torch.Tensor,
        h2_p: torch.Tensor,
        g_ng: float,
        h_ng: float,
        g_vg: float,
        h_vg: float,
    ) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
        g_pl_l = g2_p[:, :n_pl].mean(dim=1)
        g_pl_r = g2_p[:, -n_pl:].mean(dim=1)
        h_pl_l = h2_p[:, :n_pl].mean(dim=1)
        h_pl_r = h2_p[:, -n_pl:].mean(dim=1)
        g_dom = torch.where(g_pl_l >= g_pl_r, g_pl_l, g_pl_r)
        h_dom = torch.where(g_pl_l >= g_pl_r, h_pl_l, h_pl_r)
        g_n_e = g_ng * (t_sg_p * t_sg_p)
        h_n_e = h_ng * (t_sg_p * t_sg_p)
        g_sig_d = (g_dom - g_n_e).clamp(min=0.0)
        h_sig_d = (h_dom - h_n_e).clamp(min=0.0)
        wiener_h = h_sig_d / (h_sig_d + h_n_e).clamp(min=_NUM_EPS)
        k_eff2 = (h_sig_d / g_sig_d.clamp(min=_NUM_EPS)).clamp(min=1e-4)
        w_h = torch.where((g_sig_d > _NUM_EPS) & (h_sig_d > _NUM_EPS), wiener_h / k_eff2, torch.zeros_like(k_eff2))

        eq2 = g2_p + w_h[:, None] * h2_p
        eq_ng = g_ng + w_h * h_ng
        eq_vg = g_vg + (w_h * w_h) * h_vg
        eq_sig = (eq2 - eq_ng[:, None] * (t_sg_p * t_sg_p)[:, None]).clamp(min=0.0)

        # Exact Marshall (1996) Appendix A quadratic inversion of E(u) = a^2 E_A + (1-a)^2 E_B + 2 a (1-a) C
        prof_sqrt = torch.sqrt(eq_sig)
        E_A_t = eq_sig[:, :n_pl].mean(dim=1, keepdim=True)
        E_B_t = eq_sig[:, -n_pl:].mean(dim=1, keepdim=True)
        E_min_ab = torch.minimum(E_A_t, E_B_t)
        sA_t = torch.sqrt(E_A_t.clamp(min=0.0))
        sB_t = torch.sqrt(E_B_t.clamp(min=0.0))
        s_min_ab = torch.minimum(sA_t, sB_t)
        s_max_ab = torch.maximum(sA_t, sB_t).clamp(min=_NUM_EPS)
        e_min_v, idx_dip = eq_sig[:, lo_dip:hi_dip].min(dim=1, keepdim=True)
        u_min_dip = (lo_dip + idx_dip).float()
        # Gate mixing-dip inversion in linear amplitude (`s_min >= FOCUS_CHANGE_THRESHOLD * s_max`, matching
        # `tan_diff_t` below rather than squared energy which clipped at `s_min/s_max >= 0.50`) AND exact
        # contour-pooled white-noise standard error of `eq_sig` (`4 * sqrt(eq_vg / n_indep) * sigma_g^2`).
        eq_noise_se = (
            torch.sqrt(eq_vg.clamp(min=_NUM_EPS)) * (t_sg_p * t_sg_p) / torch.sqrt(t_n_indep_p)
        )[:, None]
        has_mix_dip = (
            (e_min_v < (1.0 - FOCUS_CHANGE_THRESHOLD) * E_min_ab)
            & (s_min_ab >= FOCUS_CHANGE_THRESHOLD * s_max_ab)
            & ((E_min_ab - e_min_v) >= CONTRAST_SNR_GATE * eq_noise_se)
        )
        C_mix = e_min_v - torch.sqrt((E_A_t - e_min_v).clamp(min=0.0) * (E_B_t - e_min_v).clamp(min=0.0))
        D_mix = (E_A_t + E_B_t - 2.0 * C_mix).clamp(min=_NUM_EPS)
        sgn_dip = torch.where(u_idx_t <= u_min_dip, torch.ones_like(u_idx_t), -torch.ones_like(u_idx_t))
        rad_dip = torch.sqrt((D_mix * (eq_sig - e_min_v).clamp(min=0.0)).clamp(min=0.0))
        alpha_dip = (((E_B_t - C_mix) + sgn_dip * rad_dip) / D_mix).clamp(0.0, 1.0)
        prof_inv = sB_t + alpha_dip * (sA_t - sB_t)
        prof_out = torch.where(has_mix_dip, prof_inv, prof_sqrt)
        sg_prof = torch.pow(eq_vg.clamp(min=_NUM_EPS), 0.25) * t_sg_p / torch.pow(t_n_indep_p, 0.25)
        return prof_out, prof_sqrt, eq_ng, sg_prof, sA_t[:, 0], sB_t[:, 0]

    t_prof_tex_iso, t_prof_sqrt_iso, t_eq_ng_iso, t_sg_tex_iso, sA_iso, sB_iso = _build_rayleigh_env(
        t_g2_p, t_h2_p, grad_noise_gain, hess_noise_gain, grad_var_gain, hess_var_gain
    )
    t_prof_tex_tan, t_prof_sqrt_tan, t_eq_ng_tan, t_sg_tex_tan, sA_tan, sB_tan = _build_rayleigh_env(
        t_gt2_p, t_htt2_p, tan_grad_noise_gain, tan_hess_noise_gain, tan_grad_var_gain, tan_hess_var_gain
    )
    # Prefer spike-free tangent Rayleigh quadrature on mid-to-heavy defocus (`use_coarse_tex_env`, e.g. 3.5 vs 7.5 px)
    # whenever tangent step contrast is strong (>= 25% relative) AND agrees with isotropic quadrature on which side
    # is sharper (eliminates `alpha'(u)*(I_A - I_B)` step spikes & parallel walls on checkerboards and oblique stripes!).
    # On sharp-vs-blurred (`not use_coarse_tex_env`, <= 1.5 px), keep the crisp 5-tap isotropic quadrature!
    tan_diff_t = sA_tan - sB_tan
    iso_diff_t = sA_iso - sB_iso
    if use_coarse_tex_env:
        t_tan_step_ok = (
            (m_tw_sum >= float(EDGE_ORDER_MIN_SEGMENT_PX))
            & (tan_diff_t.abs() >= FOCUS_CHANGE_THRESHOLD * torch.maximum(sA_tan, sB_tan).clamp(min=_NUM_EPS))
            & ((tan_diff_t * iso_diff_t) > 0.0)
            & (tan_diff_t.abs() >= CONTRAST_SNR_GATE * torch.sqrt(t_eq_ng_tan.clamp(min=_NUM_EPS)) * t_sg_p)
        )
    else:
        t_tan_step_ok = torch.zeros(n_ut, dtype=torch.bool, device=dev)
    t_prof_tex = torch.where(t_tan_step_ok[:, None], t_prof_tex_tan, t_prof_tex_iso)
    t_prof_tex_sqrt = torch.where(t_tan_step_ok[:, None], t_prof_sqrt_tan, t_prof_sqrt_iso)
    t_eq_noise_gain = torch.where(t_tan_step_ok, t_eq_ng_tan, t_eq_ng_iso)
    t_sg_tex_prof = torch.where(t_tan_step_ok, t_sg_tex_tan, t_sg_tex_iso)
    t_tex_spatial_var = torch.where(
        t_tan_step_ok,
        torch.full((n_ut,), float(tan_spatial_var), dtype=torch.float32, device=dev),
        torch.full((n_ut,), float(tex_spatial_var), dtype=torch.float32, device=dev),
    )

    # Broadcast pooled tile-segment profiles back to boundary pixels for per-pixel gate accounting.
    # Only contour-pool `t_prof_luma` on mid-to-heavy defocus (`use_coarse_tex_env`, e.g. 3.5 vs 7.5 px)
    # when a genuine macro luminance step exists (`t_macro_luma_ok`) AND coarse surface texture rides on top
    # of it (`t_luma_textured`); on sharp-vs-blurred (`<= 1.5 px`) and equal-mean-colour boundaries
    # (`~t_macro_luma_ok`), keep each tile's un-pooled `t_prof_luma` and local `bw.edges` crisp and local!
    if use_coarse_tex_env:
        t_pool_luma = t_macro_luma_ok & t_luma_textured
    else:
        t_pool_luma = torch.zeros(n_ut, dtype=torch.bool, device=dev)
    t_prof_luma_eff = torch.where(t_pool_luma[:, None], t_prof_luma_pooled, t_prof_luma)
    t_luma_tan_se_p = torch.sqrt((m_tv_sum / m_w_safe).clamp(min=0.0) / t_n_indep_p)
    t_sg_luma_eff = torch.where(
        t_pool_luma,
        torch.maximum(t_sg_p / torch.sqrt(t_n_indep_p), t_luma_tan_se_p),
        t_sg_luma_prof,
    )
    t_luma_tan_se_eff = torch.where(t_pool_luma, t_luma_tan_se_p, t_luma_tan_se)
    prof_luma = t_prof_luma_eff[inv_t]
    prof_tex = t_prof_tex[inv_t]
    sg_luma_prof = t_sg_luma_eff[inv_t]
    luma_tan_se_px = t_luma_tan_se_eff[inv_t]
    sg_tex_prof = t_sg_tex_prof[inv_t]
    seg_ok = seg_ok & t_has_seg[inv_t]

    # ---- Gate 2 & Edge-width measurement (BlurWidthResult.edges -> 1D luminance step -> texture envelope) ----
    luma_left = prof_luma[:, :outer_n].mean(dim=1)
    luma_right = prof_luma[:, -outer_n:].mean(dim=1)
    luma_step = (luma_right - luma_left).abs()
    luma_noise_eff = torch.maximum(sg_px, luma_tan_se_px)
    has_macro_luma_step = (luma_step >= CONTRAST_SNR_GATE * luma_noise_eff.clamp(min=_NUM_EPS)) & t_macro_luma_ok[inv_t]

    # Local per-tile clean luminance step detector strictly for `BlurWidthResult.edges` on equal-mean coarse
    # regions (`~t_macro_luma_ok`, e.g. 32..48 px checkerboards on BOTH 0.7 vs 3.5 AND 3.5 vs 7.5 px where
    # constant-polarity seam tiles have a clean step measured accurately by `bw.edges` with strict +-15 deg
    # normal alignment, while crossing tiles with high `t_loc_tan_std` fall back to tangent Rayleigh envelope!).
    # Never triggers 1D full-profile luma (`use_luma_1d` stays macro-only so adjacent interior walls are never crossed!).
    r_near = min(rn_eff, max(outer_n + 2, rn_eff // 2))
    t_near_l = t_prof_luma[:, rn_eff - r_near : rn_eff - r_near + outer_n].mean(dim=1)
    t_near_r = t_prof_luma[:, rn_eff + r_near - outer_n + 1 : rn_eff + r_near + 1].mean(dim=1)
    t_loc_diff_out = t_prof_luma[:, -outer_n:].mean(dim=1) - t_prof_luma[:, :outer_n].mean(dim=1)
    t_loc_diff_near = t_near_r - t_near_l
    t_loc_step = torch.maximum(t_loc_diff_out.abs(), t_loc_diff_near.abs())
    t_loc_tan_std = torch.sqrt(t_tan_var.clamp(min=0.0))
    loc_luma_noise = torch.maximum(sg_px, t_luma_tan_se[inv_t])
    has_local_bw_step = (
        (~t_macro_luma_ok[inv_t])
        & (t_loc_step[inv_t] >= CONTRAST_SNR_GATE * loc_luma_noise.clamp(min=_NUM_EPS))
        & (t_loc_step[inv_t] >= CONTRAST_SNR_GATE * t_loc_tan_std[inv_t])
    )
    has_luma_step = has_macro_luma_step

    sig_luma, sig_zs_l, sig_ez_l, _, _, snr_luma_ok = _measure_1d_edge_blur(
        prof_luma, sg_luma_prof, sigma_1=EDGE_PROFILE_SIGMA_1, sigma_r=EDGE_PROFILE_SIGMA_R, method=method
    )
    use_luma_1d = has_luma_step & snr_luma_ok

    tex_left = t_prof_tex_sqrt[inv_t, :outer_n].mean(dim=1)
    tex_right = t_prof_tex_sqrt[inv_t, -outer_n:].mean(dim=1)
    tex_step = (tex_right - tex_left).abs()
    sig_tex_raw, sig_zs_t_raw, sig_ez_t_raw, _, _, snr_tex_ok = _measure_1d_edge_blur(
        prof_tex, sg_tex_prof, sigma_1=EDGE_PROFILE_SIGMA_1, sigma_r=EDGE_PROFILE_SIGMA_R, method=method
    )
    # Subtract the exact derived 1D spatial footprint variance of the active texture-energy envelope in quadrature
    tex_svar_px = t_tex_spatial_var[inv_t]
    sig_tex = torch.sqrt((sig_tex_raw * sig_tex_raw - tex_svar_px).clamp(min=0.0))
    sig_zs_t = torch.sqrt((sig_zs_t_raw * sig_zs_t_raw - tex_svar_px).clamp(min=0.0))
    sig_ez_t = torch.sqrt((sig_ez_t_raw * sig_ez_t_raw - tex_svar_px).clamp(min=0.0))
    tex_noise_floor = CONTRAST_SNR_GATE * torch.sqrt(t_eq_noise_gain[inv_t].clamp(min=_NUM_EPS)) * sg_px
    tan_tex_ready = (
        t_tan_step_ok[inv_t]
        & snr_tex_ok
        & (tex_step >= tex_noise_floor.clamp(min=_NUM_EPS))
        & torch.isfinite(sig_tex)
    )

    # Direct single-measure readout from BlurWidthResult.edges on luminance-step boundaries (when available!)
    if bw_active is not None and (int(bw_active.height), int(bw_active.width)) == (H4, W4):
        bw_edge_search_r = EDGE_PEAK_SEARCH_RADIUS_PX if max_side_sig_est <= FOCUS_BLUR_SAT_SIGMA_PX else 2
        bw_edge_w, _bw_edge_c, bw_edge_mot_sig, bw_edge_ok, bw_edge_swamped = _sample_bw_edges_on_boundary(
            bw_active, by_idx, bx_idx, ny, nx, inv_t, n_ut, dev, search_radius=bw_edge_search_r
        )
        bw_has_mot_deconv = bw_edge_mot_sig > _NUM_EPS
        use_bw_macro = (
            bw_edge_ok
            & has_macro_luma_step
            & (method != "elder_zucker")
            & ((~t_pool_luma[inv_t]) | bw_has_mot_deconv)
        )
        suppress_tex_crossing = torch.zeros(n_bnd, dtype=torch.bool, device=dev)
        if bool(has_local_bw_step.any()) and (method != "elder_zucker"):
            bw_w_s, _, bw_m_s, bw_ok_s, _ = _sample_bw_edges_on_boundary(
                bw_active, by_idx, bx_idx, ny, nx, inv_t, n_ut, dev,
                search_radius=bw_edge_search_r, min_cos=EDGE_NORMAL_ALIGN_STRICT_COS_MIN,
            )
            use_bw_local_raw = bw_ok_s & has_local_bw_step
            # Contour-local majority check along normal-aligned boundary neighbors (`dist2 <= r_pool_t2`, `cos >= cos(pi/4)`):
            #   - On mid-to-heavy defocus equal-mean seams (`use_coarse_tex_env`, `~t_macro_luma_ok`), nearby
            #     opposite-polarity 2D corners/walls inside `3 * sigma_front` compress local 1D `bw.edges`
            #     strictly downward toward the sharper side while the spike-free tangent-only Rayleigh envelope
            #     (`sig_tex`, `d_t alpha == 0`) stays uncompressed. Whenever `tan_tex_ready` holds with no
            #     motion deconvolution on `bw_w_s` and `sig_tex` exceeds `bw_w_s` by a full optical step
            #     (`MIN_OPTICAL_SIGMA_REL`, `MIN_OPTICAL_SIGMA_DIFF_PX`) AND reaches the blurrier side's
            #     optical width (`bw_hi_side`), `bw_w_s` is corner-compressed and yields to `use_tex`!
            #   - If uncontaminated local `bw.edges` seam steps still cover >= 50% of the local contour
            #     (`t_local_bw_maj`), use `bw.edges` on those clean tiles and abstain on minority crossing tiles;
            #     otherwise keep the full contour on `use_tex`!
            if use_coarse_tex_env:
                bw_hi_side = torch.maximum(sig_a_bw, sig_b_bw) if standalone_mode else torch.maximum(sig_a, sig_b)
                bw_compressed = (
                    tan_tex_ready
                    & (bw_m_s <= _NUM_EPS)
                    & (sig_tex >= (1.0 + MIN_OPTICAL_SIGMA_REL) * bw_w_s.clamp(min=_NYQUIST_HALF_PX))
                    & ((sig_tex - bw_w_s) >= MIN_OPTICAL_SIGMA_DIFF_PX)
                    & torch.isfinite(bw_hi_side)
                    & (sig_tex >= bw_hi_side)
                )
                use_bw_local_raw = use_bw_local_raw & (~bw_compressed)
                t_loc_bw_cnt = _det_index_add(n_ut, inv_t, (use_bw_local_raw & seg_ok).float())
                m_lbw_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
                for i0 in range(0, n_ut, chunk_sz):
                    i1 = min(n_ut, i0 + chunk_sz)
                    dy_c = ut_y[i0:i1, None] - ut_y[None, :]
                    dx_c = ut_x[i0:i1, None] - ut_x[None, :]
                    dist2_c = dy_c * dy_c + dx_c * dx_c
                    cos_c = t_nx_u[i0:i1, None] * t_nx_u[None, :] + t_ny_u[i0:i1, None] * t_ny_u[None, :]
                    nb_ok_c = (dist2_c <= r_pool_t2) & (cos_c >= SHARP_PIXEL_ORIENT_COS_MIN) & t_has_seg[None, :]
                    m_lbw_sum[i0:i1] = _det_matmul(nb_ok_c.float(), t_loc_bw_cnt[:, None])[:, 0]
                t_local_bw_maj = (m_lbw_sum >= (_NYQUIST_HALF_PX * m_w_safe)) & (m_w_sum > 0.0) & (~t_macro_luma_ok)
                contour_bw_maj_px = t_local_bw_maj[inv_t]
                use_bw_local = use_bw_local_raw & contour_bw_maj_px
                suppress_tex_crossing = contour_bw_maj_px & (~use_bw_local)
            else:
                use_bw_local = use_bw_local_raw
            bw_edge_w = torch.where(use_bw_local & (~use_bw_macro), bw_w_s, bw_edge_w)
            bw_edge_mot_sig = torch.where(use_bw_local & (~use_bw_macro), bw_m_s, bw_edge_mot_sig)
            use_bw_edge = use_bw_macro | use_bw_local
        else:
            use_bw_edge = use_bw_macro
    else:
        bw_edge_w = torch.full((n_bnd,), float("nan"), dtype=torch.float32, device=dev)
        bw_edge_mot_sig = torch.zeros(n_bnd, dtype=torch.float32, device=dev)
        bw_edge_swamped = torch.zeros(n_bnd, dtype=torch.bool, device=dev)
        use_bw_edge = torch.zeros(n_bnd, dtype=torch.bool, device=dev)
        suppress_tex_crossing = torch.zeros(n_bnd, dtype=torch.bool, device=dev)

    use_luma = use_bw_edge | (use_luma_1d & (~(bw_edge_swamped & apply_motion_gate)))

    use_tex = (
        (~use_luma)
        & (~suppress_tex_crossing)
        & (~(bw_edge_swamped & apply_motion_gate))
        & (tex_step >= tex_noise_floor.clamp(min=_NUM_EPS))
        & snr_tex_ok
    )

    gate_contrast_ok = use_luma | use_tex
    sig_luma_eff = torch.where(use_bw_edge, bw_edge_w, sig_luma)
    sig_zs_l_eff = torch.where(use_bw_edge, bw_edge_w, sig_zs_l)
    sig_ez_l_eff = torch.where(use_bw_edge, torch.where(torch.isfinite(sig_ez_l), sig_ez_l, bw_edge_w), sig_ez_l)

    sig_meas = torch.where(use_luma, sig_luma_eff, sig_tex)
    sig_zs_m = torch.where(use_luma, sig_zs_l_eff, sig_zs_t)
    sig_ez_m = torch.where(use_luma, sig_ez_l_eff, sig_ez_t)

    # Finalize standalone side optical widths by fusing `compute_blur_width` (`bw_standalone.areas`) with
    # beside-outline micro-texture evidence (exact optics upper-bound law, zero `3.464 px` clamp!).
    if standalone_mode:
        t_con_cnt = _det_index_add(n_ut, inv_t, gate_contrast_ok.float())
        t_sig_edge = (
            _det_index_add(
                n_ut,
                inv_t,
                torch.where(gate_contrast_ok & torch.isfinite(sig_meas), sig_meas, torch.zeros_like(sig_meas)),
            )
            / t_con_cnt.clamp(min=1.0)
        )
        t_luma_cnt = _det_index_add(n_ut, inv_t, use_luma.float())
        t_luma_step = (
            _det_index_add(
                n_ut,
                inv_t,
                torch.where(use_luma & torch.isfinite(luma_step), luma_step, torch.zeros_like(luma_step)),
            )
            / t_luma_cnt.clamp(min=1.0)
        )
        inf_a_tx, conf_a_tx, val_a_tx, sig_a_tx, inf_b_tx, conf_b_tx, val_b_tx, sig_b_tx, q1_a, q1_b = _measure_sides_beside_outline(
            Y_safe, y_finite, mask_a, mask_b, y0, x0, ny, nx, inv_t, n_ut, t_sg_all, ts,
            t_sig_edge=t_sig_edge, t_luma_step=t_luma_step,
        )

        def _fuse_standalone_side(
            v_bw: torch.Tensor,
            c_bw: torch.Tensor,
            s_bw: torch.Tensor,
            v_tx: torch.Tensor,
            c_tx: torch.Tensor,
            s_tx: torch.Tensor,
            q1_tx: torch.Tensor,
            sp_bw: float,
        ) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
            ok_bw = v_bw & torch.isfinite(s_bw) & (c_bw >= FOCUS_MIN_CONFIDENCE)
            ok_tx = v_tx & torch.isfinite(s_tx) & (c_tx >= FOCUS_MIN_CONFIDENCE)
            both = ok_bw & ok_tx
            s_bw_s = torch.where(ok_bw, s_bw, torch.zeros_like(s_bw))
            s_tx_s = torch.where(ok_tx, s_tx, torch.zeros_like(s_tx))
            # Fine sharp texture (< 2.964 px) proves lens blur < saturation (optics upper-bound min(s_bw, s_tx)).
            # Otherwise trust authoritative tight blur_width (CV = spread / width <= 0.5) across [0.7, 8.0] px,
            # falling back to s_tx only when blur_width has high dispersion (CV > 0.5, e.g. blurred micro-texture).
            tx_proves_sharp = ok_tx & q1_tx & (s_tx_s < (FOCUS_BLUR_SAT_SIGMA_PX - MIN_OPTICAL_SIGMA_DIFF_PX))
            bw_tight = ok_bw & (sp_bw <= (_NYQUIST_HALF_PX * s_bw_s.clamp(min=_NYQUIST_HALF_PX)))
            bw_auth = bw_tight & ((s_bw_s <= EDGE_PROFILE_SIGMA_1) | (s_bw_s > FOCUS_BLUR_SAT_SIGMA_PX))
            s_both = torch.where(
                tx_proves_sharp,
                torch.minimum(s_bw_s, s_tx_s),
                torch.where(bw_auth, s_bw_s, torch.maximum(s_bw_s, s_tx_s)),
            )
            val = ok_bw | ok_tx
            sig = torch.where(both, s_both, torch.where(ok_bw, s_bw_s, torch.where(ok_tx, s_tx_s, torch.full_like(s_bw, float("nan")))))
            conf = torch.where(both, torch.maximum(c_bw, c_tx), torch.where(ok_bw, c_bw, torch.where(ok_tx, c_tx, torch.zeros_like(c_bw))))
            sig_safe = torch.where(val, sig, torch.ones_like(sig))
            inf = torch.where(val, sigma_px_to_focus_score(sig_safe), torch.zeros_like(sig_safe))
            return inf, conf, val, sig, tx_proves_sharp, bw_tight

        inf_a, conf_a, val_a, sig_a, tx_sharp_a, bw_tight_a = _fuse_standalone_side(
            val_a_bw, conf_a_bw, sig_a_bw, val_a_tx, conf_a_tx, sig_a_tx, q1_a, sp_a_bw_val
        )
        inf_b, conf_b, val_b, sig_b, tx_sharp_b, bw_tight_b = _fuse_standalone_side(
            val_b_bw, conf_b_bw, sig_b_bw, val_b_tx, conf_b_tx, sig_b_tx, q1_b, sp_b_bw_val
        )
        # Same-ruler invariance: whenever BOTH sides have tight `compute_blur_width` piece estimates (`CV <= 0.5`),
        # keep any non-micro-texture-sharp side on the shared `blur_width` ruler (never inflate a tight 2.7 px
        # reading up to 3.464 px while keeping the sharper side at 0.6 px or the blurrier side at 4.6 px!).
        both_bw_tight = bw_tight_a & bw_tight_b
        use_bw_a_sr = both_bw_tight & (~tx_sharp_a)
        use_bw_b_sr = both_bw_tight & (~tx_sharp_b)
        sig_a = torch.where(use_bw_a_sr, sig_a_bw, sig_a)
        sig_b = torch.where(use_bw_b_sr, sig_b_bw, sig_b)
        inf_a = torch.where(use_bw_a_sr, sigma_px_to_focus_score(sig_a_bw.clamp(min=0.0)), inf_a)
        inf_b = torch.where(use_bw_b_sr, sigma_px_to_focus_score(sig_b_bw.clamp(min=0.0)), inf_b)
        # Dispersion-overlap guard for unresolvable noisy micro-texture outliers (`CV > 0.75`, beyond any
        # bimodal cross-boundary bleed of clean `{w1, w2}` strips): abstain when fused `|sig_a - sig_b|`
        # falls within 1 combined piece spread `hypot(sp_a, sp_b)`!
        bw_noisy_cv = 1.0 - FOCUS_CHANGE_THRESHOLD
        bw_noisy_a = val_a_bw & torch.isfinite(sig_a_bw) & (sp_a_bw_val > (bw_noisy_cv * sig_a_bw.clamp(min=_NYQUIST_HALF_PX)))
        bw_noisy_b = val_b_bw & torch.isfinite(sig_b_bw) & (sp_b_bw_val > (bw_noisy_cv * sig_b_bw.clamp(min=_NYQUIST_HALF_PX)))
        sa_spread_uncertain = (
            (~tx_sharp_a)
            & (~tx_sharp_b)
            & (bw_noisy_a | bw_noisy_b)
            & ((sig_a - sig_b).abs() <= math.hypot(sp_a_bw_val, sp_b_bw_val))
        )
    else:
        sa_spread_uncertain = torch.zeros(n_bnd, dtype=torch.bool, device=dev)

    # ---- Gate 3: Plain / unmeasurable side (NaN-safe for BlurWidthResult unknown contract) ----
    gate_plain_ok = (
        val_a
        & val_b
        & torch.isfinite(sig_a)
        & torch.isfinite(sig_b)
        & (conf_a >= FOCUS_MIN_CONFIDENCE)
        & (conf_b >= FOCUS_MIN_CONFIDENCE)
    )
    sig_a_s = torch.where(gate_plain_ok, sig_a, torch.ones_like(sig_a))
    sig_b_s = torch.where(gate_plain_ok, sig_b, torch.ones_like(sig_b))

    # ---- Gate 1: Both sides equally sharp ----
    delta_sig_opt = (sig_a_s - sig_b_s).abs()
    min_sig_ab = torch.minimum(sig_a_s, sig_b_s).clamp(min=_NYQUIST_HALF_PX)
    rel_sig_gap = delta_sig_opt / min_sig_ab
    if standalone_mode or (fm is not None and fm.sigma_px is not None):
        gate_sharp_diff_ok = (delta_sig_opt >= MIN_OPTICAL_SIGMA_DIFF_PX) & (rel_sig_gap >= MIN_OPTICAL_SIGMA_REL) & (~sa_spread_uncertain)
    else:
        gate_sharp_diff_ok = (
            ((inf_a - inf_b).abs() >= FOCUS_CHANGE_THRESHOLD)
            & (delta_sig_opt >= MIN_OPTICAL_SIGMA_DIFF_PX)
            & (rel_sig_gap >= MIN_OPTICAL_SIGMA_REL)
        )

    # ---- Gate 4: Motion blur across edge (BlurWidthResult directional deconv + quadrature guard) ----
    vax, vay = _sample_flow_at_coords(v_a, ya_in, xa_in, H4, W4, motion_unit, dev, cell_px=eff_cell_px)
    vbx, vby = _sample_flow_at_coords(v_b, yb_in, xb_in, H4, W4, motion_unit, dev, cell_px=eff_cell_px)
    flow_fin = torch.isfinite(vax) & torch.isfinite(vay) & torch.isfinite(vbx) & torch.isfinite(vby)
    vax_s = torch.where(flow_fin, vax, torch.zeros_like(vax))
    vay_s = torch.where(flow_fin, vay, torch.zeros_like(vay))
    vbx_s = torch.where(flow_fin, vbx, torch.zeros_like(vbx))
    vby_s = torch.where(flow_fin, vby, torch.zeros_like(vby))
    mot_len_a = tau * (vax_s * nx + vay_s * ny).abs()  # tau * |v_A . n|
    mot_len_b = tau * (vbx_s * nx + vby_s * ny).abs()  # tau * |v_B . n|
    sig_mot_a = mot_len_a / BOX_PSF_STD_DIVISOR
    sig_mot_b = mot_len_b / BOX_PSF_STD_DIVISOR

    if apply_motion_gate:
        # When BlurWidthResult.edges already directionally deconvolved this edge AND actually observed the
        # boundary's perpendicular motion (`bw_edge_mot_sig >= 0.5 * max(sig_mot_a, sig_mot_b)`),
        # sig_meas is optical width sigma_opt; otherwise (e.g. fast silhouette crest landing on v=0 bg) gate normally!
        bw_deconv_edge = (
            use_bw_edge
            & (bw_edge_mot_sig > _NUM_EPS)
            & (bw_edge_mot_sig >= _NYQUIST_HALF_PX * torch.maximum(sig_mot_a, sig_mot_b))
        )
        sig_pred_a_raw = torch.sqrt(sig_a_s * sig_a_s + sig_mot_a * sig_mot_a)
        sig_pred_b_raw = torch.sqrt(sig_b_s * sig_b_s + sig_mot_b * sig_mot_b)
        sig_pred_a = torch.where(bw_deconv_edge, sig_a_s, sig_pred_a_raw)
        sig_pred_b = torch.where(bw_deconv_edge, sig_b_s, sig_pred_b_raw)
        pred_gap = (sig_pred_a - sig_pred_b).abs()
        gate_motion_quad = (
            flow_fin
            & (torch.maximum(mot_len_a, mot_len_b) < delta_sig_opt)
            & (pred_gap >= torch.maximum(0.5 * delta_sig_opt, torch.full_like(delta_sig_opt, MIN_OPTICAL_SIGMA_DIFF_PX)))
        )
        gate_motion_ok = (~bw_edge_swamped) & torch.where(bw_deconv_edge, flow_fin, gate_motion_quad)
    else:
        # Un-gated diagnostic baseline (strictly for negative-control ablation testing!)
        sig_pred_a = sig_a_s
        sig_pred_b = sig_b_s
        pred_gap = delta_sig_opt
        gate_motion_ok = torch.ones(n_bnd, dtype=torch.bool, device=dev)

    # Compare measured edge blur against predicted A vs B blur (closer side is IN FRONT!)
    d_a = (sig_meas - sig_pred_a).abs()
    d_b = (sig_meas - sig_pred_b).abs()
    signed_aff = ((d_b - d_a) / pred_gap.clamp(min=_NUM_EPS)).clamp(-1.0, 1.0)
    gate_unambiguous = signed_aff.abs() >= EDGE_ORDER_AMBIGUITY_MARGIN

    # Method agreement check when method == "both" (skip conflict rejection on authoritative BlurWidthResult.edges!)
    if method == "both":
        aff_zs = (((sig_zs_m - sig_pred_b).abs() - (sig_zs_m - sig_pred_a).abs()) / pred_gap.clamp(min=_NUM_EPS)).clamp(-1.0, 1.0)
        aff_ez = (((sig_ez_m - sig_pred_b).abs() - (sig_ez_m - sig_pred_a).abs()) / pred_gap.clamp(min=_NUM_EPS)).clamp(-1.0, 1.0)
        disagree = (sig_zs_m - sig_ez_m).abs() / pred_gap.clamp(min=_NUM_EPS)
        opp_sign = (aff_zs * aff_ez) < 0.0
        one_uncertain = (aff_zs.abs() < EDGE_ORDER_AMBIGUITY_MARGIN) | (aff_ez.abs() < EDGE_ORDER_AMBIGUITY_MARGIN)
        methods_conflict = (~use_bw_edge) & (
            (opp_sign & (disagree >= EDGE_ORDER_AMBIGUITY_MARGIN))
            | (one_uncertain & (disagree >= MIN_OPTICAL_SIGMA_REL))
        )
        gate_unambiguous = gate_unambiguous & (~methods_conflict)
        agree_w = torch.where(use_bw_edge, torch.ones_like(signed_aff), (1.0 - 0.5 * disagree).clamp(0.25, 1.0))
    else:
        agree_w = torch.ones_like(signed_aff)

    # Ordered hierarchical abstention accounting (every abstaining boundary pixel has exactly one primary reason).
    ok_so_far = torch.ones(n_bnd, dtype=torch.bool, device=dev)

    if standalone_mode:
        r_plain_low_con = ok_so_far & (~gate_plain_ok) & seg_ok & (~gate_contrast_ok) & (~(bw_edge_swamped & apply_motion_gate))
        abstain_reasons["low_contrast"] += int(r_plain_low_con.sum().item())
        ok_so_far = ok_so_far & (~r_plain_low_con)

    r_plain = ok_so_far & (~gate_plain_ok)
    abstain_reasons["plain_side"] += int(r_plain.sum().item())
    ok_so_far = ok_so_far & gate_plain_ok

    r_equal = ok_so_far & (~gate_sharp_diff_ok)
    abstain_reasons["equal_sharpness"] += int(r_equal.sum().item())
    ok_so_far = ok_so_far & gate_sharp_diff_ok

    r_mot = ok_so_far & (~gate_motion_ok)
    abstain_reasons["motion_blur_across_edge"] += int(r_mot.sum().item())
    ok_so_far = ok_so_far & gate_motion_ok

    r_seg = ok_so_far & (~seg_ok) & (~use_bw_edge)
    abstain_reasons["insufficient_segment"] += int(r_seg.sum().item())
    ok_so_far = ok_so_far & (seg_ok | use_bw_edge)

    r_con = ok_so_far & (~gate_contrast_ok)
    abstain_reasons["low_contrast"] += int(r_con.sum().item())
    ok_so_far = ok_so_far & gate_contrast_ok

    r_amb = ok_so_far & (~gate_unambiguous)
    abstain_reasons["ambiguous_width"] += int(r_amb.sum().item())
    px_valid_vote = ok_so_far & gate_unambiguous & torch.isfinite(sig_meas) & torch.isfinite(signed_aff)

    px_conf_raw = (signed_aff.abs() * torch.minimum(conf_a, conf_b) * agree_w).clamp(0.0, 1.0)
    px_conf = torch.where(
        px_valid_vote & torch.isfinite(px_conf_raw),
        px_conf_raw,
        torch.zeros_like(signed_aff),
    )
    px_signed_w = torch.where(px_valid_vote & torch.isfinite(px_conf_raw), torch.sign(signed_aff) * px_conf, torch.zeros_like(px_conf))

    # Pool votes per active outline tile (requiring >= EDGE_ORDER_MIN_SEGMENT_PX valid votes in tile; never isolated 1-px!)
    t_cnt = _det_index_add(n_ut, inv_t, px_valid_vote.float())
    t_signed_sum = _det_index_add(n_ut, inv_t, px_signed_w)
    t_abs_sum = _det_index_add(n_ut, inv_t, px_conf)

    t_enough = t_cnt >= float(EDGE_ORDER_MIN_SEGMENT_PX)
    t_norm_score = torch.where(t_abs_sum > _NUM_EPS, t_signed_sum / t_abs_sum.clamp(min=_NUM_EPS), torch.zeros_like(t_abs_sum))
    t_mean_conf = torch.where(t_cnt > 0.0, t_signed_sum.abs() / t_cnt.clamp(min=1.0), torch.zeros_like(t_cnt))
    t_vote_ok = t_enough & (t_norm_score.abs() >= EDGE_ORDER_AMBIGUITY_MARGIN)
    t_vote = torch.where(
        t_vote_ok,
        torch.where(t_norm_score > 0.0, torch.ones(n_ut, dtype=torch.int8, device=dev), -torch.ones(n_ut, dtype=torch.int8, device=dev)),
        torch.zeros(n_ut, dtype=torch.int8, device=dev),
    )
    t_conf = torch.where(t_vote_ok, t_mean_conf.clamp(0.0, 1.0), torch.zeros_like(t_mean_conf))

    # Account for pixels dropped by tile-segment minimum count or tile-level disagreement
    px_dropped_seg = px_valid_vote & (~t_enough[inv_t])
    px_dropped_amb = px_valid_vote & t_enough[inv_t] & (~t_vote_ok[inv_t])
    abstain_reasons["insufficient_segment"] += int(px_dropped_seg.sum().item())
    abstain_reasons["ambiguous_width"] += int(px_dropped_amb.sum().item())

    final_px_vote = torch.where(px_valid_vote, t_vote[inv_t], torch.zeros(n_bnd, dtype=torch.int8, device=dev))
    final_px_conf = torch.where(px_valid_vote, t_conf[inv_t], torch.zeros(n_bnd, dtype=torch.float32, device=dev))

    order_vote[by_idx, bx_idx] = final_px_vote
    order_conf[by_idx, bx_idx] = final_px_conf
    sigma_edge_map[by_idx, bx_idx] = sig_meas
    sigma_zs_map[by_idx, bx_idx] = sig_zs_m
    sigma_ez_map[by_idx, bx_idx] = sig_ez_m

    for i_t in range(n_ut):
        tf = int(uniq_tiles[i_t].item())
        ty_i, tx_i = tf // tw, tf % tw
        tile_votes[(ty_i, tx_i)] = (int(t_vote[i_t].item()), float(t_conf[i_t].item()))

    n_voted = int((final_px_vote != 0).sum().item())
    vote_share = float(n_voted) / float(max(n_bnd, 1))
    n_active_tiles = int(active_tiles.sum().item())
    n_total_tiles = int(active_tiles.numel())

    return EdgeBlurOrderOutput(
        order_vote=order_vote,
        order_confidence=order_conf,
        sigma_edge=sigma_edge_map,
        sigma_edge_zs=sigma_zs_map,
        sigma_edge_ez=sigma_ez_map,
        boundary_mask=boundary_mask,
        active_tiles=active_tiles,
        vote_share=vote_share,
        abstain_reasons=abstain_reasons,
        tile_votes=tile_votes,
        diagnostics={
            **fm_diag,
            "method": method,
            "apply_motion_gate": bool(apply_motion_gate),
            "profile_half_len_eff": int(rn_eff),
            "coarse_texture_envelope": bool(use_coarse_tex_env),
            "n_boundary_px": n_bnd,
            "n_voted_px": n_voted,
            "n_bw_edge_px": int((px_valid_vote & use_bw_edge).sum().item()),
            "n_luma_channel_px": int((px_valid_vote & use_luma).sum().item()),
            "n_texture_envelope_px": int((px_valid_vote & use_tex).sum().item()),
            "active_tile_count": n_active_tiles,
            "total_tile_count": n_total_tiles,
            "active_tile_frac": float(n_active_tiles) / float(max(n_total_tiles, 1)),
            "mean_sigma_edge_voted": float(sig_meas[final_px_vote != 0].mean().item()) if n_voted > 0 else float("nan"),
        },
    )


# ==============================================================================
# 3b. One-Pass Multi-Piece & Label-Free `edge_blur_order` (Change Log #52 & #53)
# ==============================================================================
class SilenceReason(IntEnum):
    """Per-outline-point primary silence / abstention code (Change Log #52 Point 6)."""

    VOTED = 0
    PLAIN_SIDE = 1
    EQUAL_SHARPNESS = 2
    MOTION_BLUR_ACROSS_EDGE = 3
    INSUFFICIENT_SEGMENT = 4
    LOW_CONTRAST = 5
    AMBIGUOUS_WIDTH = 6


SILENCE_REASON_NAMES: Dict[int, str] = {
    int(SilenceReason.VOTED): "voted",
    int(SilenceReason.PLAIN_SIDE): "plain_side",
    int(SilenceReason.EQUAL_SHARPNESS): "equal_sharpness",
    int(SilenceReason.MOTION_BLUR_ACROSS_EDGE): "motion_blur_across_edge",
    int(SilenceReason.INSUFFICIENT_SEGMENT): "insufficient_segment",
    int(SilenceReason.LOW_CONTRAST): "low_contrast",
    int(SilenceReason.AMBIGUOUS_WIDTH): "ambiguous_width",
}


@dataclass
class OutlinePointMeasurements:
    """Label-free per-outline-point measurements (Change Log #52 Points 6 & 7 + #53 #2 + #54 Stage 1).

    Each outline point records position `(y, x)`, unit normal `(ny, nx)` pointing from Side 0 (`-n`)
    toward Side 1 (`+n`), optical blur width of both sides with spread (`sigma_side0`, `sigma_side1`,
    `spread_side0`, `spread_side1`), optical blur width across the outline itself (`sigma_edge`),
    optical `(vote, confidence, silence_reason)`, and Point 7 extra total-blur reading INCLUDING
    motion blur (`total_blur_*`, NO decision from it).
    Labels (`side_0_label`, `side_1_label`) are strictly optional and ONLY required when summing per piece.
    """

    y: torch.Tensor  # (N_pts,) int64 full-res row
    x: torch.Tensor  # (N_pts,) int64 full-res col
    ny: torch.Tensor  # (N_pts,) float32 unit normal y (Side 0 -> Side 1)
    nx: torch.Tensor  # (N_pts,) float32 unit normal x (Side 0 -> Side 1)
    sigma_edge: torch.Tensor  # (N_pts,) float32 optical blur width across the edge (Change Log #53)
    vote: torch.Tensor  # (N_pts,) int8: +1 Side 0 in front, -1 Side 1 in front, 0 silent
    confidence: torch.Tensor  # (N_pts,) float32 in [0, 1]
    silence_reason: torch.Tensor  # (N_pts,) int8 SilenceReason code (0=voted, 1..6=reason)
    total_blur_vote: torch.Tensor  # (N_pts,) int8 Point 7 total-blur vote (NO decision from it)
    total_blur_confidence: torch.Tensor  # (N_pts,) float32 in [0, 1]
    total_blur_sigma_edge: torch.Tensor  # (N_pts,) float32 total blur width INCLUDING motion blur
    total_blur_sigma_side0: torch.Tensor  # (N_pts,) float32 directional total blur on Side 0 (-n)
    total_blur_sigma_side1: torch.Tensor  # (N_pts,) float32 directional total blur on Side 1 (+n)
    active_tiles: torch.Tensor  # (th, tw) bool
    abstain_reasons: Dict[str, int]
    side_0_label: Optional[torch.Tensor] = None  # (N_pts,) int32 optional Side 0 / piece label
    side_1_label: Optional[torch.Tensor] = None  # (N_pts,) int32 optional Side 1 / beside label
    sigma_side0: Optional[torch.Tensor] = None  # (N_pts,) float32 optical blur width on Side 0 (-n), NaN if unknown
    sigma_side1: Optional[torch.Tensor] = None  # (N_pts,) float32 optical blur width on Side 1 (+n), NaN if unknown
    spread_side0: Optional[torch.Tensor] = None  # (N_pts,) float32 robust blur spread on Side 0 (-n), NaN if unknown
    spread_side1: Optional[torch.Tensor] = None  # (N_pts,) float32 robust blur spread on Side 1 (+n), NaN if unknown
    diagnostics: Dict[str, Any] = field(default_factory=dict)


@dataclass
class MultiPieceEdgeBlurOrderOutput:
    """One-pass multi-piece output of `run_edge_blur_order_multipiece` (cost independent of piece count)."""

    piece_vote: torch.Tensor  # (K,) int8: +1 piece in front, -1 beside in front, 0 silent
    piece_net_margin: torch.Tensor  # (K,) float32
    piece_outline_px: torch.Tensor  # (K,) int64
    piece_vote_pos_px: torch.Tensor  # (K,) int64
    piece_vote_neg_px: torch.Tensor  # (K,) int64
    piece_w_pos: torch.Tensor  # (K,) float32
    piece_w_neg: torch.Tensor  # (K,) float32
    boundary_y: torch.Tensor  # (N_bnd,) int64
    boundary_x: torch.Tensor  # (N_bnd,) int64
    side_a_label: torch.Tensor  # (N_bnd,) int32 in [1..K]
    side_b_label: torch.Tensor  # (N_bnd,) int32 >= 0 (0=bg or neighbor label)
    px_vote: torch.Tensor  # (N_bnd,) int8
    px_confidence: torch.Tensor  # (N_bnd,) float32
    px_sigma_edge: torch.Tensor  # (N_bnd,) float32
    active_tiles: torch.Tensor  # (th, tw) bool
    abstain_reasons: Dict[str, int]
    diagnostics: Dict[str, Any] = field(default_factory=dict)
    outline_points: Optional[OutlinePointMeasurements] = None
    px_silence_reason: Optional[torch.Tensor] = None  # (N_bnd,) int8 SilenceReason
    piece_longest_pos_stretch_px: Optional[torch.Tensor] = None  # (K,) int64 Point 6
    piece_longest_neg_stretch_px: Optional[torch.Tensor] = None  # (K,) int64 Point 6
    piece_has_opposite_stretches: Optional[torch.Tensor] = None  # (K,) bool Point 6
    piece_total_blur_vote: Optional[torch.Tensor] = None  # (K,) int8 Point 7 (NO decision!)
    piece_total_blur_margin: Optional[torch.Tensor] = None  # (K,) float32 Point 7
    piece_total_blur_pos_px: Optional[torch.Tensor] = None  # (K,) int64 Point 7
    piece_total_blur_neg_px: Optional[torch.Tensor] = None  # (K,) int64 Point 7
    px_total_blur_vote: Optional[torch.Tensor] = None  # (N_bnd,) int8 Point 7
    px_total_blur_confidence: Optional[torch.Tensor] = None  # (N_bnd,) float32 Point 7
    px_total_blur_sigma_edge: Optional[torch.Tensor] = None  # (N_bnd,) float32 Point 7


def _erode_label_interior_chebyshev(lbl_hw: torch.Tensor, radius: int) -> torch.Tensor:
    """Exact one-pass Chebyshev interior mask for ALL labels simultaneously (replicate-border exact).

    A pixel `(y, x)` with label `L` survives iff EVERY pixel in `[y-r..y+r] x [x-r..x+r]`
    (with frame-border replicate padding) has label `== L`. Bit-identical to `_erode_chebyshev(lbl == L, r)`.
    """
    r = int(radius)
    if r <= 0:
        return torch.ones_like(lbl_hw, dtype=torch.bool)
    lbl_f = lbl_hw.float()
    k = 2 * r + 1
    p = Fn.pad(lbl_f[None, None], (r, r, r, r), mode="replicate")
    bmax = Fn.max_pool2d(Fn.max_pool2d(p, kernel_size=(1, k), stride=1, padding=0), kernel_size=(k, 1), stride=1, padding=0)[0, 0]
    bmin = -Fn.max_pool2d(Fn.max_pool2d(-p, kernel_size=(1, k), stride=1, padding=0), kernel_size=(k, 1), stride=1, padding=0)[0, 0]
    return (bmax == lbl_f) & (bmin == lbl_f)


def _morph_dtype_for(max_val: int) -> Any:
    """Choose the narrowest exact OpenCV morphology dtype (`uint8` 4x faster than `float32`!)."""
    if max_val <= 254:
        return np.uint8
    if max_val <= 65534:
        return np.uint16
    return np.float32


def _compute_piece_isolation_maps(
    lbl_np: np.ndarray,
    num_pieces: int,
    radius: int,
    y_min: int,
    y_max: int,
    x_min: int,
    x_max: int,
) -> Tuple[Optional[np.ndarray], Optional[np.ndarray], int, int]:
    """Compute `(lmax, lmin, cy0, cx0)` of nonzero piece labels in `+-radius` strictly on the active bbox.

    Returns `(None, None, 0, 0)` when `num_pieces <= 1` (all pixels trivially isolated).
    Otherwise, a pixel `(y, x)` with piece label `L > 0` has NO OTHER piece anywhere inside
    `[y-radius..y+radius] x [x-radius..x+radius]` iff `lmax[y-cy0, x-cx0] == L` and `lmin[y-cy0, x-cx0] == L`.
    """
    if num_pieces <= 1 or radius <= 0:
        return None, None, 0, 0
    H4, W4 = lbl_np.shape
    r = int(radius)
    cy0 = max(0, int(y_min) - r)
    cy1 = min(H4, int(y_max) + r + 1)
    cx0 = max(0, int(x_min) - r)
    cx1 = min(W4, int(x_max) + r + 1)
    sub_i = lbl_np[cy0:cy1, cx0:cx1]
    pos = sub_i > 0
    mdt = _morph_dtype_for(num_pieces)
    sub_m = sub_i.astype(mdt, copy=False)
    sent = mdt(num_pieces + 1)
    l_hi = np.where(pos, sub_m, mdt(0))
    l_lo = np.where(pos, sub_m, sent)
    k = 2 * r + 1
    kh = np.ones((1, k), dtype=np.uint8)
    kv = np.ones((k, 1), dtype=np.uint8)
    lmax = cv2.dilate(cv2.dilate(l_hi, kh, borderType=cv2.BORDER_REPLICATE), kv, borderType=cv2.BORDER_REPLICATE)
    lmin = cv2.erode(cv2.erode(l_lo, kh, borderType=cv2.BORDER_REPLICATE), kv, borderType=cv2.BORDER_REPLICATE)
    return lmax, lmin, cy0, cx0


def _compute_piece_isolated_normals(
    lbl: torch.Tensor,
    by_idx: torch.Tensor,
    bx_idx: torch.Tensor,
    side_a_lbl: torch.Tensor,
    device: torch.device,
    isolated_mask: Optional[torch.Tensor] = None,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Compute piece-isolated unit normals `(nx, ny)` strictly at the `N_bnd` outline points in ONE pass.

    Isolated outline points (no other piece within `+-7 px`) use exact separable `G_2.0 * Sobel`
    on `(lbl > 0)` over the tight active bbox (~25x faster); close-neighbor points fall back to the
    exact composite `15x15` per-piece patch gather, preserving 100% bit-exact isolation at 2-px gaps.
    """
    H4, W4 = lbl.shape
    n_bnd = int(by_idx.numel())
    if n_bnd == 0:
        z = torch.zeros(0, dtype=torch.float32, device=device)
        return z, z

    r_n = 7  # Exact support of _gaussian_1d(2.0) (r=6) + _sobel_3x3 (r=1)
    nx_raw = torch.empty(n_bnd, dtype=torch.float32, device=device)
    ny_raw = torch.empty(n_bnd, dtype=torch.float32, device=device)

    if isolated_mask is not None and bool(isolated_mask.any()):
        iso_all = bool(isolated_mask.all())
        by_i = by_idx if iso_all else by_idx[isolated_mask]
        bx_i = bx_idx if iso_all else bx_idx[isolated_mask]
        cy0 = max(0, int(by_i.min().item()) - r_n)
        cy1 = min(H4, int(by_i.max().item()) + r_n + 1)
        cx0 = max(0, int(bx_i.min().item()) - r_n)
        cx1 = min(W4, int(bx_i.max().item()) + r_n + 1)
        if device.type == "cpu":
            kg_n = _gaussian_1d(2.0, torch.device("cpu")).numpy().astype(np.float64)
            kd_n = np.convolve(kg_n, np.array([-1.0, 0.0, 1.0], dtype=np.float64)).astype(np.float32)
            ks_n = np.convolve(kg_n, np.array([1.0, 2.0, 1.0], dtype=np.float64)).astype(np.float32)
            sub_np = lbl[cy0:cy1, cx0:cx1].detach().numpy()
            s_bin_np = np.where(sub_np > 0, np.float32(-1.0), np.float32(1.0))
            gx_np = cv2.sepFilter2D(s_bin_np, cv2.CV_32F, kd_n, ks_n, borderType=cv2.BORDER_REPLICATE)
            gy_np = cv2.sepFilter2D(s_bin_np, cv2.CV_32F, ks_n, kd_n, borderType=cv2.BORDER_REPLICATE)
            by_in = by_i.detach().numpy() - cy0
            bx_in = bx_i.detach().numpy() - cx0
            gx_v = torch.from_numpy(np.ascontiguousarray(gx_np[by_in, bx_in]))
            gy_v = torch.from_numpy(np.ascontiguousarray(gy_np[by_in, bx_in]))
        else:
            sub_l = lbl[cy0:cy1, cx0:cx1]
            s_bin = 1.0 - 2.0 * (sub_l > 0).float()
            sm_b = _gaussian_blur_2d(s_bin, 2.0)
            gx_b, gy_b = _sobel_3x3(sm_b)
            gx_v = gx_b[by_i - cy0, bx_i - cx0]
            gy_v = gy_b[by_i - cy0, bx_i - cx0]
        if iso_all:
            n_norm = torch.sqrt(gx_v * gx_v + gy_v * gy_v).clamp(min=_NUM_EPS)
            return gx_v / n_norm, gy_v / n_norm
        nx_raw[isolated_mask] = gx_v
        ny_raw[isolated_mask] = gy_v
        rem_idx = torch.nonzero(~isolated_mask, as_tuple=True)[0]
    else:
        rem_idx = None

    kg = _gaussian_1d(2.0, torch.device("cpu")).numpy().astype(np.float64)
    kd = np.convolve(kg, np.array([-1.0, 0.0, 1.0], dtype=np.float64))
    ks = np.convolve(kg, np.array([1.0, 2.0, 1.0], dtype=np.float64))
    kx_t = torch.from_numpy((ks[:, None] * kd[None, :]).reshape(-1).astype(np.float32)).to(device)
    ky_t = torch.from_numpy((kd[:, None] * ks[None, :]).reshape(-1).astype(np.float32)).to(device)
    offs = torch.arange(-r_n, r_n + 1, dtype=torch.long, device=device)
    dy_g, dx_g = torch.meshgrid(offs, offs, indexing="ij")
    dy_f = dy_g.reshape(1, -1)
    dx_f = dx_g.reshape(1, -1)

    by_r = by_idx if rem_idx is None else by_idx[rem_idx]
    bx_r = bx_idx if rem_idx is None else bx_idx[rem_idx]
    sa_r = side_a_lbl if rem_idx is None else side_a_lbl[rem_idx]
    n_rem = int(by_r.numel())
    nx_r = torch.empty(n_rem, dtype=torch.float32, device=device)
    ny_r = torch.empty(n_rem, dtype=torch.float32, device=device)
    chunk = 4096
    for c0 in range(0, n_rem, chunk):
        c1 = min(n_rem, c0 + chunk)
        yc = (by_r[c0:c1, None] + dy_f).clamp(0, H4 - 1)
        xc = (bx_r[c0:c1, None] + dx_f).clamp(0, W4 - 1)
        patch_l = lbl[yc, xc]  # (C, 225)
        la_c = sa_r[c0:c1, None]
        s_loc = ((patch_l != la_c) & (patch_l >= 0)).float() - (patch_l == la_c).float()
        nx_r[c0:c1] = (s_loc * kx_t[None, :]).sum(dim=1)
        ny_r[c0:c1] = (s_loc * ky_t[None, :]).sum(dim=1)

    if rem_idx is None:
        nx_raw, ny_raw = nx_r, ny_r
    else:
        nx_raw[rem_idx] = nx_r
        ny_raw[rem_idx] = ny_r

    n_norm = torch.sqrt(nx_raw * nx_raw + ny_raw * ny_raw).clamp(min=_NUM_EPS)
    return nx_raw / n_norm, ny_raw / n_norm


def _box_pool_inv_rms_np_patches(
    aw: np.ndarray,
    ac: np.ndarray,
    seed_mask: np.ndarray,
    r_pool: int,
    tile_active_np: np.ndarray,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """O(1)-per-pixel tile-cropped `cv2.boxFilter` sharpness-squared (`p=-2`) pool on CPU (0 MB VRAM)."""
    h, w = aw.shape
    k = 2 * r_pool + 1
    m = seed_mask & np.isfinite(aw) & np.isfinite(ac) & (ac > np.float32(0.0)) & (aw >= np.float32(0.0))
    out_w = np.full((h, w), np.nan, dtype=np.float32)
    out_c = np.zeros((h, w), dtype=np.float32)
    out_v = np.zeros((h, w), dtype=bool)
    if not np.any(m):
        return out_w, out_c, out_v

    patches = _build_tile_patches(tile_active_np, r_pool + OUTLINE_TILE_PX, h, w)
    total_crop = sum(
        (min(h, oy1 + r_pool) - max(0, oy0 - r_pool)) * (min(w, ox1 + r_pool) - max(0, ox0 - r_pool))
        for oy0, oy1, ox0, ox1 in patches
    )
    if total_crop >= int(0.70 * h * w) or not patches:
        patches = [(0, h, 0, w)]

    eps_f = np.float32(_NUM_EPS)
    nyq_f = np.float32(_NYQUIST_HALF_PX)
    for oy0, oy1, ox0, ox1 in patches:
        cy0, cy1 = max(0, oy0 - r_pool), min(h, oy1 + r_pool)
        cx0, cx1 = max(0, ox0 - r_pool), min(w, ox1 + r_pool)
        ms = m[cy0:cy1, cx0:cx1]
        if not np.any(ms):
            continue
        ws = np.maximum(np.where(ms, aw[cy0:cy1, cx0:cx1], nyq_f), nyq_f).astype(np.float32, copy=False)
        cs = np.where(ms, ac[cy0:cy1, cx0:cx1], np.float32(0.0)).astype(np.float32, copy=False)
        ns = np.where(ms, cs / (ws * ws), np.float32(0.0)).astype(np.float32, copy=False)
        ks = ms.astype(np.float32)
        ry0, ry1 = oy0 - cy0, oy1 - cy0
        rx0, rx1 = ox0 - cx0, ox1 - cx0
        tri = np.stack([cs, ns, ks], axis=-1)
        filt = cv2.boxFilter(tri, cv2.CV_32F, (k, k), normalize=False, borderType=cv2.BORDER_CONSTANT)[ry0:ry1, rx0:rx1]
        sc, sn, sk = filt[..., 0], filt[..., 1], filt[..., 2]
        ok = (sk > np.float32(0.5)) & (sc > eps_f) & (sn > eps_f)
        if np.any(ok):
            inv_w2 = sn[ok] / sc[ok]
            ow_sub = out_w[oy0:oy1, ox0:ox1]
            oc_sub = out_c[oy0:oy1, ox0:ox1]
            ov_sub = out_v[oy0:oy1, ox0:ox1]
            ow_sub[ok] = (np.float32(1.0) / np.sqrt(np.maximum(inv_w2, eps_f))).astype(np.float32)
            oc_sub[ok] = np.clip(sc[ok] / np.maximum(sk[ok], np.float32(1.0)), np.float32(0.0), np.float32(1.0))
            ov_sub[ok] = True
    return out_w, out_c, out_v


def _query_inv_rms_on_patches(
    aw: np.ndarray,
    ac: np.ndarray,
    seed_mask: np.ndarray,
    r_pool: int,
    sel_idx: np.ndarray,
    qy1_all: np.ndarray,
    qx1_all: np.ndarray,
    qy0_all: np.ndarray,
    qx0_all: np.ndarray,
    ty0_p: np.ndarray,
    tx0_p: np.ndarray,
    th_t: int,
    tw_t: int,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """O(1)-per-point exact integral-image inv-RMS (`p=-2`) side fallback (ZERO full-frame outputs!)."""
    h, w = aw.shape
    n_q = int(sel_idx.size)
    q_w = np.full(n_q, np.nan, dtype=np.float32)
    q_c = np.zeros(n_q, dtype=np.float32)
    q_v = np.zeros(n_q, dtype=bool)
    q_p1 = np.zeros(n_q, dtype=bool)
    if n_q == 0:
        return q_w, q_c, q_v, q_p1

    sub_at = np.zeros((th_t, tw_t), dtype=bool)
    sub_at[ty0_p[sel_idx], tx0_p[sel_idx]] = True
    patches = _build_tile_patches(sub_at, OUTLINE_TILE_PX, h, w)
    tot_crop = sum(
        (min(h, oy1 + r_pool) - max(0, oy0 - r_pool)) * (min(w, ox1 + r_pool) - max(0, ox0 - r_pool))
        for oy0, oy1, ox0, ox1 in patches
    )
    if tot_crop >= int(0.70 * h * w) or not patches:
        patches = [(0, h, 0, w)]

    qy1, qx1 = qy1_all[sel_idx], qx1_all[sel_idx]
    qy0, qx0 = qy0_all[sel_idx], qx0_all[sel_idx]
    eps_f = float(_NUM_EPS)
    nyq_f = np.float32(_NYQUIST_HALF_PX)

    for oy0, oy1, ox0, ox1 in patches:
        if len(patches) == 1 and oy0 == 0 and oy1 == h and ox0 == 0 and ox1 == w:
            loc_i = np.arange(n_q, dtype=np.intp)
        else:
            in_p = (
                ((qy1 >= oy0) & (qy1 < oy1) & (qx1 >= ox0) & (qx1 < ox1))
                | ((qy0 >= oy0) & (qy0 < oy1) & (qx0 >= ox0) & (qx0 < ox1))
            )
            if not np.any(in_p):
                continue
            loc_i = np.nonzero(in_p)[0]

        cy0, cy1 = max(0, oy0 - r_pool), min(h, oy1 + r_pool)
        cx0, cx1 = max(0, ox0 - r_pool), min(w, ox1 + r_pool)
        ph, pw = cy1 - cy0, cx1 - cx0
        ms = seed_mask[cy0:cy1, cx0:cx1]
        if not np.any(ms):
            continue
        aw_s = aw[cy0:cy1, cx0:cx1]
        ac_s = ac[cy0:cy1, cx0:cx1]
        ms = ms & np.isfinite(aw_s) & np.isfinite(ac_s) & (ac_s > np.float32(0.0)) & (aw_s >= np.float32(0.0))
        if not np.any(ms):
            continue
        ws = np.maximum(np.where(ms, aw_s, nyq_f), nyq_f).astype(np.float32, copy=False)
        cs = np.where(ms, ac_s, np.float32(0.0)).astype(np.float32, copy=False)
        ns = np.where(ms, cs / (ws * ws), np.float32(0.0)).astype(np.float32, copy=False)
        ks = ms.astype(np.float32)
        ii_tri = cv2.integral(np.stack([cs, ns, ks], axis=-1), sdepth=cv2.CV_64F)

        def _ev(py: np.ndarray, px: np.ndarray) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
            y0l = np.clip(py - r_pool - cy0, 0, ph)
            y1l = np.clip(py + r_pool + 1 - cy0, 0, ph)
            x0l = np.clip(px - r_pool - cx0, 0, pw)
            x1l = np.clip(px + r_pool + 1 - cx0, 0, pw)
            st = ii_tri[y1l, x1l] - ii_tri[y0l, x1l] - ii_tri[y1l, x0l] + ii_tri[y0l, x0l]
            return st[:, 0], st[:, 1], st[:, 2]

        sc1, sn1, sk1 = _ev(qy1[loc_i], qx1[loc_i])
        ok1 = (sk1 > 0.5) & (sc1 > eps_f) & (sn1 > eps_f)
        if np.any(ok1):
            li1 = loc_i[ok1]
            q_w[li1] = np.sqrt(sc1[ok1] / np.maximum(sn1[ok1], eps_f)).astype(np.float32)
            q_c[li1] = np.clip(sc1[ok1] / np.maximum(sk1[ok1], 1.0), 0.0, 1.0).astype(np.float32)
            q_v[li1] = True
            q_p1[li1] = True
        miss1 = ~ok1
        if np.any(miss1):
            lim = loc_i[miss1]
            sc0, sn0, sk0 = _ev(qy0[lim], qx0[lim])
            ok0 = (sk0 > 0.5) & (sc0 > eps_f) & (sn0 > eps_f)
            if np.any(ok0):
                li0 = lim[ok0]
                q_w[li0] = np.sqrt(sc0[ok0] / np.maximum(sn0[ok0], eps_f)).astype(np.float32)
                q_c[li0] = np.clip(sc0[ok0] / np.maximum(sk0[ok0], 1.0), 0.0, 1.0).astype(np.float32)
                q_v[li0] = True
    return q_w, q_c, q_v, q_p1


def _sample_bw_areas_on_sides_multipiece(
    bw_res: BlurWidthResult,
    lbl: torch.Tensor,
    num_pieces: int,
    y0: torch.Tensor,
    x0: torch.Tensor,
    ya_in: torch.Tensor,
    xa_in: torch.Tensor,
    yb_in: torch.Tensor,
    xb_in: torch.Tensor,
    side_a_lbl: torch.Tensor,
    side_b_lbl: torch.Tensor,
    active_tiles: torch.Tensor,
    device: torch.device,
    iso_maps: Optional[Tuple[Optional[np.ndarray], Optional[np.ndarray], int, int]] = None,
) -> Tuple[
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
]:
    """One-pass CPU tile-cropped side optical width readout from `BlurWidthResult.areas` (0 MB VRAM!)."""
    H4, W4 = lbl.shape
    n_b = int(y0.numel())
    aw = np.asarray(bw_res.areas.width_px, dtype=np.float32)
    ac = np.asarray(bw_res.areas.confidence, dtype=np.float32)
    av = np.asarray(bw_res.areas.valid, dtype=bool)
    a_ok = av & np.isfinite(aw) & (aw >= np.float32(0.0)) & np.isfinite(ac) & (ac >= np.float32(0.0))

    has_pieces = bool(bw_res.areas.piece_stats)
    excl = 0 if has_pieces else max(4, int(bw_res.block_px) // 2)
    r_pool = max(8, int(bw_res.block_px))

    lbl_np = lbl.detach().cpu().numpy().astype(np.int32, copy=False)
    sa_np = side_a_lbl.detach().cpu().numpy().astype(np.int32, copy=False)
    sb_np = side_b_lbl.detach().cpu().numpy().astype(np.int32, copy=False)
    iy0 = np.clip(np.floor(y0.detach().cpu().numpy()).astype(np.intp), 0, H4 - 1)
    ix0 = np.clip(np.floor(x0.detach().cpu().numpy()).astype(np.intp), 0, W4 - 1)
    iya = np.clip(np.floor(ya_in.detach().cpu().numpy()).astype(np.intp), 0, H4 - 1)
    ixa = np.clip(np.floor(xa_in.detach().cpu().numpy()).astype(np.intp), 0, W4 - 1)
    iyb = np.clip(np.floor(yb_in.detach().cpu().numpy()).astype(np.intp), 0, H4 - 1)
    ixb = np.clip(np.floor(xb_in.detach().cpu().numpy()).astype(np.intp), 0, W4 - 1)
    at_np = active_tiles.detach().cpu().numpy().astype(bool, copy=False)

    # Tile-cropped Chebyshev interior mask for ALL labels in ONE fast OpenCV pass (0 MB VRAM!)
    if excl > 0:
        ke = 2 * excl + 1
        kern_h = np.ones((1, ke), dtype=np.uint8)
        kern_v = np.ones((ke, 1), dtype=np.uint8)
        er_patches = _build_tile_patches(at_np, r_pool + OUTLINE_TILE_PX + excl, H4, W4)
        tot_er = sum(
            (min(H4, oy1 + excl) - max(0, oy0 - excl)) * (min(W4, ox1 + excl) - max(0, ox0 - excl))
            for oy0, oy1, ox0, ox1 in er_patches
        )
        if tot_er >= int(0.70 * H4 * W4) or not er_patches:
            er_patches = [(0, H4, 0, W4)]
        interior_all = np.zeros((H4, W4), dtype=bool)
        mdt_a = _morph_dtype_for(num_pieces)
        for oy0, oy1, ox0, ox1 in er_patches:
            cy0, cy1 = max(0, oy0 - excl), min(H4, oy1 + excl)
            cx0, cx1 = max(0, ox0 - excl), min(W4, ox1 + excl)
            sub_m = lbl_np[cy0:cy1, cx0:cx1].astype(mdt_a, copy=False)
            bmax = cv2.dilate(cv2.dilate(sub_m, kern_h, borderType=cv2.BORDER_REPLICATE), kern_v, borderType=cv2.BORDER_REPLICATE)
            bmin = cv2.erode(cv2.erode(sub_m, kern_h, borderType=cv2.BORDER_REPLICATE), kern_v, borderType=cv2.BORDER_REPLICATE)
            ry0, ry1 = oy0 - cy0, oy1 - cy0
            rx0, rx1 = ox0 - cx0, ox1 - cx0
            interior_all[oy0:oy1, ox0:ox1] = (bmax[ry0:ry1, rx0:rx1] == sub_m[ry0:ry1, rx0:rx1]) & (
                bmin[ry0:ry1, rx0:rx1] == sub_m[ry0:ry1, rx0:rx1]
            )
    else:
        interior_all = np.ones((H4, W4), dtype=bool)

    pos_m = lbl_np > 0
    bg_m = lbl_np == 0
    m_seed_a = interior_all & pos_m & a_ok
    if excl > 0:
        eroded_cnt = np.bincount(lbl_np[m_seed_a], minlength=num_pieces + 1)
        use_fb_a = pos_m & (eroded_cnt[np.maximum(lbl_np, 0)] == 0)
        m_seed_a |= use_fb_a & a_ok

    m_seed_b = interior_all & bg_m & a_ok
    if excl > 0 and (not np.any(m_seed_b)):
        m_seed_b = bg_m & a_ok

    # Side A readout
    d_ok_a = m_seed_a[iya, ixa] & (lbl_np[iya, ixa] == sa_np)
    d_w_a = aw[iya, ixa]
    d_c_a = ac[iya, ixa]
    if np.all(d_ok_a):
        sig_a_np = d_w_a.astype(np.float32, copy=True)
        conf_a_np = np.clip(d_c_a, 0.0, 1.0).astype(np.float32, copy=True)
        val_a_np = d_ok_a.copy()
    elif not np.any(m_seed_a):
        sig_a_np = np.full(n_b, np.nan, dtype=np.float32)
        conf_a_np = np.zeros(n_b, dtype=np.float32)
        val_a_np = np.zeros(n_b, dtype=bool)
    else:
        miss_a = ~d_ok_a
        ma_idx = np.nonzero(miss_a)[0]
        ty0_a = np.minimum(iy0 // OUTLINE_TILE_PX, at_np.shape[0] - 1)
        tx0_a = np.minimum(ix0 // OUTLINE_TILE_PX, at_np.shape[1] - 1)
        qw_a, qc_a, qv_a, qp1_a = _query_inv_rms_on_patches(
            aw, ac, m_seed_a, r_pool, ma_idx, iya, ixa, iy0, ix0, ty0_a, tx0_a, at_np.shape[0], at_np.shape[1]
        )
        sig_a_np = np.where(d_ok_a, d_w_a, np.nan).astype(np.float32)
        conf_a_np = np.where(d_ok_a, np.clip(d_c_a, 0.0, 1.0), np.float32(0.0)).astype(np.float32)
        val_a_np = d_ok_a.copy()
        p1_ok = np.zeros(n_b, dtype=bool)
        if np.any(qv_a):
            ga = ma_idx[qv_a]
            sig_a_np[ga] = qw_a[qv_a]
            conf_a_np[ga] = qc_a[qv_a]
            val_a_np[ga] = True
            p1_ok[ga] = qp1_a[qv_a]
        # Guard rare fallback pixels whose r_pool box touches a different piece
        need_fb = (~d_ok_a) & val_a_np
        if np.any(need_fb) and num_pieces > 1:
            fb_idx = np.nonzero(need_fb)[0]
            qy = np.where(p1_ok[fb_idx], iya[fb_idx], iy0[fb_idx])
            qx = np.where(p1_ok[fb_idx], ixa[fb_idx], ix0[fb_idx])
            # O(1) vectorized isolation screen via precomputed piece-isolation maps (0 Python iters on isolated pieces!)
            if iso_maps is not None and iso_maps[0] is not None and iso_maps[1] is not None:
                lmx_g, lmn_g, gcy0, gcx0 = iso_maps
                gy_f = qy - gcy0
                gx_f = qx - gcx0
                in_g = (gy_f >= 0) & (gy_f < lmx_g.shape[0]) & (gx_f >= 0) & (gx_f < lmx_g.shape[1])
                dirty_fb = np.ones(fb_idx.size, dtype=bool)
                if np.any(in_g):
                    la_f = sa_np[fb_idx[in_g]].astype(np.float32, copy=False)
                    dirty_fb[in_g] = (lmx_g[gy_f[in_g], gx_f[in_g]] != la_f) | (lmn_g[gy_f[in_g], gx_f[in_g]] != la_f)
                fb_idx = fb_idx[dirty_fb]
                qy = qy[dirty_fb]
                qx = qx[dirty_fb]
            for k_f in range(fb_idx.size):
                mi = int(fb_idx[k_f])
                la_i = int(sa_np[mi])
                cy_q, cx_q = int(qy[k_f]), int(qx[k_f])
                y_lo, y_hi = max(0, cy_q - r_pool), min(H4, cy_q + r_pool + 1)
                x_lo, x_hi = max(0, cx_q - r_pool), min(W4, cx_q + r_pool + 1)
                sub_m = m_seed_a[y_lo:y_hi, x_lo:x_hi]
                sub_l = lbl_np[y_lo:y_hi, x_lo:x_hi]
                if np.any(sub_m & (sub_l != la_i)):
                    found_local = False
                    for cy_i, cx_i in ((int(iya[mi]), int(ixa[mi])), (int(iy0[mi]), int(ix0[mi]))):
                        yl, yh = max(0, cy_i - r_pool), min(H4, cy_i + r_pool + 1)
                        xl, xh = max(0, cx_i - r_pool), min(W4, cx_i + r_pool + 1)
                        sm_loc = m_seed_a[yl:yh, xl:xh] & (lbl_np[yl:yh, xl:xh] == la_i)
                        cnt_loc = int(np.count_nonzero(sm_loc))
                        if cnt_loc > 0:
                            wc_l = np.maximum(aw[yl:yh, xl:xh][sm_loc], np.float32(_NYQUIST_HALF_PX))
                            cc_l = ac[yl:yh, xl:xh][sm_loc]
                            sc_l = float(np.sum(cc_l, dtype=np.float64))
                            sn_l = float(np.sum(cc_l / (wc_l * wc_l), dtype=np.float64))
                            if sc_l > _NUM_EPS and sn_l > _NUM_EPS:
                                sig_a_np[mi] = np.float32(math.sqrt(sc_l / sn_l))
                                conf_a_np[mi] = np.float32(min(max(sc_l / float(cnt_loc), 0.0), 1.0))
                                val_a_np[mi] = True
                                found_local = True
                                break
                    if not found_local:
                        val_a_np[mi] = False
                        sig_a_np[mi] = np.nan
                        conf_a_np[mi] = 0.0
        sig_a_np = np.where(val_a_np, sig_a_np, np.nan).astype(np.float32)
        conf_a_np = np.where(val_a_np, conf_a_np, np.float32(0.0)).astype(np.float32)

    # Side B readout
    b_is_bg = sb_np == 0
    d_ok_b = np.where(b_is_bg, m_seed_b[iyb, ixb], m_seed_a[iyb, ixb]) & (lbl_np[iyb, ixb] == sb_np)
    d_w_b = aw[iyb, ixb]
    d_c_b = ac[iyb, ixb]
    if np.all(d_ok_b):
        sig_b_np = d_w_b.astype(np.float32, copy=True)
        conf_b_np = np.clip(d_c_b, 0.0, 1.0).astype(np.float32, copy=True)
        val_b_np = d_ok_b.copy()
    elif not (np.any(m_seed_b) or np.any(m_seed_a)):
        sig_b_np = np.full(n_b, np.nan, dtype=np.float32)
        conf_b_np = np.zeros(n_b, dtype=np.float32)
        val_b_np = np.zeros(n_b, dtype=bool)
    else:
        miss_b = ~d_ok_b
        ty0_b = np.minimum(iy0 // OUTLINE_TILE_PX, at_np.shape[0] - 1)
        tx0_b = np.minimum(ix0 // OUTLINE_TILE_PX, at_np.shape[1] - 1)
        sig_b_np = np.where(d_ok_b, d_w_b, np.nan).astype(np.float32)
        conf_b_np = np.where(d_ok_b, np.clip(d_c_b, 0.0, 1.0), np.float32(0.0)).astype(np.float32)
        val_b_np = d_ok_b.copy()
        p1_ok_b = np.zeros(n_b, dtype=bool)
        mb_bg = miss_b & b_is_bg
        if np.any(mb_bg):
            mbg_idx = np.nonzero(mb_bg)[0]
            qwb, qcb, qvb, qp1b = _query_inv_rms_on_patches(
                aw, ac, m_seed_b, r_pool, mbg_idx, iyb, ixb, iy0, ix0, ty0_b, tx0_b, at_np.shape[0], at_np.shape[1]
            )
            if np.any(qvb):
                gbg = mbg_idx[qvb]
                sig_b_np[gbg] = qwb[qvb]
                conf_b_np[gbg] = qcb[qvb]
                val_b_np[gbg] = True
                p1_ok_b[gbg] = qp1b[qvb]
        mb_p = miss_b & (~b_is_bg)
        if np.any(mb_p):
            mbp_idx = np.nonzero(mb_p)[0]
            qwp, qcp, qvp, qp1p = _query_inv_rms_on_patches(
                aw, ac, m_seed_a, r_pool, mbp_idx, iyb, ixb, iy0, ix0, ty0_b, tx0_b, at_np.shape[0], at_np.shape[1]
            )
            if np.any(qvp):
                gbp = mbp_idx[qvp]
                sig_b_np[gbp] = qwp[qvp]
                conf_b_np[gbp] = qcp[qvp]
                val_b_np[gbp] = True
                p1_ok_b[gbp] = qp1p[qvp]
        # Guard rare Side B piece-to-piece (`sb_np > 0`) fallback pixels whose r_pool box touches another piece
        need_fb_b = (~d_ok_b) & val_b_np & (~b_is_bg)
        if np.any(need_fb_b) and num_pieces > 1:
            fb_b_idx = np.nonzero(need_fb_b)[0]
            qyb = np.where(p1_ok_b[fb_b_idx], iyb[fb_b_idx], iy0[fb_b_idx])
            qxb = np.where(p1_ok_b[fb_b_idx], ixb[fb_b_idx], ix0[fb_b_idx])
            if iso_maps is not None and iso_maps[0] is not None and iso_maps[1] is not None:
                lmx_g, lmn_g, gcy0, gcx0 = iso_maps
                gy_f = qyb - gcy0
                gx_f = qxb - gcx0
                in_g = (gy_f >= 0) & (gy_f < lmx_g.shape[0]) & (gx_f >= 0) & (gx_f < lmx_g.shape[1])
                dirty_fb = np.ones(fb_b_idx.size, dtype=bool)
                if np.any(in_g):
                    lb_f = sb_np[fb_b_idx[in_g]].astype(np.float32, copy=False)
                    dirty_fb[in_g] = (lmx_g[gy_f[in_g], gx_f[in_g]] != lb_f) | (lmn_g[gy_f[in_g], gx_f[in_g]] != lb_f)
                fb_b_idx = fb_b_idx[dirty_fb]
                qyb = qyb[dirty_fb]
                qxb = qxb[dirty_fb]
            for k_f in range(fb_b_idx.size):
                mi = int(fb_b_idx[k_f])
                lb_i = int(sb_np[mi])
                cy_q, cx_q = int(qyb[k_f]), int(qxb[k_f])
                y_lo, y_hi = max(0, cy_q - r_pool), min(H4, cy_q + r_pool + 1)
                x_lo, x_hi = max(0, cx_q - r_pool), min(W4, cx_q + r_pool + 1)
                sub_m = m_seed_a[y_lo:y_hi, x_lo:x_hi]
                sub_l = lbl_np[y_lo:y_hi, x_lo:x_hi]
                if np.any(sub_m & (sub_l != lb_i)):
                    found_local = False
                    for cy_i, cx_i in ((int(iyb[mi]), int(ixb[mi])), (int(iy0[mi]), int(ix0[mi]))):
                        yl, yh = max(0, cy_i - r_pool), min(H4, cy_i + r_pool + 1)
                        xl, xh = max(0, cx_i - r_pool), min(W4, cx_i + r_pool + 1)
                        sm_loc = m_seed_a[yl:yh, xl:xh] & (lbl_np[yl:yh, xl:xh] == lb_i)
                        cnt_loc = int(np.count_nonzero(sm_loc))
                        if cnt_loc > 0:
                            wc_l = np.maximum(aw[yl:yh, xl:xh][sm_loc], np.float32(_NYQUIST_HALF_PX))
                            cc_l = ac[yl:yh, xl:xh][sm_loc]
                            sc_l = float(np.sum(cc_l, dtype=np.float64))
                            sn_l = float(np.sum(cc_l / (wc_l * wc_l), dtype=np.float64))
                            if sc_l > _NUM_EPS and sn_l > _NUM_EPS:
                                sig_b_np[mi] = np.float32(math.sqrt(sc_l / sn_l))
                                conf_b_np[mi] = np.float32(min(max(sc_l / float(cnt_loc), 0.0), 1.0))
                                val_b_np[mi] = True
                                found_local = True
                                break
                    if not found_local:
                        val_b_np[mi] = False
                        sig_b_np[mi] = np.nan
                        conf_b_np[mi] = 0.0
        sig_b_np = np.where(val_b_np, sig_b_np, np.nan).astype(np.float32)
        conf_b_np = np.where(val_b_np, conf_b_np, np.float32(0.0)).astype(np.float32)

    sig_a = torch.from_numpy(sig_a_np).to(device)
    conf_a = torch.from_numpy(conf_a_np).to(device)
    val_a = torch.from_numpy(val_a_np).to(device)
    sig_b = torch.from_numpy(sig_b_np).to(device)
    conf_b = torch.from_numpy(conf_b_np).to(device)
    val_b = torch.from_numpy(val_b_np).to(device)
    sig_a_s = torch.where(val_a, sig_a, torch.ones_like(sig_a))
    sig_b_s = torch.where(val_b, sig_b, torch.ones_like(sig_b))
    inf_a = torch.where(val_a, sigma_px_to_focus_score(sig_a_s), torch.zeros_like(sig_a_s))
    inf_b = torch.where(val_b, sigma_px_to_focus_score(sig_b_s), torch.zeros_like(sig_b_s))
    return inf_a, conf_a, val_a, sig_a, inf_b, conf_b, val_b, sig_b


def _sample_bw_areas_label_free(
    bw_res: BlurWidthResult,
    y0: torch.Tensor,
    x0: torch.Tensor,
    ny: torch.Tensor,
    nx: torch.Tensor,
    ya_in: torch.Tensor,
    xa_in: torch.Tensor,
    yb_in: torch.Tensor,
    xb_in: torch.Tensor,
    active_tiles: torch.Tensor,
    device: torch.device,
) -> Tuple[
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
]:
    """Label-free CPU tile-cropped readout of optical blur widths at stepped side coordinates (Point 6).

    Guards against outline-edge Dirichlet diffusion leaking into an adjacent plain/untextured side
    by requiring at least one real interior `BlurWidthResult.edges` sample strictly inside each
    side's non-crossing check box (keeping plain sides strictly `valid=False, sigma=NaN, spread=NaN`).
    """
    H4, W4 = int(bw_res.height), int(bw_res.width)
    aw = np.asarray(bw_res.areas.width_px, dtype=np.float32)
    ac = np.asarray(bw_res.areas.confidence, dtype=np.float32)
    av = np.asarray(bw_res.areas.valid, dtype=bool)
    a_ok = av & np.isfinite(aw) & (aw >= np.float32(0.0)) & np.isfinite(ac) & (ac >= np.float32(0.0))

    iya = np.clip(np.floor(ya_in.detach().cpu().numpy()).astype(np.intp), 0, H4 - 1)
    ixa = np.clip(np.floor(xa_in.detach().cpu().numpy()).astype(np.intp), 0, W4 - 1)
    iyb = np.clip(np.floor(yb_in.detach().cpu().numpy()).astype(np.intp), 0, H4 - 1)
    ixb = np.clip(np.floor(xb_in.detach().cpu().numpy()).astype(np.intp), 0, W4 - 1)
    at_np = active_tiles.detach().cpu().numpy().astype(bool, copy=False)

    d_ok_a = a_ok[iya, ixa]
    d_ok_b = a_ok[iyb, ixb]
    if np.all(d_ok_a) and np.all(d_ok_b):
        sig_a_np = aw[iya, ixa].astype(np.float32, copy=True)
        conf_a_np = np.clip(ac[iya, ixa], 0.0, 1.0).astype(np.float32, copy=True)
        val_a_np = d_ok_a.copy()
        sig_b_np = aw[iyb, ixb].astype(np.float32, copy=True)
        conf_b_np = np.clip(ac[iyb, ixb], 0.0, 1.0).astype(np.float32, copy=True)
        val_b_np = d_ok_b.copy()
    else:
        # Keep local box radius strictly <= step/2 so Side 0 and Side 1 never cross the outline!
        r_lf = max(6, int(bw_res.block_px) // 2)
        pw, pc, pv = _box_pool_inv_rms_np_patches(aw, ac, a_ok, r_lf, at_np)
        val_a_np = d_ok_a | pv[iya, ixa]
        sig_a_np = np.where(d_ok_a, aw[iya, ixa], np.where(pv[iya, ixa], pw[iya, ixa], np.nan)).astype(np.float32)
        conf_a_np = np.where(val_a_np, np.clip(np.where(d_ok_a, ac[iya, ixa], pc[iya, ixa]), 0.0, 1.0), 0.0).astype(np.float32)
        val_b_np = d_ok_b | pv[iyb, ixb]
        sig_b_np = np.where(d_ok_b, aw[iyb, ixb], np.where(pv[iyb, ixb], pw[iyb, ixb], np.nan)).astype(np.float32)
        conf_b_np = np.where(val_b_np, np.clip(np.where(d_ok_b, ac[iyb, ixb], pc[iyb, ixb]), 0.0, 1.0), 0.0).astype(np.float32)

    # Interior-edge support check strictly on each side (prevents outline crest flooding a plain side!)
    ed = bw_res.edges
    em_ok = (
        np.asarray(ed.edge_mask, dtype=bool)
        & np.isfinite(ed.width_px)
        & (np.asarray(ed.confidence, dtype=np.float32) >= np.float32(FOCUS_MIN_CONFIDENCE))
    )
    ii_em = cv2.integral(em_ok.astype(np.float32), sdepth=cv2.CV_64F)
    y0_np = y0.detach().cpu().numpy().astype(np.float64, copy=False)
    x0_np = x0.detach().cpu().numpy().astype(np.float64, copy=False)
    ny_np = ny.detach().cpu().numpy().astype(np.float64, copy=False)
    nx_np = nx.detach().cpu().numpy().astype(np.float64, copy=False)
    step_chk = max(20.0, 1.25 * float(bw_res.block_px))
    inv_sqrt2 = 1.0 / math.sqrt(2.0)

    def _side_has_inner_edges(sign_s: float) -> np.ndarray:
        yc = np.clip(y0_np + sign_s * step_chk * ny_np, 0.0, float(H4 - 1))
        xc = np.clip(x0_np + sign_s * step_chk * nx_np, 0.0, float(W4 - 1))
        dist_n = sign_s * ((xc - x0_np) * nx_np + (yc - y0_np) * ny_np)
        r_i = np.clip(np.floor(dist_n * inv_sqrt2) - 2.0, 0.0, 12.0).astype(np.intp)
        cy_i = np.clip(np.floor(yc).astype(np.intp), 0, H4 - 1)
        cx_i = np.clip(np.floor(xc).astype(np.intp), 0, W4 - 1)
        y0b = np.clip(cy_i - r_i, 0, H4)
        y1b = np.clip(cy_i + r_i + 1, 0, H4)
        x0b = np.clip(cx_i - r_i, 0, W4)
        x1b = np.clip(cx_i + r_i + 1, 0, W4)
        cnt = ii_em[y1b, x1b] - ii_em[y0b, x1b] - ii_em[y1b, x0b] + ii_em[y0b, x0b]
        return (r_i >= 1) & (cnt >= 0.5)

    val_a_np = val_a_np & _side_has_inner_edges(-1.0)
    val_b_np = val_b_np & _side_has_inner_edges(+1.0)
    sig_a_np = np.where(val_a_np, sig_a_np, np.nan).astype(np.float32)
    conf_a_np = np.where(val_a_np, conf_a_np, np.float32(0.0)).astype(np.float32)
    sig_b_np = np.where(val_b_np, sig_b_np, np.nan).astype(np.float32)
    conf_b_np = np.where(val_b_np, conf_b_np, np.float32(0.0)).astype(np.float32)

    sig_a = torch.from_numpy(sig_a_np).to(device)
    conf_a = torch.from_numpy(conf_a_np).to(device)
    val_a = torch.from_numpy(val_a_np).to(device)
    sig_b = torch.from_numpy(sig_b_np).to(device)
    conf_b = torch.from_numpy(conf_b_np).to(device)
    val_b = torch.from_numpy(val_b_np).to(device)
    sig_a_s = torch.where(val_a, sig_a, torch.ones_like(sig_a))
    sig_b_s = torch.where(val_b, sig_b, torch.ones_like(sig_b))
    inf_a = torch.where(val_a, sigma_px_to_focus_score(sig_a_s), torch.zeros_like(sig_a_s))
    inf_b = torch.where(val_b, sigma_px_to_focus_score(sig_b_s), torch.zeros_like(sig_b_s))
    return inf_a, conf_a, val_a, sig_a, inf_b, conf_b, val_b, sig_b


def _box_pool_linear_np_patches(
    rw: np.ndarray,
    rc: np.ndarray,
    seed_mask: np.ndarray,
    r_pool: int,
    tile_active_np: np.ndarray,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """O(1)-per-pixel CPU tile-cropped confidence-weighted mean pool for Point 7 total blur (0 MB VRAM)."""
    h, w = rw.shape
    k = 2 * r_pool + 1
    m = seed_mask & np.isfinite(rw) & np.isfinite(rc) & (rc > np.float32(0.0)) & (rw >= np.float32(0.0))
    out_w = np.full((h, w), np.nan, dtype=np.float32)
    out_c = np.zeros((h, w), dtype=np.float32)
    out_v = np.zeros((h, w), dtype=bool)
    if not np.any(m):
        return out_w, out_c, out_v

    patches = _build_tile_patches(tile_active_np, r_pool + OUTLINE_TILE_PX, h, w)
    total_crop = sum(
        (min(h, oy1 + r_pool) - max(0, oy0 - r_pool)) * (min(w, ox1 + r_pool) - max(0, ox0 - r_pool))
        for oy0, oy1, ox0, ox1 in patches
    )
    if total_crop >= int(0.70 * h * w) or not patches:
        patches = [(0, h, 0, w)]

    eps_f = np.float32(_NUM_EPS)
    for oy0, oy1, ox0, ox1 in patches:
        cy0, cy1 = max(0, oy0 - r_pool), min(h, oy1 + r_pool)
        cx0, cx1 = max(0, ox0 - r_pool), min(w, ox1 + r_pool)
        ms = m[cy0:cy1, cx0:cx1]
        if not np.any(ms):
            continue
        cs = np.where(ms, rc[cy0:cy1, cx0:cx1], np.float32(0.0)).astype(np.float32, copy=False)
        ws = np.where(ms, rw[cy0:cy1, cx0:cx1] * cs, np.float32(0.0)).astype(np.float32, copy=False)
        ks = ms.astype(np.float32)
        ry0, ry1 = oy0 - cy0, oy1 - cy0
        rx0, rx1 = ox0 - cx0, ox1 - cx0
        tri = np.stack([cs, ws, ks], axis=-1)
        filt = cv2.boxFilter(tri, cv2.CV_32F, (k, k), normalize=False, borderType=cv2.BORDER_CONSTANT)[ry0:ry1, rx0:rx1]
        sc, sw, sk = filt[..., 0], filt[..., 1], filt[..., 2]
        ok = (sk > np.float32(0.5)) & (sc > eps_f)
        if np.any(ok):
            ow_sub = out_w[oy0:oy1, ox0:ox1]
            oc_sub = out_c[oy0:oy1, ox0:ox1]
            ov_sub = out_v[oy0:oy1, ox0:ox1]
            ow_sub[ok] = (sw[ok] / sc[ok]).astype(np.float32)
            oc_sub[ok] = np.clip(sc[ok] / np.maximum(sk[ok], np.float32(1.0)), np.float32(0.0), np.float32(1.0))
            ov_sub[ok] = True
    return out_w, out_c, out_v


def _sample_bw_raw_edges_on_boundary(
    bw_res: BlurWidthResult,
    by_idx: torch.Tensor,
    bx_idx: torch.Tensor,
    ny: torch.Tensor,
    nx: torch.Tensor,
    inv_t: torch.Tensor,
    n_ut: int,
    device: torch.device,
    *,
    search_radius: int = 2,
    min_cos: float = EDGE_NORMAL_ALIGN_COS_MIN,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Point 7 total-blur readout across the outline from `BlurWidthResult.edges.raw_width_px`.

    Includes motion blur WITHOUT subtracting `motion_sigma_perp_px` and WITHOUT abstaining on
    `motion_swamped_mask`. Deterministic tile median + `_det_index_add`.
    """
    H4, W4 = int(bw_res.height), int(bw_res.width)
    n_bnd = int(by_idx.numel())
    ed = bw_res.edges
    rw_arr = getattr(ed, "raw_width_px", None)
    if rw_arr is None:
        return (
            torch.full((n_bnd,), float("nan"), dtype=torch.float32, device=device),
            torch.zeros(n_bnd, dtype=torch.float32, device=device),
            torch.zeros(n_bnd, dtype=torch.bool, device=device),
        )
    rc_arr = getattr(ed, "raw_confidence_px", None)
    if rc_arr is None:
        rc_arr = np.where(np.isfinite(rw_arr), np.maximum(ed.confidence, np.float32(FOCUS_MIN_CONFIDENCE)), np.float32(0.0))

    by_np = by_idx.detach().cpu().numpy().astype(np.float32, copy=False)
    bx_np = bx_idx.detach().cpu().numpy().astype(np.float32, copy=False)
    ny_np = ny.detach().cpu().numpy().astype(np.float32, copy=False)
    nx_np = nx.detach().cpu().numpy().astype(np.float32, copy=False)

    hit_v_np = np.zeros(n_bnd, dtype=bool)
    w_px_np = np.full(n_bnd, np.nan, dtype=np.float32)
    c_px_np = np.zeros(n_bnd, dtype=np.float32)

    k_offsets: Tuple[int, ...] = (0, 1, -1) if int(search_radius) <= 1 else (0, 1, -1, 2, -2)
    min_c_f = np.float32(min_cos)
    min_conf_f = np.float32(FOCUS_MIN_CONFIDENCE)
    for k_off in k_offsets:
        yk = np.clip(np.rint(by_np + np.float32(k_off) * ny_np).astype(np.intp), 0, H4 - 1)
        xk = np.clip(np.rint(bx_np + np.float32(k_off) * nx_np).astype(np.intp), 0, W4 - 1)
        cos_a = np.abs(ed.normal_x[yk, xk] * nx_np + ed.normal_y[yk, xk] * ny_np)
        aligned = cos_a >= min_c_f
        rw_k = rw_arr[yk, xk]
        rc_k = rc_arr[yk, xk]
        cand_ok = (~hit_v_np) & aligned & np.isfinite(rw_k) & (rw_k >= np.float32(0.0)) & np.isfinite(rc_k) & (rc_k >= min_conf_f)
        if np.any(cand_ok):
            w_px_np[cand_ok] = rw_k[cand_ok]
            c_px_np[cand_ok] = rc_k[cand_ok]
            hit_v_np |= cand_ok

    hit_v = torch.from_numpy(hit_v_np).to(device)
    w_px = torch.from_numpy(w_px_np).to(device)
    c_px = torch.from_numpy(c_px_np).to(device)

    t_cnt = _det_index_add(n_ut, inv_t, hit_v.float())
    t_c_sum = _det_index_add(n_ut, inv_t, torch.where(hit_v, c_px, torch.zeros_like(c_px)))
    t_ok = t_cnt >= float(EDGE_ORDER_MIN_SEGMENT_PX)
    t_w = torch.full((n_ut,), float("nan"), dtype=torch.float32, device=device)
    if bool(t_ok.any()):
        v_idx = torch.nonzero(hit_v, as_tuple=True)[0]
        v_tiles = inv_t[v_idx]
        v_widths = w_px[v_idx]
        ord_w = torch.argsort(v_widths, stable=True)
        vt_w = v_tiles[ord_w]
        vw_w = v_widths[ord_w]
        ord_t = torch.argsort(vt_w, stable=True)
        vt_s = vt_w[ord_t]
        vw_s = vw_w[ord_t]
        if vw_s.numel() > 0:
            t_ids = torch.arange(n_ut, device=device)
            starts = torch.searchsorted(vt_s, t_ids, right=False)
            ends = torch.searchsorted(vt_s, t_ids, right=True)
            cnt_i = (ends - starts).clamp(min=1)
            n_el = int(vw_s.numel())
            mid_lo = (starts + ((cnt_i - 1) // 2)).clamp(0, n_el - 1)
            mid_hi = (starts + (cnt_i // 2)).clamp(0, n_el - 1)
            t_med = 0.5 * (vw_s[mid_lo] + vw_s[mid_hi])
            t_w = torch.where(t_ok, t_med, t_w)
    t_c = torch.where(t_ok, (t_c_sum / t_cnt.clamp(min=1.0)).clamp(0.0, 1.0), torch.zeros_like(t_c_sum))
    return t_w[inv_t], t_c[inv_t], t_ok[inv_t]


def _sample_bw_raw_areas_directional_np(
    bw_res: BlurWidthResult,
    lbl_opt: Optional[torch.Tensor],
    num_pieces: int,
    y0: torch.Tensor,
    x0: torch.Tensor,
    ya_in: torch.Tensor,
    xa_in: torch.Tensor,
    yb_in: torch.Tensor,
    xb_in: torch.Tensor,
    ny: torch.Tensor,
    nx: torch.Tensor,
    side_a_lbl_opt: Optional[torch.Tensor],
    side_b_lbl_opt: Optional[torch.Tensor],
    active_tiles: torch.Tensor,
    device: torch.device,
    iso_maps: Optional[Tuple[Optional[np.ndarray], Optional[np.ndarray], int, int]] = None,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Point 7 directional side total-blur readout (INCLUDING motion blur, ZERO velocity dependence!).

    Measures each side's total blur perpendicular to the outline normal `(nx, ny)` directly from
    `BlurWidthResult.edges.raw_width_px` in orientation-matched bins (4-axis `0/45/90/135 deg`
    with orthogonal `H/V` fallback — never mixing perpendicular sharp edges into a smeared direction!).
    Works BOTH with `lbl_opt=None` (label-free) and with piece-isolated `lbl_opt`.
    """
    H4, W4 = int(bw_res.height), int(bw_res.width)
    n_b = int(y0.numel())
    ed = bw_res.edges
    rw_arr = getattr(ed, "raw_width_px", None)
    if rw_arr is None or n_b == 0:
        nan_t = torch.full((n_b,), float("nan"), dtype=torch.float32, device=device)
        z_f = torch.zeros(n_b, dtype=torch.float32, device=device)
        z_b = torch.zeros(n_b, dtype=torch.bool, device=device)
        return nan_t, z_f, z_b, nan_t.clone(), z_f.clone(), z_b.clone()

    rc_arr = getattr(ed, "raw_confidence_px", None)
    if rc_arr is None:
        rc_arr = np.where(np.isfinite(rw_arr), np.maximum(ed.confidence, np.float32(FOCUS_MIN_CONFIDENCE)), np.float32(0.0))

    rw = np.asarray(rw_arr, dtype=np.float32)
    rc = np.asarray(rc_arr, dtype=np.float32)
    enx = np.asarray(ed.normal_x, dtype=np.float32)
    eny = np.asarray(ed.normal_y, dtype=np.float32)

    at_np = active_tiles.detach().cpu().numpy().astype(bool, copy=False)
    th_t, tw_t = at_np.shape
    iy0 = np.clip(np.floor(y0.detach().cpu().numpy()).astype(np.intp), 0, H4 - 1)
    ix0 = np.clip(np.floor(x0.detach().cpu().numpy()).astype(np.intp), 0, W4 - 1)
    iya = np.clip(np.floor(ya_in.detach().cpu().numpy()).astype(np.intp), 0, H4 - 1)
    ixa = np.clip(np.floor(xa_in.detach().cpu().numpy()).astype(np.intp), 0, W4 - 1)
    iyb = np.clip(np.floor(yb_in.detach().cpu().numpy()).astype(np.intp), 0, H4 - 1)
    ixb = np.clip(np.floor(xb_in.detach().cpu().numpy()).astype(np.intp), 0, W4 - 1)
    nx_np = nx.detach().cpu().numpy().astype(np.float32, copy=False)
    ny_np = ny.detach().cpu().numpy().astype(np.float32, copy=False)

    # 4 orientation axes (0, 45, 90, 135 deg) with exact +-22.5 deg bin threshold cos(pi/8)
    s2 = float(math.sqrt(0.5))
    axes4 = ((1.0, 0.0), (s2, s2), (0.0, 1.0), (-s2, s2))
    cos_225 = np.float32(math.cos(math.pi / 8.0))
    dots4_pt = np.stack([np.abs(nx_np * ax + ny_np * ay) for ax, ay in axes4], axis=0)  # (4, n_b)
    pt_bin4 = np.argmax(dots4_pt, axis=0)
    pt_is_h = np.abs(nx_np) >= np.abs(ny_np)

    sig_a_np = np.full(n_b, np.nan, dtype=np.float32)
    conf_a_np = np.zeros(n_b, dtype=np.float32)
    val_a_np = np.zeros(n_b, dtype=bool)
    sig_b_np = np.full(n_b, np.nan, dtype=np.float32)
    conf_b_np = np.zeros(n_b, dtype=np.float32)
    val_b_np = np.zeros(n_b, dtype=bool)

    min_c_f = np.float32(FOCUS_MIN_CONFIDENCE)
    eps_f = np.float32(_NUM_EPS)
    ty0_p = np.minimum(iy0 // OUTLINE_TILE_PX, th_t - 1)
    tx0_p = np.minimum(ix0 // OUTLINE_TILE_PX, tw_t - 1)

    def _subset_tile_grid(sel_pts: np.ndarray) -> np.ndarray:
        tg = np.zeros((th_t, tw_t), dtype=bool)
        if np.any(sel_pts):
            tg[ty0_p[sel_pts], tx0_p[sel_pts]] = True
        return tg

    # Precompute valid raw-edge validity, weighted values, and orientation tags ONCE on the active bbox
    # (eliminates 8-12 redundant full-frame np.isfinite / dot-product / rw*rc passes across bins!)
    r_max_bb = max(16, int(bw_res.block_px)) + OUTLINE_TILE_PX + 8
    bb_y0 = max(0, int(min(iy0.min(), iya.min(), iyb.min())) - r_max_bb)
    bb_y1 = min(H4, int(max(iy0.max(), iya.max(), iyb.max())) + r_max_bb + 1)
    bb_x0 = max(0, int(min(ix0.min(), ixa.min(), ixb.min())) - r_max_bb)
    bb_x1 = min(W4, int(max(ix0.max(), ixa.max(), ixb.max())) + r_max_bb + 1)
    rw_bb = rw[bb_y0:bb_y1, bb_x0:bb_x1]
    rc_bb = rc[bb_y0:bb_y1, bb_x0:bb_x1]
    enx_bb = enx[bb_y0:bb_y1, bb_x0:bb_x1]
    eny_bb = eny[bb_y0:bb_y1, bb_x0:bb_x1]
    rok_bb = (
        np.isfinite(rw_bb)
        & (rw_bb >= np.float32(0.0))
        & np.isfinite(rc_bb)
        & (rc_bb >= min_c_f)
        & np.isfinite(enx_bb)
        & np.isfinite(eny_bb)
    )
    rc_v_bb = np.where(rok_bb, rc_bb, np.float32(0.0)).astype(np.float32, copy=False)
    rwc_v_bb = np.where(rok_bb, rw_bb * rc_v_bb, np.float32(0.0)).astype(np.float32, copy=False)
    # 4-axis membership bitmask per pixel (bits 0..3 for 0/45/90/135 deg, bit 4 for H |enx|>=|eny|, bit 5 for V)
    dir_bits_bb = np.zeros(rok_bb.shape, dtype=np.uint8)
    if np.any(rok_bb):
        ry_e, rx_e = np.nonzero(rok_bb)
        ex_e = enx_bb[ry_e, rx_e]
        ey_e = eny_bb[ry_e, rx_e]
        bits_e = np.zeros(ry_e.size, dtype=np.uint8)
        for bi_k, (ax_k, ay_k) in enumerate(axes4):
            bits_e |= (np.abs(ex_e * np.float32(ax_k) + ey_e * np.float32(ay_k)) >= cos_225).astype(np.uint8) << bi_k
        is_he = np.abs(ex_e) >= np.abs(ey_e)
        bits_e |= is_he.astype(np.uint8) << 4
        bits_e |= (~is_he).astype(np.uint8) << 5
        dir_bits_bb[ry_e, rx_e] = bits_e

    def _dir_mask_patch(
        rw_p: np.ndarray, rc_p: np.ndarray, enx_p: np.ndarray, eny_p: np.ndarray, mode_kind: int, bin_id: int
    ) -> np.ndarray:
        rok = (
            np.isfinite(rw_p)
            & (rw_p >= np.float32(0.0))
            & np.isfinite(rc_p)
            & (rc_p >= min_c_f)
            & np.isfinite(enx_p)
            & np.isfinite(eny_p)
        )
        if mode_kind == 4:
            ax, ay = axes4[bin_id]
            return rok & (np.abs(enx_p * np.float32(ax) + eny_p * np.float32(ay)) >= cos_225)
        if bin_id == 0:
            return rok & (np.abs(enx_p) >= np.abs(eny_p))
        return rok & (np.abs(eny_p) > np.abs(enx_p))

    def _query_dir_on_patches(
        r_p: int,
        sel_idx: np.ndarray,
        qy1_all: np.ndarray,
        qx1_all: np.ndarray,
        qy0_all: Optional[np.ndarray],
        qx0_all: Optional[np.ndarray],
        mode_kind: int,
        bin_id: int,
        base_mask: Optional[np.ndarray],
        lmax_g: Optional[np.ndarray] = None,
        lmin_g: Optional[np.ndarray] = None,
        g_cy0: int = 0,
        g_cx0: int = 0,
        target_lbl_all: Optional[np.ndarray] = None,
    ) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
        """O(1)-per-point exact integral-image directional pooling using precomputed orientation bits."""
        n_q = int(sel_idx.size)
        q_w = np.full(n_q, np.nan, dtype=np.float32)
        q_c = np.zeros(n_q, dtype=np.float32)
        q_v = np.zeros(n_q, dtype=bool)
        q_dirty = np.zeros(n_q, dtype=bool)
        if n_q == 0:
            return q_w, q_c, q_v, q_dirty

        bit_mask = np.uint8(1 << (bin_id if mode_kind == 4 else (4 + bin_id)))
        qy1 = qy1_all[sel_idx]
        qx1 = qx1_all[sel_idx]
        qy0 = qy0_all[sel_idx] if qy0_all is not None else None
        qx0 = qx0_all[sel_idx] if qx0_all is not None else None
        need_g = (lmax_g is not None) and (lmin_g is not None) and (target_lbl_all is not None) and (num_pieces > 1)
        tl_f = target_lbl_all[sel_idx].astype(np.float32, copy=False) if (need_g and target_lbl_all is not None) else None

        sub_at = np.zeros((th_t, tw_t), dtype=bool)
        sub_at[ty0_p[sel_idx], tx0_p[sel_idx]] = True
        patches = _build_tile_patches(sub_at, OUTLINE_TILE_PX, H4, W4)
        tot_crop = sum(
            (min(H4, oy1 + r_p) - max(0, oy0 - r_p)) * (min(W4, ox1 + r_p) - max(0, ox0 - r_p))
            for oy0, oy1, ox0, ox1 in patches
        )
        bb_area = max(1, (bb_y1 - bb_y0) * (bb_x1 - bb_x0))
        if tot_crop >= int(0.70 * bb_area) or not patches:
            patches = [(bb_y0, bb_y1, bb_x0, bb_x1)]
            tot_crop = bb_area

        # Sparse-query fast path (e.g. corner pixels or sparse fallback): avoid full-bbox integral image!
        win_area = (2 * r_p + 1) * (2 * r_p + 1)
        if n_q <= 640 and (n_q * win_area * 2 < tot_crop):
            for ki in range(n_q):
                coords = ((int(qy1[ki]), int(qx1[ki])), (int(qy0[ki]), int(qx0[ki]))) if (qy0 is not None and qx0 is not None) else ((int(qy1[ki]), int(qx1[ki])),)
                for cy_i, cx_i in coords:
                    yl, yh = max(bb_y0, cy_i - r_p), min(bb_y1, cy_i + r_p + 1)
                    xl, xh = max(bb_x0, cx_i - r_p), min(bb_x1, cx_i + r_p + 1)
                    by_l, by_h = yl - bb_y0, yh - bb_y0
                    bx_l, bx_h = xl - bb_x0, xh - bb_x0
                    ms_w = (dir_bits_bb[by_l:by_h, bx_l:bx_h] & bit_mask) != 0
                    if base_mask is not None:
                        ms_w = ms_w & base_mask[yl:yh, xl:xh]
                    cnt_w = int(np.count_nonzero(ms_w))
                    if cnt_w > 0:
                        sc_w = float(np.sum(rc_v_bb[by_l:by_h, bx_l:bx_h][ms_w], dtype=np.float64))
                        if sc_w > float(eps_f):
                            sw_w = float(np.sum(rwc_v_bb[by_l:by_h, bx_l:bx_h][ms_w], dtype=np.float64))
                            q_w[ki] = np.float32(sw_w / sc_w)
                            q_c[ki] = np.float32(min(max(sc_w / float(cnt_w), 0.0), 1.0))
                            q_v[ki] = True
                            if need_g and lmax_g is not None and lmin_g is not None and tl_f is not None:
                                gy_i = cy_i - g_cy0
                                gx_i = cx_i - g_cx0
                                if 0 <= gy_i < lmax_g.shape[0] and 0 <= gx_i < lmax_g.shape[1]:
                                    q_dirty[ki] = (lmax_g[gy_i, gx_i] != tl_f[ki]) or (lmin_g[gy_i, gx_i] != tl_f[ki])
                                else:
                                    q_dirty[ki] = True
                            break
            return q_w, q_c, q_v, q_dirty

        def _box_eval(
            ii_tri: np.ndarray,
            py: np.ndarray,
            px: np.ndarray,
            cy0: int,
            cx0: int,
            ph: int,
            pw: int,
        ) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
            y0l = np.clip(py - r_p - cy0, 0, ph)
            y1l = np.clip(py + r_p + 1 - cy0, 0, ph)
            x0l = np.clip(px - r_p - cx0, 0, pw)
            x1l = np.clip(px + r_p + 1 - cx0, 0, pw)
            s_tri = ii_tri[y1l, x1l] - ii_tri[y0l, x1l] - ii_tri[y1l, x0l] + ii_tri[y0l, x0l]
            return s_tri[:, 0], s_tri[:, 1], s_tri[:, 2]

        for oy0, oy1, ox0, ox1 in patches:
            if len(patches) == 1 and oy0 <= bb_y0 and oy1 >= bb_y1 and ox0 <= bb_x0 and ox1 >= bb_x1:
                loc_i = np.arange(n_q, dtype=np.intp)
            else:
                in_p = (qy1 >= oy0) & (qy1 < oy1) & (qx1 >= ox0) & (qx1 < ox1)
                if qy0 is not None and qx0 is not None:
                    in_p |= (qy0 >= oy0) & (qy0 < oy1) & (qx0 >= ox0) & (qx0 < ox1)
                if not np.any(in_p):
                    continue
                loc_i = np.nonzero(in_p)[0]

            cy0, cy1 = max(bb_y0, oy0 - r_p), min(bb_y1, oy1 + r_p)
            cx0, cx1 = max(bb_x0, ox0 - r_p), min(bb_x1, ox1 + r_p)
            ph, pw = cy1 - cy0, cx1 - cx0
            by_l, by_h = cy0 - bb_y0, cy1 - bb_y0
            bx_l, bx_h = cx0 - bb_x0, cx1 - bb_x0
            ms = (dir_bits_bb[by_l:by_h, bx_l:bx_h] & bit_mask) != 0
            if base_mask is not None:
                ms = ms & base_mask[cy0:cy1, cx0:cx1]
            if not np.any(ms):
                continue

            ms_f = ms.astype(np.float32)
            cs = rc_v_bb[by_l:by_h, bx_l:bx_h] * ms_f
            ws = rwc_v_bb[by_l:by_h, bx_l:bx_h] * ms_f
            ii_tri = cv2.integral(np.stack([cs, ws, ms_f], axis=-1), sdepth=cv2.CV_64F)

            # Primary query at stepped interior (qy1, qx1)
            sc1, sw1, sk1 = _box_eval(ii_tri, qy1[loc_i], qx1[loc_i], cy0, cx0, ph, pw)
            ok1 = (sk1 > 0.5) & (sc1 > float(eps_f))
            if np.any(ok1):
                li1 = loc_i[ok1]
                q_w[li1] = (sw1[ok1] / sc1[ok1]).astype(np.float32)
                q_c[li1] = np.clip(sc1[ok1] / np.maximum(sk1[ok1], 1.0), 0.0, 1.0).astype(np.float32)
                q_v[li1] = True
                if need_g and lmax_g is not None and lmin_g is not None and tl_f is not None:
                    gy1 = qy1[li1] - g_cy0
                    gx1 = qx1[li1] - g_cx0
                    in_g = (gy1 >= 0) & (gy1 < lmax_g.shape[0]) & (gx1 >= 0) & (gx1 < lmax_g.shape[1])
                    d1 = np.ones(li1.size, dtype=bool)
                    if np.any(in_g):
                        d1[in_g] = (lmax_g[gy1[in_g], gx1[in_g]] != tl_f[li1[in_g]]) | (lmin_g[gy1[in_g], gx1[in_g]] != tl_f[li1[in_g]])
                    q_dirty[li1] = d1

            # Fallback query at boundary locus (qy0, qx0) for points that missed primary
            if qy0 is not None and qx0 is not None:
                miss1 = ~ok1
                if np.any(miss1):
                    lim = loc_i[miss1]
                    sc0, sw0, sk0 = _box_eval(ii_tri, qy0[lim], qx0[lim], cy0, cx0, ph, pw)
                    ok0 = (sk0 > 0.5) & (sc0 > float(eps_f))
                    if np.any(ok0):
                        li0 = lim[ok0]
                        q_w[li0] = (sw0[ok0] / sc0[ok0]).astype(np.float32)
                        q_c[li0] = np.clip(sc0[ok0] / np.maximum(sk0[ok0], 1.0), 0.0, 1.0).astype(np.float32)
                        q_v[li0] = True
                        if need_g and lmax_g is not None and lmin_g is not None and tl_f is not None:
                            gy0 = qy0[li0] - g_cy0
                            gx0 = qx0[li0] - g_cx0
                            in_g0 = (gy0 >= 0) & (gy0 < lmax_g.shape[0]) & (gx0 >= 0) & (gx0 < lmax_g.shape[1])
                            d0 = np.ones(li0.size, dtype=bool)
                            if np.any(in_g0):
                                d0[in_g0] = (lmax_g[gy0[in_g0], gx0[in_g0]] != tl_f[li0[in_g0]]) | (lmin_g[gy0[in_g0], gx0[in_g0]] != tl_f[li0[in_g0]])
                            q_dirty[li0] = d0
        return q_w, q_c, q_v, q_dirty

    if lbl_opt is None:
        r_lf = max(8, int(bw_res.block_px) // 2)
        for bi in range(4):
            sel = pt_bin4 == bi
            if not np.any(sel):
                continue
            s_idx = np.nonzero(sel)[0]
            wa, ca, va, _ = _query_dir_on_patches(r_lf, s_idx, iya, ixa, None, None, 4, bi, None)
            wb, cb, vb, _ = _query_dir_on_patches(r_lf, s_idx, iyb, ixb, None, None, 4, bi, None)
            if np.any(va):
                ga = s_idx[va]
                sig_a_np[ga], conf_a_np[ga], val_a_np[ga] = wa[va], ca[va], True
            if np.any(vb):
                gb = s_idx[vb]
                sig_b_np[gb], conf_b_np[gb], val_b_np[gb] = wb[vb], cb[vb], True
        for bi2, cond_p in ((0, pt_is_h), (1, ~pt_is_h)):
            need_a = cond_p & (~val_a_np)
            need_b = cond_p & (~val_b_np)
            if np.any(need_a):
                sa_i = np.nonzero(need_a)[0]
                wa, ca, va, _ = _query_dir_on_patches(r_lf, sa_i, iya, ixa, None, None, 2, bi2, None)
                if np.any(va):
                    ga = sa_i[va]
                    sig_a_np[ga], conf_a_np[ga], val_a_np[ga] = wa[va], ca[va], True
            if np.any(need_b):
                sb_i = np.nonzero(need_b)[0]
                wb, cb, vb, _ = _query_dir_on_patches(r_lf, sb_i, iyb, ixb, None, None, 2, bi2, None)
                if np.any(vb):
                    gb = sb_i[vb]
                    sig_b_np[gb], conf_b_np[gb], val_b_np[gb] = wb[vb], cb[vb], True
    else:
        lbl_np = lbl_opt.detach().cpu().numpy().astype(np.int32, copy=False)
        assert side_a_lbl_opt is not None and side_b_lbl_opt is not None
        sa_np = side_a_lbl_opt.detach().cpu().numpy().astype(np.int32, copy=False)
        sb_np = side_b_lbl_opt.detach().cpu().numpy().astype(np.int32, copy=False)
        b_is_bg = sb_np == 0
        r_pool = max(16, int(bw_res.block_px))
        excl_r = 3
        ke = 2 * excl_r + 1
        kh, kv = np.ones((1, ke), dtype=np.uint8), np.ones((ke, 1), dtype=np.uint8)
        er_patches = _build_tile_patches(at_np, r_pool + OUTLINE_TILE_PX + excl_r, H4, W4)
        tot_er = sum(
            (min(H4, oy1 + excl_r) - max(0, oy0 - excl_r)) * (min(W4, ox1 + excl_r) - max(0, ox0 - excl_r))
            for oy0, oy1, ox0, ox1 in er_patches
        )
        if tot_er >= int(0.70 * H4 * W4) or not er_patches:
            er_patches = [(bb_y0, bb_y1, bb_x0, bb_x1)]
        m_a_base = np.zeros((H4, W4), dtype=bool)
        m_b_base = np.zeros((H4, W4), dtype=bool)
        er_cnt_a = np.zeros(num_pieces + 1, dtype=np.int64)
        has_b_er_raw = False
        mdt_r = _morph_dtype_for(num_pieces)
        for oy0, oy1, ox0, ox1 in er_patches:
            cy0, cy1 = max(0, oy0 - excl_r), min(H4, oy1 + excl_r)
            cx0, cx1 = max(0, ox0 - excl_r), min(W4, ox1 + excl_r)
            sub_i = lbl_np[cy0:cy1, cx0:cx1]
            sub_m = sub_i.astype(mdt_r, copy=False)
            bmax = cv2.dilate(cv2.dilate(sub_m, kh, borderType=cv2.BORDER_REPLICATE), kv, borderType=cv2.BORDER_REPLICATE)
            bmin = cv2.erode(cv2.erode(sub_m, kh, borderType=cv2.BORDER_REPLICATE), kv, borderType=cv2.BORDER_REPLICATE)
            ry0, ry1 = oy0 - cy0, oy1 - cy0
            rx0, rx1 = ox0 - cx0, ox1 - cx0
            sl = sub_i[ry0:ry1, rx0:rx1]
            inter_s = (bmax[ry0:ry1, rx0:rx1] == sl) & (bmin[ry0:ry1, rx0:rx1] == sl)
            ma_s = inter_s & (sl > 0)
            mb_s = inter_s & (sl == 0)
            m_a_base[oy0:oy1, ox0:ox1] = ma_s
            m_b_base[oy0:oy1, ox0:ox1] = mb_s
            if oy0 >= bb_y0 and oy1 <= bb_y1 and ox0 >= bb_x0 and ox1 <= bb_x1:
                rok_o = dir_bits_bb[oy0 - bb_y0 : oy1 - bb_y0, ox0 - bb_x0 : ox1 - bb_x0] != 0
            else:
                rw_o = rw[oy0:oy1, ox0:ox1]
                rc_o = rc[oy0:oy1, ox0:ox1]
                rok_o = np.isfinite(rw_o) & (rw_o >= np.float32(0.0)) & np.isfinite(rc_o) & (rc_o >= min_c_f)
            if np.any(ma_s & rok_o):
                er_cnt_a += np.bincount(sl[ma_s & rok_o], minlength=num_pieces + 1)
            if (not has_b_er_raw) and np.any(mb_s & rok_o):
                has_b_er_raw = True

        zero_er_pids = er_cnt_a == 0
        zero_er_pids[0] = False
        if np.any(zero_er_pids) or (not has_b_er_raw):
            for oy0, oy1, ox0, ox1 in er_patches:
                sl = lbl_np[oy0:oy1, ox0:ox1]
                if np.any(zero_er_pids):
                    m_a_base[oy0:oy1, ox0:ox1] |= (sl > 0) & zero_er_pids[np.maximum(sl, 0)]
                if not has_b_er_raw:
                    m_b_base[oy0:oy1, ox0:ox1] |= sl == 0

        def _refine_dirty_piece(
            d_idx: np.ndarray,
            iy_s: np.ndarray,
            ix_s: np.ndarray,
            target_lbl: np.ndarray,
            mode_kind: int,
            bin_id: int,
            sig_arr: np.ndarray,
            conf_arr: np.ndarray,
            val_arr: np.ndarray,
        ) -> None:
            for kf in range(d_idx.size):
                mi = int(d_idx[kf])
                tl_i = int(target_lbl[mi])
                found_l = False
                for cy_i, cx_i in ((int(iy_s[mi]), int(ix_s[mi])), (int(iy0[mi]), int(ix0[mi]))):
                    yl, yh = max(0, cy_i - r_pool), min(H4, cy_i + r_pool + 1)
                    xl, xh = max(0, cx_i - r_pool), min(W4, cx_i + r_pool + 1)
                    sl_w = lbl_np[yl:yh, xl:xh]
                    sm_l = (
                        m_a_base[yl:yh, xl:xh]
                        & (sl_w == tl_i)
                        & _dir_mask_patch(
                            rw[yl:yh, xl:xh], rc[yl:yh, xl:xh], enx[yl:yh, xl:xh], eny[yl:yh, xl:xh], mode_kind, bin_id
                        )
                    )
                    cnt_l = int(np.count_nonzero(sm_l))
                    if cnt_l > 0:
                        wc_l = rw[yl:yh, xl:xh][sm_l]
                        cc_l = rc[yl:yh, xl:xh][sm_l]
                        sc_l = float(np.sum(cc_l, dtype=np.float64))
                        sw_l = float(np.sum(wc_l.astype(np.float64) * cc_l.astype(np.float64), dtype=np.float64))
                        if sc_l > _NUM_EPS:
                            sig_arr[mi] = np.float32(sw_l / sc_l)
                            conf_arr[mi] = np.float32(min(max(sc_l / float(cnt_l), 0.0), 1.0))
                            val_arr[mi] = True
                            found_l = True
                            break
                if not found_l:
                    val_arr[mi] = False
                    sig_arr[mi] = np.nan
                    conf_arr[mi] = 0.0

        if iso_maps is not None:
            lmax_g, lmin_g, g_cy0, g_cx0 = iso_maps
        else:
            lmax_g, lmin_g, g_cy0, g_cx0 = _compute_piece_isolation_maps(
                lbl_np, num_pieces, r_pool, int(min(iy0.min(), iya.min())), int(max(iy0.max(), iya.max())),
                int(min(ix0.min(), ixa.min())), int(max(ix0.max(), ixa.max())),
            )

        def _apply_dir_pass(mode_kind: int, bin_id: int, need_a: np.ndarray, need_b: np.ndarray) -> None:
            if not (np.any(need_a) or np.any(need_b)):
                return
            need_bp = need_b & (~b_is_bg)
            need_bg = need_b & b_is_bg

            if np.any(need_a):
                sa_i = np.nonzero(need_a)[0]
                wa, ca, va, da = _query_dir_on_patches(
                    r_pool, sa_i, iya, ixa, iy0, ix0, mode_kind, bin_id, m_a_base,
                    lmax_g=lmax_g, lmin_g=lmin_g, g_cy0=g_cy0, g_cx0=g_cx0, target_lbl_all=sa_np,
                )
                if np.any(va):
                    ga = sa_i[va]
                    sig_a_np[ga], conf_a_np[ga], val_a_np[ga] = wa[va], ca[va], True
                    if np.any(da & va):
                        _refine_dirty_piece(sa_i[da & va], iya, ixa, sa_np, mode_kind, bin_id, sig_a_np, conf_a_np, val_a_np)

            if np.any(need_bg):
                sbg_i = np.nonzero(need_bg)[0]
                wb, cb, vb, _ = _query_dir_on_patches(
                    r_pool, sbg_i, iyb, ixb, iy0, ix0, mode_kind, bin_id, m_b_base,
                )
                if np.any(vb):
                    gb = sbg_i[vb]
                    sig_b_np[gb], conf_b_np[gb], val_b_np[gb] = wb[vb], cb[vb], True

            if np.any(need_bp):
                sbp_i = np.nonzero(need_bp)[0]
                wbp, cbp, vbp, dbp = _query_dir_on_patches(
                    r_pool, sbp_i, iyb, ixb, iy0, ix0, mode_kind, bin_id, m_a_base,
                    lmax_g=lmax_g, lmin_g=lmin_g, g_cy0=g_cy0, g_cx0=g_cx0, target_lbl_all=sb_np,
                )
                if np.any(vbp):
                    gbp = sbp_i[vbp]
                    sig_b_np[gbp], conf_b_np[gbp], val_b_np[gbp] = wbp[vbp], cbp[vbp], True
                    if np.any(dbp & vbp):
                        _refine_dirty_piece(sbp_i[dbp & vbp], iyb, ixb, sb_np, mode_kind, bin_id, sig_b_np, conf_b_np, val_b_np)

        for bi in range(4):
            sel = pt_bin4 == bi
            _apply_dir_pass(4, bi, sel & (~val_a_np), sel & (~val_b_np))
        for bi2, cond_p in ((0, pt_is_h), (1, ~pt_is_h)):
            _apply_dir_pass(2, bi2, cond_p & (~val_a_np), cond_p & (~val_b_np))

    return (
        torch.from_numpy(sig_a_np).to(device),
        torch.from_numpy(conf_a_np).to(device),
        torch.from_numpy(val_a_np).to(device),
        torch.from_numpy(sig_b_np).to(device),
        torch.from_numpy(conf_b_np).to(device),
        torch.from_numpy(val_b_np).to(device),
    )


def _compute_opposite_stretch_stats(
    by_np: np.ndarray,
    bx_np: np.ndarray,
    p_idx_np: np.ndarray,
    vote_np: np.ndarray,
    K: int,
    tile_size: int = OUTLINE_TILE_PX,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Point 6 bimodal split-candidate detector (report ONLY, split nothing).

    Computes the longest 8-connected same-sign outline-tile stretch (in voted outline px) for
    `+1` and `-1` per piece in O(N_voted_tiles) time. Flags `has_opposite_stretches` iff BOTH
    opposite stretches span at least `2 * tile_size` (32 px = 2 full outline tiles) AND the
    minority sign accounts for >= `EDGE_ORDER_AMBIGUITY_MARGIN` (0.20) of the piece's voted px.
    """
    longest_pos = np.zeros(K, dtype=np.int64)
    longest_neg = np.zeros(K, dtype=np.int64)
    has_opp = np.zeros(K, dtype=bool)
    if K <= 0 or vote_np.size == 0:
        return longest_pos, longest_neg, has_opp

    ts = max(1, int(tile_size))
    min_stretch_px = 2 * ts
    pos_tot = np.zeros(K, dtype=np.int64)
    neg_tot = np.zeros(K, dtype=np.int64)

    for sign_val, out_arr, tot_arr in ((1, longest_pos, pos_tot), (-1, longest_neg, neg_tot)):
        sel = (vote_np == sign_val) & (p_idx_np >= 0) & (p_idx_np < K)
        if not np.any(sel):
            continue
        sp = p_idx_np[sel].astype(np.int64, copy=False)
        sty = (by_np[sel] // ts).astype(np.int64, copy=False)
        stx = (bx_np[sel] // ts).astype(np.int64, copy=False)
        tot_arr += np.bincount(sp, minlength=K)
        max_ty = int(sty.max()) + 1
        max_tx = int(stx.max()) + 1
        stride_p = max_ty * max_tx
        flat_k = sp * stride_p + sty * max_tx + stx
        uk, uc = np.unique(flat_k, return_counts=True)
        u_p = (uk // stride_p).tolist()
        u_rem = uk % stride_p
        u_ty = (u_rem // max_tx).tolist()
        u_tx = (u_rem % max_tx).tolist()
        per_piece_tiles: Dict[int, Dict[Tuple[int, int], int]] = {}
        for pi_v, ty_v, tx_v, cnt_v in zip(u_p, u_ty, u_tx, uc.tolist()):
            d_p = per_piece_tiles.get(pi_v)
            if d_p is None:
                d_p = {}
                per_piece_tiles[pi_v] = d_p
            d_p[(ty_v, tx_v)] = cnt_v
        # Exact 8-connected BFS on the sparse tile graph of each piece
        for pi_v, tmap in per_piece_tiles.items():
            visited = set()
            best = 0
            for node in tmap:
                if node in visited:
                    continue
                stack = [node]
                visited.add(node)
                acc = 0
                while stack:
                    cy, cx = stack.pop()
                    acc += tmap[(cy, cx)]
                    for dy in (-1, 0, 1):
                        for dx in (-1, 0, 1):
                            if dy == 0 and dx == 0:
                                continue
                            nb = (cy + dy, cx + dx)
                            if nb in tmap and nb not in visited:
                                visited.add(nb)
                                stack.append(nb)
                if acc > best:
                    best = acc
            out_arr[pi_v] = best

    tot_v = pos_tot + neg_tot
    min_share = np.where(tot_v > 0, np.minimum(pos_tot, neg_tot) / np.maximum(tot_v, 1), 0.0)
    has_opp = (longest_pos >= min_stretch_px) & (longest_neg >= min_stretch_px) & (min_share >= EDGE_ORDER_AMBIGUITY_MARGIN)
    return longest_pos, longest_neg, has_opp


def _bilinear_label_majority_sides(
    lbl: torch.Tensor,
    sx_l: torch.Tensor,
    sy_l: torch.Tensor,
    target_a: torch.Tensor,
    sx_r: torch.Tensor,
    sy_r: torch.Tensor,
    target_b: torch.Tensor,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """L2-cache-chunked exact 4-corner bilinear label majority strictly on left-A and right-B halves.

    Bit-identical to `(ma_strip[:,:,:rn_eff-1].mean(dim=2) > 0.5, mb_strip[:,:,rn_eff+2:].mean(dim=2) > 0.5)`
    while cutting elements by 56% and avoiding ~240 MB full-strip intermediate allocations.
    """
    H4, W4 = lbl.shape
    n_b, Nt, _ = sx_l.shape
    dev = lbl.device
    left_ok = torch.empty((n_b, Nt), dtype=torch.bool, device=dev)
    right_ok = torch.empty((n_b, Nt), dtype=torch.bool, device=dev)
    chunk = 2048

    def _side_chunk(sx_c: torch.Tensor, sy_c: torch.Tensor, t_c: torch.Tensor) -> torch.Tensor:
        px = (sx_c - 0.5).clamp(0.0, float(W4 - 1))
        py = (sy_c - 0.5).clamp(0.0, float(H4 - 1))
        x0 = torch.floor(px).long()
        y0 = torch.floor(py).long()
        x1 = (x0 + 1).clamp(max=W4 - 1)
        y1 = (y0 + 1).clamp(max=H4 - 1)
        fx = px - x0.float()
        fy = py - y0.float()
        t3 = t_c[:, None, None]
        m = (
            ((1.0 - fx) * (1.0 - fy)) * (lbl[y0, x0] == t3).float()
            + (fx * (1.0 - fy)) * (lbl[y0, x1] == t3).float()
            + ((1.0 - fx) * fy) * (lbl[y1, x0] == t3).float()
            + (fx * fy) * (lbl[y1, x1] == t3).float()
        )
        return m.mean(dim=2) > 0.5

    for c0 in range(0, n_b, chunk):
        c1 = min(n_b, c0 + chunk)
        left_ok[c0:c1] = _side_chunk(sx_l[c0:c1], sy_l[c0:c1], target_a[c0:c1])
        right_ok[c0:c1] = _side_chunk(sx_r[c0:c1], sy_r[c0:c1], target_b[c0:c1])
    return left_ok, right_ok


def _sample_strips_tile_local(
    Y_safe: torch.Tensor,
    y_finite: torch.Tensor,
    by_b: torch.Tensor,
    bx_b: torch.Tensor,
    sx: torch.Tensor,
    sy: torch.Tensor,
    tx_b_v: torch.Tensor,
    ty_b_v: torch.Tensor,
    rn_eff: int,
    rt: int,
    use_coarse_tex_env: bool,
    s_env: float,
    device: torch.device,
    *,
    fg_mask_hw: Optional[torch.Tensor] = None,
    precomp_fine: Optional[Tuple[torch.Tensor, int, int, int, int, bool, bool]] = None,
) -> Tuple[
    torch.Tensor,
    torch.Tensor,
    Optional[torch.Tensor],
    Optional[torch.Tensor],
    Optional[torch.Tensor],
    Optional[torch.Tensor],
    Optional[torch.Tensor],
    float,
    float,
    float,
    float,
    float,
    float,
    float,
    float,
    float,
    float,
]:
    """Compute fine/coarse texture derivative planes & bilinear strip sampling strictly on active tile patches.

    Eliminates 133-365 MB full-4K `stack_in` allocations and full-4K convolutions while staying
    bit-identical to full-frame evaluation on every strip sample! Optionally fuses `fg_mask_hw`
    into the same `grid_sample` pass so isolated pieces skip separate label gathers.
    """
    H4, W4 = Y_safe.shape
    n_b, Nt, Nn = sx.shape
    has_fg = fg_mask_hw is not None
    if use_coarse_tex_env:
        g0_e = _gaussian_1d(s_env, device)
        g1_e = _gaussian_deriv1_1d(s_env, device)
        g2_e = _gaussian_deriv2_1d(s_env, device)
        r_env = int(g0_e.numel() // 2)
        g0_n2 = float(torch.dot(g0_e, g0_e).item())
        g1_n2 = float(torch.dot(g1_e, g1_e).item())
        g2_n2 = float(torch.dot(g2_e, g2_e).item())
        c20_e = float(torch.dot(g2_e, g0_e).item()) ** 2
        n_g1_e = g1_n2 * g0_n2
        n_h2_e = g2_n2 * g0_n2
        n_h11_e = g1_n2 * g1_n2
        grad_noise_gain = 2.0 * n_g1_e
        hess_noise_gain = 2.0 * (n_h2_e + n_h11_e)
        grad_var_gain = 4.0 * n_g1_e * n_g1_e
        hess_var_gain = 4.0 * n_h2_e * n_h2_e + 4.0 * c20_e * c20_e + 8.0 * n_h11_e * n_h11_e
        tex_spatial_var = s_env * s_env
        tan_grad_noise_gain = n_g1_e
        tan_hess_noise_gain = n_h2_e
        tan_grad_var_gain = 2.0 * n_g1_e * n_g1_e
        tan_hess_var_gain = 2.0 * n_h2_e * n_h2_e
        tan_spatial_var = s_env * s_env
        halo_pad = int(math.ceil(math.hypot(float(rn_eff), float(rt)))) + r_env + 3
    else:
        r_env = 1
        grad_noise_gain = QUADRATURE_TEX_NOISE_VAR
        hess_noise_gain = 0.0
        grad_var_gain = QUADRATURE_TEX_ENERGY_VAR_GAIN
        hess_var_gain = 0.0
        tex_spatial_var = QUADRATURE_TEX_SPATIAL_VAR
        tan_grad_noise_gain = 0.5
        tan_hess_noise_gain = 6.0
        tan_grad_var_gain = 0.5
        tan_hess_var_gain = 72.0
        tan_spatial_var = 0.0
        halo_pad = int(math.ceil(math.hypot(float(rn_eff), float(rt)))) + 3

        # Fast path: precomputed single-pass fine stack (reused across all rn_eff buckets, zero copy!)
        if precomp_fine is not None:
            stack_pf, cy0, cy1, cx0, cx1, pf_has_fin, pf_has_fg = precomp_fine
            ch_p = cy1 - cy0
            cw_p = cx1 - cx0
            gx_loc = (sx - float(cx0)) * (2.0 / float(cw_p)) - 1.0
            gy_loc = (sy - float(cy0)) * (2.0 / float(ch_p)) - 1.0
            sg_p = torch.stack([gx_loc, gy_loc], dim=-1).view(1, n_b * Nt, Nn, 2)
            n_ch_pf = int(stack_pf.shape[1])
            samp = Fn.grid_sample(stack_pf, sg_p, mode="bilinear", padding_mode="border", align_corners=False)[0].view(n_ch_pf, n_b, Nt, Nn)
            y_strip = samp[0]
            g2_strip = samp[1]
            c_idx = 2
            fin_strip = samp[c_idx] if pf_has_fin else None
            if pf_has_fin:
                c_idx += 1
            fg_strip = samp[c_idx] if pf_has_fg else None
            return (
                y_strip, g2_strip, None, fin_strip, None, None, fg_strip,
                grad_noise_gain, hess_noise_gain, grad_var_gain, hess_var_gain, tex_spatial_var,
                tan_grad_noise_gain, tan_hess_noise_gain, tan_grad_var_gain, tan_hess_var_gain, tan_spatial_var,
            )

    # Partition boundary points by 128x128 super-blocks so each patch holds only <=160x160 pixels (< 8 MB)!
    block_px = 128
    bw_n = (W4 + block_px - 1) // block_px
    blk_y = torch.div(by_b, block_px, rounding_mode="floor")
    blk_x = torch.div(bx_b, block_px, rounding_mode="floor")
    blk_id = blk_y * bw_n + blk_x
    uniq_blk, inv_blk = torch.unique(blk_id, return_inverse=True)

    ub_list = uniq_blk.detach().cpu().tolist()
    patch_specs: List[Tuple[int, int, int, int, int]] = []
    tot_crop = 0
    for bi_loc, bid_val in enumerate(ub_list):
        sby, sbx = divmod(int(bid_val), bw_n)
        oy0, oy1 = sby * block_px, min(H4, (sby + 1) * block_px)
        ox0, ox1 = sbx * block_px, min(W4, (sbx + 1) * block_px)
        cy0, cy1 = max(0, oy0 - halo_pad), min(H4, oy1 + halo_pad)
        cx0, cx1 = max(0, ox0 - halo_pad), min(W4, ox1 + halo_pad)
        tot_crop += (cy1 - cy0) * (cx1 - cx0)
        patch_specs.append((bi_loc, cy0, cy1, cx0, cx1))

    use_full = (len(patch_specs) == 1 and tot_crop >= int(0.70 * H4 * W4)) or (tot_crop >= int(0.75 * H4 * W4))
    all_fin_global = bool(y_finite.all().item())

    y_strip_out: Optional[torch.Tensor] = None if use_full else torch.empty((n_b, Nt, Nn), dtype=torch.float32, device=device)
    g2_strip_out: Optional[torch.Tensor] = None if use_full else torch.empty((n_b, Nt, Nn), dtype=torch.float32, device=device)
    h2_strip: Optional[torch.Tensor] = (None if use_full else torch.empty((n_b, Nt, Nn), dtype=torch.float32, device=device)) if use_coarse_tex_env else None
    fin_strip: Optional[torch.Tensor] = None if all_fin_global else (None if use_full else torch.empty((n_b, Nt, Nn), dtype=torch.float32, device=device))
    gt2_strip: Optional[torch.Tensor] = (None if use_full else torch.zeros((n_b, Nt, Nn), dtype=torch.float32, device=device)) if use_coarse_tex_env else None
    htt2_strip: Optional[torch.Tensor] = (None if use_full else torch.zeros((n_b, Nt, Nn), dtype=torch.float32, device=device)) if use_coarse_tex_env else None
    fg_strip: Optional[torch.Tensor] = (None if use_full else torch.empty((n_b, Nt, Nn), dtype=torch.float32, device=device)) if has_fg else None

    def _run_crop(sel_idx: Optional[torch.Tensor], cy0: int, cy1: int, cx0: int, cx1: int) -> None:
        nonlocal y_strip_out, g2_strip_out, h2_strip, fin_strip, gt2_strip, htt2_strip, fg_strip
        sub_y = Y_safe[cy0:cy1, cx0:cx1]
        sub_fin = y_finite[cy0:cy1, cx0:cx1]
        ch_p, cw_p = sub_y.shape
        if use_coarse_tex_env:
            y_ok_p = torch.ones_like(sub_y) if all_fin_global else _erode_chebyshev(sub_fin, r_env).float()
            y4d_p = sub_y[None, None]
            gx_p = _conv_sep_2d(y4d_p, g1_e, g0_e)[0, 0]
            gy_p = _conv_sep_2d(y4d_p, g0_e, g1_e)[0, 0]
            hxx_p = _conv_sep_2d(y4d_p, g2_e, g0_e)[0, 0]
            hyy_p = _conv_sep_2d(y4d_p, g0_e, g2_e)[0, 0]
            hxy_p = _conv_sep_2d(y4d_p, g1_e, g1_e)[0, 0]
            grad2_p = gx_p * gx_p + gy_p * gy_p
            hess2_p = hxx_p * hxx_p + 2.0 * hxy_p * hxy_p + hyy_p * hyy_p
            ch_list = [sub_y, grad2_p, hess2_p, y_ok_p, gx_p, gy_p, hxx_p, hxy_p, hyy_p]
            if fg_mask_hw is not None:
                ch_list.append(fg_mask_hw[cy0:cy1, cx0:cx1])
            stack_p = torch.stack(ch_list, dim=0)[None]
            n_ch_loc = len(ch_list)
        else:
            yp_x = Fn.pad(sub_y[None, None], (1, 1, 0, 0), mode="replicate")[0, 0]
            yp_y = Fn.pad(sub_y[None, None], (0, 0, 1, 1), mode="replicate")[0, 0]
            gx_c = 0.5 * (yp_x[:, 2:] - yp_x[:, :-2])
            gy_c = 0.5 * (yp_y[2:, :] - yp_y[:-2, :])
            lap_p = 0.25 * (yp_x[:, :-2] + yp_x[:, 2:] + yp_y[:-2, :] + yp_y[2:, :]) - sub_y
            grad2_p = gx_c * gx_c + gy_c * gy_c + QUADRATURE_LAP_WEIGHT * lap_p * lap_p
            ch_list = [sub_y, grad2_p]
            if not all_fin_global:
                ch_list.append((Fn.max_pool2d((~sub_fin)[None, None].float(), 3, 1, 1)[0, 0] < 0.5).float())
            if fg_mask_hw is not None:
                ch_list.append(fg_mask_hw[cy0:cy1, cx0:cx1])
            stack_p = torch.stack(ch_list, dim=0)[None]
            n_ch_loc = len(ch_list)

        if sel_idx is None:
            sx_p, sy_p = sx, sy
            m_p = n_b
        else:
            sx_p, sy_p = sx[sel_idx], sy[sel_idx]
            m_p = int(sel_idx.numel())

        gx_loc = (sx_p - float(cx0)) * (2.0 / float(cw_p)) - 1.0
        gy_loc = (sy_p - float(cy0)) * (2.0 / float(ch_p)) - 1.0
        sg_p = torch.stack([gx_loc, gy_loc], dim=-1).view(1, m_p * Nt, Nn, 2)
        samp = Fn.grid_sample(stack_p, sg_p, mode="bilinear", padding_mode="border", align_corners=False)[0].view(n_ch_loc, m_p, Nt, Nn)

        if sel_idx is None:
            y_strip_out = samp[0]
            g2_strip_out = samp[1]
            if use_coarse_tex_env:
                h2_strip = samp[2]
                if not all_fin_global:
                    fin_strip = samp[3]
                tx_3 = tx_b_v[:, None, None]
                ty_3 = ty_b_v[:, None, None]
                gt_s = samp[4] * tx_3 + samp[5] * ty_3
                htt_s = samp[6] * (tx_3 * tx_3) + 2.0 * samp[7] * (tx_3 * ty_3) + samp[8] * (ty_3 * ty_3)
                gt2_strip = gt_s * gt_s
                htt2_strip = htt_s * htt_s
                if has_fg:
                    fg_strip = samp[9]
            else:
                ci = 2
                if not all_fin_global:
                    fin_strip = samp[ci]
                    ci += 1
                if has_fg:
                    fg_strip = samp[ci]
        else:
            assert y_strip_out is not None and g2_strip_out is not None
            y_strip_out[sel_idx] = samp[0]
            g2_strip_out[sel_idx] = samp[1]
            if use_coarse_tex_env:
                assert h2_strip is not None and gt2_strip is not None and htt2_strip is not None
                h2_strip[sel_idx] = samp[2]
                if fin_strip is not None:
                    fin_strip[sel_idx] = samp[3]
                tx_3 = tx_b_v[sel_idx][:, None, None]
                ty_3 = ty_b_v[sel_idx][:, None, None]
                gt_s = samp[4] * tx_3 + samp[5] * ty_3
                htt_s = samp[6] * (tx_3 * tx_3) + 2.0 * samp[7] * (tx_3 * ty_3) + samp[8] * (ty_3 * ty_3)
                gt2_strip[sel_idx] = gt_s * gt_s
                htt2_strip[sel_idx] = htt_s * htt_s
                if fg_strip is not None:
                    fg_strip[sel_idx] = samp[9]
            else:
                ci = 2
                if fin_strip is not None:
                    fin_strip[sel_idx] = samp[ci]
                    ci += 1
                if fg_strip is not None:
                    fg_strip[sel_idx] = samp[ci]

    if use_full:
        _run_crop(None, 0, H4, 0, W4)
    else:
        for bi_loc, cy0, cy1, cx0, cx1 in patch_specs:
            sel_i = torch.nonzero(inv_blk == bi_loc, as_tuple=True)[0]
            if sel_i.numel() > 0:
                _run_crop(sel_i, cy0, cy1, cx0, cx1)

    assert y_strip_out is not None and g2_strip_out is not None
    return (
        y_strip_out,
        g2_strip_out,
        h2_strip,
        fin_strip,
        gt2_strip,
        htt2_strip,
        fg_strip,
        grad_noise_gain,
        hess_noise_gain,
        grad_var_gain,
        hess_var_gain,
        tex_spatial_var,
        tan_grad_noise_gain,
        tan_hess_noise_gain,
        tan_grad_var_gain,
        tan_hess_var_gain,
        tan_spatial_var,
    )


def measure_outline_points(
    Y_full: torch.Tensor,
    focus_map: Union[
        BlurWidthResult, CellBlurGrid, FocusMapData, Mapping[str, Any], torch.Tensor, np.ndarray, bytes, str, os.PathLike
    ],
    sigma_grain: Union[float, torch.Tensor] = 0.0,
    *,
    points_yx: Optional[Tuple[torch.Tensor, torch.Tensor]] = None,
    normals_nyx: Optional[Tuple[torch.Tensor, torch.Tensor]] = None,
    piece_labels: Optional[torch.Tensor] = None,
    num_pieces: Optional[int] = None,
    v_a: Optional[torch.Tensor] = None,
    v_b: Optional[torch.Tensor] = None,
    motion_unit: str = "full_px",
    shutter_duty: float = DEFAULT_SHUTTER_DUTY,
    method: str = "both",
    tile_size: int = OUTLINE_TILE_PX,
    segment_half_len: int = 4,
    profile_half_len: int = 10,
    apply_motion_gate: bool = True,
    quantization_step: float = 0.0,
    intensity_range: Optional[float] = None,
) -> OutlinePointMeasurements:
    """Change Log #52 Points 1, 6, 7, 8 & Change Log #53 #2: Measure ALL outline points ONCE!

    Does NOT need piece labels (`piece_labels=None` works cleanly from `points_yx`/`normals_nyx`
    or automatically from `BlurWidthResult.edges`). Records per outline point:
      - position `(y, x)`, unit normal `(ny, nx)` (Side 0 `-n` -> Side 1 `+n`),
      - optical blur width `sigma_edge` (kept per point for Change Log #53),
      - optical `vote` (`+1` Side 0 front, `-1` Side 1 front, `0` silent), `confidence`, `silence_reason`,
      - Point 7 extra total-blur reading INCLUDING motion blur (`total_blur_*`, NO decision from it).
    When `piece_labels` is passed, uses piece-isolated normals, side sampling, and tile scoping so
    multi-piece summing matches single-piece `run_edge_blur_order` pixel-for-pixel.
    All reductions use deterministic CPU float64/int64 sums (Point 8 bit-repeatable to the last vote).
    """
    Y = Y_full.float()
    if Y.ndim != 2:
        raise ValueError(f"Expected 2D full-res luma Y_full (H4, W4), got shape {tuple(Y.shape)}")
    dev = Y.device
    H4, W4 = Y.shape
    lbl: Optional[torch.Tensor] = None
    if piece_labels is not None:
        lbl = piece_labels.to(dev).to(torch.int32)
        if lbl.shape != (H4, W4):
            raise ValueError(f"piece_labels shape {tuple(lbl.shape)} != Y_full shape {(H4, W4)}")
    if v_a is not None and (v_a.ndim != 3 or v_a.shape[0] < 2):
        raise ValueError(f"Expected v_a motion field shape (2+, H, W), got {tuple(v_a.shape)}")
    if v_b is not None and (v_b.ndim != 3 or v_b.shape[0] < 2):
        raise ValueError(f"Expected v_b motion field shape (2+, H, W), got {tuple(v_b.shape)}")
    tau = float(shutter_duty)
    if not math.isfinite(tau) or tau <= 0.0:
        raise ValueError(f"shutter_duty must be finite and > 0.0, got {shutter_duty!r}")
    rn = int(profile_half_len)
    if rn < 2:
        raise ValueError(f"profile_half_len must be >= 2, got {profile_half_len}")
    rt = int(segment_half_len)
    if rt < 0:
        raise ValueError(f"segment_half_len must be >= 0, got {segment_half_len}")
    ts = int(tile_size)
    if ts < 1:
        raise ValueError(f"tile_size must be >= 1, got {tile_size}")
    if method not in ("both", "zhuo_sim", "elder_zucker"):
        raise ValueError(f"Unknown edge blur method {method!r}; expected 'both', 'zhuo_sim', or 'elder_zucker'")
    if focus_map is None:
        raise ValueError("measure_outline_points requires a shared tile-local focus_map / BlurWidthResult")

    sg_valid = _validate_sigma_grain(sigma_grain, dev)
    y_finite = torch.isfinite(Y)
    Y_safe = torch.where(y_finite, Y, torch.zeros_like(Y))
    noise_floor = _effective_noise_floor(Y_full, Y[y_finite], quantization_step)
    fm = load_focus_map(focus_map, device=dev)
    bw_res: Optional[BlurWidthResult] = (
        fm.blur_width_result if _is_blur_width_result(fm.blur_width_result) else None
    )

    abstain_reasons: Dict[str, int] = {
        "plain_side": 0,
        "equal_sharpness": 0,
        "motion_blur_across_edge": 0,
        "low_contrast": 0,
        "ambiguous_width": 0,
        "insufficient_segment": 0,
    }

    th_grid = (H4 + ts - 1) // ts
    tw_grid = (W4 + ts - 1) // ts
    n_total_tiles = int(th_grid * tw_grid)

    def _empty_result(n_p: int) -> OutlinePointMeasurements:
        empty_i64 = torch.zeros(0, dtype=torch.int64, device=dev)
        empty_i32 = torch.zeros(0, dtype=torch.int32, device=dev)
        empty_i8 = torch.zeros(0, dtype=torch.int8, device=dev)
        empty_f32 = torch.zeros(0, dtype=torch.float32, device=dev)
        return OutlinePointMeasurements(
            y=empty_i64,
            x=empty_i64,
            ny=empty_f32,
            nx=empty_f32,
            sigma_edge=empty_f32,
            vote=empty_i8,
            confidence=empty_f32,
            silence_reason=empty_i8,
            total_blur_vote=empty_i8,
            total_blur_confidence=empty_f32,
            total_blur_sigma_edge=empty_f32,
            total_blur_sigma_side0=empty_f32,
            total_blur_sigma_side1=empty_f32,
            active_tiles=torch.zeros((th_grid, tw_grid), dtype=torch.bool, device=dev),
            abstain_reasons=abstain_reasons,
            side_0_label=empty_i32 if lbl is not None else None,
            side_1_label=empty_i32 if lbl is not None else None,
            sigma_side0=empty_f32,
            sigma_side1=empty_f32,
            spread_side0=empty_f32,
            spread_side1=empty_f32,
            diagnostics={
                "label_free": bool(lbl is None),
                "n_pieces": n_p,
                "n_boundary_px": 0,
                "n_voted_px": 0,
                "n_total_blur_voted_px": 0,
                "n_buckets": 0,
                "active_tile_count": 0,
                "total_tile_count": n_total_tiles,
                "active_tile_frac": 0.0,
            },
        )

    # 1. Obtain outline points `(by_idx, bx_idx)` and unit normals `(nx, ny)` (Side 0 `-n` -> Side 1 `+n`)
    side_a_lbl: Optional[torch.Tensor] = None
    side_b_lbl: Optional[torch.Tensor] = None
    if lbl is not None:
        K = int(num_pieces) if num_pieces is not None else int(lbl.max().item())
        K = max(0, K)
        if K == 0:
            return _empty_result(0)
        lbl_p = Fn.pad(lbl[None, None].float(), (1, 1, 1, 1), mode="constant", value=-1.0)[0, 0].to(torch.int32)
        nb_n = lbl_p[:-2, 1:-1]
        nb_s = lbl_p[2:, 1:-1]
        nb_w = lbl_p[1:-1, :-2]
        nb_e = lbl_p[1:-1, 2:]
        is_pos = lbl > 0
        dn = (nb_n >= 0) & (nb_n != lbl)
        ds = (nb_s >= 0) & (nb_s != lbl)
        dw = (nb_w >= 0) & (nb_w != lbl)
        de = (nb_e >= 0) & (nb_e != lbl)
        boundary_mask = is_pos & (dn | ds | dw | de)
        active_tiles = _active_tile_mask_from_pixels(boundary_mask, ts)
        by_idx, bx_idx = torch.nonzero(boundary_mask, as_tuple=True)
        n_bnd = int(by_idx.numel())
        if n_bnd == 0:
            return _empty_result(K)
        side_a_lbl = lbl[by_idx, bx_idx]
        p_idx = (side_a_lbl - 1).long()
        nb_n_b, nb_s_b, nb_w_b, nb_e_b = nb_n[by_idx, bx_idx], nb_s[by_idx, bx_idx], nb_w[by_idx, bx_idx], nb_e[by_idx, bx_idx]
        dn_b, ds_b, dw_b, de_b = dn[by_idx, bx_idx], ds[by_idx, bx_idx], dw[by_idx, bx_idx], de[by_idx, bx_idx]
        any_bg = (dn_b & (nb_n_b == 0)) | (ds_b & (nb_s_b == 0)) | (dw_b & (nb_w_b == 0)) | (de_b & (nb_e_b == 0))
        first_nb = torch.where(dn_b, nb_n_b, torch.where(ds_b, nb_s_b, torch.where(dw_b, nb_w_b, nb_e_b)))
        side_b_lbl = torch.where(any_bg, torch.zeros_like(first_nb), first_nb)
        lbl_np_iso = lbl.detach().cpu().numpy().astype(np.int32, copy=False)
        by_np_i = by_idx.detach().cpu().numpy()
        bx_np_i = bx_idx.detach().cpu().numpy()
        sa_np_i = side_a_lbl.detach().cpu().numpy().astype(np.float32, copy=False)
        r_iso_init = max(24, int(bw_res.block_px) if bw_res is not None else 16, rn + rt + 2)
        lmax_iso, lmin_iso, iso_cy0, iso_cx0 = _compute_piece_isolation_maps(
            lbl_np_iso, K, r_iso_init, int(by_np_i.min()), int(by_np_i.max()), int(bx_np_i.min()), int(bx_np_i.max())
        )
        if lmax_iso is None or lmin_iso is None:
            iso_n_mask = torch.ones(n_bnd, dtype=torch.bool, device=dev)
        else:
            iso_n_np = (lmax_iso[by_np_i - iso_cy0, bx_np_i - iso_cx0] == sa_np_i) & (
                lmin_iso[by_np_i - iso_cy0, bx_np_i - iso_cx0] == sa_np_i
            )
            iso_n_mask = torch.from_numpy(iso_n_np).to(dev)
        nx, ny = _compute_piece_isolated_normals(lbl, by_idx, bx_idx, side_a_lbl, dev, isolated_mask=iso_n_mask)
    else:
        # Truly label-free mode (Change Log #52 Point 6: measure first, things second!)
        K = 1
        if points_yx is not None:
            by_idx = points_yx[0].to(dev).long().reshape(-1).clamp(0, H4 - 1)
            bx_idx = points_yx[1].to(dev).long().reshape(-1).clamp(0, W4 - 1)
        elif bw_res is not None and (int(bw_res.height), int(bw_res.width)) == (H4, W4):
            ed_e = bw_res.edges
            rw_e = getattr(ed_e, "raw_width_px", None)
            cand_e = (ed_e.edge_mask | ed_e.motion_swamped_mask) & np.isfinite(ed_e.normal_x) & np.isfinite(ed_e.normal_y)
            if rw_e is not None:
                cand_e = cand_e & np.isfinite(rw_e)
            ey_np, ex_np = np.nonzero(cand_e)
            by_idx = torch.from_numpy(ey_np.astype(np.int64, copy=False)).to(dev)
            bx_idx = torch.from_numpy(ex_np.astype(np.int64, copy=False)).to(dev)
        else:
            raise ValueError("Label-free measure_outline_points requires either points_yx or a full-res BlurWidthResult")

        n_bnd = int(by_idx.numel())
        if n_bnd == 0:
            return _empty_result(0)
        boundary_mask = torch.zeros((H4, W4), dtype=torch.bool, device=dev)
        boundary_mask[by_idx, bx_idx] = True
        active_tiles = _active_tile_mask_from_pixels(boundary_mask, ts)
        p_idx = torch.zeros(n_bnd, dtype=torch.long, device=dev)

        if normals_nyx is not None:
            ny_r = normals_nyx[0].to(dev).float().reshape(-1)
            nx_r = normals_nyx[1].to(dev).float().reshape(-1)
            n_nrm = torch.sqrt(nx_r * nx_r + ny_r * ny_r).clamp(min=_NUM_EPS)
            nx, ny = nx_r / n_nrm, ny_r / n_nrm
        else:
            # Extract normals from BlurWidthResult.edges (if finite) or smooth luma Sobel gradient
            gx_y, gy_y = _sobel_3x3(_gaussian_blur_2d(Y_safe, 2.0))
            nx_r = gx_y[by_idx, bx_idx]
            ny_r = gy_y[by_idx, bx_idx]
            if bw_res is not None and (int(bw_res.height), int(bw_res.width)) == (H4, W4):
                by_c = by_idx.detach().cpu().numpy()
                bx_c = bx_idx.detach().cpu().numpy()
                enx_pt = torch.from_numpy(np.ascontiguousarray(bw_res.edges.normal_x[by_c, bx_c], dtype=np.float32)).to(dev)
                eny_pt = torch.from_numpy(np.ascontiguousarray(bw_res.edges.normal_y[by_c, bx_c], dtype=np.float32)).to(dev)
                e_ok = torch.isfinite(enx_pt) & torch.isfinite(eny_pt) & ((enx_pt * enx_pt + eny_pt * eny_pt) > 0.25)
                nx_r = torch.where(e_ok, enx_pt, nx_r)
                ny_r = torch.where(e_ok, eny_pt, ny_r)
            n_nrm = torch.sqrt(nx_r * nx_r + ny_r * ny_r).clamp(min=_NUM_EPS)
            nx = nx_r / n_nrm
            ny = ny_r / n_nrm
            # Canonical deterministic orientation when normals were inferred from unsigned image edges
            flip_n = (nx < 0.0) | ((nx == 0.0) & (ny < 0.0))
            nx = torch.where(flip_n, -nx, nx)
            ny = torch.where(flip_n, -ny, ny)

    tx = -ny
    ty = nx
    x0 = bx_idx.float() + 0.5
    y0 = by_idx.float() + 0.5

    tile_y = torch.div(by_idx, ts, rounding_mode="floor")
    tile_x = torch.div(bx_idx, ts, rounding_mode="floor")
    tile_flat = tile_y * tw_grid + tile_x

    eff_cell_px = fm.cell_px
    sg_px = _sample_sigma_grain_at_coords(sg_valid, y0, x0, H4, W4, dev, cell_px=eff_cell_px).clamp(min=noise_floor)

    # 2. Step cleanly inside Side 0 (-n) and Side 1 (+n)
    step_primary = float(eff_cell_px)
    step_fallback = max(2.0, 0.5 * float(eff_cell_px))
    ya_1 = (y0 - step_primary * ny).clamp(0.5, float(H4) - 0.5)
    xa_1 = (x0 - step_primary * nx).clamp(0.5, float(W4) - 0.5)
    yb_1 = (y0 + step_primary * ny).clamp(0.5, float(H4) - 0.5)
    xb_1 = (x0 + step_primary * nx).clamp(0.5, float(W4) - 0.5)
    if lbl is not None:
        assert side_a_lbl is not None and side_b_lbl is not None
        in_a1 = lbl[torch.floor(ya_1).long().clamp(0, H4 - 1), torch.floor(xa_1).long().clamp(0, W4 - 1)] == side_a_lbl
        in_b1 = lbl[torch.floor(yb_1).long().clamp(0, H4 - 1), torch.floor(xb_1).long().clamp(0, W4 - 1)] == side_b_lbl
        ya_2 = (y0 - step_fallback * ny).clamp(0.5, float(H4) - 0.5)
        xa_2 = (x0 - step_fallback * nx).clamp(0.5, float(W4) - 0.5)
        yb_2 = (y0 + step_fallback * ny).clamp(0.5, float(H4) - 0.5)
        xb_2 = (x0 + step_fallback * nx).clamp(0.5, float(W4) - 0.5)
        ya_in = torch.where(in_a1, ya_1, ya_2)
        xa_in = torch.where(in_a1, xa_1, xa_2)
        yb_in = torch.where(in_b1, yb_1, yb_2)
        xb_in = torch.where(in_b1, xb_1, xb_2)
    else:
        ya_in, xa_in, yb_in, xb_in = ya_1, xa_1, yb_1, xb_1

    # 3. Read side optical blur widths AND Point 7 directional total-blur widths ONCE for ALL points!
    bw_active: Optional[BlurWidthResult] = None
    if bw_res is not None and (int(bw_res.height), int(bw_res.width)) == (H4, W4):
        bw_active = bw_res
        if lbl is not None:
            assert side_a_lbl is not None and side_b_lbl is not None
            inf_a, conf_a, val_a, sig_a, inf_b, conf_b, val_b, sig_b = _sample_bw_areas_on_sides_multipiece(
                bw_res, lbl, K, y0, x0, ya_in, xa_in, yb_in, xb_in, side_a_lbl, side_b_lbl, active_tiles, dev,
                iso_maps=(lmax_iso, lmin_iso, iso_cy0, iso_cx0),
            )
        else:
            inf_a, conf_a, val_a, sig_a, inf_b, conf_b, val_b, sig_b = _sample_bw_areas_label_free(
                bw_res, y0, x0, ny, nx, ya_in, xa_in, yb_in, xb_in, active_tiles, dev
            )
        sig_a_tot, conf_a_tot, val_a_tot, sig_b_tot, conf_b_tot, val_b_tot = _sample_bw_raw_areas_directional_np(
            bw_res, lbl, K, y0, x0, ya_in, xa_in, yb_in, xb_in, ny, nx, side_a_lbl, side_b_lbl, active_tiles, dev,
            iso_maps=((lmax_iso, lmin_iso, iso_cy0, iso_cx0) if lbl is not None else None),
        )
    else:
        inf_a, conf_a, val_a, sig_a = _sample_focus_on_side(fm, ya_in, xa_in, H4, W4)
        inf_b, conf_b, val_b, sig_b = _sample_focus_on_side(fm, yb_in, xb_in, H4, W4)
        sig_a_tot, conf_a_tot, val_a_tot = sig_a, conf_a, val_a
        sig_b_tot, conf_b_tot, val_b_tot = sig_b, conf_b, val_b

    # Per-point side blur widths & robust spreads (Change Log #54 Stage 1; NaN when unknown/plain)
    sig_a_out = torch.where(val_a, sig_a, torch.full_like(sig_a, float("nan")))
    sig_b_out = torch.where(val_b, sig_b, torch.full_like(sig_b, float("nan")))
    spread_a_raw = _sample_focus_spread_on_side(fm, ya_in, xa_in, H4, W4)
    spread_b_raw = _sample_focus_spread_on_side(fm, yb_in, xb_in, H4, W4)
    spread_a_out = torch.where(val_a, spread_a_raw, torch.full_like(spread_a_raw, float("nan")))
    spread_b_out = torch.where(val_b, spread_b_raw, torch.full_like(spread_b_raw, float("nan")))

    # 4. Determine adaptive `(use_coarse_tex_env, rn_eff, s_env, wide_bw_search)` buckets (fine 0.05 px step)
    side_probe_ok = (
        val_a & val_b & torch.isfinite(sig_a) & torch.isfinite(sig_b)
        & (conf_a >= FOCUS_MIN_CONFIDENCE) & (conf_b >= FOCUS_MIN_CONFIDENCE)
    )
    piece_max_sig = torch.zeros(K, dtype=torch.float32, device=dev)
    piece_med_min_sig = torch.zeros(K, dtype=torch.float32, device=dev)
    if bool(side_probe_ok.any()):
        ok_p = p_idx[side_probe_ok]
        ok_hi = torch.maximum(sig_a[side_probe_ok], sig_b[side_probe_ok])
        ok_lo = torch.minimum(sig_a[side_probe_ok], sig_b[side_probe_ok])
        piece_max_sig.scatter_reduce_(0, ok_p, ok_hi, reduce="amax", include_self=True)
        ord_v = torch.argsort(ok_lo, stable=True)
        p_v = ok_p[ord_v]
        lo_v = ok_lo[ord_v]
        ord_p = torch.argsort(p_v, stable=True)
        p_s = p_v[ord_p]
        lo_s = lo_v[ord_p]
        k_ids = torch.arange(K, device=dev)
        st_k = torch.searchsorted(p_s, k_ids, right=False)
        en_k = torch.searchsorted(p_s, k_ids, right=True)
        cnt_k = en_k - st_k
        has_k = cnt_k > 0
        mid_k = (st_k + ((cnt_k.clamp(min=1) - 1) // 2)).clamp(0, max(int(lo_s.numel()) - 1, 0))
        piece_med_min_sig = torch.where(has_k, lo_s[mid_k], piece_med_min_sig)

    p_max_list = piece_max_sig.detach().cpu().tolist()
    p_min_list = piece_med_min_sig.detach().cpu().tolist()
    rn_cap = max(rn, min(H4, W4) // 4)
    bucket_of_piece: List[Tuple[bool, int, float, bool]] = []
    buckets_pieces: Dict[Tuple[bool, int, float, bool], List[int]] = {}
    for pi_k in range(K):
        mx_s = float(p_max_list[pi_k])
        mn_s = float(p_min_list[pi_k])
        uc = mn_s > EDGE_PROFILE_SIGMA_1
        rn_e = max(rn, min(28, int(math.ceil(3.0 * mx_s)), rn_cap)) if mx_s > (float(rn) / 2.5) else rn
        s_env_k = round(min(4.0 * ZHUO_SIM_SIGMA_1, max(ZHUO_SIM_SIGMA_1, _NYQUIST_HALF_PX * mn_s)) * 20.0) / 20.0 if uc else 0.0
        wide_bw = mx_s > FOCUS_BLUR_SAT_SIGMA_PX
        bkey = (uc, rn_e, s_env_k, wide_bw)
        bucket_of_piece.append(bkey)
        buckets_pieces.setdefault(bkey, []).append(pi_k)

    v_vec = torch.arange(-rt, rt + 1, dtype=torch.float32, device=dev)
    Nt = int(v_vec.numel())

    vax_all, vay_all = _sample_flow_at_coords(v_a, ya_in, xa_in, H4, W4, motion_unit, dev, cell_px=eff_cell_px)
    vbx_all, vby_all = _sample_flow_at_coords(v_b, yb_in, xb_in, H4, W4, motion_unit, dev, cell_px=eff_cell_px)

    px_vote_all = torch.zeros(n_bnd, dtype=torch.int8, device=dev)
    px_conf_all = torch.zeros(n_bnd, dtype=torch.float32, device=dev)
    px_sig_all = torch.full((n_bnd,), float("nan"), dtype=torch.float32, device=dev)
    px_sil_all = torch.zeros(n_bnd, dtype=torch.int8, device=dev)

    px_tot_vote_all = torch.zeros(n_bnd, dtype=torch.int8, device=dev)
    px_tot_conf_all = torch.zeros(n_bnd, dtype=torch.float32, device=dev)
    px_tot_sig_all = torch.full((n_bnd,), float("nan"), dtype=torch.float32, device=dev)

    bucket_keys = list(buckets_pieces.keys())
    bkey_to_id = {bk: i for i, bk in enumerate(bucket_keys)}
    piece_bid_t = torch.tensor([bkey_to_id[bk] for bk in bucket_of_piece], dtype=torch.int64, device=dev)
    bnd_bid = piece_bid_t[p_idx]

    # Precompute strip piece-isolation mask + single shared fine-mode stack across all fine buckets!
    fg_mask_hw: Optional[torch.Tensor] = None
    iso_strip_all: Optional[torch.Tensor] = None
    if lbl is not None:
        assert side_a_lbl is not None and side_b_lbl is not None
        max_rn_b = max((bk[1] for bk in bucket_keys), default=rn)
        r_strip_need = int(math.ceil(math.hypot(float(max_rn_b), float(rt)))) + 2
        if r_strip_need <= r_iso_init:
            lmx_s, lmn_s, scy0, scx0 = lmax_iso, lmin_iso, iso_cy0, iso_cx0
        else:
            lmx_s, lmn_s, scy0, scx0 = _compute_piece_isolation_maps(
                lbl_np_iso, K, r_strip_need, int(by_np_i.min()), int(by_np_i.max()), int(bx_np_i.min()), int(bx_np_i.max())
            )
        if lmx_s is None or lmn_s is None:
            iso_strip_all = side_b_lbl == 0
        else:
            iso_s_np = (lmx_s[by_np_i - scy0, bx_np_i - scx0] == sa_np_i) & (
                lmn_s[by_np_i - scy0, bx_np_i - scx0] == sa_np_i
            )
            iso_strip_all = torch.from_numpy(iso_s_np).to(dev) & (side_b_lbl == 0)
        if bool(iso_strip_all.any()):
            fg_mask_hw = (lbl > 0).float()

    # Build ONE shared fine-mode derivative stack over the active fine bbox (reused across all rn_eff buckets!)
    precomp_fine: Optional[Tuple[torch.Tensor, int, int, int, int, bool, bool]] = None
    fine_rns = [bk[1] for bk in bucket_keys if not bk[0]]
    if fine_rns:
        fine_halo = int(math.ceil(math.hypot(float(max(fine_rns)), float(rt)))) + 3
        fine_b_mask = torch.zeros(n_bnd, dtype=torch.bool, device=dev)
        for bid_f, bk_f in enumerate(bucket_keys):
            if not bk_f[0]:
                fine_b_mask |= bnd_bid == bid_f
        if bool(fine_b_mask.any()):
            fby = by_idx[fine_b_mask]
            fbx = bx_idx[fine_b_mask]
            fcy0 = max(0, int(fby.min().item()) - fine_halo)
            fcy1 = min(H4, int(fby.max().item()) + fine_halo + 1)
            fcx0 = max(0, int(fbx.min().item()) - fine_halo)
            fcx1 = min(W4, int(fbx.max().item()) + fine_halo + 1)
            sub_y_f = Y_safe[fcy0:fcy1, fcx0:fcx1]
            sub_fin_f = y_finite[fcy0:fcy1, fcx0:fcx1]
            all_fin_f = bool(sub_fin_f.all().item())
            yp_xf = Fn.pad(sub_y_f[None, None], (1, 1, 0, 0), mode="replicate")[0, 0]
            yp_yf = Fn.pad(sub_y_f[None, None], (0, 0, 1, 1), mode="replicate")[0, 0]
            gx_cf = 0.5 * (yp_xf[:, 2:] - yp_xf[:, :-2])
            gy_cf = 0.5 * (yp_yf[2:, :] - yp_yf[:-2, :])
            lap_pf = 0.25 * (yp_xf[:, :-2] + yp_xf[:, 2:] + yp_yf[:-2, :] + yp_yf[2:, :]) - sub_y_f
            grad2_pf = gx_cf * gx_cf + gy_cf * gy_cf + QUADRATURE_LAP_WEIGHT * lap_pf * lap_pf
            f_ch = [sub_y_f, grad2_pf]
            if not all_fin_f:
                f_ch.append((Fn.max_pool2d((~sub_fin_f)[None, None].float(), 3, 1, 1)[0, 0] < 0.5).float())
            if fg_mask_hw is not None:
                f_ch.append(fg_mask_hw[fcy0:fcy1, fcx0:fcx1])
            precomp_fine = (
                torch.stack(f_ch, dim=0)[None],
                fcy0, fcy1, fcx0, fcx1,
                (not all_fin_f),
                (fg_mask_hw is not None),
            )

    for bid_i, (use_coarse_tex_env, rn_eff, s_env_key, wide_bw_search) in enumerate(bucket_keys):
        idx_b = torch.nonzero(bnd_bid == bid_i, as_tuple=True)[0]
        n_b = int(idx_b.numel())
        if n_b == 0:
            continue

        by_b = by_idx[idx_b]
        bx_b = bx_idx[idx_b]
        p_b = p_idx[idx_b]
        nx_b = nx[idx_b]
        ny_b = ny[idx_b]
        tx_b_v = tx[idx_b]
        ty_b_v = ty[idx_b]
        x0_b = x0[idx_b]
        y0_b = y0[idx_b]
        sg_b = sg_px[idx_b]
        tf_b = tile_flat[idx_b]

        inf_a_b, conf_a_b, val_a_b, sig_a_b = inf_a[idx_b], conf_a[idx_b], val_a[idx_b], sig_a[idx_b]
        inf_b_b, conf_b_b, val_b_b, sig_b_b = inf_b[idx_b], conf_b[idx_b], val_b[idx_b], sig_b[idx_b]
        sig_a_tb, conf_a_tb, val_a_tb = sig_a_tot[idx_b], conf_a_tot[idx_b], val_a_tot[idx_b]
        sig_b_tb, conf_b_tb, val_b_tb = sig_b_tot[idx_b], conf_b_tot[idx_b], val_b_tot[idx_b]
        vax_b, vay_b = vax_all[idx_b], vay_all[idx_b]
        vbx_b, vby_b = vbx_all[idx_b], vby_all[idx_b]

        # Unique outline tiles (piece-scoped when piece_labels given; strictly tile-scoped when label-free!)
        pt_key_b = p_b * n_total_tiles + tf_b
        uniq_pt_b, inv_t = torch.unique(pt_key_b, return_inverse=True)
        n_ut = int(uniq_pt_b.numel())
        ut_pid = torch.div(uniq_pt_b, n_total_tiles, rounding_mode="floor")
        ut_tf = uniq_pt_b % n_total_tiles
        ut_y = torch.div(ut_tf, tw_grid, rounding_mode="floor").float()
        ut_x = (ut_tf % tw_grid).float()

        u_vec = torch.arange(-rn_eff, rn_eff + 1, dtype=torch.float32, device=dev)
        Nn = int(u_vec.numel())
        sx = x0_b[:, None, None] + u_vec[None, None, :] * nx_b[:, None, None] + v_vec[None, :, None] * tx_b_v[:, None, None]
        sy = y0_b[:, None, None] + u_vec[None, None, :] * ny_b[:, None, None] + v_vec[None, :, None] * ty_b_v[:, None, None]

        core_lo = rn_eff - rn
        core_hi = rn_eff + rn + 1
        # Exact affine-endpoint in-bounds test (100% equivalent to .all(dim=2), zero 3.3M bool tensor!)
        w_hi_f = float(W4) - 0.5
        h_hi_f = float(H4) - 0.5
        ib_l = (
            (sx[:, :, core_lo] >= 0.5) & (sx[:, :, core_lo] <= w_hi_f)
            & (sy[:, :, core_lo] >= 0.5) & (sy[:, :, core_lo] <= h_hi_f)
            & (sx[:, :, rn_eff - 2] >= 0.5) & (sx[:, :, rn_eff - 2] <= w_hi_f)
            & (sy[:, :, rn_eff - 2] >= 0.5) & (sy[:, :, rn_eff - 2] <= h_hi_f)
        )
        ib_r = (
            (sx[:, :, rn_eff + 2] >= 0.5) & (sx[:, :, rn_eff + 2] <= w_hi_f)
            & (sy[:, :, rn_eff + 2] >= 0.5) & (sy[:, :, rn_eff + 2] <= h_hi_f)
            & (sx[:, :, core_hi - 1] >= 0.5) & (sx[:, :, core_hi - 1] <= w_hi_f)
            & (sy[:, :, core_hi - 1] >= 0.5) & (sy[:, :, core_hi - 1] <= h_hi_f)
        )

        b_pids = buckets_pieces[(use_coarse_tex_env, rn_eff, s_env_key, wide_bw_search)]
        s_env_eff = (
            min(4.0 * ZHUO_SIM_SIGMA_1, max(ZHUO_SIM_SIGMA_1, _NYQUIST_HALF_PX * float(p_min_list[b_pids[0]])))
            if (use_coarse_tex_env and len(b_pids) == 1)
            else float(s_env_key)
        )
        (
            y_strip,
            g2_strip,
            h2_strip,
            fin_strip,
            gt2_strip,
            htt2_strip,
            fg_strip,
            grad_noise_gain,
            hess_noise_gain,
            grad_var_gain,
            hess_var_gain,
            tex_spatial_var,
            tan_grad_noise_gain,
            tan_hess_noise_gain,
            tan_grad_var_gain,
            tan_hess_var_gain,
            tan_spatial_var,
        ) = _sample_strips_tile_local(
            Y_safe, y_finite, by_b, bx_b, sx, sy, tx_b_v, ty_b_v, rn_eff, rt, use_coarse_tex_env, s_env_eff, dev,
            fg_mask_hw=fg_mask_hw,
            precomp_fine=(None if use_coarse_tex_env else precomp_fine),
        )

        if lbl is not None:
            assert side_a_lbl is not None and side_b_lbl is not None and iso_strip_all is not None
            iso_b = iso_strip_all[idx_b]
            if fg_strip is not None and bool(iso_b.all()):
                la_maj = fg_strip[:, :, : rn_eff - 1].mean(dim=2) > 0.5
                rb_maj = fg_strip[:, :, rn_eff + 2 :].mean(dim=2) < 0.5
            elif fg_strip is not None and bool(iso_b.any()):
                la_maj = fg_strip[:, :, : rn_eff - 1].mean(dim=2) > 0.5
                rb_maj = fg_strip[:, :, rn_eff + 2 :].mean(dim=2) < 0.5
                ni = torch.nonzero(~iso_b, as_tuple=True)[0]
                la_ni, rb_ni = _bilinear_label_majority_sides(
                    lbl,
                    sx[ni, :, : rn_eff - 1],
                    sy[ni, :, : rn_eff - 1],
                    side_a_lbl[idx_b[ni]],
                    sx[ni, :, rn_eff + 2 :],
                    sy[ni, :, rn_eff + 2 :],
                    side_b_lbl[idx_b[ni]],
                )
                la_maj[ni] = la_ni
                rb_maj[ni] = rb_ni
            else:
                la_maj, rb_maj = _bilinear_label_majority_sides(
                    lbl,
                    sx[:, :, : rn_eff - 1],
                    sy[:, :, : rn_eff - 1],
                    side_a_lbl[idx_b],
                    sx[:, :, rn_eff + 2 :],
                    sy[:, :, rn_eff + 2 :],
                    side_b_lbl[idx_b],
                )
            left_a = la_maj & ib_l
            right_b = rb_maj & ib_r
        else:
            left_a = ib_l
            right_b = ib_r
        if fin_strip is not None:
            row_finite = (fin_strip > (1.0 - _F32_ROUNDING_GUARD)).all(dim=2)
            row_ok = left_a & right_b & row_finite
            n_rows_ok = row_ok.float().sum(dim=1)
            seg_ok = (n_rows_ok >= float(EDGE_ORDER_MIN_SEGMENT_PX)) & row_finite[:, rt]
        else:
            row_ok = left_a & right_b
            n_rows_ok = row_ok.float().sum(dim=1)
            seg_ok = n_rows_ok >= float(EDGE_ORDER_MIN_SEGMENT_PX)

        row_w = row_ok.float() / n_rows_ok.clamp(min=1.0)[:, None]
        row_w_b = row_w[:, None, :]
        prof_luma = torch.bmm(row_w_b, y_strip)[:, 0, :]
        outer_n = max(1, min(3, rn_eff - 2))
        y_dev_l = ((y_strip[:, :, :outer_n] - prof_luma[:, None, :outer_n]) ** 2 * row_w[:, :, None]).sum(dim=1)
        y_dev_r = ((y_strip[:, :, -outer_n:] - prof_luma[:, None, -outer_n:]) ** 2 * row_w[:, :, None]).sum(dim=1)
        tex_tan_var_px = 0.5 * (y_dev_l.mean(dim=1) + y_dev_r.mean(dim=1))

        seg_w = seg_ok.float()
        t_seg_cnt = _det_index_add(n_ut, inv_t, seg_w)
        t_luma_sum = _det_index_add(n_ut, inv_t, prof_luma * seg_w[:, None])
        g2_mean_px = torch.bmm(row_w_b, g2_strip)[:, 0, :]
        t_g2_sum = _det_index_add(n_ut, inv_t, g2_mean_px * seg_w[:, None])
        if use_coarse_tex_env:
            assert h2_strip is not None and gt2_strip is not None and htt2_strip is not None
            h2_mean_px = torch.bmm(row_w_b, h2_strip)[:, 0, :]
            t_h2_sum = _det_index_add(n_ut, inv_t, h2_mean_px * seg_w[:, None])
            tan_seg_ok = seg_ok & (n_rows_ok >= 1.0)
            tan_seg_w = tan_seg_ok.float()
            gt2_mean_px = torch.bmm(row_w_b, gt2_strip)[:, 0, :]
            htt2_mean_px = torch.bmm(row_w_b, htt2_strip)[:, 0, :]
            t_tan_cnt = _det_index_add(n_ut, inv_t, tan_seg_w)
            t_gt2_sum = _det_index_add(n_ut, inv_t, gt2_mean_px * tan_seg_w[:, None])
            t_htt2_sum = _det_index_add(n_ut, inv_t, htt2_mean_px * tan_seg_w[:, None])
            t_has_tan = t_tan_cnt >= float(EDGE_ORDER_MIN_SEGMENT_PX)
            t_h2_mean = t_h2_sum / t_seg_cnt.clamp(min=1.0)[:, None]
            t_gt2_mean = t_gt2_sum / t_tan_cnt.clamp(min=1.0)[:, None]
            t_htt2_mean = t_htt2_sum / t_tan_cnt.clamp(min=1.0)[:, None]
        else:
            t_tan_cnt = torch.zeros(n_ut, dtype=torch.float32, device=dev)
            t_has_tan = torch.zeros(n_ut, dtype=torch.bool, device=dev)
            t_h2_mean = t_gt2_mean = t_htt2_mean = None

        t_tan_var_sum = _det_index_add(n_ut, inv_t, tex_tan_var_px * seg_w)
        t_rows_sum = _det_index_add(n_ut, inv_t, n_rows_ok * seg_w)
        t_sg_sum = _det_index_add(n_ut, inv_t, sg_b * seg_w)
        t_nx_sum = _det_index_add(n_ut, inv_t, nx_b)
        t_ny_sum = _det_index_add(n_ut, inv_t, ny_b)
        t_n_norm = torch.sqrt(t_nx_sum * t_nx_sum + t_ny_sum * t_ny_sum).clamp(min=_NUM_EPS)
        t_nx_u = t_nx_sum / t_n_norm
        t_ny_u = t_ny_sum / t_n_norm

        t_has_seg = t_seg_cnt >= float(EDGE_ORDER_MIN_SEGMENT_PX)
        t_prof_luma = t_luma_sum / t_seg_cnt.clamp(min=1.0)[:, None]
        t_g2_mean = t_g2_sum / t_seg_cnt.clamp(min=1.0)[:, None]
        t_tan_var = t_tan_var_sum / t_seg_cnt.clamp(min=1.0)
        t_sg = t_sg_sum / t_seg_cnt.clamp(min=1.0)
        t_mean_rows = t_rows_sum / t_seg_cnt.clamp(min=1.0)
        t_n_indep = torch.maximum(t_seg_cnt, t_mean_rows).clamp(min=1.0)
        t_luma_tan_se = torch.sqrt(t_tan_var.clamp(min=0.0) / t_n_indep)
        t_sg_luma_prof = torch.maximum(t_sg / torch.sqrt(t_n_indep), t_luma_tan_se)

        # Deterministic float64 block-band contour neighbor pooling (strictly `ut_pid_i == ut_pid_j`!)
        r_pool_px = float(max(3 * ts, 8 * rn_eff))
        r_pool_t2 = (r_pool_px / float(max(ts, 1))) ** 2
        t_luma_l = t_prof_luma[:, :outer_n].mean(dim=1)
        t_luma_r = t_prof_luma[:, -outer_n:].mean(dim=1)
        m_w_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
        m_l_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
        m_r_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
        m_l2_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
        m_r2_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
        m_tv_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
        m_luma_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev) if use_coarse_tex_env else None
        m_g2_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev)
        m_h2_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev) if use_coarse_tex_env else None
        m_tw_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev) if use_coarse_tex_env else None
        m_gt2_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev) if use_coarse_tex_env else None
        m_htt2_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev) if use_coarse_tex_env else None
        m_n_indep_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
        m_sg_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)

        t_seg_valid_w = torch.where(t_has_seg, t_seg_cnt, torch.zeros_like(t_seg_cnt))
        t_tan_valid_w = torch.where(t_has_tan, t_tan_cnt, torch.zeros_like(t_tan_cnt)) if use_coarse_tex_env else None
        t_n_indep_valid = torch.where(t_has_seg, t_n_indep, torch.zeros_like(t_n_indep))
        chunk_sz = 256
        for i0 in range(0, n_ut, chunk_sz):
            i1 = min(n_ut, i0 + chunk_sz)
            j_lo = int(torch.searchsorted(ut_pid, ut_pid[i0], right=False).item())
            j_hi = int(torch.searchsorted(ut_pid, ut_pid[i1 - 1], right=True).item())
            same_p = ut_pid[i0:i1, None] == ut_pid[None, j_lo:j_hi]
            dy_c = ut_y[i0:i1, None] - ut_y[None, j_lo:j_hi]
            dx_c = ut_x[i0:i1, None] - ut_x[None, j_lo:j_hi]
            dist2_c = dy_c * dy_c + dx_c * dx_c
            cos_c = t_nx_u[i0:i1, None] * t_nx_u[None, j_lo:j_hi] + t_ny_u[i0:i1, None] * t_ny_u[None, j_lo:j_hi]
            nb_ok_c = same_p & (dist2_c <= r_pool_t2) & (cos_c >= SHARP_PIXEL_ORIENT_COS_MIN) & t_has_seg[None, j_lo:j_hi]
            w_mat = nb_ok_c.float() * t_seg_valid_w[None, j_lo:j_hi]
            ones_j = torch.ones((j_hi - j_lo, 1), dtype=torch.float32, device=dev)
            m_w_sum[i0:i1] = _det_matmul(w_mat, ones_j)[:, 0]
            m_l_sum[i0:i1] = _det_matmul(w_mat, t_luma_l[j_lo:j_hi, None])[:, 0]
            m_r_sum[i0:i1] = _det_matmul(w_mat, t_luma_r[j_lo:j_hi, None])[:, 0]
            m_l2_sum[i0:i1] = _det_matmul(w_mat, (t_luma_l[j_lo:j_hi] * t_luma_l[j_lo:j_hi])[:, None])[:, 0]
            m_r2_sum[i0:i1] = _det_matmul(w_mat, (t_luma_r[j_lo:j_hi] * t_luma_r[j_lo:j_hi])[:, None])[:, 0]
            m_tv_sum[i0:i1] = _det_matmul(w_mat, t_tan_var[j_lo:j_hi, None])[:, 0]
            m_g2_sum[i0:i1] = _det_matmul(w_mat, t_g2_mean[j_lo:j_hi])
            m_n_indep_sum[i0:i1] = _det_matmul(nb_ok_c.float(), t_n_indep_valid[j_lo:j_hi, None])[:, 0]
            m_sg_sum[i0:i1] = _det_matmul(w_mat, t_sg[j_lo:j_hi, None])[:, 0]
            if use_coarse_tex_env:
                assert m_luma_sum is not None and m_h2_sum is not None and m_tw_sum is not None and m_gt2_sum is not None and m_htt2_sum is not None
                assert t_h2_mean is not None and t_gt2_mean is not None and t_htt2_mean is not None and t_tan_valid_w is not None
                wt_mat = nb_ok_c.float() * t_tan_valid_w[None, j_lo:j_hi]
                m_luma_sum[i0:i1] = _det_matmul(w_mat, t_prof_luma[j_lo:j_hi])
                m_h2_sum[i0:i1] = _det_matmul(w_mat, t_h2_mean[j_lo:j_hi])
                m_tw_sum[i0:i1] = _det_matmul(wt_mat, ones_j)[:, 0]
                m_gt2_sum[i0:i1] = _det_matmul(wt_mat, t_gt2_mean[j_lo:j_hi])
                m_htt2_sum[i0:i1] = _det_matmul(wt_mat, t_htt2_mean[j_lo:j_hi])

        m_w_safe = m_w_sum.clamp(min=1.0)
        macro_l = m_l_sum / m_w_safe
        macro_r = m_r_sum / m_w_safe
        macro_step = (macro_r - macro_l).abs()
        macro_tile_var = (
            (m_l2_sum / m_w_safe - macro_l * macro_l).clamp(min=0.0)
            + (m_r2_sum / m_w_safe - macro_r * macro_r).clamp(min=0.0)
        )
        macro_tan_var = 2.0 * (m_tv_sum / m_w_safe).clamp(min=0.0)
        macro_tile_std = torch.sqrt(macro_tile_var)
        macro_total_std = torch.sqrt(macro_tile_var + macro_tan_var)
        t_macro_luma_ok = (macro_step >= macro_tile_std) & (macro_step >= _NYQUIST_HALF_PX * macro_total_std)
        t_prof_luma_pooled = (m_luma_sum / m_w_safe[:, None]) if m_luma_sum is not None else t_prof_luma
        t_luma_textured = (macro_tile_std > (FOCUS_CHANGE_THRESHOLD * macro_step)) & (m_w_sum > t_seg_cnt)

        t_g2_p = m_g2_sum / m_w_safe[:, None]
        t_h2_p = (m_h2_sum / m_w_safe[:, None]) if m_h2_sum is not None else torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev)
        t_sg_p = (m_sg_sum / m_w_safe).clamp(min=noise_floor)
        t_n_indep_p = m_n_indep_sum.clamp(min=1.0)
        n_pl = max(outer_n, min(Nn // 4, 6))
        c_u = (Nn - 1) // 2
        r_dip = max(3, min(c_u - 1, Nn // 3))
        lo_dip = c_u - r_dip
        hi_dip = c_u + r_dip + 1
        u_idx_t = torch.arange(Nn, dtype=torch.float32, device=dev)[None, :]

        def _build_rayleigh_env_b(
            g2_p: torch.Tensor,
            h2_p: torch.Tensor,
            g_ng: float,
            h_ng: float,
            g_vg: float,
            h_vg: float,
        ) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
            g_pl_l = g2_p[:, :n_pl].mean(dim=1)
            g_pl_r = g2_p[:, -n_pl:].mean(dim=1)
            h_pl_l = h2_p[:, :n_pl].mean(dim=1)
            h_pl_r = h2_p[:, -n_pl:].mean(dim=1)
            g_dom = torch.where(g_pl_l >= g_pl_r, g_pl_l, g_pl_r)
            h_dom = torch.where(g_pl_l >= g_pl_r, h_pl_l, h_pl_r)
            g_n_e = g_ng * (t_sg_p * t_sg_p)
            h_n_e = h_ng * (t_sg_p * t_sg_p)
            g_sig_d = (g_dom - g_n_e).clamp(min=0.0)
            h_sig_d = (h_dom - h_n_e).clamp(min=0.0)
            wiener_h = h_sig_d / (h_sig_d + h_n_e).clamp(min=_NUM_EPS)
            k_eff2 = (h_sig_d / g_sig_d.clamp(min=_NUM_EPS)).clamp(min=1e-4)
            w_h = torch.where((g_sig_d > _NUM_EPS) & (h_sig_d > _NUM_EPS), wiener_h / k_eff2, torch.zeros_like(k_eff2))

            eq2 = g2_p + w_h[:, None] * h2_p
            eq_ng = g_ng + w_h * h_ng
            eq_vg = g_vg + (w_h * w_h) * h_vg
            eq_sig = (eq2 - eq_ng[:, None] * (t_sg_p * t_sg_p)[:, None]).clamp(min=0.0)

            prof_sqrt = torch.sqrt(eq_sig)
            E_A_t = eq_sig[:, :n_pl].mean(dim=1, keepdim=True)
            E_B_t = eq_sig[:, -n_pl:].mean(dim=1, keepdim=True)
            E_min_ab = torch.minimum(E_A_t, E_B_t)
            sA_t = torch.sqrt(E_A_t.clamp(min=0.0))
            sB_t = torch.sqrt(E_B_t.clamp(min=0.0))
            s_min_ab = torch.minimum(sA_t, sB_t)
            s_max_ab = torch.maximum(sA_t, sB_t).clamp(min=_NUM_EPS)
            e_min_v, idx_dip = eq_sig[:, lo_dip:hi_dip].min(dim=1, keepdim=True)
            u_min_dip = (lo_dip + idx_dip).float()
            eq_noise_se = (torch.sqrt(eq_vg.clamp(min=_NUM_EPS)) * (t_sg_p * t_sg_p) / torch.sqrt(t_n_indep_p))[:, None]
            has_mix_dip = (
                (e_min_v < (1.0 - FOCUS_CHANGE_THRESHOLD) * E_min_ab)
                & (s_min_ab >= FOCUS_CHANGE_THRESHOLD * s_max_ab)
                & ((E_min_ab - e_min_v) >= CONTRAST_SNR_GATE * eq_noise_se)
            )
            C_mix = e_min_v - torch.sqrt((E_A_t - e_min_v).clamp(min=0.0) * (E_B_t - e_min_v).clamp(min=0.0))
            D_mix = (E_A_t + E_B_t - 2.0 * C_mix).clamp(min=_NUM_EPS)
            sgn_dip = torch.where(u_idx_t <= u_min_dip, torch.ones_like(u_idx_t), -torch.ones_like(u_idx_t))
            rad_dip = torch.sqrt((D_mix * (eq_sig - e_min_v).clamp(min=0.0)).clamp(min=0.0))
            alpha_dip = (((E_B_t - C_mix) + sgn_dip * rad_dip) / D_mix).clamp(0.0, 1.0)
            prof_inv = sB_t + alpha_dip * (sA_t - sB_t)
            prof_out = torch.where(has_mix_dip, prof_inv, prof_sqrt)
            sg_prof = torch.pow(eq_vg.clamp(min=_NUM_EPS), 0.25) * t_sg_p / torch.pow(t_n_indep_p, 0.25)
            return prof_out, prof_sqrt, eq_ng, sg_prof, sA_t[:, 0], sB_t[:, 0]

        t_prof_tex_iso, t_prof_sqrt_iso, t_eq_ng_iso, t_sg_tex_iso, sA_iso, sB_iso = _build_rayleigh_env_b(
            t_g2_p, t_h2_p, grad_noise_gain, hess_noise_gain, grad_var_gain, hess_var_gain
        )
        if use_coarse_tex_env:
            assert m_tw_sum is not None and m_gt2_sum is not None and m_htt2_sum is not None
            m_tw_safe = m_tw_sum.clamp(min=1.0)
            t_gt2_p = m_gt2_sum / m_tw_safe[:, None]
            t_htt2_p = m_htt2_sum / m_tw_safe[:, None]
            t_prof_tex_tan, t_prof_sqrt_tan, t_eq_ng_tan, t_sg_tex_tan, sA_tan, sB_tan = _build_rayleigh_env_b(
                t_gt2_p, t_htt2_p, tan_grad_noise_gain, tan_hess_noise_gain, tan_grad_var_gain, tan_hess_var_gain
            )
            tan_diff_t = sA_tan - sB_tan
            iso_diff_t = sA_iso - sB_iso
            t_tan_step_ok = (
                (m_tw_sum >= float(EDGE_ORDER_MIN_SEGMENT_PX))
                & (tan_diff_t.abs() >= FOCUS_CHANGE_THRESHOLD * torch.maximum(sA_tan, sB_tan).clamp(min=_NUM_EPS))
                & ((tan_diff_t * iso_diff_t) > 0.0)
                & (tan_diff_t.abs() >= CONTRAST_SNR_GATE * torch.sqrt(t_eq_ng_tan.clamp(min=_NUM_EPS)) * t_sg_p)
            )
            t_prof_tex = torch.where(t_tan_step_ok[:, None], t_prof_tex_tan, t_prof_tex_iso)
            t_prof_tex_sqrt = torch.where(t_tan_step_ok[:, None], t_prof_sqrt_tan, t_prof_sqrt_iso)
            t_eq_noise_gain = torch.where(t_tan_step_ok, t_eq_ng_tan, t_eq_ng_iso)
            t_sg_tex_prof = torch.where(t_tan_step_ok, t_sg_tex_tan, t_sg_tex_iso)
            t_tex_spatial_var = torch.where(
                t_tan_step_ok,
                torch.full((n_ut,), float(tan_spatial_var), dtype=torch.float32, device=dev),
                torch.full((n_ut,), float(tex_spatial_var), dtype=torch.float32, device=dev),
            )
        else:
            t_tan_step_ok = torch.zeros(n_ut, dtype=torch.bool, device=dev)
            t_prof_tex = t_prof_tex_iso
            t_prof_tex_sqrt = t_prof_sqrt_iso
            t_eq_noise_gain = t_eq_ng_iso
            t_sg_tex_prof = t_sg_tex_iso
            t_tex_spatial_var = torch.full((n_ut,), float(tex_spatial_var), dtype=torch.float32, device=dev)

        if use_coarse_tex_env:
            t_pool_luma = t_macro_luma_ok & t_luma_textured
        else:
            t_pool_luma = torch.zeros(n_ut, dtype=torch.bool, device=dev)
        t_prof_luma_eff = torch.where(t_pool_luma[:, None], t_prof_luma_pooled, t_prof_luma)
        t_luma_tan_se_p = torch.sqrt((m_tv_sum / m_w_safe).clamp(min=0.0) / t_n_indep_p)
        t_sg_luma_eff = torch.where(
            t_pool_luma,
            torch.maximum(t_sg_p / torch.sqrt(t_n_indep_p), t_luma_tan_se_p),
            t_sg_luma_prof,
        )
        t_luma_tan_se_eff = torch.where(t_pool_luma, t_luma_tan_se_p, t_luma_tan_se)
        prof_luma_b = t_prof_luma_eff[inv_t]
        sg_luma_prof = t_sg_luma_eff[inv_t]
        luma_tan_se_px = t_luma_tan_se_eff[inv_t]
        seg_ok = seg_ok & t_has_seg[inv_t]

        # ---- Gate 2 & Edge-width measurement (exact same limits & gates as run_edge_blur_order) ----
        luma_left = prof_luma_b[:, :outer_n].mean(dim=1)
        luma_right = prof_luma_b[:, -outer_n:].mean(dim=1)
        luma_step = (luma_right - luma_left).abs()
        luma_noise_eff = torch.maximum(sg_b, luma_tan_se_px)
        has_macro_luma_step = (luma_step >= CONTRAST_SNR_GATE * luma_noise_eff.clamp(min=_NUM_EPS)) & t_macro_luma_ok[inv_t]

        r_near = min(rn_eff, max(outer_n + 2, rn_eff // 2))
        t_near_l = t_prof_luma[:, rn_eff - r_near : rn_eff - r_near + outer_n].mean(dim=1)
        t_near_r = t_prof_luma[:, rn_eff + r_near - outer_n + 1 : rn_eff + r_near + 1].mean(dim=1)
        t_loc_diff_out = t_prof_luma[:, -outer_n:].mean(dim=1) - t_prof_luma[:, :outer_n].mean(dim=1)
        t_loc_diff_near = t_near_r - t_near_l
        t_loc_step = torch.maximum(t_loc_diff_out.abs(), t_loc_diff_near.abs())
        t_loc_tan_std = torch.sqrt(t_tan_var.clamp(min=0.0))
        loc_luma_noise = torch.maximum(sg_b, t_luma_tan_se[inv_t])
        has_local_bw_step = (
            (~t_macro_luma_ok[inv_t])
            & (t_loc_step[inv_t] >= CONTRAST_SNR_GATE * loc_luma_noise.clamp(min=_NUM_EPS))
            & (t_loc_step[inv_t] >= CONTRAST_SNR_GATE * t_loc_tan_std[inv_t])
        )
        has_luma_step = has_macro_luma_step

        # Evaluate 1D edge blur ONCE per unique tile (~100x faster than N_bnd!)
        t_sig_luma, t_sig_zs_l, t_sig_ez_l, _, _, t_snr_luma_ok = _measure_1d_edge_blur(
            t_prof_luma_eff, t_sg_luma_eff, sigma_1=EDGE_PROFILE_SIGMA_1, sigma_r=EDGE_PROFILE_SIGMA_R, method=method
        )
        sig_luma = t_sig_luma[inv_t]
        sig_zs_l = t_sig_zs_l[inv_t]
        sig_ez_l = t_sig_ez_l[inv_t]
        snr_luma_ok = t_snr_luma_ok[inv_t]
        use_luma_1d = has_luma_step & snr_luma_ok

        tex_left = t_prof_tex_sqrt[inv_t, :outer_n].mean(dim=1)
        tex_right = t_prof_tex_sqrt[inv_t, -outer_n:].mean(dim=1)
        tex_step = (tex_right - tex_left).abs()
        t_sig_tex_raw, t_sig_zs_t_raw, t_sig_ez_t_raw, _, _, t_snr_tex_ok = _measure_1d_edge_blur(
            t_prof_tex, t_sg_tex_prof, sigma_1=EDGE_PROFILE_SIGMA_1, sigma_r=EDGE_PROFILE_SIGMA_R, method=method
        )
        sig_tex_raw = t_sig_tex_raw[inv_t]
        sig_zs_t_raw = t_sig_zs_t_raw[inv_t]
        sig_ez_t_raw = t_sig_ez_t_raw[inv_t]
        snr_tex_ok = t_snr_tex_ok[inv_t]
        tex_svar_px = t_tex_spatial_var[inv_t]
        sig_tex = torch.sqrt((sig_tex_raw * sig_tex_raw - tex_svar_px).clamp(min=0.0))
        sig_zs_t = torch.sqrt((sig_zs_t_raw * sig_zs_t_raw - tex_svar_px).clamp(min=0.0))
        sig_ez_t = torch.sqrt((sig_ez_t_raw * sig_ez_t_raw - tex_svar_px).clamp(min=0.0))
        tex_noise_floor = CONTRAST_SNR_GATE * torch.sqrt(t_eq_noise_gain[inv_t].clamp(min=_NUM_EPS)) * sg_b
        tan_tex_ready = (
            t_tan_step_ok[inv_t]
            & snr_tex_ok
            & (tex_step >= tex_noise_floor.clamp(min=_NUM_EPS))
            & torch.isfinite(sig_tex)
        )

        if bw_active is not None:
            bw_edge_search_r = 2 if wide_bw_search else EDGE_PEAK_SEARCH_RADIUS_PX
            bw_edge_w, _bw_edge_c, bw_edge_mot_sig, bw_edge_ok, bw_edge_swamped = _sample_bw_edges_on_boundary(
                bw_active, by_b, bx_b, ny_b, nx_b, inv_t, n_ut, dev, search_radius=bw_edge_search_r
            )
            # Point 7 total-blur readout across the EXACT SAME outline points (no motion deconv, no abstention!)
            bw_raw_w, _bw_raw_c, bw_raw_ok = _sample_bw_raw_edges_on_boundary(
                bw_active, by_b, bx_b, ny_b, nx_b, inv_t, n_ut, dev, search_radius=2
            )
            bw_has_mot_deconv = bw_edge_mot_sig > _NUM_EPS
            use_bw_macro = (
                bw_edge_ok
                & has_macro_luma_step
                & (method != "elder_zucker")
                & ((~t_pool_luma[inv_t]) | bw_has_mot_deconv)
            )
            suppress_tex_crossing = torch.zeros(n_b, dtype=torch.bool, device=dev)
            if bool(has_local_bw_step.any()) and (method != "elder_zucker"):
                bw_w_s, _, bw_m_s, bw_ok_s, _ = _sample_bw_edges_on_boundary(
                    bw_active, by_b, bx_b, ny_b, nx_b, inv_t, n_ut, dev,
                    search_radius=bw_edge_search_r, min_cos=EDGE_NORMAL_ALIGN_STRICT_COS_MIN,
                )
                use_bw_local_raw = bw_ok_s & has_local_bw_step
                if use_coarse_tex_env:
                    bw_hi_side = torch.maximum(sig_a_b, sig_b_b)
                    bw_compressed = (
                        tan_tex_ready
                        & (bw_m_s <= _NUM_EPS)
                        & (sig_tex >= (1.0 + MIN_OPTICAL_SIGMA_REL) * bw_w_s.clamp(min=_NYQUIST_HALF_PX))
                        & ((sig_tex - bw_w_s) >= MIN_OPTICAL_SIGMA_DIFF_PX)
                        & torch.isfinite(bw_hi_side)
                        & (sig_tex >= bw_hi_side)
                    )
                    use_bw_local_raw = use_bw_local_raw & (~bw_compressed)
                    t_loc_bw_cnt = _det_index_add(n_ut, inv_t, (use_bw_local_raw & seg_ok).float())
                    m_lbw_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
                    for i0 in range(0, n_ut, chunk_sz):
                        i1 = min(n_ut, i0 + chunk_sz)
                        j_lo = int(torch.searchsorted(ut_pid, ut_pid[i0], right=False).item())
                        j_hi = int(torch.searchsorted(ut_pid, ut_pid[i1 - 1], right=True).item())
                        same_p = ut_pid[i0:i1, None] == ut_pid[None, j_lo:j_hi]
                        dy_c = ut_y[i0:i1, None] - ut_y[None, j_lo:j_hi]
                        dx_c = ut_x[i0:i1, None] - ut_x[None, j_lo:j_hi]
                        dist2_c = dy_c * dy_c + dx_c * dx_c
                        cos_c = t_nx_u[i0:i1, None] * t_nx_u[None, j_lo:j_hi] + t_ny_u[i0:i1, None] * t_ny_u[None, j_lo:j_hi]
                        nb_ok_c = same_p & (dist2_c <= r_pool_t2) & (cos_c >= SHARP_PIXEL_ORIENT_COS_MIN) & t_has_seg[None, j_lo:j_hi]
                        m_lbw_sum[i0:i1] = _det_matmul(nb_ok_c.float(), t_loc_bw_cnt[j_lo:j_hi, None])[:, 0]
                    t_local_bw_maj = (m_lbw_sum >= (_NYQUIST_HALF_PX * m_w_safe)) & (m_w_sum > 0.0) & (~t_macro_luma_ok)
                    contour_bw_maj_px = t_local_bw_maj[inv_t]
                    use_bw_local = use_bw_local_raw & contour_bw_maj_px
                    suppress_tex_crossing = contour_bw_maj_px & (~use_bw_local)
                else:
                    use_bw_local = use_bw_local_raw
                bw_edge_w = torch.where(use_bw_local & (~use_bw_macro), bw_w_s, bw_edge_w)
                bw_edge_mot_sig = torch.where(use_bw_local & (~use_bw_macro), bw_m_s, bw_edge_mot_sig)
                use_bw_edge = use_bw_macro | use_bw_local
            else:
                use_bw_edge = use_bw_macro
        else:
            bw_edge_w = torch.full((n_b,), float("nan"), dtype=torch.float32, device=dev)
            bw_edge_mot_sig = torch.zeros(n_b, dtype=torch.float32, device=dev)
            bw_edge_swamped = torch.zeros(n_b, dtype=torch.bool, device=dev)
            use_bw_edge = torch.zeros(n_b, dtype=torch.bool, device=dev)
            suppress_tex_crossing = torch.zeros(n_b, dtype=torch.bool, device=dev)
            bw_raw_w = torch.full((n_b,), float("nan"), dtype=torch.float32, device=dev)
            bw_raw_ok = torch.zeros(n_b, dtype=torch.bool, device=dev)

        use_luma = use_bw_edge | (use_luma_1d & (~(bw_edge_swamped & apply_motion_gate)))
        use_tex = (
            (~use_luma)
            & (~suppress_tex_crossing)
            & (~(bw_edge_swamped & apply_motion_gate))
            & (tex_step >= tex_noise_floor.clamp(min=_NUM_EPS))
            & snr_tex_ok
        )
        gate_contrast_ok = use_luma | use_tex
        sig_luma_eff = torch.where(use_bw_edge, bw_edge_w, sig_luma)
        sig_zs_l_eff = torch.where(use_bw_edge, bw_edge_w, sig_zs_l)
        sig_ez_l_eff = torch.where(use_bw_edge, torch.where(torch.isfinite(sig_ez_l), sig_ez_l, bw_edge_w), sig_ez_l)
        sig_meas = torch.where(use_luma, sig_luma_eff, sig_tex)
        sig_zs_m = torch.where(use_luma, sig_zs_l_eff, sig_zs_t)
        sig_ez_m = torch.where(use_luma, sig_ez_l_eff, sig_ez_t)

        # ---- Gate 3: Plain / unmeasurable side ----
        gate_plain_ok = (
            val_a_b & val_b_b & torch.isfinite(sig_a_b) & torch.isfinite(sig_b_b)
            & (conf_a_b >= FOCUS_MIN_CONFIDENCE) & (conf_b_b >= FOCUS_MIN_CONFIDENCE)
        )
        sig_a_s = torch.where(gate_plain_ok, sig_a_b, torch.ones_like(sig_a_b))
        sig_b_s = torch.where(gate_plain_ok, sig_b_b, torch.ones_like(sig_b_b))

        # ---- Gate 1: Equal sharpness ----
        delta_sig_opt = (sig_a_s - sig_b_s).abs()
        min_sig_ab = torch.minimum(sig_a_s, sig_b_s).clamp(min=_NYQUIST_HALF_PX)
        rel_sig_gap = delta_sig_opt / min_sig_ab
        if fm.sigma_px is not None:
            gate_sharp_diff_ok = (delta_sig_opt >= MIN_OPTICAL_SIGMA_DIFF_PX) & (rel_sig_gap >= MIN_OPTICAL_SIGMA_REL)
        else:
            gate_sharp_diff_ok = (
                ((inf_a_b - inf_b_b).abs() >= FOCUS_CHANGE_THRESHOLD)
                & (delta_sig_opt >= MIN_OPTICAL_SIGMA_DIFF_PX)
                & (rel_sig_gap >= MIN_OPTICAL_SIGMA_REL)
            )

        # ---- Gate 4: Motion blur across edge ----
        flow_fin = torch.isfinite(vax_b) & torch.isfinite(vay_b) & torch.isfinite(vbx_b) & torch.isfinite(vby_b)
        vax_s = torch.where(flow_fin, vax_b, torch.zeros_like(vax_b))
        vay_s = torch.where(flow_fin, vay_b, torch.zeros_like(vay_b))
        vbx_s = torch.where(flow_fin, vbx_b, torch.zeros_like(vbx_b))
        vby_s = torch.where(flow_fin, vby_b, torch.zeros_like(vby_b))
        mot_len_a = tau * (vax_s * nx_b + vay_s * ny_b).abs()
        mot_len_b = tau * (vbx_s * nx_b + vby_s * ny_b).abs()
        sig_mot_a = mot_len_a / BOX_PSF_STD_DIVISOR
        sig_mot_b = mot_len_b / BOX_PSF_STD_DIVISOR

        if apply_motion_gate:
            bw_deconv_edge = (
                use_bw_edge
                & (bw_edge_mot_sig > _NUM_EPS)
                & (bw_edge_mot_sig >= _NYQUIST_HALF_PX * torch.maximum(sig_mot_a, sig_mot_b))
            )
            sig_pred_a = torch.where(bw_deconv_edge, sig_a_s, torch.sqrt(sig_a_s * sig_a_s + sig_mot_a * sig_mot_a))
            sig_pred_b = torch.where(bw_deconv_edge, sig_b_s, torch.sqrt(sig_b_s * sig_b_s + sig_mot_b * sig_mot_b))
            pred_gap = (sig_pred_a - sig_pred_b).abs()
            gate_motion_quad = (
                flow_fin
                & (torch.maximum(mot_len_a, mot_len_b) < delta_sig_opt)
                & (pred_gap >= torch.maximum(0.5 * delta_sig_opt, torch.full_like(delta_sig_opt, MIN_OPTICAL_SIGMA_DIFF_PX)))
            )
            gate_motion_ok = (~bw_edge_swamped) & torch.where(bw_deconv_edge, flow_fin, gate_motion_quad)
        else:
            sig_pred_a = sig_a_s
            sig_pred_b = sig_b_s
            pred_gap = delta_sig_opt
            gate_motion_ok = torch.ones(n_b, dtype=torch.bool, device=dev)

        d_a = (sig_meas - sig_pred_a).abs()
        d_b = (sig_meas - sig_pred_b).abs()
        signed_aff = ((d_b - d_a) / pred_gap.clamp(min=_NUM_EPS)).clamp(-1.0, 1.0)
        gate_unambiguous = signed_aff.abs() >= EDGE_ORDER_AMBIGUITY_MARGIN

        if method == "both":
            aff_zs = (((sig_zs_m - sig_pred_b).abs() - (sig_zs_m - sig_pred_a).abs()) / pred_gap.clamp(min=_NUM_EPS)).clamp(-1.0, 1.0)
            aff_ez = (((sig_ez_m - sig_pred_b).abs() - (sig_ez_m - sig_pred_a).abs()) / pred_gap.clamp(min=_NUM_EPS)).clamp(-1.0, 1.0)
            disagree = (sig_zs_m - sig_ez_m).abs() / pred_gap.clamp(min=_NUM_EPS)
            opp_sign = (aff_zs * aff_ez) < 0.0
            one_uncertain = (aff_zs.abs() < EDGE_ORDER_AMBIGUITY_MARGIN) | (aff_ez.abs() < EDGE_ORDER_AMBIGUITY_MARGIN)
            methods_conflict = (~use_bw_edge) & (
                (opp_sign & (disagree >= EDGE_ORDER_AMBIGUITY_MARGIN))
                | (one_uncertain & (disagree >= MIN_OPTICAL_SIGMA_REL))
            )
            gate_unambiguous = gate_unambiguous & (~methods_conflict)
            agree_w = torch.where(use_bw_edge, torch.ones_like(signed_aff), (1.0 - 0.5 * disagree).clamp(0.25, 1.0))
        else:
            agree_w = torch.ones_like(signed_aff)

        # Ordered hierarchical per-point silence reasons (Point 6: exact 1-to-1 with abstain_reasons!)
        sil_b = torch.zeros(n_b, dtype=torch.int8, device=dev)
        ok_so_far = torch.ones(n_b, dtype=torch.bool, device=dev)

        r_plain = ok_so_far & (~gate_plain_ok)
        sil_b = torch.where(r_plain, torch.full_like(sil_b, int(SilenceReason.PLAIN_SIDE)), sil_b)
        abstain_reasons["plain_side"] += int(r_plain.sum().item())
        ok_so_far = ok_so_far & gate_plain_ok

        r_equal = ok_so_far & (~gate_sharp_diff_ok)
        sil_b = torch.where(r_equal, torch.full_like(sil_b, int(SilenceReason.EQUAL_SHARPNESS)), sil_b)
        abstain_reasons["equal_sharpness"] += int(r_equal.sum().item())
        ok_so_far = ok_so_far & gate_sharp_diff_ok

        r_mot = ok_so_far & (~gate_motion_ok)
        sil_b = torch.where(r_mot, torch.full_like(sil_b, int(SilenceReason.MOTION_BLUR_ACROSS_EDGE)), sil_b)
        abstain_reasons["motion_blur_across_edge"] += int(r_mot.sum().item())
        ok_so_far = ok_so_far & gate_motion_ok

        r_seg = ok_so_far & (~seg_ok) & (~use_bw_edge)
        sil_b = torch.where(r_seg, torch.full_like(sil_b, int(SilenceReason.INSUFFICIENT_SEGMENT)), sil_b)
        abstain_reasons["insufficient_segment"] += int(r_seg.sum().item())
        ok_so_far = ok_so_far & (seg_ok | use_bw_edge)

        r_con = ok_so_far & (~gate_contrast_ok)
        sil_b = torch.where(r_con, torch.full_like(sil_b, int(SilenceReason.LOW_CONTRAST)), sil_b)
        abstain_reasons["low_contrast"] += int(r_con.sum().item())
        ok_so_far = ok_so_far & gate_contrast_ok

        r_amb = ok_so_far & (~gate_unambiguous)
        sil_b = torch.where(r_amb, torch.full_like(sil_b, int(SilenceReason.AMBIGUOUS_WIDTH)), sil_b)
        abstain_reasons["ambiguous_width"] += int(r_amb.sum().item())
        px_valid_vote = ok_so_far & gate_unambiguous & torch.isfinite(sig_meas) & torch.isfinite(signed_aff)
        r_nonfin = ok_so_far & gate_unambiguous & (~px_valid_vote)
        sil_b = torch.where(r_nonfin, torch.full_like(sil_b, int(SilenceReason.AMBIGUOUS_WIDTH)), sil_b)

        px_conf_raw = (signed_aff.abs() * torch.minimum(conf_a_b, conf_b_b) * agree_w).clamp(0.0, 1.0)
        px_conf = torch.where(px_valid_vote & torch.isfinite(px_conf_raw), px_conf_raw, torch.zeros_like(signed_aff))
        px_signed_w = torch.where(px_valid_vote & torch.isfinite(px_conf_raw), torch.sign(signed_aff) * px_conf, torch.zeros_like(px_conf))

        # Deterministic tile pooling (Point 8)
        t_cnt = _det_index_add(n_ut, inv_t, px_valid_vote.float())
        t_signed_sum = _det_index_add(n_ut, inv_t, px_signed_w)
        t_abs_sum = _det_index_add(n_ut, inv_t, px_conf)

        t_enough = t_cnt >= float(EDGE_ORDER_MIN_SEGMENT_PX)
        t_norm_score = torch.where(t_abs_sum > _NUM_EPS, t_signed_sum / t_abs_sum.clamp(min=_NUM_EPS), torch.zeros_like(t_abs_sum))
        t_mean_conf = torch.where(t_cnt > 0.0, t_signed_sum.abs() / t_cnt.clamp(min=1.0), torch.zeros_like(t_cnt))
        t_vote_ok = t_enough & (t_norm_score.abs() >= EDGE_ORDER_AMBIGUITY_MARGIN)
        t_vote = torch.where(
            t_vote_ok,
            torch.where(t_norm_score > 0.0, torch.ones(n_ut, dtype=torch.int8, device=dev), -torch.ones(n_ut, dtype=torch.int8, device=dev)),
            torch.zeros(n_ut, dtype=torch.int8, device=dev),
        )
        t_conf = torch.where(t_vote_ok, t_mean_conf.clamp(0.0, 1.0), torch.zeros_like(t_mean_conf))

        px_dropped_seg = px_valid_vote & (~t_enough[inv_t])
        px_dropped_amb = px_valid_vote & t_enough[inv_t] & (~t_vote_ok[inv_t])
        sil_b = torch.where(px_dropped_seg, torch.full_like(sil_b, int(SilenceReason.INSUFFICIENT_SEGMENT)), sil_b)
        sil_b = torch.where(px_dropped_amb, torch.full_like(sil_b, int(SilenceReason.AMBIGUOUS_WIDTH)), sil_b)
        abstain_reasons["insufficient_segment"] += int(px_dropped_seg.sum().item())
        abstain_reasons["ambiguous_width"] += int(px_dropped_amb.sum().item())

        px_vote_all[idx_b] = torch.where(px_valid_vote, t_vote[inv_t], torch.zeros(n_b, dtype=torch.int8, device=dev))
        px_conf_all[idx_b] = torch.where(px_valid_vote, t_conf[inv_t], torch.zeros(n_b, dtype=torch.float32, device=dev))
        px_sig_all[idx_b] = sig_meas
        px_sil_all[idx_b] = sil_b

        # ---- Point 7: Second reading of the EXACT SAME points — total blur INCLUDING motion blur (NO decision!) ----
        use_tex_nomot = (~bw_raw_ok) & (~use_luma_1d) & (tex_step >= tex_noise_floor.clamp(min=_NUM_EPS)) & snr_tex_ok
        tot_edge_ok = bw_raw_ok | use_luma_1d | use_tex_nomot
        sig_tot_edge = torch.where(bw_raw_ok, bw_raw_w, torch.where(use_luma_1d, sig_luma, sig_tex))
        tot_plain_ok = (
            val_a_tb & val_b_tb & torch.isfinite(sig_a_tb) & torch.isfinite(sig_b_tb)
            & (conf_a_tb >= FOCUS_MIN_CONFIDENCE) & (conf_b_tb >= FOCUS_MIN_CONFIDENCE)
        )
        sig_at_s = torch.where(tot_plain_ok, sig_a_tb, torch.ones_like(sig_a_tb))
        sig_bt_s = torch.where(tot_plain_ok, sig_b_tb, torch.ones_like(sig_b_tb))
        delta_tot = (sig_at_s - sig_bt_s).abs()
        min_tot_ab = torch.minimum(sig_at_s, sig_bt_s).clamp(min=_NYQUIST_HALF_PX)
        tot_diff_ok = (delta_tot >= MIN_OPTICAL_SIGMA_DIFF_PX) & ((delta_tot / min_tot_ab) >= MIN_OPTICAL_SIGMA_REL)
        da_t = (sig_tot_edge - sig_at_s).abs()
        db_t = (sig_tot_edge - sig_bt_s).abs()
        aff_tot = ((db_t - da_t) / delta_tot.clamp(min=_NUM_EPS)).clamp(-1.0, 1.0)
        tot_unamb = aff_tot.abs() >= EDGE_ORDER_AMBIGUITY_MARGIN
        px_tot_valid = (
            tot_plain_ok & tot_diff_ok & tot_edge_ok & (seg_ok | bw_raw_ok) & tot_unamb
            & torch.isfinite(sig_tot_edge) & torch.isfinite(aff_tot)
        )
        px_tot_c_raw = (aff_tot.abs() * torch.minimum(conf_a_tb, conf_b_tb)).clamp(0.0, 1.0)
        px_tot_c = torch.where(px_tot_valid & torch.isfinite(px_tot_c_raw), px_tot_c_raw, torch.zeros_like(aff_tot))
        px_tot_sw = torch.where(px_tot_valid & torch.isfinite(px_tot_c_raw), torch.sign(aff_tot) * px_tot_c, torch.zeros_like(px_tot_c))

        tt_cnt = _det_index_add(n_ut, inv_t, px_tot_valid.float())
        tt_ssum = _det_index_add(n_ut, inv_t, px_tot_sw)
        tt_asum = _det_index_add(n_ut, inv_t, px_tot_c)
        tt_en = tt_cnt >= float(EDGE_ORDER_MIN_SEGMENT_PX)
        tt_ns = torch.where(tt_asum > _NUM_EPS, tt_ssum / tt_asum.clamp(min=_NUM_EPS), torch.zeros_like(tt_asum))
        tt_mc = torch.where(tt_cnt > 0.0, tt_ssum.abs() / tt_cnt.clamp(min=1.0), torch.zeros_like(tt_cnt))
        tt_ok = tt_en & (tt_ns.abs() >= EDGE_ORDER_AMBIGUITY_MARGIN)
        tt_v = torch.where(
            tt_ok,
            torch.where(tt_ns > 0.0, torch.ones(n_ut, dtype=torch.int8, device=dev), -torch.ones(n_ut, dtype=torch.int8, device=dev)),
            torch.zeros(n_ut, dtype=torch.int8, device=dev),
        )
        tt_c = torch.where(tt_ok, tt_mc.clamp(0.0, 1.0), torch.zeros_like(tt_mc))

        px_tot_vote_all[idx_b] = torch.where(px_tot_valid, tt_v[inv_t], torch.zeros(n_b, dtype=torch.int8, device=dev))
        px_tot_conf_all[idx_b] = torch.where(px_tot_valid, tt_c[inv_t], torch.zeros(n_b, dtype=torch.float32, device=dev))
        px_tot_sig_all[idx_b] = sig_tot_edge

    n_voted = int((px_vote_all != 0).sum().item())
    n_tot_voted = int((px_tot_vote_all != 0).sum().item())
    n_active_tiles = int(active_tiles.sum().item())
    return OutlinePointMeasurements(
        y=by_idx,
        x=bx_idx,
        ny=ny,
        nx=nx,
        sigma_edge=px_sig_all,
        vote=px_vote_all,
        confidence=px_conf_all,
        silence_reason=px_sil_all,
        total_blur_vote=px_tot_vote_all,
        total_blur_confidence=px_tot_conf_all,
        total_blur_sigma_edge=px_tot_sig_all,
        total_blur_sigma_side0=sig_a_tot,
        total_blur_sigma_side1=sig_b_tot,
        active_tiles=active_tiles,
        abstain_reasons=abstain_reasons,
        side_0_label=side_a_lbl,
        side_1_label=side_b_lbl,
        sigma_side0=sig_a_out,
        sigma_side1=sig_b_out,
        spread_side0=spread_a_out,
        spread_side1=spread_b_out,
        diagnostics={
            "label_free": bool(lbl is None),
            "n_pieces": K if lbl is not None else 0,
            "n_boundary_px": n_bnd,
            "n_voted_px": n_voted,
            "n_total_blur_voted_px": n_tot_voted,
            "n_buckets": len(bucket_keys),
            "active_tile_count": n_active_tiles,
            "total_tile_count": n_total_tiles,
            "active_tile_frac": float(n_active_tiles) / float(max(n_total_tiles, 1)),
            "method": method,
            "apply_motion_gate": bool(apply_motion_gate),
        },
    )


def aggregate_outline_votes_by_piece(
    outline_points: OutlinePointMeasurements,
    side_a_label: Optional[torch.Tensor] = None,
    side_b_label: Optional[torch.Tensor] = None,
    *,
    piece_labels: Optional[torch.Tensor] = None,
    num_pieces: Optional[int] = None,
    tile_size: int = OUTLINE_TILE_PX,
) -> MultiPieceEdgeBlurOrderOutput:
    """Change Log #52 Point 6 ("measure first, things second"): sum per-point votes by piece label!

    Labels ONLY enter here. Deterministically aggregates optical votes, Point 7 total-blur votes
    (diagnostic only), and Point 6 opposite-stretch split-candidate metrics per piece via `_det_index_add`.
    """
    dev = outline_points.y.device
    n_bnd = int(outline_points.y.numel())

    sa = side_a_label if side_a_label is not None else outline_points.side_0_label
    sb = side_b_label if side_b_label is not None else outline_points.side_1_label
    if sa is None:
        if piece_labels is None:
            raise ValueError("aggregate_outline_votes_by_piece requires side_a_label, outline_points.side_0_label, or piece_labels")
        lbl_t = piece_labels.to(dev).to(torch.int32)
        H4, W4 = lbl_t.shape
        if n_bnd > 0:
            y_a = torch.clamp(torch.round(outline_points.y.float() - outline_points.ny).long(), 0, H4 - 1)
            x_a = torch.clamp(torch.round(outline_points.x.float() - outline_points.nx).long(), 0, W4 - 1)
            sa_raw = lbl_t[outline_points.y, outline_points.x]
            sa = torch.where(sa_raw > 0, sa_raw, lbl_t[y_a, x_a])
            if sb is None:
                y_b = torch.clamp(torch.round(outline_points.y.float() + outline_points.ny).long(), 0, H4 - 1)
                x_b = torch.clamp(torch.round(outline_points.x.float() + outline_points.nx).long(), 0, W4 - 1)
                sb = lbl_t[y_b, x_b]
        else:
            sa = torch.zeros(0, dtype=torch.int32, device=dev)
            sb = torch.zeros(0, dtype=torch.int32, device=dev)
    else:
        sa = sa.to(dev).to(torch.int32)
        sb = sb.to(dev).to(torch.int32) if sb is not None else torch.zeros_like(sa)

    if num_pieces is not None:
        K = max(0, int(num_pieces))
    elif piece_labels is not None:
        K = max(0, int(piece_labels.max().item())) if piece_labels.numel() > 0 else 0
    elif n_bnd > 0:
        K = max(0, int(sa.max().item()))
    else:
        K = 0

    if K == 0 or n_bnd == 0:
        z_i8 = torch.zeros(K, dtype=torch.int8, device=dev)
        z_i64 = torch.zeros(K, dtype=torch.int64, device=dev)
        z_f32 = torch.zeros(K, dtype=torch.float32, device=dev)
        z_b = torch.zeros(K, dtype=torch.bool, device=dev)
        return MultiPieceEdgeBlurOrderOutput(
            piece_vote=z_i8,
            piece_net_margin=z_f32,
            piece_outline_px=z_i64,
            piece_vote_pos_px=z_i64.clone(),
            piece_vote_neg_px=z_i64.clone(),
            piece_w_pos=z_f32.clone(),
            piece_w_neg=z_f32.clone(),
            boundary_y=outline_points.y,
            boundary_x=outline_points.x,
            side_a_label=sa,
            side_b_label=sb,
            px_vote=outline_points.vote,
            px_confidence=outline_points.confidence,
            px_sigma_edge=outline_points.sigma_edge,
            active_tiles=outline_points.active_tiles,
            abstain_reasons=dict(outline_points.abstain_reasons),
            diagnostics={**outline_points.diagnostics, "n_pieces": K},
            outline_points=outline_points,
            px_silence_reason=outline_points.silence_reason,
            piece_longest_pos_stretch_px=z_i64.clone(),
            piece_longest_neg_stretch_px=z_i64.clone(),
            piece_has_opposite_stretches=z_b,
            piece_total_blur_vote=z_i8.clone(),
            piece_total_blur_margin=z_f32.clone(),
            piece_total_blur_pos_px=z_i64.clone(),
            piece_total_blur_neg_px=z_i64.clone(),
            px_total_blur_vote=outline_points.total_blur_vote,
            px_total_blur_confidence=outline_points.total_blur_confidence,
            px_total_blur_sigma_edge=outline_points.total_blur_sigma_edge,
        )

    # Filter strictly to points belonging to pieces 1..K (and flip sign cleanly if a label-free point
    # had its piece on Side 1 instead of Side 0!)
    on_s0 = (sa >= 1) & (sa <= K)
    on_s1 = (~on_s0) & (sb >= 1) & (sb <= K)
    valid_pt = on_s0 | on_s1
    if bool(valid_pt.all()) and bool(on_s0.all()):
        p_idx = (sa - 1).long()
        v_opt = outline_points.vote
        c_opt = outline_points.confidence
        v_tot = outline_points.total_blur_vote
        c_tot = outline_points.total_blur_confidence
        by_v = outline_points.y
        bx_v = outline_points.x
    else:
        vi = torch.nonzero(valid_pt, as_tuple=True)[0]
        use_s0 = on_s0[vi]
        p_lbl = torch.where(use_s0, sa[vi], sb[vi])
        sgn = torch.where(use_s0, torch.ones(vi.numel(), dtype=torch.int8, device=dev), -torch.ones(vi.numel(), dtype=torch.int8, device=dev))
        p_idx = (p_lbl - 1).long()
        v_opt = (outline_points.vote[vi] * sgn).to(torch.int8)
        c_opt = outline_points.confidence[vi]
        v_tot = (outline_points.total_blur_vote[vi] * sgn).to(torch.int8)
        c_tot = outline_points.total_blur_confidence[vi]
        by_v = outline_points.y[vi]
        bx_v = outline_points.x[vi]

    # Deterministic per-piece optical vote aggregation (Point 8)
    pos_m = v_opt > 0
    neg_m = v_opt < 0
    n_bnd_p = _det_index_add(K, p_idx, torch.ones(int(p_idx.numel()), dtype=torch.int64, device=dev))
    n_pos_p = _det_index_add(K, p_idx, pos_m.long())
    n_neg_p = _det_index_add(K, p_idx, neg_m.long())
    w_pos_p = _det_index_add(K, p_idx, torch.where(pos_m, c_opt, torch.zeros_like(c_opt)))
    w_neg_p = _det_index_add(K, p_idx, torch.where(neg_m, c_opt, torch.zeros_like(c_opt)))
    w_tot_p = w_pos_p + w_neg_p
    net_margin_p = torch.where(w_tot_p > 0.0, (w_pos_p - w_neg_p) / w_tot_p.clamp(min=_NUM_EPS), torch.zeros_like(w_tot_p))
    piece_vote_p = torch.where(
        net_margin_p >= EDGE_ORDER_AMBIGUITY_MARGIN,
        torch.ones(K, dtype=torch.int8, device=dev),
        torch.where(net_margin_p <= -EDGE_ORDER_AMBIGUITY_MARGIN, -torch.ones(K, dtype=torch.int8, device=dev), torch.zeros(K, dtype=torch.int8, device=dev)),
    )

    # Point 6 opposite-stretch (split-candidate) stats per piece (report ONLY, split nothing!)
    lp_np, ln_np, ho_np = _compute_opposite_stretch_stats(
        by_v.detach().cpu().numpy(),
        bx_v.detach().cpu().numpy(),
        p_idx.detach().cpu().numpy(),
        v_opt.detach().cpu().numpy(),
        K,
        tile_size=tile_size,
    )

    # Point 7 per-piece total-blur extra column (NO decision from it!)
    tpos_m = v_tot > 0
    tneg_m = v_tot < 0
    nt_pos_p = _det_index_add(K, p_idx, tpos_m.long())
    nt_neg_p = _det_index_add(K, p_idx, tneg_m.long())
    wt_pos_p = _det_index_add(K, p_idx, torch.where(tpos_m, c_tot, torch.zeros_like(c_tot)))
    wt_neg_p = _det_index_add(K, p_idx, torch.where(tneg_m, c_tot, torch.zeros_like(c_tot)))
    wt_tot_p = wt_pos_p + wt_neg_p
    tot_margin_p = torch.where(wt_tot_p > 0.0, (wt_pos_p - wt_neg_p) / wt_tot_p.clamp(min=_NUM_EPS), torch.zeros_like(wt_tot_p))
    tot_vote_p = torch.where(
        tot_margin_p >= EDGE_ORDER_AMBIGUITY_MARGIN,
        torch.ones(K, dtype=torch.int8, device=dev),
        torch.where(tot_margin_p <= -EDGE_ORDER_AMBIGUITY_MARGIN, -torch.ones(K, dtype=torch.int8, device=dev), torch.zeros(K, dtype=torch.int8, device=dev)),
    )

    return MultiPieceEdgeBlurOrderOutput(
        piece_vote=piece_vote_p,
        piece_net_margin=net_margin_p,
        piece_outline_px=n_bnd_p,
        piece_vote_pos_px=n_pos_p,
        piece_vote_neg_px=n_neg_p,
        piece_w_pos=w_pos_p,
        piece_w_neg=w_neg_p,
        boundary_y=outline_points.y,
        boundary_x=outline_points.x,
        side_a_label=sa,
        side_b_label=sb,
        px_vote=outline_points.vote,
        px_confidence=outline_points.confidence,
        px_sigma_edge=outline_points.sigma_edge,
        active_tiles=outline_points.active_tiles,
        abstain_reasons=dict(outline_points.abstain_reasons),
        diagnostics={**outline_points.diagnostics, "n_pieces": K},
        outline_points=outline_points,
        px_silence_reason=outline_points.silence_reason,
        piece_longest_pos_stretch_px=torch.from_numpy(lp_np).to(dev),
        piece_longest_neg_stretch_px=torch.from_numpy(ln_np).to(dev),
        piece_has_opposite_stretches=torch.from_numpy(ho_np).to(dev),
        piece_total_blur_vote=tot_vote_p,
        piece_total_blur_margin=tot_margin_p,
        piece_total_blur_pos_px=nt_pos_p,
        piece_total_blur_neg_px=nt_neg_p,
        px_total_blur_vote=outline_points.total_blur_vote,
        px_total_blur_confidence=outline_points.total_blur_confidence,
        px_total_blur_sigma_edge=outline_points.total_blur_sigma_edge,
    )


def run_edge_blur_order_multipiece(
    Y_full: torch.Tensor,
    piece_labels: torch.Tensor,
    focus_map: Optional[
        Union[BlurWidthResult, CellBlurGrid, FocusMapData, Mapping[str, Any], torch.Tensor, np.ndarray, bytes, str, os.PathLike]
    ] = None,
    sigma_grain: Union[float, torch.Tensor] = 0.0,
    *,
    num_pieces: Optional[int] = None,
    v_a: Optional[torch.Tensor] = None,
    v_b: Optional[torch.Tensor] = None,
    motion_unit: str = "full_px",
    shutter_duty: float = DEFAULT_SHUTTER_DUTY,
    method: str = "both",
    tile_size: int = OUTLINE_TILE_PX,
    segment_half_len: int = 4,
    profile_half_len: int = 10,
    apply_motion_gate: bool = True,
    quantization_step: float = 0.0,
    intensity_range: Optional[float] = None,
) -> MultiPieceEdgeBlurOrderOutput:
    """Change Log #52 ONE-PASS multi-piece `edge_blur_order`: delegates to `measure_outline_points` + `aggregate_outline_votes_by_piece`."""
    if focus_map is None:
        raise ValueError("run_edge_blur_order_multipiece requires a shared tile-local focus_map / BlurWidthResult")
    pts = measure_outline_points(
        Y_full,
        focus_map=focus_map,
        sigma_grain=sigma_grain,
        piece_labels=piece_labels,
        num_pieces=num_pieces,
        v_a=v_a,
        v_b=v_b,
        motion_unit=motion_unit,
        shutter_duty=shutter_duty,
        method=method,
        tile_size=tile_size,
        segment_half_len=segment_half_len,
        profile_half_len=profile_half_len,
        apply_motion_gate=apply_motion_gate,
        quantization_step=quantization_step,
        intensity_range=intensity_range,
    )
    return aggregate_outline_votes_by_piece(pts, num_pieces=num_pieces, tile_size=tile_size)


# ==============================================================================
# 4. Item 11c — `sharp_pixel` (Connected Fine-Structure Owner Vote Along Rims)
# ==============================================================================
@dataclass
class SharpPixelOutput:
    """Output of Item 11c (`sharp_pixel`): connected fine-structure pixel-owner vote along outlines."""

    owner_vote: torch.Tensor  # (H4, W4) int8: +1 = A is sharp owner, -1 = B is sharp owner, 0 = abstain
    vote_confidence: torch.Tensor  # (H4, W4) float32 in [0, 1]
    structure_response: torch.Tensor  # (H4, W4) float32 tangent-averaged strand SNR above grain floor
    connected_size: torch.Tensor  # (H4, W4) int32 8-connected same-sign component pixel count
    outline_strip_mask: torch.Tensor  # (H4, W4) bool active sharp-vs-blurred outline strip
    active_tiles: torch.Tensor  # (TH, TW) bool sparse active outline tiles
    vote_share: float  # Fraction of eligible strip pixels receiving a sharp-side vote
    abstain_reasons: Dict[str, int]
    card_form: str = SWITCH_CARDS["sharp_pixel"].card_form
    card_ms_est: float = SWITCH_CARDS["sharp_pixel"].card_ms_est
    card_ms_basis: str = SWITCH_CARDS["sharp_pixel"].card_ms_basis
    diagnostics: Dict[str, Any] = field(default_factory=dict)


def _connected_component_sizes_gpu(mask_hw: torch.Tensor, max_passes: int = 0) -> torch.Tensor:
    """Exact pure-PyTorch GPU-friendly 8-connected component size counter (Shiloach-Vishkin).

    Uses tree hooking (`scatter_reduce_(reduce="amin")`) + pointer jumping (`O(log(H*W))` rounds)
    over `int64` flat labels with zero Python pixel loops and zero cv2 dependency. Every pixel in
    any 8-connected component of arbitrary length or topology (including 1-px vertical, diagonal,
    curved, or U-shaped strands of any length) receives its exact total component pixel count.
    """
    H, W = mask_hw.shape
    dev = mask_hw.device
    mask_flat = mask_hw.reshape(-1)
    if not bool(mask_flat.any()):
        return torch.zeros((H, W), dtype=torch.int32, device=dev)

    total_px = H * W
    sentinel = total_px
    flat_ids = torch.arange(total_px, dtype=torch.int64, device=dev)
    sent_t = torch.full((total_px,), sentinel, dtype=torch.int64, device=dev)
    lbl = torch.where(mask_flat, flat_ids, sent_t)
    active_idx = torch.nonzero(mask_flat, as_tuple=True)[0]

    log_px = int(math.ceil(math.log2(max(total_px, 2))))
    max_rounds = max(int(max_passes or 0), 2 * log_px + 4)
    max_jumps = log_px + 2

    for _ in range(max_rounds):
        # Step 1: 8-neighbor minimum label on active pixels
        lbl_2d = lbl.view(H, W)
        pad_l = Fn.pad(lbl_2d[None, None], (1, 1, 1, 1), mode="constant", value=sentinel)[0, 0]
        nbr_min = lbl_2d
        for dy in (0, 1, 2):
            for dx in (0, 1, 2):
                if dy == 1 and dx == 1:
                    continue
                nbr_min = torch.minimum(nbr_min, pad_l[dy : dy + H, dx : dx + W])
        nbr_flat = nbr_min.reshape(-1)

        # Step 2: Shiloach-Vishkin tree hooking (hook current root p=lbl[u] to min neighbor label <= p)
        p_act = lbl[active_idx]
        m_act = nbr_flat[active_idx]
        hooked = lbl.clone()
        hooked.scatter_reduce_(0, p_act, m_act, reduce="amin", include_self=True)
        hooked = torch.where(mask_flat, torch.minimum(hooked, nbr_flat), sent_t)

        # Step 3: Pointer jumping (compress every rooted tree to depth 1 in O(log(depth)) vector lookups)
        cur = hooked
        for _ in range(max_jumps):
            nxt = torch.where(mask_flat, cur[cur.clamp(max=total_px - 1)], sent_t)
            if torch.equal(nxt, cur):
                break
            cur = nxt

        if torch.equal(cur, lbl):
            break
        lbl = cur

    active_labels = lbl[mask_flat]
    counts = torch.bincount(active_labels, minlength=total_px)
    size_flat = torch.where(
        mask_flat,
        counts[lbl.clamp(max=total_px - 1)].to(torch.int32),
        torch.zeros((total_px,), dtype=torch.int32, device=dev),
    )
    return size_flat.view(H, W)


def _hessian_2d_exact_noise_norm(
    sigma_s: float, device: torch.device
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, float, float]:
    """Build separable 2D Gaussian Hessian kernels and return exact white-noise std gain & 5-tap tangent corr."""
    g0 = _gaussian_1d(sigma_s, device)
    g1 = _gaussian_deriv1_1d(sigma_s, device)
    g2 = _gaussian_deriv2_1d(sigma_s, device)
    # Exact 2D L2 norm of separable kernel `g2(x) * g0(y)` is `||g2||_2 * ||g0||_2`
    g0_norm2 = float(torch.dot(g0, g0).item())
    norm_hxx = float((torch.linalg.vector_norm(g2) * math.sqrt(max(g0_norm2, _NUM_EPS))).item())
    # Exact white-noise variance correlation factor of a 5-tap tangent average filtered by g0:
    # Var((1/M) sum_{m=0..M-1} Z_m) = (1/M) * (1 + (2/M) sum_{d=1..M-1} (M - d) R0[d])
    m_taps = 5
    corr_sum = 0.0
    n_k = g0.numel()
    for d in range(1, m_taps):
        if d < n_k:
            r_d = float(torch.dot(g0[:-d], g0[d:]).item()) / max(g0_norm2, _NUM_EPS)
            corr_sum += float(m_taps - d) * r_d
    tangent_corr_5 = 1.0 + (2.0 / float(m_taps)) * corr_sum
    return g0, g1, g2, norm_hxx, tangent_corr_5


def run_sharp_pixel(
    Y_full: torch.Tensor,
    region_a_mask: torch.Tensor,
    focus_map: Union[
        BlurWidthResult, CellBlurGrid, FocusMapData, Mapping[str, Any], torch.Tensor, np.ndarray, bytes, str, os.PathLike
    ],
    sigma_grain: Union[float, torch.Tensor],
    *,
    region_b_mask: Optional[torch.Tensor] = None,
    v_a: Optional[torch.Tensor] = None,
    v_b: Optional[torch.Tensor] = None,
    motion_unit: str = "full_px",
    shutter_duty: float = DEFAULT_SHUTTER_DUTY,
    apply_motion_gate: bool = True,
    motion_speed_gate_px: Optional[float] = None,
    strip_radius_px: int = 8,
    min_connected_px: int = SHARP_PIXEL_MIN_CONNECTED,
    tile_size: int = OUTLINE_TILE_PX,
    quantization_step: float = 0.0,
    order_vote: Optional[Union[torch.Tensor, EdgeBlurOrderOutput]] = None,
) -> SharpPixelOutput:
    """Item 11c (`sharp_pixel`): connected fine-structure owner vote along sharp-vs-blurred outlines.

    Strictly inside the outline strip (`strip_radius_px` around the A/B boundary) where one side is
    clearly sharp and the other clearly blurred (both confident in `BlurWidthResult` / `CellBlurGrid`
    / `kFocusMap`), detects 1-2 px fine structures (hair, lashes, cloth threads) above the shared
    `sigma_grain` floor using:
      1. Steger (1998) small-scale 2D Gaussian Hessian (`sigma = sqrt(3)/2` px) principal curvature
         and sign-invariant nematic double-angle tangent field `(cos 2*theta, sin 2*theta)`;
      2. Two-sided normal ridge prominence (zero on monotonic step edges, high on dark/bright strands);
      3. Tangent-aligned coherent 5-tap strand integration (orientation-gated `|t . t'| >= cos(pi/4)`);
      4. Exact pure-PyTorch Shiloach-Vishkin 8-connected same-sign structure size gate (`>= min_connected_px`);
      5. Blurred-foreground occlusion guard via optional `order_vote` (suppressing sharp background
         bleed-through strictly inside an occluding blurred foreground mask);
      6. Directional strand-normal motion gate (`L_perp_strand = tau * |v_sharp . n_strand|`), allowing
         motion parallel to strands and static sharp hair over fast-moving blurred backgrounds when
         `focus_map` is motion-compensated, while abstaining on perpendicular race smear and reporting
         explicit Rule 4 partial-flow diagnostics.
    """
    Y = Y_full.float()
    if Y.ndim != 2:
        raise ValueError(f"Expected 2D full-res luma Y_full (H4, W4), got shape {tuple(Y.shape)}")
    dev = Y.device
    H4, W4 = Y.shape
    mask_a = region_a_mask.to(dev).bool()
    if mask_a.shape != (H4, W4):
        raise ValueError(f"region_a_mask shape {tuple(mask_a.shape)} != Y_full shape {(H4, W4)}")
    mask_b = (~mask_a) if region_b_mask is None else region_b_mask.to(dev).bool()
    if mask_b.shape != (H4, W4):
        raise ValueError(f"region_b_mask shape {tuple(mask_b.shape)} != Y_full shape {(H4, W4)}")
    if v_a is not None and (v_a.ndim != 3 or v_a.shape[0] < 2):
        raise ValueError(f"Expected v_a motion field shape (2+, H, W), got {tuple(v_a.shape)}")
    if v_b is not None and (v_b.ndim != 3 or v_b.shape[0] < 2):
        raise ValueError(f"Expected v_b motion field shape (2+, H, W), got {tuple(v_b.shape)}")
    if motion_unit not in ("full_px", "half_px"):
        raise ValueError(f"Unknown motion_unit {motion_unit!r}; expected 'full_px' or 'half_px'")
    tau = float(shutter_duty)
    if not math.isfinite(tau) or tau <= 0.0:
        raise ValueError(f"shutter_duty must be finite and > 0.0, got {shutter_duty!r}")
    if motion_speed_gate_px is not None:
        v_gate_in = float(motion_speed_gate_px)
        if math.isnan(v_gate_in) or v_gate_in < 0.0:
            raise ValueError(f"motion_speed_gate_px must be non-NaN and >= 0.0, got {motion_speed_gate_px!r}")
    ts = int(tile_size)
    if ts < 1:
        raise ValueError(f"tile_size must be >= 1, got {tile_size}")
    if int(strip_radius_px) < 1:
        raise ValueError(f"strip_radius_px must be >= 1, got {strip_radius_px}")
    if int(min_connected_px) < 1:
        raise ValueError(f"min_connected_px must be >= 1, got {min_connected_px}")

    ov_sign: Optional[torch.Tensor] = None
    if order_vote is not None:
        ov_raw = order_vote.order_vote if isinstance(order_vote, EdgeBlurOrderOutput) else order_vote
        ov_t = ov_raw.to(dev) if torch.is_tensor(ov_raw) else torch.as_tensor(ov_raw, device=dev)
        if ov_t.ndim != 2 or tuple(ov_t.shape) != (H4, W4):
            raise ValueError(f"order_vote shape {tuple(ov_t.shape)} != Y_full shape {(H4, W4)}")
        if ov_t.is_floating_point():
            ov_f = torch.where(torch.isfinite(ov_t), ov_t, torch.zeros_like(ov_t))
            ov_sign = torch.where(
                ov_f > 0.0,
                torch.ones((H4, W4), dtype=torch.int8, device=dev),
                torch.where(ov_f < 0.0, -torch.ones((H4, W4), dtype=torch.int8, device=dev), torch.zeros((H4, W4), dtype=torch.int8, device=dev)),
            )
        else:
            ov_sign = torch.where(
                ov_t > 0,
                torch.ones((H4, W4), dtype=torch.int8, device=dev),
                torch.where(ov_t < 0, -torch.ones((H4, W4), dtype=torch.int8, device=dev), torch.zeros((H4, W4), dtype=torch.int8, device=dev)),
            )

    sg_valid = _validate_sigma_grain(sigma_grain, dev)
    y_finite_full = torch.isfinite(Y)
    noise_floor = _effective_noise_floor(Y_full, Y[y_finite_full], quantization_step)

    fm = load_focus_map(focus_map, device=dev)
    bw_res: Optional[BlurWidthResult] = (
        fm.blur_width_result if _is_blur_width_result(fm.blur_width_result) else None
    )
    blur_side_motion_compensated = _has_motion_compensated_blur_side(fm)
    r_strip = max(1, min(int(strip_radius_px), int(MAX_RIM_HALF_WIDTH_PX)))
    k_min = max(2, int(min_connected_px))

    v_a_provided = v_a is not None
    v_b_provided = v_b is not None
    motion_fields_provided = v_a_provided or v_b_provided
    partial_motion_fields = v_a_provided != v_b_provided
    sharp_side_motion_missing = False

    def _resolve_motion_gate_status(sharp_missing: bool) -> str:
        if not apply_motion_gate:
            return "disabled_by_caller"
        if not motion_fields_provided:
            return "missing_motion_fields_ungated_assumed_static"
        if partial_motion_fields:
            return (
                "partial_flow_sharp_side_missing_assumed_static"
                if sharp_missing
                else "partial_flow_blur_side_missing_sharp_gated"
            )
        return "active_directional_sharp_side_motion"

    motion_gate_status = _resolve_motion_gate_status(False)
    v_gate_eff = (
        float(motion_speed_gate_px)
        if motion_speed_gate_px is not None
        else (0.5 * FOCUS_SHARP_SIGMA_PX * BOX_PSF_STD_DIVISOR) / tau
    )

    # Strict 4-connected 1-px boundary dilated to outline strip around A/B boundary
    dil_b1 = _dilate_4conn(mask_b)
    dil_a1 = _dilate_4conn(mask_a)
    boundary_1px = (mask_a & dil_b1) | (mask_b & dil_a1)
    k_st = 2 * r_strip + 1
    rs_x = Fn.max_pool2d(boundary_1px[None, None].float(), (1, k_st), 1, (0, r_strip))
    raw_strip = Fn.max_pool2d(rs_x, (k_st, 1), 1, (r_strip, 0))[0, 0] > 0.5
    active_tiles = _active_tile_mask_from_pixels(raw_strip, ts)

    owner_vote = torch.zeros((H4, W4), dtype=torch.int8, device=dev)
    vote_conf = torch.zeros((H4, W4), dtype=torch.float32, device=dev)
    struct_resp = torch.zeros((H4, W4), dtype=torch.float32, device=dev)
    conn_size_map = torch.zeros((H4, W4), dtype=torch.int32, device=dev)
    eligible_strip = torch.zeros((H4, W4), dtype=torch.bool, device=dev)
    abstain_reasons: Dict[str, int] = {
        "plain_side": 0,
        "equal_sharpness": 0,
        "blurred_foreground_occludes": 0,
        "motion_blur_race": 0,
        "below_grain_floor": 0,
        "unconnected_or_isolated": 0,
    }

    if not bool(raw_strip.any()):
        return SharpPixelOutput(
            owner_vote=owner_vote,
            vote_confidence=vote_conf,
            structure_response=struct_resp,
            connected_size=conn_size_map,
            outline_strip_mask=eligible_strip,
            active_tiles=active_tiles,
            vote_share=0.0,
            abstain_reasons=abstain_reasons,
            diagnostics={
                "n_strip_px": 0,
                "n_eligible_px": 0,
                "n_voted_px": 0,
                "apply_motion_gate": bool(apply_motion_gate),
                "v_a_provided": bool(v_a_provided),
                "v_b_provided": bool(v_b_provided),
                "partial_motion_fields": bool(partial_motion_fields),
                "sharp_side_motion_missing": False,
                "blur_side_motion_compensated": bool(blur_side_motion_compensated),
                "order_vote_provided": bool(order_vote is not None),
                "motion_fields_provided": bool(motion_fields_provided),
                "motion_gate_status": motion_gate_status,
                "motion_speed_gate_px": v_gate_eff,
            },
        )

    # Determine focus sharpness of side A and side B across the outline strip (sampling cleanly inside each side)
    signed_m = mask_b.float() - mask_a.float()
    smooth_m = _gaussian_blur_2d(signed_m, 2.0)
    gx_m, gy_m = _sobel_3x3(smooth_m)
    n_norm = torch.sqrt(gx_m * gx_m + gy_m * gy_m).clamp(min=_NUM_EPS)
    nx_map = gx_m / n_norm
    ny_map = gy_m / n_norm

    sy_idx, sx_idx = torch.nonzero(raw_strip, as_tuple=True)
    n_strip = int(sy_idx.numel())
    y0 = sy_idx.float() + 0.5
    x0 = sx_idx.float() + 0.5
    nx_s = nx_map[sy_idx, sx_idx]
    ny_s = ny_map[sy_idx, sx_idx]

    # Step past the strip radius + 1 full cell width into pure side A and side B (fallback 0.5*cell on thin regions)
    ya_in, xa_in, yb_in, xb_in = _step_inside_sides(
        y0, x0, ny_s, nx_s, mask_a, mask_b,
        step_primary=float(r_strip) + float(fm.cell_px),
        step_fallback=float(r_strip) + 0.5 * float(fm.cell_px),
    )

    if bw_res is not None and (int(bw_res.height), int(bw_res.width)) == (H4, W4):
        inf_a, conf_a, val_a, sig_a, inf_b, conf_b, val_b, sig_b = _sample_bw_areas_on_sides(
            bw_res, mask_a, mask_b, y0, x0, ya_in, xa_in, yb_in, xb_in, dev
        )
    else:
        inf_a, conf_a, val_a, sig_a = _sample_focus_on_side(fm, ya_in, xa_in, H4, W4)
        inf_b, conf_b, val_b, sig_b = _sample_focus_on_side(fm, yb_in, xb_in, H4, W4)

    plain_ok = (
        val_a
        & val_b
        & torch.isfinite(sig_a)
        & torch.isfinite(sig_b)
        & (conf_a >= FOCUS_MIN_CONFIDENCE)
        & (conf_b >= FOCUS_MIN_CONFIDENCE)
    )
    sig_a_s = torch.where(plain_ok, sig_a, torch.ones_like(sig_a))
    sig_b_s = torch.where(plain_ok, sig_b, torch.ones_like(sig_b))
    delta_sig = (sig_a_s - sig_b_s).abs()
    min_sig = torch.minimum(sig_a_s, sig_b_s).clamp(min=_NYQUIST_HALF_PX)
    if fm.sigma_px is not None:
        sharp_vs_blur_ok = (delta_sig >= MIN_OPTICAL_SIGMA_DIFF_PX) & ((delta_sig / min_sig) >= MIN_OPTICAL_SIGMA_REL)
        a_is_sharp = sig_a_s < sig_b_s
    else:
        sharp_vs_blur_ok = (
            ((inf_a - inf_b).abs() >= FOCUS_CHANGE_THRESHOLD)
            & (delta_sig >= MIN_OPTICAL_SIGMA_DIFF_PX)
            & ((delta_sig / min_sig) >= MIN_OPTICAL_SIGMA_REL)
        )
        a_is_sharp = inf_a > inf_b

    # Update partial-flow Rule 4 diagnostics knowing which side is sharp on the strip
    testable_s = plain_ok & sharp_vs_blur_ok
    if apply_motion_gate and partial_motion_fields and bool(testable_s.any()):
        need_a = bool((testable_s & a_is_sharp).any().item())
        need_b = bool((testable_s & (~a_is_sharp)).any().item())
        sharp_side_motion_missing = (need_a and not v_a_provided) or (need_b and not v_b_provided)
    motion_gate_status = _resolve_motion_gate_status(sharp_side_motion_missing)

    # [P1-4] Blurred-foreground-over-sharp-striped-background occlusion guard:
    # Propagate boundary `order_vote` across the `r_strip` strip unambiguously; suppress sharp-side
    # votes strictly inside an occluding blurred foreground mask!
    if ov_sign is not None:
        k_ov = 2 * r_strip + 1
        hp_x = Fn.max_pool2d((ov_sign > 0)[None, None].float(), (1, k_ov), 1, (0, r_strip))
        has_pos = Fn.max_pool2d(hp_x, (k_ov, 1), 1, (r_strip, 0))[0, 0] > 0.5
        hn_x = Fn.max_pool2d((ov_sign < 0)[None, None].float(), (1, k_ov), 1, (0, r_strip))
        has_neg = Fn.max_pool2d(hn_x, (k_ov, 1), 1, (r_strip, 0))[0, 0] > 0.5
        strip_order = torch.where(
            has_pos & (~has_neg),
            torch.ones((H4, W4), dtype=torch.int8, device=dev),
            torch.where(
                has_neg & (~has_pos),
                -torch.ones((H4, W4), dtype=torch.int8, device=dev),
                torch.zeros((H4, W4), dtype=torch.int8, device=dev),
            ),
        )
        strip_ord_s = strip_order[sy_idx, sx_idx]
        blurred_fg_occludes_s = (
            (a_is_sharp & (strip_ord_s == -1) & mask_b[sy_idx, sx_idx])
            | ((~a_is_sharp) & (strip_ord_s == 1) & mask_a[sy_idx, sx_idx])
        )
    else:
        blurred_fg_occludes_s = torch.zeros(n_strip, dtype=torch.bool, device=dev)
    not_occluded_s = ~blurred_fg_occludes_s

    # [P1-5] Stage A strip-level motion gate (directional strand-normal check runs in Stage B on ROI!).
    # Non-finite sharp-side flow and strict `motion_speed_gate_px=0.0` abstain here; legacy non-motion-
    # compensated `kFocusMap` v2 ALSO checks blurred-side leakage since v2 cannot prove blur is optical.
    vsx_s = torch.zeros(n_strip, dtype=torch.float32, device=dev)
    vsy_s = torch.zeros(n_strip, dtype=torch.float32, device=dev)
    if apply_motion_gate and motion_fields_provided:
        vax, vay = _sample_flow_at_coords(v_a, ya_in, xa_in, H4, W4, motion_unit, dev, cell_px=fm.cell_px)
        vbx, vby = _sample_flow_at_coords(v_b, yb_in, xb_in, H4, W4, motion_unit, dev, cell_px=fm.cell_px)
        vsx_raw = torch.where(a_is_sharp, vax, vbx)
        vsy_raw = torch.where(a_is_sharp, vay, vby)
        vux_raw = torch.where(a_is_sharp, vbx, vax)
        vuy_raw = torch.where(a_is_sharp, vby, vay)

        sharp_fin = torch.isfinite(vsx_raw) & torch.isfinite(vsy_raw)
        blur_fin = torch.isfinite(vux_raw) & torch.isfinite(vuy_raw)
        vsx_s = torch.where(sharp_fin, vsx_raw, torch.zeros_like(vsx_raw))
        vsy_s = torch.where(sharp_fin, vsy_raw, torch.zeros_like(vsy_raw))

        if motion_speed_gate_px is not None and v_gate_eff <= _NUM_EPS:
            # Strict zero-motion gate: any non-zero sharp-side velocity abstains
            strip_sharp_ok = sharp_fin & (torch.hypot(vsx_s, vsy_s) <= v_gate_eff)
        else:
            strip_sharp_ok = sharp_fin

        if not blur_side_motion_compensated:
            vux_s = torch.where(blur_fin, vux_raw, torch.zeros_like(vux_raw))
            vuy_s = torch.where(blur_fin, vuy_raw, torch.zeros_like(vuy_raw))
            v_blur_mag = torch.hypot(vux_s, vuy_s)
            l_mot_blur = tau * v_blur_mag
            sig_mot_blur = l_mot_blur / BOX_PSF_STD_DIVISOR
            if motion_speed_gate_px is not None:
                blur_motion_ok = blur_fin if math.isinf(v_gate_eff) else (blur_fin & (v_blur_mag <= v_gate_eff))
            else:
                blur_motion_ok = blur_fin & (sig_mot_blur < 0.5 * FOCUS_SHARP_SIGMA_PX) & (l_mot_blur < delta_sig)
        else:
            blur_motion_ok = torch.ones(n_strip, dtype=torch.bool, device=dev)
        strip_motion_ok = strip_sharp_ok & blur_motion_ok
    else:
        strip_motion_ok = torch.ones(n_strip, dtype=torch.bool, device=dev)

    abstain_reasons["plain_side"] = int((~plain_ok).sum().item())
    abstain_reasons["equal_sharpness"] = int((plain_ok & (~sharp_vs_blur_ok)).sum().item())
    abstain_reasons["blurred_foreground_occludes"] = int((testable_s & blurred_fg_occludes_s).sum().item())
    abstain_reasons["motion_blur_race"] = int((testable_s & not_occluded_s & (~strip_motion_ok)).sum().item())
    elig_s = testable_s & not_occluded_s & strip_motion_ok
    if not bool(elig_s.any()):
        return SharpPixelOutput(
            owner_vote=owner_vote,
            vote_confidence=vote_conf,
            structure_response=struct_resp,
            connected_size=conn_size_map,
            outline_strip_mask=eligible_strip,
            active_tiles=active_tiles,
            vote_share=0.0,
            abstain_reasons=abstain_reasons,
            diagnostics={
                "n_strip_px": n_strip,
                "n_eligible_px": 0,
                "n_voted_px": 0,
                "apply_motion_gate": bool(apply_motion_gate),
                "v_a_provided": bool(v_a_provided),
                "v_b_provided": bool(v_b_provided),
                "partial_motion_fields": bool(partial_motion_fields),
                "sharp_side_motion_missing": bool(sharp_side_motion_missing),
                "blur_side_motion_compensated": bool(blur_side_motion_compensated),
                "order_vote_provided": bool(order_vote is not None),
                "motion_fields_provided": bool(motion_fields_provided),
                "motion_gate_status": motion_gate_status,
                "motion_speed_gate_px": v_gate_eff,
                "active_tile_count": int(active_tiles.sum().item()),
            },
        )

    ey_idx = sy_idx[elig_s]
    ex_idx = sx_idx[elig_s]
    eligible_strip[ey_idx, ex_idx] = True
    sharp_target_map = torch.zeros((H4, W4), dtype=torch.int8, device=dev)
    sharp_target_map[ey_idx, ex_idx] = torch.where(
        a_is_sharp[elig_s],
        torch.ones(int(elig_s.sum().item()), dtype=torch.int8, device=dev),
        -torch.ones(int(elig_s.sum().item()), dtype=torch.int8, device=dev),
    )
    pair_conf_map = torch.zeros((H4, W4), dtype=torch.float32, device=dev)
    pair_conf_map[ey_idx, ex_idx] = torch.minimum(conf_a[elig_s], conf_b[elig_s])

    vsx_map = torch.zeros((H4, W4), dtype=torch.float32, device=dev)
    vsy_map = torch.zeros((H4, W4), dtype=torch.float32, device=dev)
    delta_sig_map = torch.zeros((H4, W4), dtype=torch.float32, device=dev)
    if apply_motion_gate and motion_fields_provided:
        vsx_map[ey_idx, ex_idx] = vsx_s[elig_s]
        vsy_map[ey_idx, ex_idx] = vsy_s[elig_s]
        delta_sig_map[ey_idx, ex_idx] = delta_sig[elig_s]

    # Restrict full-res Hessian computation strictly to the active outline-tile bounding box + halo
    ty_act, tx_act = torch.nonzero(active_tiles, as_tuple=True)
    halo = max(6, int(math.ceil(3.0 * STEGER_STRAND_SIGMA)) + 3)
    y_lo = max(0, int(ty_act.min().item()) * ts - halo)
    y_hi = min(H4, (int(ty_act.max().item()) + 1) * ts + halo)
    x_lo = max(0, int(tx_act.min().item()) * ts - halo)
    x_hi = min(W4, (int(tx_act.max().item()) + 1) * ts + halo)

    Y_roi = Y[y_lo:y_hi, x_lo:x_hi]
    rh, rw = Y_roi.shape
    elig_roi = eligible_strip[y_lo:y_hi, x_lo:x_hi]

    # Exact Steger (1998) 2D Gaussian Hessian & 1st derivatives at sigma = sqrt(3)/2 px (optimal for 1-2 px strands).
    # Sanitize any localized NaN/Inf in Y_roi before filtering and mask out pixels whose stencil touches non-finite data!
    g0, g1, g2, norm_hxx, tangent_corr_5 = _hessian_2d_exact_noise_norm(STEGER_STRAND_SIGMA, dev)
    y_fin_roi = torch.isfinite(Y_roi)
    Y_roi_safe = torch.where(y_fin_roi, Y_roi, torch.zeros_like(Y_roi))
    r_stencil = max(int(g0.numel() // 2), 3)
    roi_stencil_fin = Fn.max_pool2d((~y_fin_roi)[None, None].float(), 2 * r_stencil + 1, 1, r_stencil)[0, 0] < 0.5
    y4d = Y_roi_safe[None, None]
    gx_s = _conv_sep_2d(y4d, g1, g0)[0, 0]
    gy_s = _conv_sep_2d(y4d, g0, g1)[0, 0]
    hxx = _conv_sep_2d(y4d, g2, g0)[0, 0]
    hyy = _conv_sep_2d(y4d, g0, g2)[0, 0]
    hxy = _conv_sep_2d(y4d, g1, g1)[0, 0]

    # Exact symmetric 2x2 eigenvalues & principal eigenvector (normal to strand)
    tr = hxx + hyy
    diff_h = hxx - hyy
    disc = torch.sqrt((diff_h * diff_h + 4.0 * hxy * hxy).clamp(min=0.0))
    lam_p = 0.5 * (tr + disc)
    lam_m = 0.5 * (tr - disc)
    # Dominant eigenvalue `lam1` (across strand) and secondary eigenvalue `lam2` (along strand)
    pick_p = lam_p.abs() >= lam_m.abs()
    lam1 = torch.where(pick_p, lam_p, lam_m)
    lam2 = torch.where(pick_p, lam_m, lam_p)
    # Principal eigenvector n_s = (nsx, nsy) for lam1 (direction across strand)
    vx1, vy1 = hxy, lam1 - hxx
    vx2, vy2 = lam1 - hyy, hxy
    use_v1 = (vx1 * vx1 + vy1 * vy1) >= (vx2 * vx2 + vy2 * vy2)
    nsx_r = torch.where(use_v1, vx1, vx2)
    nsy_r = torch.where(use_v1, vy1, vy2)
    ns_norm = torch.sqrt(nsx_r * nsx_r + nsy_r * nsy_r).clamp(min=_NUM_EPS)
    nsx = nsx_r / ns_norm
    nsy = nsy_r / ns_norm
    # Unit tangent along the strand + sign-invariant nematic double-angle representation (cos 2*theta, sin 2*theta):
    # avoids eigenvector +t/-t sign-flip cancellation under bilinear interpolation on 45-deg diagonals!
    tsx = -nsy
    tsy = nsx
    t_c2 = tsx * tsx - tsy * tsy
    t_s2 = 2.0 * tsx * tsy

    # [P1-5] Stage B ROI-level directional strand-normal motion gate:
    # Motion parallel to a strand (`v_sharp . n_strand == 0`) leaves the strand crisp and votes actively;
    # perpendicular race smear across the strand (`L_perp = tau * |v_sharp . n_strand|`) abstains 100%!
    if apply_motion_gate and motion_fields_provided:
        vsx_roi = vsx_map[y_lo:y_hi, x_lo:x_hi]
        vsy_roi = vsy_map[y_lo:y_hi, x_lo:x_hi]
        dsig_roi = delta_sig_map[y_lo:y_hi, x_lo:x_hi]
        v_perp_strand = (vsx_roi * nsx + vsy_roi * nsy).abs()
        l_mot_strand = tau * v_perp_strand
        sig_mot_strand = l_mot_strand / BOX_PSF_STD_DIVISOR
        if motion_speed_gate_px is not None:
            if math.isinf(v_gate_eff):
                roi_motion_ok = torch.ones_like(elig_roi)
            else:
                roi_motion_ok = v_perp_strand <= v_gate_eff
        else:
            roi_motion_ok = (sig_mot_strand < 0.5 * FOCUS_SHARP_SIGMA_PX) & (l_mot_strand < dsig_roi)
        roi_mot_abstain = elig_roi & (~roi_motion_ok)
        abstain_reasons["motion_blur_race"] += int(roi_mot_abstain.sum().item())
        elig_roi = elig_roi & roi_motion_ok
        eligible_strip[y_lo:y_hi, x_lo:x_hi] = elig_roi

    # Steger (1998) Eq. 22 exact curvilinear-structure guards:
    #   (a) Non-blobness / strand anisotropy: |lam2| <= 0.5 * |lam1| (rejects isotropic 1-px spikes/dots where |lam2| ~= |lam1|);
    #   (b) Subpixel ridge-center offset |t_ridge| = |-(g . n_s) / lam1| <= 1.0 px (keeps 1-2 px strands, rejects step-edge flanks!).
    gn_s = gx_s * nsx + gy_s * nsy
    t_ridge = (gn_s / lam1.abs().clamp(min=_NUM_EPS)).abs()
    steger_ridge_ok = (lam2.abs() <= 0.5 * lam1.abs()) & (t_ridge <= 1.0)

    # Two-sided normal ridge prominence (zero on monotonic step edges; peaks on 1-2 px dark or bright strands)
    yy_r, xx_r = torch.meshgrid(
        torch.arange(rh, dtype=torch.float32, device=dev) + 0.5,
        torch.arange(rw, dtype=torch.float32, device=dev) + 0.5,
        indexing="ij",
    )

    def _sample_roi(img2d: torch.Tensor, px: torch.Tensor, py: torch.Tensor) -> torch.Tensor:
        gx = px * (2.0 / float(rw)) - 1.0
        gy = py * (2.0 / float(rh)) - 1.0
        g = torch.stack([gx, gy], dim=-1)[None]
        return Fn.grid_sample(img2d[None, None], g, mode="bilinear", padding_mode="border", align_corners=False)[0, 0]

    # Sample at r = 1.5 px (1-px strand) and r = 2.5 px (2-px strand) on BOTH normal sides
    prom_dark = torch.zeros_like(Y_roi_safe)
    prom_bright = torch.zeros_like(Y_roi_safe)
    for r_off in (1.5, 2.5):
        y_plus = _sample_roi(Y_roi_safe, xx_r + r_off * nsx, yy_r + r_off * nsy)
        y_minus = _sample_roi(Y_roi_safe, xx_r - r_off * nsx, yy_r - r_off * nsy)
        d_plus = Y_roi_safe - y_plus
        d_minus = Y_roi_safe - y_minus
        # Dark strand: darker than BOTH sides (-d_plus > 0 and -d_minus > 0)
        prom_dark = torch.maximum(prom_dark, torch.minimum(-d_plus, -d_minus).clamp(min=0.0))
        # Bright strand: brighter than BOTH sides (d_plus > 0 and d_minus > 0)
        prom_bright = torch.maximum(prom_bright, torch.minimum(d_plus, d_minus).clamp(min=0.0))

    # Signed ridge prominence aligned with Hessian curvature sign (+ dark strand, - bright strand)
    prom_aligned = torch.where(lam1 >= 0.0, prom_dark, prom_bright)

    # Exact local shared `sigma_grain` on ROI (scale-invariant floor unless quantization_step > 0 / integer dtype)
    sg_roi = _sample_sigma_grain_at_coords(
        sg_valid,
        (yy_r + float(y_lo)).reshape(-1),
        (xx_r + float(x_lo)).reshape(-1),
        H4,
        W4,
        dev,
        cell_px=fm.cell_px,
    ).view(rh, rw).clamp(min=noise_floor)

    # Exact white-noise std of Hessian principal curvature:
    hess_noise_std = (math.sqrt(2.0) * norm_hxx * sg_roi).clamp(min=_NUM_EPS)
    prom_noise_std = (math.sqrt(2.0) * sg_roi).clamp(min=_NUM_EPS)

    z_hess_signed = lam1 / hess_noise_std
    z_prom = prom_aligned / prom_noise_std
    # Combined per-pixel signed SNR (requires BOTH Hessian curvature AND two-sided ridge prominence!)
    z_px_mag = torch.minimum(z_hess_signed.abs(), z_prom)
    z_px_signed = torch.where(roi_stencil_fin, torch.sign(lam1) * z_px_mag, torch.zeros_like(z_px_mag))

    # Tangent-aligned coherent 5-tap strand integration along `t = (tsx, tsy)` (m in {-2,-1,0,+1,+2})
    acc_strand = z_px_signed.clone()
    cnt_strand = torch.ones_like(z_px_signed)
    for m_step in (-2.0, -1.0, 1.0, 2.0):
        px_m = xx_r + m_step * tsx
        py_m = yy_r + m_step * tsy
        z_m = _sample_roi(z_px_signed, px_m, py_m)
        c2_m = _sample_roi(t_c2, px_m, py_m)
        s2_m = _sample_roi(t_s2, px_m, py_m)
        c2_norm = torch.sqrt((c2_m * c2_m + s2_m * s2_m).clamp(min=_NUM_EPS))
        cos_2d = ((t_c2 * c2_m + t_s2 * s2_m) / c2_norm).clamp(-1.0, 1.0)
        t_dot = torch.sqrt((0.5 * (1.0 + cos_2d)).clamp(min=0.0))
        same_sign = ((z_m > 0.0) & (z_px_signed > 0.0)) | ((z_m < 0.0) & (z_px_signed < 0.0))
        aligned = same_sign & (c2_norm >= 0.5) & (t_dot >= SHARP_PIXEL_ORIENT_COS_MIN)
        acc_strand = acc_strand + torch.where(aligned, z_m, torch.zeros_like(z_m))
        cnt_strand = cnt_strand + aligned.float()

    # Coherent strand SNR using exact `g0` tangent autocorrelation factor `tangent_corr_5`
    z_strand_mean = (acc_strand / cnt_strand.clamp(min=1.0)).abs()
    z_strand_snr_raw = z_strand_mean * torch.sqrt((cnt_strand / max(tangent_corr_5, 1.0)).clamp(min=1.0))
    z_strand_snr = torch.where(
        roi_stencil_fin,
        torch.nan_to_num(z_strand_snr_raw, nan=0.0, posinf=0.0, neginf=0.0),
        torch.zeros_like(z_strand_snr_raw),
    )

    # Candidate fine-structure pixels: strictly inside eligible finite strip, Steger curvilinear ridge
    # (anisotropic + subpixel center within 1 px), above BOTH pixel & strand grain thresholds,
    # with >= 3 aligned tangent taps in the 5-tap window
    cand_dark = (
        elig_roi
        & roi_stencil_fin
        & steger_ridge_ok
        & (lam1 > 0.0)
        & (z_px_mag >= SHARP_PIXEL_Z_PX)
        & (z_strand_snr >= SHARP_PIXEL_Z_STRAND)
        & (cnt_strand >= 3.0)
    )
    cand_bright = (
        elig_roi
        & roi_stencil_fin
        & steger_ridge_ok
        & (lam1 < 0.0)
        & (z_px_mag >= SHARP_PIXEL_Z_PX)
        & (z_strand_snr >= SHARP_PIXEL_Z_STRAND)
        & (cnt_strand >= 3.0)
    )

    # Exact Shiloach-Vishkin 8-connected component size filtering separately by sign (zero strand-length truncation!)
    size_dark = _connected_component_sizes_gpu(cand_dark)
    size_bright = _connected_component_sizes_gpu(cand_bright)
    size_roi = torch.maximum(size_dark, size_bright)
    cand_any = cand_dark | cand_bright
    connected_ok = cand_any & (size_roi >= k_min)

    # Map ROI results back to full frame (strictly NaN/Inf-isolated via torch.nan_to_num)
    struct_resp[y_lo:y_hi, x_lo:x_hi] = torch.where(
        elig_roi,
        torch.nan_to_num(z_strand_snr, nan=0.0, posinf=0.0, neginf=0.0),
        torch.zeros_like(z_strand_snr),
    )
    conn_size_map[y_lo:y_hi, x_lo:x_hi] = torch.where(elig_roi, size_roi, torch.zeros_like(size_roi))

    voted_roi = connected_ok
    target_roi = sharp_target_map[y_lo:y_hi, x_lo:x_hi]
    pconf_roi = pair_conf_map[y_lo:y_hi, x_lo:x_hi]
    snr_conf = _linear_ramp(z_strand_snr, SHARP_PIXEL_Z_STRAND, 2.0 * SHARP_PIXEL_Z_STRAND)
    conf_roi = torch.where(
        voted_roi,
        torch.nan_to_num((pconf_roi * (0.5 + 0.5 * snr_conf)).clamp(0.0, 1.0), nan=0.0, posinf=0.0, neginf=0.0),
        torch.zeros_like(snr_conf),
    )

    owner_vote[y_lo:y_hi, x_lo:x_hi] = torch.where(voted_roi, target_roi, torch.zeros_like(target_roi))
    vote_conf[y_lo:y_hi, x_lo:x_hi] = conf_roi

    n_elig = int(elig_roi.sum().item())
    n_cand = int(cand_any.sum().item())
    n_voted = int(voted_roi.sum().item())
    abstain_reasons["below_grain_floor"] = n_elig - n_cand
    abstain_reasons["unconnected_or_isolated"] = n_cand - n_voted
    vote_share = float(n_voted) / float(max(n_elig, 1))

    return SharpPixelOutput(
        owner_vote=owner_vote,
        vote_confidence=vote_conf,
        structure_response=struct_resp,
        connected_size=conn_size_map,
        outline_strip_mask=eligible_strip,
        active_tiles=active_tiles,
        vote_share=vote_share,
        abstain_reasons=abstain_reasons,
        diagnostics={
            "n_strip_px": n_strip,
            "n_eligible_px": n_elig,
            "n_candidate_px": n_cand,
            "n_voted_px": n_voted,
            "apply_motion_gate": bool(apply_motion_gate),
            "v_a_provided": bool(v_a_provided),
            "v_b_provided": bool(v_b_provided),
            "partial_motion_fields": bool(partial_motion_fields),
            "sharp_side_motion_missing": bool(sharp_side_motion_missing),
            "blur_side_motion_compensated": bool(blur_side_motion_compensated),
            "order_vote_provided": bool(order_vote is not None),
            "motion_fields_provided": bool(motion_fields_provided),
            "motion_gate_status": motion_gate_status,
            "motion_speed_gate_px": v_gate_eff,
            "min_connected_px": k_min,
            "strip_radius_px": r_strip,
            "active_tile_count": int(active_tiles.sum().item()),
            "total_tile_count": int(active_tiles.numel()),
        },
    )
