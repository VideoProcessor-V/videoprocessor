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
from enum import IntFlag
import json
import math
import os
import struct
from typing import Any, Callable, Dict, Mapping, Optional, Sequence, Tuple, Union

import numpy as np
import torch
import torch.nn.functional as Fn

try:
    from stations.blur_width import BlurWidthResult, CellBlurGrid, compute_blur_width
except ImportError:  # pragma: no cover
    from blur_width import BlurWidthResult, CellBlurGrid, compute_blur_width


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
                sums = torch.zeros(uniq.shape[0], dtype=torch.float32, device=dev).index_add_(0, inv, w_dp)
                cnts = torch.zeros(uniq.shape[0], dtype=torch.float32, device=dev).index_add_(
                    0, inv, torch.ones_like(w_dp)
                )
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
    """Pure-PyTorch confidence-weighted sharpness-squared (`p = -2`) masked box pool matching `blur_width.py`."""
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
    area = float(k * k)
    # Separable constant-padded box sums via avg_pool2d * k^2
    stack = torch.stack([c_f, num_f, cnt_f], dim=0)[None]
    sums = Fn.avg_pool2d(stack, kernel_size=k, stride=1, padding=r, count_include_pad=True)[0] * area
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
    """Return cached device-resident `(width_px, confidence, valid)` views of `bw_res.areas`."""
    cache = getattr(bw_res, "_torch_view_cache", None)
    if cache is None:
        cache = {}
        bw_res._torch_view_cache = cache
    key = (
        "areas",
        str(device),
        id(bw_res.areas.width_px),
        id(bw_res.areas.confidence),
        id(bw_res.areas.valid),
    )
    cached = cache.get(key)
    if cached is not None:
        return cached
    aw = torch.from_numpy(np.ascontiguousarray(bw_res.areas.width_px, dtype=np.float32)).to(device=device)
    ac = torch.from_numpy(np.ascontiguousarray(bw_res.areas.confidence, dtype=np.float32)).to(device=device)
    av = torch.from_numpy(np.ascontiguousarray(bw_res.areas.valid, dtype=np.bool_)).to(device=device)
    val = (aw, ac, av)
    cache[key] = val
    return val


def _get_bw_torch_edges(
    bw_res: BlurWidthResult,
    device: torch.device,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Return cached device-resident tensor views of `bw_res.edges`."""
    cache = getattr(bw_res, "_torch_view_cache", None)
    if cache is None:
        cache = {}
        bw_res._torch_view_cache = cache
    ed = bw_res.edges
    key = (
        "edges",
        str(device),
        id(ed.edge_mask),
        id(ed.width_px),
        id(ed.confidence),
        id(ed.normal_x),
        id(ed.normal_y),
        id(ed.motion_sigma_perp_px),
        id(ed.motion_swamped_mask),
    )
    cached = cache.get(key)
    if cached is not None:
        return cached
    val = (
        torch.from_numpy(np.ascontiguousarray(ed.edge_mask, dtype=np.bool_)).to(device=device),
        torch.from_numpy(np.ascontiguousarray(ed.width_px, dtype=np.float32)).to(device=device),
        torch.from_numpy(np.ascontiguousarray(ed.confidence, dtype=np.float32)).to(device=device),
        torch.from_numpy(np.ascontiguousarray(ed.normal_x, dtype=np.float32)).to(device=device),
        torch.from_numpy(np.ascontiguousarray(ed.normal_y, dtype=np.float32)).to(device=device),
        torch.from_numpy(np.ascontiguousarray(ed.motion_sigma_perp_px, dtype=np.float32)).to(device=device),
        torch.from_numpy(np.ascontiguousarray(ed.motion_swamped_mask, dtype=np.bool_)).to(device=device),
    )
    cache[key] = val
    return val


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
    excl = 0 if has_pieces else min(8, max(3, int(bw_res.block_px) // 2))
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
    e_mask, e_w, e_c, e_nx, e_ny, e_mot, e_swamp = _get_bw_torch_edges(bw_res, device)

    hit_v = torch.zeros(n_bnd, dtype=torch.bool, device=device)
    w_px = torch.full((n_bnd,), float("nan"), dtype=torch.float32, device=device)
    c_px = torch.zeros(n_bnd, dtype=torch.float32, device=device)
    m_px = torch.zeros(n_bnd, dtype=torch.float32, device=device)
    sw_px = torch.zeros(n_bnd, dtype=torch.bool, device=device)

    by_f = by_idx.float()
    bx_f = bx_idx.float()
    # Boundary locus `mask_a & dilate(mask_b)` sits on A-side; search 0, +1 (B-side), -1 strictly first.
    k_offsets: Tuple[int, ...] = (0, 1, -1) if int(search_radius) <= 1 else (0, 1, -1, 2, -2)
    for k_off in k_offsets:
        yk = torch.round(by_f + float(k_off) * ny).long().clamp(0, H4 - 1)
        xk = torch.round(bx_f + float(k_off) * nx).long().clamp(0, W4 - 1)
        cos_a = (e_nx[yk, xk] * nx + e_ny[yk, xk] * ny).abs()
        aligned = cos_a >= float(min_cos)
        cand_ok = (~hit_v) & aligned & e_mask[yk, xk] & torch.isfinite(e_w[yk, xk]) & (e_c[yk, xk] >= FOCUS_MIN_CONFIDENCE)
        if bool(cand_ok.any()):
            w_px = torch.where(cand_ok, e_w[yk, xk], w_px)
            c_px = torch.where(cand_ok, e_c[yk, xk], c_px)
            m_k = torch.where(torch.isfinite(e_mot[yk, xk]), e_mot[yk, xk], torch.zeros_like(m_px))
            m_px = torch.where(cand_ok, m_k, m_px)
            hit_v = hit_v | cand_ok
        sw_px = sw_px | (aligned & e_swamp[yk, xk])

    # Pool across active outline tiles (median width over valid aligned hits per tile resists corner outliers!)
    t_cnt = torch.zeros(n_ut, dtype=torch.float32, device=device).index_add_(0, inv_t, hit_v.float())
    t_sw_cnt = torch.zeros(n_ut, dtype=torch.float32, device=device).index_add_(0, inv_t, sw_px.float())
    t_c_sum = torch.zeros(n_ut, dtype=torch.float32, device=device).index_add_(
        0, inv_t, torch.where(hit_v, c_px, torch.zeros_like(c_px))
    )
    t_m_sum = torch.zeros(n_ut, dtype=torch.float32, device=device).index_add_(
        0, inv_t, torch.where(hit_v, m_px, torch.zeros_like(m_px))
    )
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
    t_cnt_all = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(
        0, inv_t, torch.ones(n_bnd, dtype=torch.float32, device=dev)
    )
    tx0 = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, x0) / t_cnt_all.clamp(min=1.0)
    ty0 = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, y0) / t_cnt_all.clamp(min=1.0)
    tnx_s = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, nx)
    tny_s = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, ny)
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
            t_all_cnt_pre = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(
                0, inv_t, torch.ones(n_bnd, dtype=torch.float32, device=dev)
            )
            t_sg_pre = (
                torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, sg_px)
                / t_all_cnt_pre.clamp(min=1.0)
            ).clamp(min=noise_floor)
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
    t_seg_cnt = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, seg_w)
    t_all_cnt = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(
        0, inv_t, torch.ones(n_bnd, dtype=torch.float32, device=dev)
    )
    t_luma_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev).index_add_(
        0, inv_t, prof_luma * seg_w[:, None]
    )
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

    t_g2_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev).index_add_(
        0, inv_t, g2_mean_px * seg_w[:, None]
    )
    t_h2_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev).index_add_(
        0, inv_t, h2_mean_px * seg_w[:, None]
    )
    t_tan_cnt = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, tan_seg_w)
    t_gt2_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev).index_add_(
        0, inv_t, gt2_mean_px * tan_seg_w[:, None]
    )
    t_htt2_sum = torch.zeros((n_ut, Nn), dtype=torch.float32, device=dev).index_add_(
        0, inv_t, htt2_mean_px * tan_seg_w[:, None]
    )
    t_tan_var_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, tex_tan_var_px * seg_w)
    t_rows_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(
        0, inv_t, n_rows_ok * seg_w
    )
    t_sg_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(
        0, inv_t, sg_px * seg_w
    )
    t_sg_all_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, sg_px)
    t_nx_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, nx)
    t_ny_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, ny)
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
        m_w_sum[i0:i1] = w_mat.sum(dim=1)
        m_l_sum[i0:i1] = w_mat @ t_luma_l
        m_r_sum[i0:i1] = w_mat @ t_luma_r
        m_l2_sum[i0:i1] = w_mat @ (t_luma_l * t_luma_l)
        m_r2_sum[i0:i1] = w_mat @ (t_luma_r * t_luma_r)
        m_tv_sum[i0:i1] = w_mat @ t_tan_var
        m_luma_sum[i0:i1] = w_mat @ t_prof_luma
        m_g2_sum[i0:i1] = w_mat @ t_g2_mean
        m_h2_sum[i0:i1] = w_mat @ t_h2_mean
        m_tw_sum[i0:i1] = wt_mat.sum(dim=1)
        m_gt2_sum[i0:i1] = wt_mat @ t_gt2_mean
        m_htt2_sum[i0:i1] = wt_mat @ t_htt2_mean
        m_n_indep_sum[i0:i1] = nb_ok_c.float() @ t_n_indep_valid
        m_sg_sum[i0:i1] = w_mat @ t_sg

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
                t_loc_bw_cnt = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(
                    0, inv_t, (use_bw_local_raw & seg_ok).float()
                )
                m_lbw_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev)
                for i0 in range(0, n_ut, chunk_sz):
                    i1 = min(n_ut, i0 + chunk_sz)
                    dy_c = ut_y[i0:i1, None] - ut_y[None, :]
                    dx_c = ut_x[i0:i1, None] - ut_x[None, :]
                    dist2_c = dy_c * dy_c + dx_c * dx_c
                    cos_c = t_nx_u[i0:i1, None] * t_nx_u[None, :] + t_ny_u[i0:i1, None] * t_ny_u[None, :]
                    nb_ok_c = (dist2_c <= r_pool_t2) & (cos_c >= SHARP_PIXEL_ORIENT_COS_MIN) & t_has_seg[None, :]
                    m_lbw_sum[i0:i1] = nb_ok_c.float() @ t_loc_bw_cnt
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
        t_con_cnt = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(
            0, inv_t, gate_contrast_ok.float()
        )
        t_sig_edge = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(
            0,
            inv_t,
            torch.where(gate_contrast_ok & torch.isfinite(sig_meas), sig_meas, torch.zeros_like(sig_meas)),
        ) / t_con_cnt.clamp(min=1.0)
        t_luma_cnt = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(
            0, inv_t, use_luma.float()
        )
        t_luma_step = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(
            0,
            inv_t,
            torch.where(use_luma & torch.isfinite(luma_step), luma_step, torch.zeros_like(luma_step)),
        ) / t_luma_cnt.clamp(min=1.0)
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
        # When BlurWidthResult.edges already directionally deconvolved this edge (`bw_edge_mot_sig > 0`),
        # sig_meas is ALREADY optical width sigma_opt — do NOT double-add sig_mot or reject valid edges!
        bw_deconv_edge = use_bw_edge & (bw_edge_mot_sig > _NUM_EPS)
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
    t_cnt = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, px_valid_vote.float())
    t_signed_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, px_signed_w)
    t_abs_sum = torch.zeros(n_ut, dtype=torch.float32, device=dev).index_add_(0, inv_t, px_conf)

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
    raw_strip = Fn.max_pool2d(boundary_1px[None, None].float(), 2 * r_strip + 1, 1, r_strip)[0, 0] > 0.5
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
        has_pos = Fn.max_pool2d((ov_sign > 0)[None, None].float(), k_ov, 1, r_strip)[0, 0] > 0.5
        has_neg = Fn.max_pool2d((ov_sign < 0)[None, None].float(), k_ov, 1, r_strip)[0, 0] > 0.5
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
