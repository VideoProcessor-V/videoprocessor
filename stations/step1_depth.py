"""step1_depth.py: Depth-first Step 1 single-frame focus/blur depth-step module (Change Logs #54 & #55).

Pure CPU (`numpy`, `cv2`, Python stdlib, optional read-only `torch.Tensor` input conversion).
ZERO GPU/CUDA, ZERO clip names, ZERO hardcoded frame sizes, ZERO piece-map dependency, ZERO motion needed.

Physics & Design Laws (DEJUDDER-DESIGN.md points 8-31, Change Logs #54 & #55):
  1. True edge from the PICTURE itself (not from any motion or piece map):
     - Extracts rough structural edges directly from the single film frame's luminance via the shared
       multi-scale total-blur measure (`stations.blur_width.compute_blur_width(..., motion_xy=None)`),
       so internal depth edges hidden inside wrongly-joined pieces appear natively.
     - At every point (picture-native OR caller-supplied rough outline), searches along the unit normal
       for the strongest normal-aligned luminance gradient above the image-derived grain floor and
       refines the edge locus `(y, x)` to sub-pixel precision via 3-tap parabolic crest interpolation.
  2. Step in depth WITHOUT a side:
     - Measures orientation-matched TOTAL blur width (lens defocus OR motion smear — identical at Step 1)
       AND its own local spread (`spread_side0`, `spread_side1`) strictly inside BOTH sides (`-n` and `+n`),
       never crossing the outline and never collapsing to one mean width per piece.
     - Evaluates BOTH `near` and `far` non-overlapping side probes along `n` to measure each side's smooth
       local blur slope (`m0, m1`). Subtracts one-sided monotonic course continuation:
           delta_sudden = max(0, |w1_near - w0_near| - 2 * d_near * max(0, m0, m1))
       so a smooth slanted surface reaching through the focal plane (including across the hyperbolic
       minimum vertex `sigma(u) = sqrt(s0^2 + (g*u)^2)`) has `delta_sudden == 0` -> GRADUAL (NO step),
       while a genuine depth discontinuity (including a slanted bar crossing itself) keeps its full jump.
     - Normalizes `delta_sudden` against combined own spread `spread_comb = hypot(se_0, se_1)` and suppresses
       weaker parallel echo steps via normal-direction step non-maximum suppression.
  3. Side (which side is in front):
     - "The outline is as sharp as the thing in front, whatever the blur comes from (lens or pan)."
     - Compares the outline's own total blur width `sigma_edge` at `(y_sub, x_sub)` against `sigma_side0`
       and `sigma_side1` using one-sided, spread-weighted evidence (Change Log #56): no fixed midpoint
       dead-zone or symmetric outer width cap.
     - Groups sudden-step pixels into coherent 8-connected edge stretches (split at T-junctions/corners)
       with consistent normal orientation along each stretch.
  4. Silence is a normal answer:
     - All sharp, drawn/plain regions, gradual ramps, high-spread/dissolve mixtures, and fades below the
       grain floor return explicit silence (`vote = 0`) with an exact `Step1SilenceReason` — never `"blurred"`
       on a fade, and no step in focus never means same depth.
  5. Cuts & still scenes (Change Log #54 addition, Design points 30-31):
     - Runs identically on still scenes (zero motion needed).
     - Any carried temporal state (`Step1DepthTemporalState`) is a starting hint only — NEVER a vote —
       and is cleared unconditionally on `cut_before=True` OR `cut_before=None` (unknown cut verdict).
       The cut verdict is strictly an INPUT; Step 1 contains zero cut detector of its own.
  6. Cost invariance & bit-exact repeatability:
     - Strictly O(H * W) integral-image / vectorized NumPy passes + O(N_edge) local lookups, zero per-piece
       loops, float64 accumulations, and `np.sqrt(gx*gx + gy*gy)` (zero `cv2.magnitude` AVX2 drift).
"""
from __future__ import annotations

from collections import deque
from dataclasses import dataclass, field
from enum import IntEnum
import math
import time
from typing import Any, Dict, List, Optional, Tuple, Union

import cv2
import numpy as np

try:
    from stations.blur_width import (
        BLUR_WIDTH_MIN_SIGMA_PX,
        BOX_PSF_STD_DIVISOR,
        BlurWidthResult,
        FOCUS_MIN_CONFIDENCE,
        compute_blur_width,
        _MIN_CELL_EDGES_FOR_SPREAD,
        _MIN_OPTICAL_SIGMA_DIFF_PX,
        _MIN_OPTICAL_SIGMA_REL,
        _MIN_STEP_CONTRAST_10BIT,
        _NYQUIST_HALF_PX,
        _QUANT_STD_10BIT,
        _RAYLEIGH_Z_GATE,
        _REGION_GRAIN_SPAN,
        _gauss_1d,
        _gauss_d1_corr_1d,
    )
    from stations.focus_face_hook import compute_vpv_grain_split_N
except ImportError:  # pragma: no cover
    from blur_width import (
        BLUR_WIDTH_MIN_SIGMA_PX,
        BOX_PSF_STD_DIVISOR,
        BlurWidthResult,
        FOCUS_MIN_CONFIDENCE,
        compute_blur_width,
        _MIN_CELL_EDGES_FOR_SPREAD,
        _MIN_OPTICAL_SIGMA_DIFF_PX,
        _MIN_OPTICAL_SIGMA_REL,
        _MIN_STEP_CONTRAST_10BIT,
        _NYQUIST_HALF_PX,
        _QUANT_STD_10BIT,
        _RAYLEIGH_Z_GATE,
        _REGION_GRAIN_SPAN,
        _gauss_1d,
        _gauss_d1_corr_1d,
    )
    from focus_face_hook import compute_vpv_grain_split_N


# ==============================================================================
# Derived Physical & Contract Constants (Rule 1 — Zero Arbitrary Numbers)
# ==============================================================================
STEP1_10BIT_FULL_SCALE: float = float((1 << 10) - 1)  # 1023.0 (FocusMap.h 10-bit luminance contract)
STEP1_TILE_PX: int = 16  # Canonical 16-px outline tile / cell grid (FocusMap.h / blur_width.py)
STEP1_SIDE_BOX_HALF_PX: int = STEP1_TILE_PX // 2  # 8 px -> 17x17 primary side probe box
STEP1_SIDE_BOX_WIDE_HALF_PX: int = STEP1_TILE_PX  # 16 px -> 33x33 aligned sparse-texture box
STEP1_SIDE_BOX_XL_HALF_PX: int = (3 * STEP1_TILE_PX) // 2  # 24 px -> 49x49 aligned coarse-texture box
STEP1_DEFAULT_ROUGH_SEARCH_PX: int = STEP1_TILE_PX  # +-16 full-px = +-8 half-px (Change Log #54 Stage 2 #1)
STEP1_NATIVE_LOCAL_SEARCH_PX: int = 2  # +-2 full-px fine crest refinement around native NMS edges
STEP1_MIN_CLEAR_PX: float = 3.0  # Minimum clearance from edge crest (> 3 * 1.0 px sharp derivative half-width)
STEP1_MAX_CLEAR_PX: float = float("inf")  # Unlimited clearance (bounded only by frame & ray-stop barriers)
STEP1_CLEAR_SIGMA_MULT: float = 2.0  # +-2 sigma clears 95.4% of a Gaussian edge transition
STEP1_MIN_SIDE_EDGES: int = _MIN_CELL_EDGES_FOR_SPREAD  # 4 edges minimum for non-degenerate spread
STEP1_MIN_STRETCH_PX: int = 3  # 2 pixels define a line, 3 pool a stretch (EDGE_ORDER_MIN_SEGMENT_PX)
STEP1_MEAS_SPREAD_FLOOR_PX: float = _NYQUIST_HALF_PX / BOX_PSF_STD_DIVISOR  # 0.5 / sqrt(12) ~= 0.1443 px
# Exact 2-sigma Gaussian separation against combined own side spread `hypot(se0, se1)` (P < 0.05):
STEP1_MIN_STEP_Z: float = 2.0
STEP1_TANGENT_CLEAR_KERNEL: int = 9  # Exact 2 * _TANGENT_HALF_LEN + 1 = 9 from blur_width.py:92
STEP1_TANGENT_HALF_LEN: int = (STEP1_TANGENT_CLEAR_KERNEL - 1) // 2  # 4 px half-length matching blur_width.py
# 5-tap (+-2 px) core support of the s1 = 1.0 px finest derivative filter:
# preserves tile midpoints while rejecting L/T junctions sitting on the tangent line.
STEP1_ORTH_CLEAR_KERNEL: int = 5
STEP1_ORTH_CLEAR_HALF: int = (STEP1_ORTH_CLEAR_KERNEL - 1) // 2  # 2 px
STEP1_NORMAL_BAND_HALF: float = 1.0  # 3-px normal ribbon (|n_proj| <= 1.0 px) tolerates 1-px raster jitter
STEP1_PROJ_EPS: float = 1e-6  # Float64 lattice-projection tie-break epsilon
STEP1_STRETCH_LINK_RADIUS: int = 2  # Connects 2-px contour stride / 1-px NMS gaps without bridging parallel lines
STEP1_STRETCH_T_PROJ_MAX: float = 2.0  # Max tangent step (px) for aligned contour union-find
STEP1_STRETCH_N_PROJ_MAX: float = 1.0  # Max normal step (px) for aligned contour union-find
STEP1_NATIVE_CLOSE_R2_MAX: float = 1.0  # Exact Euclidean <= 1.0 px reuse gate for native blur_width widths
STEP1_GRADUAL_COURSE_KEEP_FRAC: float = 0.5  # Course > 50% of raw jump marks GRADUAL (also partial course when step_z < 2)
STEP1_NORMAL_ALIGN_COS_MIN: float = math.cos(math.pi / 4.0)  # cos(45 deg) = 1/sqrt(2)
STEP1_EDGE_NORMAL_ALIGN_COS_MIN: float = math.sqrt(3.0) / 2.0  # cos(30 deg) matching blur_width / focus_edge_switches
# Exact cos(30 deg) = sqrt(3)/2 matching blur_width / focus_edge_switches so aligned side windows
# cover all 4x45 deg orientation bins with zero angular gaps (7.5 deg margin past each 22.5 deg bin edge;
# 15 deg total adjacent overlap) while keeping orthogonal bins strictly disjoint (30 + 30 = 60 deg < 90 deg).
STEP1_SIDE_NORMAL_ALIGN_COS_MIN: float = STEP1_EDGE_NORMAL_ALIGN_COS_MIN
STEP1_STRETCH_CORNER_COS_MIN: float = 0.5  # cos(60 deg): split stretch at sharp corners / T-junctions
STEP1_ORIENT_BINS: int = 4  # 0 deg, 45 deg, 90 deg, 135 deg (+-22.5 deg orientation-matched total-blur channels)
STEP1_MIDPOINT_FRAC: float = 0.5  # Exact symmetric midpoint fraction of gap_s
STEP1_MIN_GAP_PX: float = _MIN_OPTICAL_SIGMA_DIFF_PX  # 0.5 px (Nyquist half-px floor)
STEP1_MIN_GAP_REL: float = _MIN_OPTICAL_SIGMA_REL  # 1/3 (FocusMap.h changeThreshold = 0.25 -> 0.25/0.75)
STEP1_GRAIN_SPAN: float = _REGION_GRAIN_SPAN  # 6.0 sigma peak-to-peak (RegionEvidence.h:547)
STEP1_MIN_CONTRAST_10BIT: float = _MIN_STEP_CONTRAST_10BIT  # 8.0 10-bit codes (FocusMap.h energyLo=2.0)
STEP1_RAYLEIGH_Z: float = _RAYLEIGH_Z_GATE  # 4.0 (RegionEvidence.h:548)
STEP1_MIN_CONFIDENCE: float = FOCUS_MIN_CONFIDENCE  # 0.30 (FocusMap.h:60)
STEP1_PROFILE_SCALES: Tuple[float, float, float] = (1.0, 2.0, 4.0)  # Dyadic 3-octave normal-search / profile bank
# Named Zhuo-Sim fallback parameters (zero inline magic literals):
# At sigma_max = 5.0 px (sigma_max^2 = 25.0) and octave pair (s1, s2) = (1.0, 2.0), the theoretical
# gradient-variance ratio (sigma^2 + s2^2) / (sigma^2 + s1^2) = (25 + 4) / (25 + 1) = 29 / 26 ~= 1.1154.
# For octave pair (s1, s2) = (2.0, 4.0), the same ratio floor extends sigma_max to 10.0 px.
STEP1_ZHUOSIM_MIN_R2: float = (25.0 + 4.0) / (25.0 + 1.0)
STEP1_ZHUOSIM_MIN_SNR2: float = 2.0  # 2-sigma coarse-scale SNR gate matching STEP1_MIN_STEP_Z
STEP1_ZHUOSIM_MAX_SIGMA_PX: float = float("inf")  # Unlimited blur scale (Change Log #63A)
STEP1_ZHUOSIM_SNR_NORM: float = 12.0  # Saturation SNR scale (3 * STEP1_RAYLEIGH_Z = 12.0)
STEP1_ZHUOSIM_5TAP_LEN: int = 5  # 5-tap uniform tangent average (-2, -1, 0, +1, +2) in 2D fallback
STEP1_TJ1D_CROSS_RADIUS: int = 4  # Normal-line crossing check half-width (px) for 1D T-junction fallback
STEP1_CROSS_GRAD_RATIO: float = 0.5  # Half-amplitude perpendicular-gradient crossing bound (|g_t| >= 0.5 * |g_n(0)|)
STEP1_UNIT_FLOAT_MAX: float = 1.0  # Upper bound for [0, 1] unit-float luma inference
# Safe upper bound on median grain std for [0, 1] unit-float inference: 10-bit grain in [0, 1] is
# typically 0.5/1023..10/1023 <= 0.01, whereas native 10-bit dark-fade grain is >= 0.1 code.
STEP1_UNIT_FLOAT_GRAIN_MAX: float = 0.05
STEP1_DIAG_BG_DIM_FACTOR: float = 0.85  # Diagnostic overlay background dim factor (85%; rendering only)
# Exact 95% statistical significance threshold (alpha = 0.05, standard two-sided 95% posterior certainty;
# never a raw pixel count!) for deciding whether a stretch or piece rises above chance:
STEP1_CERTAINTY_DECIDE_PROB: float = 0.95
STEP1_STRETCH_DECIDE_PROB: float = 0.5  # Stretch-level majority-over-alternative threshold (piece-level uses 0.95)
STEP1_NULL_PRIOR_FLOOR: float = 1.0 / 3.0  # Equal 3-way prior floor P(H_0) = max(1/3, 1 - answer_share)
STEP1_GL_ORDER: int = 64  # 64-point Gauss-Legendre quadrature order (error < 1e-10 even at n_eff=10000)
# Upper physical bound on single-vote error rate for any usable blur/grain class (strictly < 0.5 chance):
STEP1_MAX_SINGLE_VOTE_ERROR: float = 0.45
# Minimum Laplace-smoothed single-vote error rate floor (1 / (2 * STEP1_TILE_PX) ~= 0.03125) so a single
# correlated run never drives log-odds to +-infinity even when synthetic error is 0%:
STEP1_MIN_SINGLE_VOTE_ERROR: float = 1.0 / float(2 * STEP1_TILE_PX)
STEP1_CERTAINTY_FLOOR_PX: float = float(STEP1_TILE_PX)
STEP1_CURVED_DOT_ROOT_MIN: float = 0.25  # Trigger BFS normal-sign alignment when min dot(n, n_root) < 0.25
STEP1_Z_SAT_FLOOR: float = 0.3  # Minimum z_factor scaling for decided confidence (= STEP1_MIN_CONFIDENCE)
STEP1_FRONT_SAMPLE_OFFSET_PX: float = 4.0  # Flow sampling offset inside front side (half of 8-px probe box)
_NUM_EPS: float = 1e-12

# Deterministic 64-point Gauss-Legendre nodes/log-weights for composite Bayesian certainty integration.
_GL_NODES_GL, _GL_WEIGHTS_GL = np.polynomial.legendre.leggauss(STEP1_GL_ORDER)
_GL_LOG_HALF_WEIGHTS_GL = np.log(0.5 * _GL_WEIGHTS_GL)


# Empirical single-vote error rate e(blur_class, grain_class) calibrated STRICTLY on synthetic made pictures
# (low=0.5, med=2.0, high=5.0 10-bit grain; blur_class by min/max blur gap & grain SNR; NEVER tuned on real clips).
# Format: grain_class in ("low", "med", "high") x gap_class in ("wide", "moderate"):
#   - grain_class: low (sigma_grain <= 1.0), med (1.0 < sigma_grain <= 3.5), high (sigma_grain > 3.5)
#   - gap_class:   wide (gap >= 2.0 px), moderate (gap < 2.0 px)
# Conservative prior upper bounds derived from synthetic 7x3 evaluation (updated transparently by
# `calibrate_error_rate_table` if caller supplies a custom synthetic calibration table):
DEFAULT_SYNTHETIC_ERROR_RATE_TABLE: Dict[Tuple[str, str], float] = {
    ("low", "wide"): 0.05,
    ("low", "moderate"): 0.12,
    ("med", "wide"): 0.08,
    ("med", "moderate"): 0.16,
    ("high", "wide"): 0.14,
    ("high", "moderate"): 0.24,
}


class Step1ProposalState(IntEnum):
    """Change Log #54 addition ('edges propose, steps confirm'): separation proposal status per edge."""

    NONE = 0       # Not a valid edge proposal (below grain contrast floor)
    OPEN = 1       # Proposed by picture edge, NOT confirmed by a sudden blur step (awaits Stage 4 motion)
    CONFIRMED = 2  # Proposed by picture edge AND confirmed by a sudden step in blur between its sides


class Step1SilenceReason(IntEnum):
    """Explicit reason why an edge point (or whole frame) is silent (Rule 4 — zero silent ambiguity)."""

    NONE = 0
    PLAIN_SIDE = 1
    GRADUAL_COURSE = 2
    EQUAL_SHARPNESS = 3
    HIGH_SPREAD = 4
    AMBIGUOUS_WIDTH = 5
    LOW_CONTRAST = 6
    FADE_BELOW_GRAIN = 7
    DISSOLVE = 8
    ECHO_SUPPRESSED = 9
    INSUFFICIENT_STRETCH = 10


@dataclass(frozen=True)
class Step1EdgeStretch:
    """One coherent connected stretch of sudden depth-step points (for Stage 2 & future Stage 4)."""

    stretch_id: int
    n_points: int
    centroid_y: float
    centroid_x: float
    mean_ny: float
    mean_nx: float
    pos_votes: int
    neg_votes: int
    silent_votes: int
    vote: int  # +1 Side 0 (-n) front, -1 Side 1 (+n) front, 0 silent
    confidence: float
    silence_reason: int
    sigma_side0: float
    sigma_side1: float
    spread_side0: float
    spread_side1: float
    sigma_edge: float
    # Change Log #55 Point 6(a) certainty & independence metrics (never a raw minimum vote count!)
    answer_share: float = 0.0       # Share of points on this stretch that answered at all
    corr_len_px: float = 16.0       # Spatial correlation length (max of empirical Bartlett tau & physical probe width)
    n_eff: float = 0.0              # Effective independent vote count = (pos + neg) / corr_len_px
    single_vote_error: float = 0.10 # Synthetic-calibrated error rate e(blur_class, grain_class)
    prob_right: float = 0.0         # Bayesian posterior probability that winning side is right (in [0, 1])
    prob_chance: float = 1.0        # Bayesian posterior probability of null/chance hypothesis H0 (in [0, 1])


@dataclass(frozen=True)
class Step1CertaintyResult:
    """Change Log #55 Point 6(a)/(b) certainty measure for a stretch or piece (probability side is right)."""

    n_outline_total: int
    n_pos: int
    n_neg: int
    n_silent: int
    answer_share: float             # (n_pos + n_neg) / max(n_outline_total, 1)
    corr_len_px: float              # Effective correlation length over which votes agree by themselves
    n_eff: float                    # Effective independent votes (n_pos + n_neg) / corr_len_px
    k_pos_eff: float                # Effective independent +1 votes
    k_neg_eff: float                # Effective independent -1 votes
    single_vote_error: float        # e(blur_class, grain_class) from synthetic made-picture table
    winning_side: int               # +1 or -1 (majority direction before certainty gate), 0 if tied/empty
    decided_vote: int               # winning_side if prob_right >= decide_prob else 0 (SILENT)
    prob_right: float               # Posterior probability that winning_side is truly right (in [0, 1])
    prob_opposite: float            # Posterior probability that opposite side is truly right
    prob_chance: float              # Posterior probability of chance / null hypothesis H0
    blur_class: str
    grain_class: str
    silence_reason: str             # "NONE" | "LOW_CERTAINTY" | "NO_VOTES" | "TIED" | "TEMPORAL_DISPUTE"


@dataclass
class Step1DepthTemporalState:
    """Optional cross-frame state for Step 1 (Design points 30-31, Change Log #54 addition).

    Hard invariants:
      - Anything kept from earlier frames is strictly a STARTING VALUE / diagnostic hint,
        NEVER an extra vote and NEVER overrides the current frame's own measurement.
      - Cleared unconditionally on every scene cut (`cut_before=True`) AND on every unknown
        cut verdict (`cut_before=None`), guaranteeing the first frame after a cut produces the
        EXACT same output (0.0 ULP) as running completely alone.
      - Contains ZERO cut detector of its own; `cut_before` is strictly an input from the caller.
    """

    frames_since_reset: int = 0
    last_reset_reason: str = "init"
    last_shape: Optional[Tuple[int, int]] = None
    prior_step_y: Optional[np.ndarray] = None
    prior_step_x: Optional[np.ndarray] = None
    prior_step_ny: Optional[np.ndarray] = None
    prior_step_nx: Optional[np.ndarray] = None
    prior_step_vote: Optional[np.ndarray] = None
    prior_focal_sigma_px: Optional[float] = None

    def reset(self, reason: str = "explicit") -> None:
        self.frames_since_reset = 0
        self.last_reset_reason = str(reason)
        self.last_shape = None
        self.prior_step_y = None
        self.prior_step_x = None
        self.prior_step_ny = None
        self.prior_step_nx = None
        self.prior_step_vote = None
        self.prior_focal_sigma_px = None


@dataclass
class Step1DepthResult:
    """Single-frame Step 1 depth-step measurement result (pure CPU, no piece map, no motion)."""

    y: np.ndarray  # (N,) float32 sub-pixel Y coordinate
    x: np.ndarray  # (N,) float32 sub-pixel X coordinate
    y_int: np.ndarray  # (N,) int32 nearest integer Y coordinate
    x_int: np.ndarray  # (N,) int32 nearest integer X coordinate
    ny: np.ndarray  # (N,) float32 unit normal Y (points Side 0 `-n` -> Side 1 `+n`)
    nx: np.ndarray  # (N,) float32 unit normal X (points Side 0 `-n` -> Side 1 `+n`)
    sigma_side0: np.ndarray  # (N,) float32 total blur width on Side 0 (`-n`), NaN if plain
    sigma_side1: np.ndarray  # (N,) float32 total blur width on Side 1 (`+n`), NaN if plain
    spread_side0: np.ndarray  # (N,) float32 own local blur spread on Side 0, NaN if plain
    spread_side1: np.ndarray  # (N,) float32 own local blur spread on Side 1, NaN if plain
    sigma_edge: np.ndarray  # (N,) float32 total blur width of the outline itself
    is_sudden_step: np.ndarray  # (N,) bool Step 2 sudden depth-step mask (without needing a side)
    is_gradual: np.ndarray  # (N,) bool Step 2 gradual blur-course mask (NO step)
    proposal_state: np.ndarray  # (N,) int8 Step1ProposalState (NONE=0, OPEN=1, CONFIRMED=2)
    delta_sudden: np.ndarray  # (N,) float32 excess blur jump above smooth course on both sides
    step_z: np.ndarray  # (N,) float32 delta_sudden / combined own spread
    vote: np.ndarray  # (N,) int8 per-point side vote (+1 Side 0 front, -1 Side 1 front, 0 silent)
    stretch_vote: np.ndarray  # (N,) int8 coherent stretch-pooled vote per point
    stretch_id: np.ndarray  # (N,) int32 connected stretch ID (>= 1 for sudden steps, 0 otherwise)
    confidence: np.ndarray  # (N,) float32 in [0, 1]
    silence_reason: np.ndarray  # (N,) int8 Step1SilenceReason code per point
    stretches: List[Step1EdgeStretch]
    height: int
    width: int
    grain_sigma_median_10bit: float
    frame_silence_reason: Step1SilenceReason
    silence_counts: Dict[str, int]
    diagnostics: Dict[str, Any] = field(default_factory=dict)

    @property
    def sudden_indices(self) -> np.ndarray:
        return np.flatnonzero(self.is_sudden_step)

    @property
    def decided_indices(self) -> np.ndarray:
        return np.flatnonzero(self.is_sudden_step & (self.vote != 0))


# ==============================================================================
# Deterministic Scale-Bank & Input Helpers
# ==============================================================================
_LOC_KERNELS: Dict[float, Tuple[np.ndarray, np.ndarray, float]] = {}
_LOC_C_D1_5TAP: Dict[float, float] = {}
_BOX5_UNIFORM = np.full(STEP1_ZHUOSIM_5TAP_LEN, 1.0 / float(STEP1_ZHUOSIM_5TAP_LEN), dtype=np.float64)
for _s_loc in STEP1_PROFILE_SCALES:
    _k0 = _gauss_1d(_s_loc)
    _k1 = _gauss_d1_corr_1d(_s_loc)
    _c_d1 = float(np.sum(_k1 * _k1) * np.sum(_k0 * _k0))
    # Exact correlated white-noise variance gain for a 5-tap uniform tangent average of the separable
    # derivative filter (k_1(n) * k_0(t)) * box_5(t) = k_1(n) * (k_0 * box_5)(t).
    _k0_5tap = np.convolve(_k0, _BOX5_UNIFORM, mode="full")
    _c_d1_5tap = float(np.sum(_k1 * _k1) * np.sum(_k0_5tap * _k0_5tap))
    _LOC_KERNELS[_s_loc] = (_k0.astype(np.float32), _k1.astype(np.float32), _c_d1)
    _LOC_C_D1_5TAP[_s_loc] = _c_d1_5tap


def _to_numpy_2d(arr: Any) -> Tuple[np.ndarray, bool]:
    """Convert NumPy array or PyTorch tensor to a 2D CPU NumPy array without invoking CUDA."""
    is_uint8 = False
    if hasattr(arr, "detach") and callable(arr.detach):
        arr = arr.detach().cpu().numpy()
    np_arr = np.asarray(arr)
    if np_arr.ndim == 3 and np_arr.shape[0] == 1:
        np_arr = np_arr[0]
    elif np_arr.ndim == 3 and np_arr.shape[-1] == 1:
        np_arr = np_arr[..., 0]
    if np_arr.ndim != 2:
        raise ValueError(f"Expected 2D full-res luma plane, got shape {tuple(np_arr.shape)}")
    is_uint8 = np_arr.dtype == np.uint8
    return np_arr, is_uint8


def _normalize_to_10bit(
    Y_full: Any,
    sigma_grain: Optional[Union[float, np.ndarray]],
    intensity_range: Optional[float],
    quantization_step: float,
) -> Tuple[np.ndarray, Optional[Union[float, np.ndarray]], float, str]:
    """Normalize luma & optional sigma_grain into canonical 10-bit [0, 1023] scale safely.

    CRITICAL: Never falsely stretches a dark/faded 10-bit float frame up by 4x as if it were 8-bit!
    """
    y_raw, is_uint8 = _to_numpy_2d(Y_full)
    y_f64 = y_raw.astype(np.float64, copy=False)
    fin = np.isfinite(y_f64)

    sg_raw_med = 0.0
    sg_arr: Optional[np.ndarray] = None
    if sigma_grain is not None:
        if hasattr(sigma_grain, "detach") and callable(sigma_grain.detach):
            sigma_grain = sigma_grain.detach().cpu().numpy()
        sg_np = np.asarray(sigma_grain, dtype=np.float64)
        sg_fin = sg_np[np.isfinite(sg_np)]
        sg_raw_med = float(np.median(sg_fin)) if sg_fin.size > 0 else 0.0
        sg_arr = sg_np

    q_step = float(quantization_step)
    if intensity_range is not None:
        scale_10 = STEP1_10BIT_FULL_SCALE / float(intensity_range)
        bucket = "explicit_intensity_range"
    elif q_step > 0.0:
        scale_10 = 1.0 / q_step
        bucket = "quantization_step"
    elif is_uint8:
        scale_10 = STEP1_10BIT_FULL_SCALE / 255.0
        bucket = "integer_uint8"
    elif np.issubdtype(y_raw.dtype, np.integer):
        scale_10 = 1.0
        bucket = "integer_10bit"
    else:
        abs_fin = np.abs(y_f64[fin])
        y_max = float(abs_fin.max()) if abs_fin.size > 0 else 0.0
        # Only infer [0, 1] unit float when actual max luma <= 1.0 + 1e-6 AND (no grain given OR
        # median grain <= 0.05): prevents dark 10-bit float fades (e.g. y_max=1.4, sg=0.2) from ever
        # being stretched 1023x into fake grain = 204.6!
        sg_ok_unit = (sg_arr is None) or (math.isfinite(sg_raw_med) and sg_raw_med <= STEP1_UNIT_FLOAT_GRAIN_MAX)
        if y_max > 0.0 and y_max <= (STEP1_UNIT_FLOAT_MAX + STEP1_PROJ_EPS) and sg_ok_unit:
            scale_10 = STEP1_10BIT_FULL_SCALE
            bucket = "float_unit_0_1"
        else:
            scale_10 = 1.0
            bucket = "float_10bit_0_1023"

    y10 = np.where(fin, y_f64 * scale_10, np.nan).astype(np.float32)
    sg10: Optional[Union[float, np.ndarray]] = None
    if sg_arr is not None:
        if sg_arr.ndim == 0:
            sg10 = max(0.0, float(sg_arr.item()) * scale_10)
        else:
            sg_scaled = sg_arr * scale_10
            sg_safe = np.where(np.isfinite(sg_scaled), sg_scaled, 0.0)
            sg10 = np.maximum(sg_safe, 0.0).astype(np.float32)
    return y10, sg10, scale_10, bucket


def _bilinear_sample(img: np.ndarray, ys: np.ndarray, xs: np.ndarray) -> np.ndarray:
    """Exact deterministic float64 bilinear lookup on a 2D image."""
    H, W = img.shape
    if H == 0 or W == 0 or ys.size == 0 or xs.shape != ys.shape:
        return np.full(ys.shape, np.nan, dtype=np.float64)
    yc = np.clip(ys.astype(np.float64, copy=False), 0.0, float(H - 1))
    xc = np.clip(xs.astype(np.float64, copy=False), 0.0, float(W - 1))
    y0 = np.floor(yc).astype(np.intp)
    x0 = np.floor(xc).astype(np.intp)
    y1 = np.minimum(y0 + 1, H - 1)
    x1 = np.minimum(x0 + 1, W - 1)
    fy = yc - y0
    fx = xc - x0
    v00 = img[y0, x0].astype(np.float64, copy=False)
    v01 = img[y0, x1].astype(np.float64, copy=False)
    v10 = img[y1, x0].astype(np.float64, copy=False)
    v11 = img[y1, x1].astype(np.float64, copy=False)
    return (v00 * (1.0 - fx) + v01 * fx) * (1.0 - fy) + (v10 * (1.0 - fx) + v11 * fx) * fy


def _integral_box_sum(ii: np.ndarray, y0: np.ndarray, x0: np.ndarray, y1: np.ndarray, x1: np.ndarray) -> np.ndarray:
    """Query inclusive [y0..y1] x [x0..x1] box sums from a cv2.integral (H+1, W+1) float64 image."""
    return ii[y1 + 1, x1 + 1] - ii[y0, x1 + 1] - ii[y1 + 1, x0] + ii[y0, x0]


def _canonical_normal_orientation(ny: np.ndarray, nx: np.ndarray) -> Tuple[np.ndarray, np.ndarray]:
    """Orient unsigned unit normals deterministically so `(nx > 0) or (nx == 0 and ny >= 0)`."""
    flip = (nx < 0.0) | ((nx == 0.0) & (ny < 0.0))
    return np.where(flip, -ny, ny).astype(np.float32), np.where(flip, -nx, nx).astype(np.float32)


def _orient_bin_from_normal(ny: np.ndarray, nx: np.ndarray) -> np.ndarray:
    """Map unit normal `(ny, nx)` into 4 orientation bins covering [0, pi): 0, 45, 90, 135 deg (+-22.5 deg)."""
    ang = np.mod(np.arctan2(ny.astype(np.float64), nx.astype(np.float64)), math.pi)
    return (np.floor((ang + math.pi / 8.0) / (math.pi / 4.0)).astype(np.int32)) % STEP1_ORIENT_BINS


def _empty_step1_result(
    H: int,
    W: int,
    grain_med: float,
    frame_reason: Step1SilenceReason,
    elapsed_ms: float,
    extra_diag: Optional[Dict[str, Any]] = None,
) -> Step1DepthResult:
    z_f = np.zeros(0, dtype=np.float32)
    z_i32 = np.zeros(0, dtype=np.int32)
    z_i8 = np.zeros(0, dtype=np.int8)
    z_b = np.zeros(0, dtype=bool)
    counts = {r.name: 0 for r in Step1SilenceReason}
    diag: Dict[str, Any] = {
        "n_points": 0,
        "n_proposed": 0,
        "n_confirmed": 0,
        "n_open": 0,
        "n_sudden_steps": 0,
        "n_gradual": 0,
        "n_decided_pos": 0,
        "n_decided_neg": 0,
        "n_silent": 0,
        "n_stretches": 0,
        "elapsed_ms": float(elapsed_ms),
        "frame_silence_reason": frame_reason.name,
    }
    if extra_diag:
        diag.update(extra_diag)
    return Step1DepthResult(
        y=z_f,
        x=z_f,
        y_int=z_i32,
        x_int=z_i32,
        ny=z_f,
        nx=z_f,
        sigma_side0=z_f,
        sigma_side1=z_f,
        spread_side0=z_f,
        spread_side1=z_f,
        sigma_edge=z_f,
        is_sudden_step=z_b,
        is_gradual=z_b,
        proposal_state=z_i8,
        delta_sudden=z_f,
        step_z=z_f,
        vote=z_i8,
        stretch_vote=z_i8,
        stretch_id=z_i32,
        confidence=z_f,
        silence_reason=z_i8,
        stretches=[],
        height=int(H),
        width=int(W),
        grain_sigma_median_10bit=float(grain_med),
        frame_silence_reason=frame_reason,
        silence_counts=counts,
        diagnostics=diag,
    )


# ==============================================================================
# Step 1A: True-Edge Localization Along Normal (Sub-Pixel Precision)
# ==============================================================================
def _compute_multiscale_gradients(
    y10_safe: np.ndarray,
) -> Dict[float, Tuple[np.ndarray, np.ndarray, float]]:
    """Compute separable Gaussian first derivatives `(gx, gy, c_d1)` at s in (1, 2, 4) px."""
    out: Dict[float, Tuple[np.ndarray, np.ndarray, float]] = {}
    y32 = np.ascontiguousarray(y10_safe, dtype=np.float32)
    for s_val in STEP1_PROFILE_SCALES:
        k0, k1, c_d1 = _LOC_KERNELS[s_val]
        gx = cv2.sepFilter2D(y32, cv2.CV_32F, k1, k0, borderType=cv2.BORDER_REPLICATE)
        gy = cv2.sepFilter2D(y32, cv2.CV_32F, k0, k1, borderType=cv2.BORDER_REPLICATE)
        out[s_val] = (gx, gy, c_d1)
    return out


def _localize_edges_along_normal(
    y0: np.ndarray,
    x0: np.ndarray,
    ny_init: np.ndarray,
    nx_init: np.ndarray,
    grads: Dict[float, Tuple[np.ndarray, np.ndarray, float]],
    sigma_n_map: np.ndarray,
    search_radius: int,
    preserve_normal_sign: bool,
    edge_width_hint: Optional[np.ndarray] = None,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Search along `n` within `+-search_radius` for the strongest normal-aligned gradient peak
    above the Rayleigh grain floor, then refine to sub-pixel precision via parabolic 3-tap fit.

    Returns `(y_sub, x_sub, ny_ref, nx_ref, best_snr, found_mask)`.
    """
    H, W = sigma_n_map.shape
    N = int(y0.size)
    if N == 0:
        z_f = np.zeros(0, dtype=np.float32)
        return z_f, z_f, z_f, z_f, z_f, np.zeros(0, dtype=bool)

    y0_f = y0.astype(np.float64, copy=False)
    x0_f = x0.astype(np.float64, copy=False)
    ny_f = ny_init.astype(np.float64, copy=False)
    nx_f = nx_init.astype(np.float64, copy=False)
    r_srch = max(0, int(search_radius))

    # Build normalized multi-scale gradient SNR + scale-weighted strength across s in (1, 2, 4).
    # For a step edge of height A and blur sigma:
    #   s * g_s(0) = (A / sqrt(2*pi)) * (s / sqrt(sigma^2 + s^2)),
    # while noise std of (s * g_s) is s * sqrt(c_d1) * sigma_n ~= const_scale * sigma_n.
    # Evaluating SNR_s = |grad_s . n| / (max(sigma_n, quant_floor) * sqrt(c_d1)) peaks cleanly at
    # the matched scale AND peaks strictly at the true sub-pixel edge center u = 0!
    u_grid = np.arange(-r_srch, r_srch + 1, dtype=np.float64)  # (U,)
    U = int(u_grid.size)

    best_score = np.full(N, -1.0, dtype=np.float64)
    best_u_idx = np.full(N, r_srch, dtype=np.int32)
    best_scale = np.full(N, STEP1_PROFILE_SCALES[0], dtype=np.float64)
    best_gn_prev = np.zeros(N, dtype=np.float64)
    best_gn_curr = np.zeros(N, dtype=np.float64)
    best_gn_next = np.zeros(N, dtype=np.float64)
    best_gx_peak = np.zeros(N, dtype=np.float64)
    best_gy_peak = np.zeros(N, dtype=np.float64)

    # Vectorized over offsets u in chunks to keep RAM tiny even at 4K (600k edges).
    chunk = 65536
    sn_floor_map = np.maximum(sigma_n_map.astype(np.float64, copy=False), _QUANT_STD_10BIT)

    for c0 in range(0, N, chunk):
        c1 = min(N, c0 + chunk)
        yc0 = y0_f[c0:c1]
        xc0 = x0_f[c0:c1]
        nyc = ny_f[c0:c1]
        nxc = nx_f[c0:c1]
        M = c1 - c0

        # Sample coordinates (M, U) using continuous bilinear interpolation (zero diagonal pixel duplication!)
        ys_u = yc0[:, None] + nyc[:, None] * u_grid[None, :]
        xs_u = xc0[:, None] + nxc[:, None] * u_grid[None, :]
        in_b = (ys_u >= 1.0) & (ys_u <= float(H - 2)) & (xs_u >= 1.0) & (xs_u <= float(W - 2))
        sn_u = _bilinear_sample(sn_floor_map, ys_u, xs_u)

        # Keep edge_width_hint parameter for API compatibility, but do NOT hard-lock to a single scale
        # bucket (noisy/NaN hints previously locked wide blurred candidates to s=1.0 only). Step A + Step B
        # MRS cleanly evaluates all 3 scales (1.0, 2.0, 4.0) deterministically in both modes.
        _ = edge_width_hint

        sc_best = np.full(M, -1.0, dtype=np.float64)
        idx_best = np.full(M, r_srch, dtype=np.int32)
        s_win = np.full(M, STEP1_PROFILE_SCALES[0], dtype=np.float64)
        gn_m_win = np.zeros(M, dtype=np.float64)
        gn_0_win = np.zeros(M, dtype=np.float64)
        gn_p_win = np.zeros(M, dtype=np.float64)
        gx_win = np.zeros(M, dtype=np.float64)
        gy_win = np.zeros(M, dtype=np.float64)
        snr_win = np.full(M, -1.0, dtype=np.float64)

        rows = np.arange(M, dtype=np.intp)
        # Precompute per-scale valid amplitude proxy `a_proxy = sqrt(2*pi) * s * |g_n|` (scale-invariant
        # step contrast estimate — ZERO artificial 16x noise-smoothing bias toward s=4!).
        scale_data: List[Tuple[float, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]] = []
        a_max_all = np.full((M, U), -1.0, dtype=np.float64)
        for s_val in STEP1_PROFILE_SCALES:
            gx_s, gy_s, c_d1 = grads[s_val]
            gx_u = _bilinear_sample(gx_s, ys_u, xs_u)
            gy_u = _bilinear_sample(gy_s, ys_u, xs_u)
            gmag_u = np.sqrt(gx_u * gx_u + gy_u * gy_u)
            gn_signed = gx_u * nxc[:, None] + gy_u * nyc[:, None]
            gn_abs = np.abs(gn_signed)
            aligned = in_b & (gmag_u > _NUM_EPS) & (gn_abs >= STEP1_NORMAL_ALIGN_COS_MIN * gmag_u)
            snr_u = gn_abs / (sn_u * math.sqrt(c_d1) + _NUM_EPS)
            a_proxy = math.sqrt(2.0 * math.pi) * s_val * gn_abs
            a_gate = np.maximum(STEP1_GRAIN_SPAN * sn_u, STEP1_MIN_CONTRAST_10BIT)
            ok_u = aligned & (snr_u >= STEP1_RAYLEIGH_Z) & (a_proxy >= a_gate)

            a_val_u = np.where(ok_u, a_proxy, -1.0)
            a_max_all = np.maximum(a_max_all, a_val_u)
            scale_data.append((s_val, a_val_u, snr_u, gn_abs, gx_u, gy_u, ok_u))

        # Step A: Find strongest step crest `u_peak_global` by scale-invariant step amplitude `a_max_all`
        u_global = np.argmax(a_max_all, axis=1)
        a_peak_global = a_max_all[rows, u_global]
        has_any = a_peak_global > 0.0

        # Step B: Elder & Zucker Minimum-Reliable-Scale (MRS) refinement around `u_global` (+-2 px):
        # Pick the FINEST scale (1.0 -> 2.0 -> 4.0) that passes SNR/contrast AND retains >= 50% of the
        # coarse step amplitude (exact half-asymptote matched scale -> <0.05 px bias on sharp edges,
        # while automatically using s=2 or s=4 on wide blurred edges!).
        u_idx_arange = np.arange(U, dtype=np.int32)[None, :]
        near_peak = np.abs(u_idx_arange - u_global[:, None]) <= 2
        chosen = np.zeros(M, dtype=bool)
        for s_val, a_val_u, snr_u, gn_abs, gx_u, gy_u, ok_u in scale_data:
            need = has_any & (~chosen)
            if not np.any(need):
                break
            # At this scale, look for local peak within +-2 px of u_global with amplitude >= 0.5 * a_peak_global
            cand_s = ok_u & near_peak & (a_val_u >= 0.5 * a_peak_global[:, None])
            sc_s = np.where(cand_s, gn_abs, -1.0)
            u_s = np.argmax(sc_s, axis=1)
            pk_s = sc_s[rows, u_s]
            take = need & (pk_s > 0.0)
            if np.any(take):
                t_rows = rows[take]
                u_t = u_s[take]
                chosen[take] = True
                sc_best[take] = a_val_u[t_rows, u_t]
                snr_win[take] = snr_u[t_rows, u_t]
                idx_best[take] = u_t.astype(np.int32)
                s_win[take] = s_val
                um = np.maximum(u_t - 1, 0)
                up = np.minimum(u_t + 1, U - 1)
                gn_m_win[take] = gn_abs[t_rows, um]
                gn_0_win[take] = gn_abs[t_rows, u_t]
                gn_p_win[take] = gn_abs[t_rows, up]
                gx_win[take] = gx_u[t_rows, u_t]
                gy_win[take] = gy_u[t_rows, u_t]

        # Fallback if somehow no scale met 0.5*a_peak_global inside +-2 px (take global coarsest winning scale)
        rem_f = has_any & (~chosen)
        if np.any(rem_f):
            for s_val, a_val_u, snr_u, gn_abs, gx_u, gy_u, ok_u in reversed(scale_data):
                r_rows = rows[rem_f]
                u_r = u_global[rem_f]
                ok_r = ok_u[r_rows, u_r]
                if not np.any(ok_r):
                    continue
                rr_ok = r_rows[ok_r]
                ur_ok = u_r[ok_r]
                chosen[rr_ok] = True
                rem_f[rr_ok] = False
                sc_best[rr_ok] = a_val_u[rr_ok, ur_ok]
                snr_win[rr_ok] = snr_u[rr_ok, ur_ok]
                idx_best[rr_ok] = ur_ok.astype(np.int32)
                s_win[rr_ok] = s_val
                um = np.maximum(ur_ok - 1, 0)
                up = np.minimum(ur_ok + 1, U - 1)
                gn_m_win[rr_ok] = gn_abs[rr_ok, um]
                gn_0_win[rr_ok] = gn_abs[rr_ok, ur_ok]
                gn_p_win[rr_ok] = gn_abs[rr_ok, up]
                gx_win[rr_ok] = gx_u[rr_ok, ur_ok]
                gy_win[rr_ok] = gy_u[rr_ok, ur_ok]

        best_score[c0:c1] = snr_win
        best_u_idx[c0:c1] = idx_best
        best_scale[c0:c1] = s_win
        best_gn_prev[c0:c1] = gn_m_win
        best_gn_curr[c0:c1] = gn_0_win
        best_gn_next[c0:c1] = gn_p_win
        best_gx_peak[c0:c1] = gx_win
        best_gy_peak[c0:c1] = gy_win

    found = best_score >= STEP1_RAYLEIGH_Z
    u_int = np.where(found, u_grid[best_u_idx], 0.0)

    # Exact 3-tap parabolic sub-pixel refinement anchored strictly on the continuous bilinear
    # peak coordinate `(y_peak, x_peak) = (y0_f + u_int * ny_f, x0_f + u_int * nx_f)`.
    y_peak = y0_f + u_int * ny_f
    x_peak = x0_f + u_int * nx_f
    denom = best_gn_prev - 2.0 * best_gn_curr + best_gn_next
    interior = found & (best_u_idx > 0) & (best_u_idx < (U - 1)) & (denom < -_NUM_EPS)
    du = np.where(interior, 0.5 * (best_gn_prev - best_gn_next) / np.where(interior, denom, -1.0), 0.0)
    du = np.clip(du, -0.5, 0.5)

    y_sub = np.where(found, np.clip(y_peak + du * ny_f, 0.0, float(H - 1)), np.clip(y0_f, 0.0, float(H - 1))).astype(np.float32)
    x_sub = np.where(found, np.clip(x_peak + du * nx_f, 0.0, float(W - 1)), np.clip(x0_f, 0.0, float(W - 1))).astype(np.float32)

    # Refine normal directly from picture gradient at the localized peak
    gnorm = np.sqrt(best_gx_peak * best_gx_peak + best_gy_peak * best_gy_peak)
    g_ok = found & (gnorm > _NUM_EPS)
    nx_g = np.where(g_ok, best_gx_peak / np.where(g_ok, gnorm, 1.0), nx_f)
    ny_g = np.where(g_ok, best_gy_peak / np.where(g_ok, gnorm, 1.0), ny_f)
    if preserve_normal_sign:
        dot_init = nx_g * nx_f + ny_g * ny_f
        flip_s = dot_init < 0.0
        nx_ref = np.where(flip_s, -nx_g, nx_g).astype(np.float32)
        ny_ref = np.where(flip_s, -ny_g, ny_g).astype(np.float32)
    else:
        ny_ref, nx_ref = _canonical_normal_orientation(ny_g, nx_g)

    return y_sub, x_sub, ny_ref, nx_ref, best_score.astype(np.float32), found


# ==============================================================================
# Step 1B: One-Pass Orientation-Matched Side Widths & Own Spreads (Integral Images)
# ==============================================================================
@dataclass
class _SideIntegralBank:
    """O(H*W) float64 integral images for 4 orientation channels + non-orthogonal fallbacks."""

    H: int
    W: int
    s0_dir: List[np.ndarray]  # weight sum per orientation bin (0..3)
    s1_dir: List[np.ndarray]  # weight * width sum
    s2_dir: List[np.ndarray]  # weight * width^2 sum
    c0_dir: List[np.ndarray]  # integer edge pixel count
    s0_iso: np.ndarray
    s1_iso: np.ndarray
    s2_iso: np.ndarray
    c0_iso: np.ndarray
    c0_raw: np.ndarray
    # Backward-compatible appended fields (Defects 8, 13, 14a):
    s0_sq_dir: Optional[List[np.ndarray]] = None       # sum(w_i^2) per bin for Kish Bessel correction
    s0_nonorth: Optional[List[np.ndarray]] = None      # zero-double-count union {(b-1)%4, b, (b+1)%4}
    s1_nonorth: Optional[List[np.ndarray]] = None
    s2_nonorth: Optional[List[np.ndarray]] = None
    c0_nonorth: Optional[List[np.ndarray]] = None
    s0_sq_nonorth: Optional[List[np.ndarray]] = None
    c0_raw_nonorth: Optional[List[np.ndarray]] = None  # raw non-orth count for gap-jump guard
    # Lazy 4K-lean sources (only materialized on demand for the queried bin):
    _clean_bin_masks: Optional[List[np.ndarray]] = None
    _raw_bin_masks: Optional[List[np.ndarray]] = None
    _rw_f64: Optional[np.ndarray] = None  # float32 accepted for 4K RAM savings
    _rc_f64: Optional[np.ndarray] = None
    _nonorth_cache: Optional[Dict[int, Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]]] = None
    _raw_nonorth_cache: Optional[Dict[int, np.ndarray]] = None


def _get_nonorth_bin(
    bank: _SideIntegralBank, b: int
) -> Optional[Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]]:
    """Return (s0, s1, s2, c0, s0_sq) for non-orthogonal union {(b-1)%4, b, (b+1)%4}."""
    if bank.s0_nonorth is not None and bank.s1_nonorth is not None and bank.s2_nonorth is not None and bank.c0_nonorth is not None and bank.s0_sq_nonorth is not None:
        return (bank.s0_nonorth[b], bank.s1_nonorth[b], bank.s2_nonorth[b], bank.c0_nonorth[b], bank.s0_sq_nonorth[b])
    if bank._clean_bin_masks is None or bank._rw_f64 is None or bank._rc_f64 is None:
        return None
    if bank._nonorth_cache is None:
        bank._nonorth_cache = {}
    if b in bank._nonorth_cache:
        return bank._nonorth_cache[b]
    bm = (b - 1) % STEP1_ORIENT_BINS
    bp = (b + 1) % STEP1_ORIENT_BINS
    m_no = bank._clean_bin_masks[bm] | bank._clean_bin_masks[b] | bank._clean_bin_masks[bp]
    w_no = np.where(m_no, bank._rc_f64, 0.0).astype(np.float64, copy=False)
    i_s0 = cv2.integral(w_no, sdepth=cv2.CV_64F)
    wsq_no = w_no * w_no
    i_s0sq = cv2.integral(wsq_no, sdepth=cv2.CV_64F)
    del wsq_no
    w1_no = w_no * np.where(m_no, bank._rw_f64, 0.0).astype(np.float64, copy=False)
    del w_no
    i_s1 = cv2.integral(w1_no, sdepth=cv2.CV_64F)
    w2_no = w1_no * np.where(m_no, bank._rw_f64, 0.0).astype(np.float64, copy=False)
    del w1_no
    i_s2 = cv2.integral(w2_no, sdepth=cv2.CV_64F)
    del w2_no
    c_no = m_no.astype(np.float64)
    i_c0 = cv2.integral(c_no, sdepth=cv2.CV_64F)
    del c_no
    tup = (i_s0, i_s1, i_s2, i_c0, i_s0sq)
    bank._nonorth_cache[b] = tup
    return tup


def _get_raw_nonorth_bin(bank: _SideIntegralBank, b: int) -> Optional[np.ndarray]:
    if bank.c0_raw_nonorth is not None:
        return bank.c0_raw_nonorth[b]
    if bank._raw_bin_masks is None:
        return None
    if bank._raw_nonorth_cache is None:
        bank._raw_nonorth_cache = {}
    if b in bank._raw_nonorth_cache:
        return bank._raw_nonorth_cache[b]
    bm = (b - 1) % STEP1_ORIENT_BINS
    bp = (b + 1) % STEP1_ORIENT_BINS
    mr_no = bank._raw_bin_masks[bm] | bank._raw_bin_masks[b] | bank._raw_bin_masks[bp]
    arr = cv2.integral(mr_no.astype(np.float64), sdepth=cv2.CV_64F)
    bank._raw_nonorth_cache[b] = arr
    return arr


def _make_oriented_tangent_kernel(ax_x: float, ax_y: float, size: int, width_px: int = 3) -> np.ndarray:
    """Build an orientation-aligned tangent kernel for normal `(ax_x, ax_y)` (tangent `(-ax_y, ax_x)`)."""
    half = size // 2
    yy, xx = np.mgrid[-half : half + 1, -half : half + 1]
    n_dist = np.abs(xx * ax_x + yy * ax_y)
    t_dist = np.abs(xx * (-ax_y) + yy * ax_x)
    n_tol = STEP1_NORMAL_BAND_HALF if width_px >= 3 else 0.25
    return ((t_dist <= float(half) + STEP1_PROJ_EPS) & (n_dist <= n_tol + STEP1_PROJ_EPS)).astype(np.uint8)


def _build_side_integral_bank(bw: BlurWidthResult) -> _SideIntegralBank:
    """Build float64 integral images over coherent 1D total-blur edges in ONE O(H*W) pass.

    Physics cleanliness gates (eliminating 2D corner width inflation, fine-texture blindness,
    and orthogonal smear leakage):
      1. Overlapping +-30 deg orientation channels around 0, 45, 90, 135 deg (`|n . e_b| >= cos(30 deg)`),
         so 0 deg and 90 deg (and 45 deg and 135 deg) NEVER mix!
      2. Orientation-aligned 9-tap (3-px normal ribbon) tangent kernel `k_tang_b` for edge majority,
         paired with a 5-tap (3-px normal ribbon) orthogonal-rejection kernel `k_orth_b`, so corners
         and T-junctions on the tangent line are rejected while parallel stripes and tile midpoints
         survive cleanly!
      3. Allows razor-sharp `rw >= 0.0` edges (matching blur_width.py's `[0.0, max_width]` output).
    """
    H, W = int(bw.height), int(bw.width)
    ed = bw.edges
    rw = ed.raw_width_px.astype(np.float64, copy=False)
    rc_raw = ed.raw_confidence_px if ed.raw_confidence_px is not None else ed.confidence
    rc = rc_raw.astype(np.float64, copy=False)
    nx_e = ed.normal_x.astype(np.float64, copy=False)
    ny_e = ed.normal_y.astype(np.float64, copy=False)

    valid_raw = (
        (ed.edge_mask | ed.motion_swamped_mask)
        & np.isfinite(rw)
        & (rw >= 0.0)
        & np.isfinite(rc)
        & (rc >= STEP1_MIN_CONFIDENCE)
        & np.isfinite(nx_e)
        & np.isfinite(ny_e)
    )

    # 4 cardinal/diagonal axes at 0, 45, 90, 135 deg with +-30 deg alignment (strictly disjoint from 90 deg orth!)
    axes = (
        (1.0, 0.0),
        (math.sqrt(0.5), math.sqrt(0.5)),
        (0.0, 1.0),
        (-math.sqrt(0.5), math.sqrt(0.5)),
    )
    k3 = np.ones((3, 3), dtype=np.uint8)
    raw_bin_masks: List[np.ndarray] = []
    cnt_3x3: List[np.ndarray] = []
    for ax_x, ax_y in axes:
        aligned_b = valid_raw & (np.abs(nx_e * ax_x + ny_e * ax_y) >= STEP1_SIDE_NORMAL_ALIGN_COS_MIN)
        raw_bin_masks.append(aligned_b)
        cnt_3x3.append(cv2.filter2D(aligned_b.astype(np.uint8), cv2.CV_16S, k3, borderType=cv2.BORDER_CONSTANT))

    # Convolve bin `b`, `orth_b`, and `valid_raw` with bin `b`'s OWN orientation-aligned tangent kernel
    # (NEVER reuse cnt_tang[orth_b], which measures along orth_b's tangent = b's normal!).
    clean_bin_masks: List[np.ndarray] = []
    any_clean = np.zeros((H, W), dtype=bool)
    for b in range(STEP1_ORIENT_BINS):
        orth_b = (b + 2) % STEP1_ORIENT_BINS
        ax_x, ax_y = axes[b]
        k_o = _make_oriented_tangent_kernel(ax_x, ax_y, STEP1_ORTH_CLEAR_KERNEL, width_px=3)
        cnt_b = cv2.filter2D(raw_bin_masks[b].astype(np.uint8), cv2.CV_16S, k_o, borderType=cv2.BORDER_CONSTANT)
        cnt_orth = cv2.filter2D(raw_bin_masks[orth_b].astype(np.uint8), cv2.CV_16S, k_o, borderType=cv2.BORDER_CONSTANT)
        any_tang_b = cv2.filter2D(valid_raw.astype(np.uint8), cv2.CV_16S, k_o, borderType=cv2.BORDER_CONSTANT)
        orth_ok = cnt_orth == 0
        mb = raw_bin_masks[b] & (cnt_3x3[b] >= 2) & orth_ok & (2 * cnt_b >= any_tang_b)
        clean_bin_masks.append(mb)
        any_clean |= mb

    extra_cm = getattr(ed, "candidate_edge_mask", None)
    all_contours = valid_raw | (
        np.asarray(extra_cm, dtype=bool)
        if (extra_cm is not None and np.asarray(extra_cm).shape == (H, W))
        else valid_raw
    )
    c0_raw_f64 = all_contours.astype(np.float64)
    c0_raw = cv2.integral(c0_raw_f64, sdepth=cv2.CV_64F)
    del c0_raw_f64, all_contours, any_clean, cnt_3x3

    s0_dir: List[np.ndarray] = []
    s1_dir: List[np.ndarray] = []
    s2_dir: List[np.ndarray] = []
    c0_dir: List[np.ndarray] = []
    s0_sq_dir: List[np.ndarray] = []
    for b in range(STEP1_ORIENT_BINS):
        mb = clean_bin_masks[b]
        wb = np.where(mb, rc, 0.0)
        s0_dir.append(cv2.integral(wb, sdepth=cv2.CV_64F))
        wsqb = wb * wb
        s0_sq_dir.append(cv2.integral(wsqb, sdepth=cv2.CV_64F))
        del wsqb
        w1b = wb * np.where(mb, rw, 0.0)
        del wb
        s1_dir.append(cv2.integral(w1b, sdepth=cv2.CV_64F))
        w2b = w1b * np.where(mb, rw, 0.0)
        del w1b
        s2_dir.append(cv2.integral(w2b, sdepth=cv2.CV_64F))
        del w2b
        cb = mb.astype(np.float64)
        c0_dir.append(cv2.integral(cb, sdepth=cv2.CV_64F))
        del cb

    return _SideIntegralBank(
        H=H,
        W=W,
        s0_dir=s0_dir,
        s1_dir=s1_dir,
        s2_dir=s2_dir,
        c0_dir=c0_dir,
        s0_iso=None,
        s1_iso=None,
        s2_iso=None,
        c0_iso=None,
        c0_raw=c0_raw,
        s0_sq_dir=s0_sq_dir,
        _clean_bin_masks=clean_bin_masks,
        _raw_bin_masks=raw_bin_masks,
        _rw_f64=rw.astype(np.float32, copy=False),
        _rc_f64=rc.astype(np.float32, copy=False),
    )


def _query_side_box_stats(
    bank: _SideIntegralBank,
    cy: np.ndarray,
    cx: np.ndarray,
    obins: np.ndarray,
    half_px: int,
    *,
    allow_isotropic_fallback: bool = False,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Query orientation-matched `(mean_w, spread_w, count, valid)` inside `[cy-r..cy+r] x [cx-r..cx+r]`.

    CRITICAL PHYSICS INVARIANT:
      By default `allow_isotropic_fallback=False`. Even when `allow_isotropic_fallback=True` (Pass 4),
      only non-orthogonal adjacent bins `{(b-1)%4, b, (b+1)%4}` are pooled — strictly excluding the
      orthogonal bin `(b+2)%4` so un-smeared 90-deg edges never leak into motion-smeared sides!
    """
    H, W = bank.H, bank.W
    N = int(cy.size)
    r = int(half_px)
    in_frame = (cy >= 0.0) & (cy <= float(H - 1)) & (cx >= 0.0) & (cx <= float(W - 1))
    cyi = np.clip(np.rint(cy).astype(np.intp), 0, H - 1)
    cxi = np.clip(np.rint(cx).astype(np.intp), 0, W - 1)
    y0 = np.clip(cyi - r, 0, H - 1)
    y1 = np.clip(cyi + r, 0, H - 1)
    x0 = np.clip(cxi - r, 0, W - 1)
    x1 = np.clip(cxi + r, 0, W - 1)

    s0 = np.zeros(N, dtype=np.float64)
    s1 = np.zeros(N, dtype=np.float64)
    s2 = np.zeros(N, dtype=np.float64)
    s0_sq = np.zeros(N, dtype=np.float64)
    cnt = np.zeros(N, dtype=np.float64)

    for b in range(STEP1_ORIENT_BINS):
        idx = np.flatnonzero((obins == b) & in_frame)
        if idx.size == 0:
            continue
        s0[idx] = _integral_box_sum(bank.s0_dir[b], y0[idx], x0[idx], y1[idx], x1[idx])
        s1[idx] = _integral_box_sum(bank.s1_dir[b], y0[idx], x0[idx], y1[idx], x1[idx])
        s2[idx] = _integral_box_sum(bank.s2_dir[b], y0[idx], x0[idx], y1[idx], x1[idx])
        cnt[idx] = _integral_box_sum(bank.c0_dir[b], y0[idx], x0[idx], y1[idx], x1[idx])
        if bank.s0_sq_dir is not None:
            s0_sq[idx] = _integral_box_sum(bank.s0_sq_dir[b], y0[idx], x0[idx], y1[idx], x1[idx])

    ok_dir = in_frame & (cnt >= float(STEP1_MIN_SIDE_EDGES)) & (s0 > _NUM_EPS)
    if allow_isotropic_fallback:
        miss = in_frame & (~ok_dir)
        if np.any(miss):
            if (bank.s0_nonorth is not None) or (bank._clean_bin_masks is not None):
                for b in range(STEP1_ORIENT_BINS):
                    mi_b = np.flatnonzero(miss & (obins == b))
                    if mi_b.size == 0:
                        continue
                    no_tup = _get_nonorth_bin(bank, b)
                    if no_tup is None:
                        continue
                    s0_no, s1_no, s2_no, c0_no, s0sq_no = no_tup
                    cnt_i = _integral_box_sum(c0_no, y0[mi_b], x0[mi_b], y1[mi_b], x1[mi_b])
                    s0_i = _integral_box_sum(s0_no, y0[mi_b], x0[mi_b], y1[mi_b], x1[mi_b])
                    ok_i = (cnt_i >= float(STEP1_MIN_SIDE_EDGES)) & (s0_i > _NUM_EPS)
                    if np.any(ok_i):
                        mi_ok = mi_b[ok_i]
                        s0[mi_ok] = s0_i[ok_i]
                        s1[mi_ok] = _integral_box_sum(s1_no, y0[mi_ok], x0[mi_ok], y1[mi_ok], x1[mi_ok])
                        s2[mi_ok] = _integral_box_sum(s2_no, y0[mi_ok], x0[mi_ok], y1[mi_ok], x1[mi_ok])
                        cnt[mi_ok] = cnt_i[ok_i]
                        s0_sq[mi_ok] = _integral_box_sum(s0sq_no, y0[mi_ok], x0[mi_ok], y1[mi_ok], x1[mi_ok])
            else:
                mi = np.flatnonzero(miss)
                cnt_i = _integral_box_sum(bank.c0_iso, y0[mi], x0[mi], y1[mi], x1[mi])
                s0_i = _integral_box_sum(bank.s0_iso, y0[mi], x0[mi], y1[mi], x1[mi])
                ok_i = (cnt_i >= float(STEP1_MIN_SIDE_EDGES)) & (s0_i > _NUM_EPS)
                if np.any(ok_i):
                    mi_ok = mi[ok_i]
                    s0[mi_ok] = s0_i[ok_i]
                    s1[mi_ok] = _integral_box_sum(bank.s1_iso, y0[mi_ok], x0[mi_ok], y1[mi_ok], x1[mi_ok])
                    s2[mi_ok] = _integral_box_sum(bank.s2_iso, y0[mi_ok], x0[mi_ok], y1[mi_ok], x1[mi_ok])
                    cnt[mi_ok] = cnt_i[ok_i]

    valid = in_frame & (cnt >= float(STEP1_MIN_SIDE_EDGES)) & (s0 > _NUM_EPS)
    mean_w = np.full(N, np.nan, dtype=np.float64)
    spread_w = np.full(N, np.nan, dtype=np.float64)
    if np.any(valid):
        mu = s1[valid] / s0[valid]
        ex2 = s2[valid] / s0[valid]
        var = np.maximum(ex2 - mu * mu, 0.0)
        if bank.s0_sq_dir is not None:
            # Exact reliability-weighted Kish Bessel correction: V1^2 / (V1^2 - V2).
            # Reduces identically to c / (c - 1) when all confidence weights are equal.
            v1_sq = s0[valid] * s0[valid]
            denom = v1_sq - s0_sq[valid]
            eps_v1 = np.maximum(_NUM_EPS, _NUM_EPS * v1_sq)
            bessel = np.where(denom > eps_v1, v1_sq / np.maximum(denom, eps_v1), 1.0)
        else:
            c_v = np.maximum(cnt[valid], 1.0)
            bessel = np.where(c_v > 1.0, c_v / np.maximum(c_v - 1.0, 1.0), 1.0)
        mean_w[valid] = mu
        spread_w[valid] = np.sqrt(var * bessel)
    return mean_w, spread_w, cnt, valid


def _query_side_multiscale_aligned(
    bank: _SideIntegralBank,
    y64: np.ndarray,
    x64: np.ndarray,
    ny64: np.ndarray,
    nx64: np.ndarray,
    side_sign: float,
    l1_norm: np.ndarray,
    clear_px: np.ndarray,
    obins: np.ndarray,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Query one side (`side_sign = -1` for Side 0, `+1` for Side 1) strictly in the normal-aligned
    orientation channel across non-crossing box half-sizes (8 -> 16 -> 24 px), falling back to
    non-orthogonal adjacent bins ONLY if ZERO aligned edges exist even at 49x49.

    Returns `(w_near, sp_near, cnt_near, valid_near, d_near_used, r_used, used_iso)` AND computes matched
    non-overlapping `far` stats using the EXACT same box half-size `r_used`!
    """
    N = int(y64.size)
    w_near = np.full(N, np.nan, dtype=np.float64)
    sp_near = np.full(N, np.nan, dtype=np.float64)
    cnt_near = np.zeros(N, dtype=np.float64)
    v_near = np.zeros(N, dtype=bool)
    d_near_used = np.zeros(N, dtype=np.float64)
    r_used = np.full(N, STEP1_SIDE_BOX_HALF_PX, dtype=np.int32)
    used_iso = np.zeros(N, dtype=bool)

    # Pass 1..3: STRICTLY orientation-aligned at r in (8, 16, 24)
    blocked_gap = np.zeros(N, dtype=bool)
    for r_cur in (STEP1_SIDE_BOX_HALF_PX, STEP1_SIDE_BOX_WIDE_HALF_PX, STEP1_SIDE_BOX_XL_HALF_PX):
        rem = (~v_near) & (~blocked_gap)
        if not np.any(rem):
            break
        ri = np.flatnonzero(rem)
        # Gap-jump guard: before escalating to r_cur > 8 (16 or 24 px), require that the
        # intervening half-radius band between the edge crest and the candidate box is NOT an
        # empty zero-edge plain-background gap (prevents leaping across a V-notch onto another arm).
        if r_cur > STEP1_SIDE_BOX_HALF_PX:
            gap_r = r_cur // 2
            d_gap = float(gap_r) * l1_norm[ri] + clear_px[ri]
            gy_c = np.clip(np.rint(y64[ri] + side_sign * d_gap * ny64[ri]).astype(np.intp), 0, bank.H - 1)
            gx_c = np.clip(np.rint(x64[ri] + side_sign * d_gap * nx64[ri]).astype(np.intp), 0, bank.W - 1)
            y0_g = np.clip(gy_c - gap_r, 0, bank.H - 1)
            y1_g = np.clip(gy_c + gap_r, 0, bank.H - 1)
            x0_g = np.clip(gx_c - gap_r, 0, bank.W - 1)
            x1_g = np.clip(gx_c + gap_r, 0, bank.W - 1)
            if (bank.c0_raw_nonorth is not None) or (bank._raw_bin_masks is not None):
                gap_cnt = np.zeros(ri.size, dtype=np.float64)
                ob_ri = obins[ri]
                for b in range(STEP1_ORIENT_BINS):
                    bm = np.flatnonzero(ob_ri == b)
                    if bm.size > 0:
                        rno = _get_raw_nonorth_bin(bank, b)
                        if rno is not None:
                            gap_cnt[bm] = _integral_box_sum(rno, y0_g[bm], x0_g[bm], y1_g[bm], x1_g[bm])
            else:
                gap_cnt = _integral_box_sum(bank.c0_raw, y0_g, x0_g, y1_g, x1_g)
            non_empty_gap = gap_cnt > 0.0
            blocked_gap[ri[~non_empty_gap]] = True
            if not np.any(non_empty_gap):
                break
            ri = ri[non_empty_gap]
        d_cur = float(r_cur) * l1_norm[ri] + clear_px[ri]
        wc, spc, cntc, vc = _query_side_box_stats(
            bank,
            y64[ri] + side_sign * d_cur * ny64[ri],
            x64[ri] + side_sign * d_cur * nx64[ri],
            obins[ri],
            r_cur,
            allow_isotropic_fallback=False,
        )
        if np.any(vc):
            gi = ri[vc]
            w_near[gi] = wc[vc]
            sp_near[gi] = spc[vc]
            cnt_near[gi] = cntc[vc]
            v_near[gi] = True
            d_near_used[gi] = d_cur[vc]
            r_used[gi] = r_cur

    # Pass 4: Non-orthogonal fallback ONLY where all 3 aligned boxes had < 4 edges and gap is unblocked
    rem_iso = (~v_near) & (~blocked_gap)
    if np.any(rem_iso):
        ri = np.flatnonzero(rem_iso)
        r_cur = STEP1_SIDE_BOX_WIDE_HALF_PX
        d_cur = float(r_cur) * l1_norm[ri] + clear_px[ri]
        wc, spc, cntc, vc = _query_side_box_stats(
            bank,
            y64[ri] + side_sign * d_cur * ny64[ri],
            x64[ri] + side_sign * d_cur * nx64[ri],
            obins[ri],
            r_cur,
            allow_isotropic_fallback=True,
        )
        if np.any(vc):
            gi = ri[vc]
            w_near[gi] = wc[vc]
            sp_near[gi] = spc[vc]
            cnt_near[gi] = cntc[vc]
            v_near[gi] = True
            d_near_used[gi] = d_cur[vc]
            r_used[gi] = r_cur
            used_iso[gi] = True

    return w_near, sp_near, cnt_near, v_near, d_near_used, r_used, used_iso


@dataclass
class _RegionBlurField:
    """Quarter-resolution (stride=4) Design-37 barrier-stopped region blur field."""

    stride: int
    H: int
    W: int
    hq: int
    wq: int
    hp_barrier_q: np.ndarray  # (hq, wq) max DoG(1,4) high-pass barrier per 4x4 cell
    # Per-bin sparse cell lists (arrays of length M_b) for fast exact distance+spread-weighted pooling
    cell_y: List[np.ndarray]
    cell_x: List[np.ndarray]
    cell_s0: List[np.ndarray]
    cell_s1: List[np.ndarray]
    cell_s2: List[np.ndarray]
    cell_cnt: List[np.ndarray]
    cell_ny: List[np.ndarray]
    cell_nx: List[np.ndarray]
    hp_thresh: float
    # Full-res high-pass barrier map reference (for sharp-barrier ray-stop when clear_base > 8.0)
    hp_full: Optional[np.ndarray] = None


def _discrete_dog_diff_var_gain_14() -> float:
    """Exact separable 1D discrete white-noise variance gain for (gx1 - gx4) at s=1.0, 4.0."""
    k0_1 = _gauss_1d(1.0)
    k1_1 = _gauss_d1_corr_1d(1.0)
    k0_4 = _gauss_1d(4.0)
    k1_4 = _gauss_d1_corr_1d(4.0)
    l0 = max(len(k0_1), len(k0_4))
    l1 = max(len(k1_1), len(k1_4))
    p0a = np.zeros(l0, dtype=np.float64)
    p0b = np.zeros(l0, dtype=np.float64)
    p0a[(l0 - len(k0_1)) // 2 : (l0 - len(k0_1)) // 2 + len(k0_1)] = k0_1
    p0b[(l0 - len(k0_4)) // 2 : (l0 - len(k0_4)) // 2 + len(k0_4)] = k0_4
    p1a = np.zeros(l1, dtype=np.float64)
    p1b = np.zeros(l1, dtype=np.float64)
    p1a[(l1 - len(k1_1)) // 2 : (l1 - len(k1_1)) // 2 + len(k1_1)] = k1_1
    p1b[(l1 - len(k1_4)) // 2 : (l1 - len(k1_4)) // 2 + len(k1_4)] = k1_4
    va = float(np.sum(p0a * p0a) * np.sum(p1a * p1a))
    vb = float(np.sum(p0b * p0b) * np.sum(p1b * p1b))
    cov = float(np.sum(p0a * p0b) * np.sum(p1a * p1b))
    return max(va + vb - 2.0 * cov, 1e-18)


def _build_region_blur_field(
    bank: _SideIntegralBank,
    grads: Dict[float, Tuple[np.ndarray, np.ndarray, float]],
    sigma_n_map: np.ndarray,
    stride: int = 4,
    normal_yx: Optional[Tuple[np.ndarray, np.ndarray]] = None,
) -> _RegionBlurField:
    """Build quarter-resolution (stride=4, < 45 MB at 4K) Design-37 region blur field."""
    H, W = bank.H, bank.W
    st = int(stride)
    hq = (H + st - 1) // st
    wq = (W + st - 1) // st
    pad_h = hq * st - H
    pad_w = wq * st - W

    # High-pass DoG barrier hp0 = hypot(gx1 - gx4, gy1 - gy4)
    hp_full: Optional[np.ndarray] = None
    if 1.0 in grads and 4.0 in grads:
        gx1, gy1, _ = grads[1.0]
        gx4, gy4, _ = grads[4.0]
        hp_full = np.hypot(gx1 - gx4, gy1 - gy4).astype(np.float32)
        if pad_h > 0 or pad_w > 0:
            hp_p = np.pad(hp_full, ((0, pad_h), (0, pad_w)), mode="constant", constant_values=0.0)
        else:
            hp_p = hp_full
        hp_barrier_q = hp_p.reshape(hq, st, wq, st).max(axis=(1, 3)).astype(np.float32)
    else:
        hp_barrier_q = np.zeros((hq, wq), dtype=np.float32)

    sn_med = float(np.nanmedian(sigma_n_map)) if sigma_n_map.size > 0 else 1.0
    if not math.isfinite(sn_med) or sn_med < _QUANT_STD_10BIT:
        sn_med = _QUANT_STD_10BIT
    c_diff_14 = _discrete_dog_diff_var_gain_14()
    hp_thresh = max(
        2.0 * STEP1_RAYLEIGH_Z * math.sqrt(2.0 * c_diff_14) * sn_med,
        STEP1_MIN_CONTRAST_10BIT / math.sqrt(2.0 * math.pi),
    )

    cell_y: List[np.ndarray] = []
    cell_x: List[np.ndarray] = []
    cell_s0: List[np.ndarray] = []
    cell_s1: List[np.ndarray] = []
    cell_s2: List[np.ndarray] = []
    cell_cnt: List[np.ndarray] = []
    cell_ny: List[np.ndarray] = []
    cell_nx: List[np.ndarray] = []

    rw = bank._rw_f64
    rc = bank._rc_f64
    clean_masks = bank._clean_bin_masks
    ny_map = normal_yx[0].astype(np.float64, copy=False) if normal_yx is not None else None
    nx_map = normal_yx[1].astype(np.float64, copy=False) if normal_yx is not None else None
    if clean_masks is not None and rw is not None and rc is not None:
        for b in range(STEP1_ORIENT_BINS):
            mb = clean_masks[b]
            ys, xs = np.nonzero(mb)
            if ys.size == 0:
                cell_y.append(np.empty(0, dtype=np.float64))
                cell_x.append(np.empty(0, dtype=np.float64))
                cell_s0.append(np.empty(0, dtype=np.float64))
                cell_s1.append(np.empty(0, dtype=np.float64))
                cell_s2.append(np.empty(0, dtype=np.float64))
                cell_cnt.append(np.empty(0, dtype=np.float64))
                cell_ny.append(np.empty(0, dtype=np.float64))
                cell_nx.append(np.empty(0, dtype=np.float64))
                continue
            qy = ys // st
            qx = xs // st
            flat = qy * wq + qx
            wt = rc[ys, xs]
            wv = rw[ys, xs]
            uniq, inv = np.unique(flat, return_inverse=True)
            m = uniq.size
            s0_c = np.bincount(inv, weights=wt, minlength=m)
            s1_c = np.bincount(inv, weights=wt * wv, minlength=m)
            s2_c = np.bincount(inv, weights=wt * wv * wv, minlength=m)
            cnt_c = np.bincount(inv, minlength=m).astype(np.float64)
            sy_c = np.bincount(inv, weights=wt * ys.astype(np.float64), minlength=m)
            sx_c = np.bincount(inv, weights=wt * xs.astype(np.float64), minlength=m)
            inv_s0 = 1.0 / np.maximum(s0_c, _NUM_EPS)
            if ny_map is not None and nx_map is not None:
                en_y = ny_map[ys, xs]
                en_x = nx_map[ys, xs]
                ang2 = 2.0 * np.arctan2(en_y, en_x)
                c2_m = np.bincount(inv, weights=wt * np.cos(ang2), minlength=m)
                s2_m = np.bincount(inv, weights=wt * np.sin(ang2), minlength=m)
                ang_m = 0.5 * np.arctan2(s2_m, c2_m)
                cny = np.sin(ang_m)
                cnx = np.cos(ang_m)
            else:
                ang_b = float(b) * (math.pi / float(STEP1_ORIENT_BINS))
                cny = np.full(m, math.sin(ang_b), dtype=np.float64)
                cnx = np.full(m, math.cos(ang_b), dtype=np.float64)
            cell_y.append(sy_c * inv_s0)
            cell_x.append(sx_c * inv_s0)
            cell_s0.append(s0_c)
            cell_s1.append(s1_c)
            cell_s2.append(s2_c)
            cell_cnt.append(cnt_c)
            cell_ny.append(cny)
            cell_nx.append(cnx)
    else:
        for _ in range(STEP1_ORIENT_BINS):
            cell_y.append(np.empty(0, dtype=np.float64))
            cell_x.append(np.empty(0, dtype=np.float64))
            cell_s0.append(np.empty(0, dtype=np.float64))
            cell_s1.append(np.empty(0, dtype=np.float64))
            cell_s2.append(np.empty(0, dtype=np.float64))
            cell_cnt.append(np.empty(0, dtype=np.float64))
            cell_ny.append(np.empty(0, dtype=np.float64))
            cell_nx.append(np.empty(0, dtype=np.float64))

    return _RegionBlurField(
        stride=st,
        H=H,
        W=W,
        hq=hq,
        wq=wq,
        hp_barrier_q=hp_barrier_q,
        cell_y=cell_y,
        cell_x=cell_x,
        cell_s0=cell_s0,
        cell_s1=cell_s1,
        cell_s2=cell_s2,
        cell_cnt=cell_cnt,
        cell_ny=cell_ny,
        cell_nx=cell_nx,
        hp_thresh=hp_thresh,
        hp_full=hp_full,
    )


def _ray_stop_clearance(
    field: _RegionBlurField,
    y64: np.ndarray,
    x64: np.ndarray,
    ny64: np.ndarray,
    nx64: np.ndarray,
    side_sign: float,
    clear_base: np.ndarray,
) -> np.ndarray:
    """Stop clearance ray before crossing a sharp DoG(1,4) barrier when clear_base > 8.0 px."""
    if field.hp_full is None or y64.size == 0:
        return clear_base
    out = clear_base.copy()
    need = clear_base > float(STEP1_SIDE_BOX_HALF_PX)
    if not np.any(need):
        return out
    hp = field.hp_full
    th = field.hp_thresh
    H, W = field.H, field.W
    idx = np.flatnonzero(need)
    max_step = int(np.clip(np.ceil(np.max(clear_base[idx])), STEP1_SIDE_BOX_HALF_PX, max(H, W)))
    # Step along side_sign * n starting past 2 px of self-edge core
    for s_px in range(4, max_step + 1, 2):
        active = out[idx] > float(s_px)
        if not np.any(active):
            break
        ai = idx[active]
        ry = np.clip(np.rint(y64[ai] + side_sign * float(s_px) * ny64[ai]).astype(np.intp), 0, H - 1)
        rx = np.clip(np.rint(x64[ai] + side_sign * float(s_px) * nx64[ai]).astype(np.intp), 0, W - 1)
        hit_bar = hp[ry, rx] >= th
        if np.any(hit_bar):
            out[ai[hit_bar]] = np.maximum(2.0, float(s_px) - 2.0)
    return out


def _query_region_field(
    field: _RegionBlurField,
    y64: np.ndarray,
    x64: np.ndarray,
    ny64: np.ndarray,
    nx64: np.ndarray,
    side_sign: float,
    clear_px: np.ndarray,
    obins: np.ndarray,
    idx: np.ndarray,
    *,
    allow_nonorth: bool = False,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Design-37 distance-and-spread-weighted region pooling over the unblocked side half-plane.

    Enforces:
      - strict `u_seed >= max(2.0, 0.5 * clear_side)` PLAIN_SIDE invariant
      - continuous double-angle normal alignment (`|cell_n . probe_n| >= 0.5`)
      - sharp-barrier stop using `hp_barrier_q` along the segment from outline to seed cell
      - transverse seed position spread `l_arc = sqrt(12 * var_pos)` incorporated in `c_eff`
    Returns `(w_out, sp_out, cnt_eff, valid, d_eff)`.
    """
    m = int(idx.size)
    w_out = np.full(m, np.nan, dtype=np.float64)
    sp_out = np.full(m, np.nan, dtype=np.float64)
    cnt_eff = np.zeros(m, dtype=np.float64)
    valid = np.zeros(m, dtype=bool)
    d_eff = np.zeros(m, dtype=np.float64)
    if m == 0:
        return w_out, sp_out, cnt_eff, valid, d_eff

    yi = y64[idx]
    xi = x64[idx]
    nyi = ny64[idx]
    nxi = nx64[idx]
    cli = clear_px[idx]
    obi = obins[idx]
    u_min = np.maximum(2.0, 0.5 * cli)
    st = float(field.stride)
    hp_q = field.hp_barrier_q
    hp_th = field.hp_thresh
    hq, wq = field.hq, field.wq
    max_rad = float(max(field.H, field.W))

    # Deduplicate queries by quarter-res cell (qy, qx) inside each orientation bin for fast 4K scaling
    qys_all = np.clip((yi / st).astype(np.intp), 0, hq - 1)
    qxs_all = np.clip((xi / st).astype(np.intp), 0, wq - 1)

    for b in range(STEP1_ORIENT_BINS):
        bi_loc = np.flatnonzero(obi == b)
        if bi_loc.size == 0:
            continue
        if allow_nonorth:
            bins_pool = ((b - 1) % STEP1_ORIENT_BINS, b, (b + 1) % STEP1_ORIENT_BINS)
            cy_b = np.concatenate([field.cell_y[k] for k in bins_pool])
            cx_b = np.concatenate([field.cell_x[k] for k in bins_pool])
            s0_b = np.concatenate([field.cell_s0[k] for k in bins_pool])
            s1_b = np.concatenate([field.cell_s1[k] for k in bins_pool])
            s2_b = np.concatenate([field.cell_s2[k] for k in bins_pool])
            cn_b = np.concatenate([field.cell_cnt[k] for k in bins_pool])
            cny_b = np.concatenate([field.cell_ny[k] for k in bins_pool])
            cnx_b = np.concatenate([field.cell_nx[k] for k in bins_pool])
        else:
            cy_b = field.cell_y[b]
            cx_b = field.cell_x[b]
            s0_b = field.cell_s0[b]
            s1_b = field.cell_s1[b]
            s2_b = field.cell_s2[b]
            cn_b = field.cell_cnt[b]
            cny_b = field.cell_ny[b]
            cnx_b = field.cell_nx[b]
        if cy_b.size == 0:
            continue

        # Pre-filter to coarse-scale cells (> Pass 1 box half-width = 8 px) that Pass 1..3 cannot span
        w_cell_all = s1_b / np.maximum(s0_b, _NUM_EPS)
        is_coarse_cell = w_cell_all > float(STEP1_SIDE_BOX_HALF_PX)
        if not np.any(is_coarse_cell):
            continue
        cy_b = cy_b[is_coarse_cell]
        cx_b = cx_b[is_coarse_cell]
        s0_b = s0_b[is_coarse_cell]
        s1_b = s1_b[is_coarse_cell]
        s2_b = s2_b[is_coarse_cell]
        cn_b = cn_b[is_coarse_cell]
        cny_b = cny_b[is_coarse_cell]
        cnx_b = cnx_b[is_coarse_cell]

        # Group queries by quarter-res cell to avoid redundant work on 4K dense outlines
        qflat_b = qys_all[bi_loc] * wq + qxs_all[bi_loc]
        uniq_q, first_idx, inv_q = np.unique(qflat_b, return_index=True, return_inverse=True)
        n_q = uniq_q.size
        qw_out = np.full(n_q, np.nan, dtype=np.float64)
        qsp_out = np.full(n_q, np.nan, dtype=np.float64)
        qcn_out = np.zeros(n_q, dtype=np.float64)
        qv_out = np.zeros(n_q, dtype=bool)
        qd_out = np.zeros(n_q, dtype=np.float64)

        for qi in range(n_q):
            loc = bi_loc[first_idx[qi]]
            py = yi[loc]
            px = xi[loc]
            pny = nyi[loc]
            pnx = nxi[loc]
            um = u_min[loc]
            dy = cy_b - py
            dx = cx_b - px
            u_proj = side_sign * (dy * pny + dx * pnx)
            in_side = (u_proj >= um) & (np.abs(cny_b * pny + cnx_b * pnx) >= STEP1_STRETCH_CORNER_COS_MIN)
            if not np.any(in_side):
                continue
            cand = np.flatnonzero(in_side)
            d2 = dy[cand] * dy[cand] + dx[cand] * dx[cand]
            # Dense quarter-res cell barrier march (checks every 4x4 cell along the ray)
            dist = np.sqrt(np.maximum(d2, 1.0))
            max_d_q = float(np.max(dist)) / st
            n_steps = max(4, int(math.ceil(max_d_q)))
            f_lo = np.minimum(0.85, np.maximum(um, 3.5 * st) / dist)
            f_hi = np.maximum(f_lo, 1.0 - st / dist)
            dy_c = dy[cand]
            dx_c = dx[cand]
            for s_i in range(n_steps):
                t_s = float(s_i) / float(max(n_steps - 1, 1))
                frac = f_lo + t_s * (f_hi - f_lo)
                sy_q = np.clip(((py + frac * dy_c) / st).astype(np.intp), 0, hq - 1)
                sx_q = np.clip(((px + frac * dx_c) / st).astype(np.intp), 0, wq - 1)
                keep_u = hp_q[sy_q, sx_q] < hp_th
                if not np.all(keep_u):
                    if not np.any(keep_u):
                        cand = cand[:0]
                        break
                    cand = cand[keep_u]
                    d2 = d2[keep_u]
                    dy_c = dy_c[keep_u]
                    dx_c = dx_c[keep_u]
                    f_lo = f_lo[keep_u]
                    f_hi = f_hi[keep_u]
            if cand.size == 0:
                continue
            sig_d = max(um, 8.0)
            w_dist = 1.0 / (1.0 + d2 / (sig_d * sig_d))
            wt = s0_b[cand] * w_dist
            w_sum = float(np.sum(wt))
            raw_cnt = float(np.sum(cn_b[cand]))
            if w_sum <= _NUM_EPS or cand.size < 2 or raw_cnt < float(2 * STEP1_MIN_SIDE_EDGES):
                continue
            mu = float(np.sum(s1_b[cand] * w_dist) / w_sum)
            ex2 = float(np.sum(s2_b[cand] * w_dist) / w_sum)
            var_w = max(ex2 - mu * mu, 0.0)
            tx = -pny
            ty = pnx
            t_pos = dy[cand] * ty + dx[cand] * tx
            t_mu = float(np.sum(wt * t_pos) / w_sum)
            var_pos = max(float(np.sum(wt * (t_pos - t_mu) ** 2) / w_sum), 0.0)
            l_arc = math.sqrt(12.0 * var_pos)
            w_sq_sum = float(np.sum(wt * wt))
            c_kish = (w_sum * w_sum) / max(w_sq_sum, _NUM_EPS)
            span_cap = max(2.0, l_arc / max(st, 1.0)) if l_arc > 0.0 else raw_cnt
            c_eff = min(raw_cnt, c_kish, max(float(STEP1_MIN_SIDE_EDGES), span_cap))
            d_mean = float(np.sum(wt * np.sqrt(np.maximum(d2, 0.0))) / w_sum)
            if d_mean > max_rad:
                continue
            qw_out[qi] = mu
            qsp_out[qi] = math.sqrt(var_w * (c_eff / max(c_eff - 1.0, 1.0))) if c_eff > 1.0 else math.sqrt(var_w)
            qcn_out[qi] = c_eff
            qv_out[qi] = True
            qd_out[qi] = d_mean

        w_out[bi_loc] = qw_out[inv_q]
        sp_out[bi_loc] = qsp_out[inv_q]
        cnt_eff[bi_loc] = qcn_out[inv_q]
        valid[bi_loc] = qv_out[inv_q]
        d_eff[bi_loc] = qd_out[inv_q]

    return w_out, sp_out, cnt_eff, valid, d_eff


def _query_side_matched_far(
    bank: _SideIntegralBank,
    y64: np.ndarray,
    x64: np.ndarray,
    ny64: np.ndarray,
    nx64: np.ndarray,
    side_sign: float,
    l1_norm: np.ndarray,
    d_near_used: np.ndarray,
    r_used: np.ndarray,
    used_iso: np.ndarray,
    v_near: np.ndarray,
    obins: np.ndarray,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Query adjacent non-overlapping FAR probe using the EXACT same box half-size `r_used` as NEAR."""
    N = int(y64.size)
    w_far = np.full(N, np.nan, dtype=np.float64)
    v_far = np.zeros(N, dtype=bool)
    d_step = np.zeros(N, dtype=np.float64)

    _r_vals = sorted(set(int(v) for v in r_used[v_near].tolist())) if np.any(v_near) else []
    for r_cur in _r_vals:
        for iso_flag in (False, True):
            sel = v_near & (r_used == r_cur) & (used_iso == iso_flag)
            if not np.any(sel):
                continue
            si = np.flatnonzero(sel)
            # Strictly disjoint adjacent far probe (center step = 2 * r_cur * l1_norm).
            step_c = 2.0 * float(r_cur) * l1_norm[si]
            d_f = d_near_used[si] + step_c
            wf, _, _, vf = _query_side_box_stats(
                bank,
                y64[si] + side_sign * d_f * ny64[si],
                x64[si] + side_sign * d_f * nx64[si],
                obins[si],
                r_cur,
                allow_isotropic_fallback=iso_flag,
            )
            if np.any(vf):
                gi = si[vf]
                w_far[gi] = wf[vf]
                v_far[gi] = True
                d_step[gi] = step_c[vf]
    return w_far, v_far, d_step


def _zhuosim_scale_spread_floor(
    sigma_w: np.ndarray,
    cnt_near: Optional[np.ndarray] = None,
    *,
    delta_r2: float = STEP1_MIN_GAP_REL,
) -> np.ndarray:
    """Analytical matched-octave Zhuo-Sim scale-sensitivity uncertainty floor (px).

    In `blur_width.py`'s multi-scale octave pyramid (`s1 = max(1.0, w)`, `s2 = 2 * s1`),
    the Gaussian derivative ratio `R^2 = (s2^2 + sigma^2) / (s1^2 + sigma^2)` has
    matched-scale Jacobian:
        |d(sigma) / d(R^2)| = (s1^2 + w^2)^2 / (2 * w * (s2^2 - s1^2)) = (2/3) * w  (w >= 1).
    Combined with the frozen Stage 1 relative ratio uncertainty `delta_r2 = STEP1_MIN_GAP_REL` (1/3)
    and correlated tangent-segment count `N_indep = max(1, cnt_near / STEP1_TANGENT_CLEAR_KERNEL)`,
    this prevents single-segment pockets (`N_indep = 1`) from claiming artificially tiny standard
    errors while preserving full sensitivity across multi-segment boundaries.
    """
    w = np.maximum(np.where(np.isfinite(sigma_w), sigma_w, 1.0), 1.0)
    s1 = w
    s2 = 2.0 * s1
    jac = ((s1 * s1 + w * w) ** 2) / (2.0 * w * (s2 * s2 - s1 * s1))
    if cnt_near is not None:
        c_safe = np.maximum(np.where(np.isfinite(cnt_near), cnt_near, 0.0), 0.0)
        n_indep = np.maximum(1.0, c_safe / float(STEP1_TANGENT_CLEAR_KERNEL))
        scale_term = (jac * float(delta_r2)) / np.sqrt(n_indep)
    else:
        scale_term = jac * float(delta_r2)
    return np.maximum(STEP1_MEAS_SPREAD_FLOOR_PX, scale_term)


def _cauchy_crofton_spacing(
    bank: _SideIntegralBank,
    cy: np.ndarray,
    cx: np.ndarray,
    r_used: np.ndarray,
) -> np.ndarray:
    """Cauchy-Crofton mean inter-edge spacing ``D_spacing = A_box / max(L_raw, 1.0)`` (px)."""
    H, W = bank.H, bank.W
    cyi = np.clip(np.rint(cy).astype(np.intp), 0, H - 1)
    cxi = np.clip(np.rint(cx).astype(np.intp), 0, W - 1)
    ri = np.maximum(r_used.astype(np.intp), 0)
    y0 = np.clip(cyi - ri, 0, H - 1)
    y1 = np.clip(cyi + ri, 0, H - 1)
    x0 = np.clip(cxi - ri, 0, W - 1)
    x1 = np.clip(cxi + ri, 0, W - 1)
    a_box = ((y1 - y0 + 1) * (x1 - x0 + 1)).astype(np.float64)
    l_raw = _integral_box_sum(bank.c0_raw, y0, x0, y1, x1)
    return np.maximum(a_box / np.maximum(l_raw, 1.0), 1.0)


def _cauchy_crofton_crowding_floor(
    bank: _SideIntegralBank,
    cy: np.ndarray,
    cx: np.ndarray,
    r_used: np.ndarray,
    sigma_w: np.ndarray,
) -> np.ndarray:
    """Cauchy-Crofton crowded-edge derivative interference floor (px).

    By 2D integral geometry, mean inter-edge spacing inside the queried side box is
    ``D_spacing = A_box / max(L_raw, 1.0)`` where ``L_raw`` is the summed raw edge
    contour length from ``bank.c0_raw``. Neighboring edges interfere with the
    Gaussian derivative kernel whenever ``sigma_w`` approaches ``D_spacing``, giving
    the dimensionally exact crowding uncertainty ``sigma_crowd = w^2 / D_spacing`` (px).
    """
    w = np.maximum(np.where(np.isfinite(sigma_w), sigma_w, 0.0), 0.0)
    r_cc = np.maximum(r_used, np.ceil(2.0 * w).astype(np.int32))
    d_spacing = _cauchy_crofton_spacing(bank, cy, cx, r_cc)
    return (w * w) / d_spacing


def _eval_1d_normal_zhuosim(
    y10_safe: np.ndarray,
    yf: np.ndarray,
    xf: np.ndarray,
    nyf: np.ndarray,
    nxf: np.ndarray,
    sigma_n_map: np.ndarray,
    *,
    pairs: Tuple[Tuple[float, float], ...] = ((1.0, 2.0), (2.0, 4.0)),
    snr1_min: float = STEP1_RAYLEIGH_Z,
    snr2_min: float = STEP1_ZHUOSIM_MIN_SNR2,
) -> Tuple[np.ndarray, np.ndarray]:
    """Pure 1D normal-line Zhuo-Sim gradient-ratio width estimate at sub-pixel `(yf, xf)`.

    Evaluates strictly along `u in [-r_max..+r_max]` at tangent offset `t = 0` so neither
    perpendicular T-junctions nor nearby soft background regions smear the edge profile.
    Returns `(sigma_1d, conf_1d)` with NaN where SNR / ratio gates fail.
    """
    H, W = sigma_n_map.shape
    M = int(yf.size)
    sig_out = np.full(M, np.nan, dtype=np.float64)
    conf_out = np.zeros(M, dtype=np.float64)
    if M == 0:
        return sig_out, conf_out

    scales_needed = sorted({s for p in pairs for s in p})
    sn_t = np.maximum(
        sigma_n_map[np.clip(np.rint(yf).astype(np.intp), 0, H - 1), np.clip(np.rint(xf).astype(np.intp), 0, W - 1)],
        _QUANT_STD_10BIT,
    )
    k_1d_bank: Dict[float, Tuple[np.ndarray, int, float]] = {}
    r_max_1d = 0
    for s_val in scales_needed:
        ks = _gauss_d1_corr_1d(s_val)
        rs = len(ks) // 2
        cs = float(np.sum(ks * ks))
        k_1d_bank[s_val] = (ks, rs, cs)
        if rs > r_max_1d:
            r_max_1d = rs

    g_1d_acc: Dict[float, np.ndarray] = {s_val: np.zeros(M, dtype=np.float64) for s_val in scales_needed}
    for u_i in range(-r_max_1d, r_max_1d + 1):
        pv = _bilinear_sample(y10_safe, yf + float(u_i) * nyf, xf + float(u_i) * nxf)
        for s_val in scales_needed:
            ks, rs, _ = k_1d_bank[s_val]
            if -rs <= u_i <= rs:
                g_1d_acc[s_val] += ks[u_i + rs] * pv

    for s1, s2 in pairs:
        _, _, c1_1d = k_1d_bank[s1]
        _, _, c2_1d = k_1d_bank[s2]
        g1_abs = np.abs(g_1d_acc[s1])
        g2_abs = np.abs(g_1d_acc[s2])
        v1_t = np.maximum(g1_abs * g1_abs - c1_1d * sn_t * sn_t, 0.0)
        v2_t = np.maximum(g2_abs * g2_abs - c2_1d * sn_t * sn_t, 0.0)
        snr1_t = np.sqrt(v1_t) / (math.sqrt(c1_1d) * sn_t + _NUM_EPS)
        snr2_t = np.sqrt(v2_t) / (math.sqrt(c2_1d) * sn_t + _NUM_EPS)
        with np.errstate(divide="ignore", invalid="ignore", over="ignore"):
            r2_t = np.where(np.isfinite(v1_t) & np.isfinite(v2_t) & (v2_t > _NUM_EPS), v1_t / np.maximum(v2_t, _NUM_EPS), 0.0)
            r2_ok_t = np.isfinite(r2_t) & (r2_t > 1.0 + _NUM_EPS)
            sig2_t = np.where(r2_ok_t, (s2 * s2 - r2_t * s1 * s1) / np.where(r2_ok_t, r2_t - 1.0, 1.0), 0.0)
        ok_1d = (snr1_t >= snr1_min) & (snr2_t >= snr2_min) & np.isfinite(r2_t) & (r2_t >= STEP1_ZHUOSIM_MIN_R2)
        sig_1d = np.clip(np.sqrt(np.maximum(np.where(np.isfinite(sig2_t), sig2_t, 0.0), 0.0)), 0.0, STEP1_ZHUOSIM_MAX_SIGMA_PX)
        use_this = ok_1d & (
            ((s1 == 1.0) & (~np.isfinite(sig_out)))
            | ((s1 == 2.0) & (sig_1d > 2.0) & ((~np.isfinite(sig_out)) | (sig_out > 2.0)))
        )
        if np.any(use_this):
            sig_out[use_this] = sig_1d[use_this]
            conf_out[use_this] = np.clip(np.minimum(snr1_t[use_this], snr2_t[use_this]) / STEP1_ZHUOSIM_SNR_NORM, STEP1_MIN_CONFIDENCE, 1.0)
    return sig_out, conf_out


STEP1_COARSE_HANDOFF_MIN_PX: float = float(STEP1_SIDE_BOX_HALF_PX) / math.sqrt(2.0)  # 8/sqrt(2) = 5.6569 px


def _eval_coarse_dominant_promotion(
    dyn_bank: Any,
    grads: Dict[float, Tuple[np.ndarray, np.ndarray, float]],
    sigma_n_map: np.ndarray,
    yf_c: np.ndarray,
    xf_c: np.ndarray,
    nyf_c: np.ndarray,
    nxf_c: np.ndarray,
    sig_fine_in: np.ndarray,
    *,
    H: int,
    W: int,
    yf_fine_ref: Optional[np.ndarray] = None,
    xf_fine_ref: Optional[np.ndarray] = None,
    nyf_fine_ref: Optional[np.ndarray] = None,
    nxf_fine_ref: Optional[np.ndarray] = None,
) -> Tuple[np.ndarray, np.ndarray]:
    """Unified contract-derived coarse octave promotion helper (Change Log #63A).

    Uses ONLY contract-derived constants:
      - s1_c >= 8.0, s2_c = 2.0 * s1_c (sorted half-octave iteration)
      - snr1_c >= STEP1_RAYLEIGH_Z, snr2_c >= STEP1_ZHUOSIM_MIN_SNR2, r2_c >= STEP1_ZHUOSIM_MIN_R2
      - sig_c >= s1_c, (is_top_cp or sig_c <= 1.5 * s1_c)
      - step-profile isolation: max(g1_+, g1_-) <= 0.5 * g1_c inside frame bounds at
        u_pr = 2*sqrt(2) * (max(s1_c, sig_c) if is_top_cp else s1_c)
      - ahat_c >= (1.0 + STEP1_MIN_GAP_REL) * ahat_fine
    Returns `(best_c_sig, best_c_conf)`.
    """
    n_pts = int(yf_c.size)
    best_c_sig = np.full(n_pts, np.nan, dtype=np.float64)
    best_c_conf = np.zeros(n_pts, dtype=np.float64)
    if dyn_bank is None or n_pts == 0 or 1.0 not in grads:
        return best_c_sig, best_c_conf

    db_scales = sorted(float(s) for s in getattr(dyn_bank, "scales", ()))
    db_grads = getattr(dyn_bank, "grads", {})
    coarse_pairs: List[Tuple[float, float]] = []
    for s1_c in db_scales:
        if s1_c < float(STEP1_SIDE_BOX_HALF_PX) - 1e-6 or s1_c not in db_grads:
            continue
        for s2_c in db_scales:
            if abs(s2_c - 2.0 * s1_c) <= 1e-3 * max(1.0, s1_c) and s2_c in db_grads:
                coarse_pairs.append((s1_c, s2_c))
                break
    if not coarse_pairs:
        return best_c_sig, best_c_conf

    sn_all = np.maximum(
        sigma_n_map[
            np.clip(np.rint(yf_c).astype(np.intp), 0, H - 1),
            np.clip(np.rint(xf_c).astype(np.intp), 0, W - 1),
        ].astype(np.float64),
        _QUANT_STD_10BIT,
    )
    sqrt_2pi = math.sqrt(2.0 * math.pi)
    sqrt2 = math.sqrt(2.0)
    inv_sqrt2 = 1.0 / sqrt2
    gx1_f, gy1_f, _ = grads[1.0]
    yf_ref = yf_c if yf_fine_ref is None else yf_fine_ref
    xf_ref = xf_c if xf_fine_ref is None else xf_fine_ref
    nyf_ref = nyf_c if nyf_fine_ref is None else nyf_fine_ref
    nxf_ref = nxf_c if nxf_fine_ref is None else nxf_fine_ref
    g1_fine = np.abs(
        _bilinear_sample(gx1_f, yf_ref, xf_ref) * nxf_ref
        + _bilinear_sample(gy1_f, yf_ref, xf_ref) * nyf_ref
    )
    sig_fine_safe = np.where(np.isfinite(sig_fine_in), sig_fine_in, 1.0)
    ahat_fine = np.where(
        np.isfinite(sig_fine_in),
        sqrt_2pi * np.sqrt(sig_fine_safe * sig_fine_safe + 1.0) * g1_fine,
        0.0,
    )
    best_c_score = np.full(n_pts, -1.0, dtype=np.float64)
    n_cp = len(coarse_pairs)
    for p_idx, (s1_c, s2_c) in enumerate(coarse_pairs):
        is_top_cp = (p_idx == n_cp - 1)
        gx1_l, gy1_l, c1_c, d1_c = db_grads[s1_c]
        gx2_l, gy2_l, c2_c, d2_c = db_grads[s2_c]
        off1 = 0.5 * float(d1_c - 1)
        off2 = 0.5 * float(d2_c - 1)
        g1_0_s = (
            _bilinear_sample(gx1_l, (yf_c - off1) / float(d1_c), (xf_c - off1) / float(d1_c)) * nxf_c
            + _bilinear_sample(gy1_l, (yf_c - off1) / float(d1_c), (xf_c - off1) / float(d1_c)) * nyf_c
        )
        g1_sign = np.where(g1_0_s >= 0.0, 1.0, -1.0)
        g1_c = np.abs(g1_0_s)
        g2_c = np.abs(
            _bilinear_sample(gx2_l, (yf_c - off2) / float(d2_c), (xf_c - off2) / float(d2_c)) * nxf_c
            + _bilinear_sample(gy2_l, (yf_c - off2) / float(d2_c), (xf_c - off2) / float(d2_c)) * nyf_c
        )
        v1_c = np.maximum(g1_c * g1_c - float(c1_c) * sn_all * sn_all, 0.0)
        v2_c = np.maximum(g2_c * g2_c - float(c2_c) * sn_all * sn_all, 0.0)
        snr1_c = np.sqrt(v1_c) / (math.sqrt(max(float(c1_c), 1e-18)) * sn_all + _NUM_EPS)
        snr2_c = np.sqrt(v2_c) / (math.sqrt(max(float(c2_c), 1e-18)) * sn_all + _NUM_EPS)
        s1_sq = s1_c * s1_c
        s2_sq = s2_c * s2_c
        with np.errstate(divide="ignore", invalid="ignore", over="ignore"):
            r2_c = np.where(v2_c > _NUM_EPS, v1_c / np.maximum(v2_c, _NUM_EPS), 0.0)
            r2_ok_c = np.isfinite(r2_c) & (r2_c >= STEP1_ZHUOSIM_MIN_R2)
            sig2_c = np.where(r2_ok_c, (s2_sq - r2_c * s1_sq) / np.where(r2_ok_c, r2_c - 1.0, 1.0), 0.0)
        sig_c = np.sqrt(np.maximum(np.where(np.isfinite(sig2_c), sig2_c, 0.0), 0.0))
        ok_cp = (
            (snr1_c >= STEP1_RAYLEIGH_Z)
            & (snr2_c >= STEP1_ZHUOSIM_MIN_SNR2)
            & r2_ok_c
            & (sig_c >= s1_c)
            & (True if is_top_cp else (sig_c <= 1.5 * s1_c))
        )
        if not np.any(ok_cp):
            continue
        # Step-profile isolation gate at +-2*sqrt(2)*(max(s1_c, sig_c) on top pair else s1_c)
        idx_ok = np.flatnonzero(ok_cp)
        u_pr = (2.0 * sqrt2) * (np.maximum(s1_c, sig_c[idx_ok]) if is_top_cp else s1_c)
        yp = yf_c[idx_ok] + u_pr * nyf_c[idx_ok]
        xp = xf_c[idx_ok] + u_pr * nxf_c[idx_ok]
        ym = yf_c[idx_ok] - u_pr * nyf_c[idx_ok]
        xm = xf_c[idx_ok] - u_pr * nxf_c[idx_ok]
        in_b = (
            (yp >= 0.0) & (yp <= float(H - 1)) & (xp >= 0.0) & (xp <= float(W - 1))
            & (ym >= 0.0) & (ym <= float(H - 1)) & (xm >= 0.0) & (xm <= float(W - 1))
        )
        g1_p_s = (
            _bilinear_sample(gx1_l, (yp - off1) / float(d1_c), (xp - off1) / float(d1_c)) * nxf_c[idx_ok]
            + _bilinear_sample(gy1_l, (yp - off1) / float(d1_c), (xp - off1) / float(d1_c)) * nyf_c[idx_ok]
        )
        g1_m_s = (
            _bilinear_sample(gx1_l, (ym - off1) / float(d1_c), (xm - off1) / float(d1_c)) * nxf_c[idx_ok]
            + _bilinear_sample(gy1_l, (ym - off1) / float(d1_c), (xm - off1) / float(d1_c)) * nyf_c[idx_ok]
        )
        g1_p_aligned = g1_p_s * g1_sign[idx_ok]
        g1_m_aligned = g1_m_s * g1_sign[idx_ok]
        iso_ok = in_b & (
            np.maximum(np.abs(g1_p_s), np.abs(g1_m_s)) <= 0.5 * g1_c[idx_ok]
        )
        if not np.any(iso_ok):
            continue
        iv = idx_ok[iso_ok]
        ssq_c = np.maximum(sig_c[iv] * sig_c[iv], 0.25)
        sens_c = (ssq_c * (s2_sq - s1_sq)) / ((ssq_c + s1_sq) * (ssq_c + s2_sq))
        score_c = sens_c * (snr1_c[iv] / (snr1_c[iv] + STEP1_RAYLEIGH_Z)) * (snr2_c[iv] / (snr2_c[iv] + STEP1_RAYLEIGH_Z))
        ahat_c = sqrt_2pi * np.sqrt(ssq_c + s2_sq) * g2_c[iv]
        upd_sub = (score_c > best_c_score[iv]) & (ahat_c >= (1.0 + STEP1_MIN_GAP_REL) * ahat_fine[iv])
        if np.any(upd_sub):
            ui = iv[upd_sub]
            best_c_score[ui] = score_c[upd_sub]
            best_c_sig[ui] = sig_c[ui]
            best_c_conf[ui] = np.clip(
                np.minimum(snr1_c[ui], snr2_c[ui]) / STEP1_ZHUOSIM_SNR_NORM,
                STEP1_MIN_CONFIDENCE,
                1.0,
            )
    return best_c_sig, best_c_conf


def _sample_outline_width_at_points(
    bw: BlurWidthResult,
    y10_safe: np.ndarray,
    grads: Dict[float, Tuple[np.ndarray, np.ndarray, float]],
    y_sub: np.ndarray,
    x_sub: np.ndarray,
    ny: np.ndarray,
    nx: np.ndarray,
    sigma_n_map: np.ndarray,
    *,
    dyn_bank: Optional[object] = None,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Measure the outline's own total blur width `sigma_edge` at sub-pixel `(y_sub, x_sub)`.

    1. Primary: normal-aligned `bw.edges.raw_width_px` within `+-1 px` along `n` (zero drift,
       already 9-tap tangent-segment averaged and Rayleigh/course-gated).
    2. Fallback: exact 3-octave 1D normal-profile Zhuo-Sim gradient ratio at `(y_sub, x_sub)` for
       localized rough-edge points that landed between discrete `bw.edges` pixels.
    """
    H, W = int(bw.height), int(bw.width)
    N = int(y_sub.size)
    ed = bw.edges
    rw = ed.raw_width_px
    rc = ed.raw_confidence_px if ed.raw_confidence_px is not None else ed.confidence
    enx = ed.normal_x
    eny = ed.normal_y
    emask = (ed.edge_mask | ed.motion_swamped_mask) & np.isfinite(rw) & (rc >= STEP1_MIN_CONFIDENCE)

    sig_e = np.full(N, np.nan, dtype=np.float64)
    conf_e = np.zeros(N, dtype=np.float64)
    hit = np.zeros(N, dtype=bool)

    yf = y_sub.astype(np.float64, copy=False)
    xf = x_sub.astype(np.float64, copy=False)
    nyf = ny.astype(np.float64, copy=False)
    nxf = nx.astype(np.float64, copy=False)

    # Direct physics-based 2D T-junction / perpendicular-crossing check along blur_width.py's exact
    # integer 9-tap tangent window (`t in [-STEP1_TANGENT_HALF_LEN..+STEP1_TANGENT_HALF_LEN]`,
    # `u in (-1.0, 0.0, 1.0)` matching `bw` lookup `koff in (0.0, 1.0, -1.0)`) using finest scale
    # `grads[1.0]` to halve tangent smear and avoid thin-stripe cancellation:
    # if a perpendicular luminance step crosses the window with |g_t| >= 0.5 * |g_n(0)|
    # (exact half-amplitude contamination bound), abstain cleanly instead of emitting a biased width.
    gx1, gy1, _ = grads[1.0]
    gx2, gy2, _ = grads[2.0]
    tyf = nxf
    txf = -nyf
    gn0_s1 = np.abs(_bilinear_sample(gx1, yf, xf) * nxf + _bilinear_sample(gy1, yf, xf) * nyf)
    gn0_s2 = np.abs(_bilinear_sample(gx2, yf, xf) * nxf + _bilinear_sample(gy2, yf, xf) * nyf)
    max_gt_s1 = np.zeros(N, dtype=np.float64)
    max_gt_s2 = np.zeros(N, dtype=np.float64)
    max_gt_t0 = np.zeros(N, dtype=np.float64)
    for t_off in range(-STEP1_TANGENT_HALF_LEN, STEP1_TANGENT_HALF_LEN + 1):
        t_f = float(t_off)
        for u_off in (-1.0, 0.0, 1.0):
            yt = yf + t_f * tyf + u_off * nyf
            xt = xf + t_f * txf + u_off * nxf
            gt_v = np.abs(_bilinear_sample(gx1, yt, xt) * txf + _bilinear_sample(gy1, yt, xt) * tyf)
            max_gt_s1 = np.maximum(max_gt_s1, gt_v)
            if t_off == 0:
                max_gt_t0 = np.maximum(max_gt_t0, gt_v)
            if u_off == 0.0:
                gt_v2 = np.abs(_bilinear_sample(gx2, yt, xt) * txf + _bilinear_sample(gy2, yt, xt) * tyf)
                max_gt_s2 = np.maximum(max_gt_s2, gt_v2)
    # Also check perpendicular crossing along active 1D normal sampling radius (|u| <= 4 px, t=0)
    # so crossings at |u| = 2..4 px don't silently bias `tj_1d` (Defect 12).
    max_gt_1d_rad = max_gt_t0.copy()
    for u_off_i in range(-STEP1_TJ1D_CROSS_RADIUS, STEP1_TJ1D_CROSS_RADIUS + 1):
        if -1 <= u_off_i <= 1:
            continue
        u_f = float(u_off_i)
        gt_u = np.abs(_bilinear_sample(gx1, yf + u_f * nyf, xf + u_f * nxf) * txf + _bilinear_sample(gy1, yf + u_f * nyf, xf + u_f * nxf) * tyf)
        max_gt_1d_rad = np.maximum(max_gt_1d_rad, gt_u)
    near_tjunc = (
        ((gn0_s1 > _NUM_EPS) & (max_gt_s1 >= STEP1_CROSS_GRAD_RATIO * gn0_s1))
        | ((gn0_s2 > _NUM_EPS) & (max_gt_s2 >= STEP1_CROSS_GRAD_RATIO * gn0_s2))
    )
    on_corner_t0 = (gn0_s1 > _NUM_EPS) & (max_gt_1d_rad >= STEP1_CROSS_GRAD_RATIO * gn0_s1)

    for koff in (0.0, 1.0, -1.0):
        rem = (~hit) & (~near_tjunc)
        if not np.any(rem):
            break
        ri = np.flatnonzero(rem)
        yk = np.clip(np.rint(yf[ri] + koff * nyf[ri]).astype(np.intp), 0, H - 1)
        xk = np.clip(np.rint(xf[ri] + koff * nxf[ri]).astype(np.intp), 0, W - 1)
        cos_a = np.abs(enx[yk, xk] * nxf[ri] + eny[yk, xk] * nyf[ri])
        ok = emask[yk, xk] & (cos_a >= STEP1_EDGE_NORMAL_ALIGN_COS_MIN)
        if np.any(ok):
            idx_ok = ri[ok]
            sig_e[idx_ok] = rw[yk[ok], xk[ok]].astype(np.float64)
            conf_e[idx_ok] = rc[yk[ok], xk[ok]].astype(np.float64)
            hit[idx_ok] = True

    # Pure 1D normal-line Zhuo-Sim measurement for tangent-adjacent T-junction pixels (`near_tjunc & ~on_corner_t0`):
    # `t = 0` itself is clean (no corner right on the point or within |u| <= 4 px along the normal), while a
    # perpendicular texture line crosses `|t| in 1..4`. Includes both (1.0, 2.0) and (2.0, 4.0) octave pairs
    # (matching the 2D `miss` branch's matched-scale hierarchy) so blurred outlines with sigma > 5 px resolve!
    tj_1d = near_tjunc & (~on_corner_t0) & (~hit)
    if np.any(tj_1d):
        ti = np.flatnonzero(tj_1d)
        sig_1d_fb, conf_1d_fb = _eval_1d_normal_zhuosim(
            y10_safe, yf[ti], xf[ti], nyf[ti], nxf[ti], sigma_n_map,
            pairs=((1.0, 2.0), (2.0, 4.0)),
        )
        ok_any_1d = np.isfinite(sig_1d_fb)
        if np.any(ok_any_1d):
            idx_1d = ti[ok_any_1d]
            sig_e[idx_1d] = sig_1d_fb[ok_any_1d]
            conf_e[idx_1d] = conf_1d_fb[ok_any_1d]
            hit[idx_1d] = True

    # Fallback: exact multi-scale Zhuo-Sim gradient ratio at (y_sub, x_sub).
    # At T-junctions (`near_tjunc`), isotropic 2D Gaussian derivatives smooth +-3*sigma along the
    # tangent into the perpendicular crossing and bias `sigma_edge`, so abstain cleanly (AMBIGUOUS_WIDTH)
    # rather than emitting a biased wrong-side vote.
    miss = (~hit) & (~near_tjunc)
    if np.any(miss):
        mi = np.flatnonzero(miss)
        ym = yf[mi]
        xm = xf[mi]
        nym = nyf[mi]
        nxm = nxf[mi]
        tym = nxm
        txm = -nym
        t_offs = (-2.0, -1.0, 0.0, 1.0, 2.0)
        sn_m = np.maximum(
            sigma_n_map[np.clip(np.rint(ym).astype(np.intp), 0, H - 1), np.clip(np.rint(xm).astype(np.intp), 0, W - 1)],
            _QUANT_STD_10BIT,
        )
        g_scales: Dict[float, np.ndarray] = {}
        c_scales: Dict[float, np.ndarray] = {}
        for s_val in STEP1_PROFILE_SCALES:
            gx_s, gy_s, _ = grads[s_val]
            # 5-tap tangent average (T-junction pixels are already gated out upstream by `near_tjunc`)
            acc = np.zeros(mi.size, dtype=np.float64)
            for toff in t_offs:
                yt = ym + toff * tym
                xt = xm + toff * txm
                acc += _bilinear_sample(gx_s, yt, xt) * nxm + _bilinear_sample(gy_s, yt, xt) * nym
            g0_5tap = np.abs(acc / float(len(t_offs)))
            g_scales[s_val] = g0_5tap
            # Exact correlated white-noise variance gain for 5-tap tangent average (Defect 6)!
            c_scales[s_val] = np.full(mi.size, float(_LOC_C_D1_5TAP[s_val]), dtype=np.float64)

        # Octave pairs (1, 2) and (2, 4): exact noise-debiased Zhuo & Sim ratio
        sig_fb = np.full(mi.size, np.nan, dtype=np.float64)
        conf_fb = np.zeros(mi.size, dtype=np.float64)
        for s1, s2 in ((1.0, 2.0), (2.0, 4.0)):
            g1 = g_scales[s1]
            g2 = g_scales[s2]
            c1 = c_scales[s1]
            c2 = c_scales[s2]
            v1 = np.maximum(g1 * g1 - c1 * sn_m * sn_m, 0.0)
            v2 = np.maximum(g2 * g2 - c2 * sn_m * sn_m, 0.0)
            snr1 = np.sqrt(v1) / (np.sqrt(c1) * sn_m + _NUM_EPS)
            snr2 = np.sqrt(v2) / (np.sqrt(c2) * sn_m + _NUM_EPS)
            with np.errstate(divide="ignore", invalid="ignore", over="ignore"):
                r2 = np.where(np.isfinite(v1) & np.isfinite(v2) & (v2 > _NUM_EPS), v1 / np.maximum(v2, _NUM_EPS), 0.0)
                r2_ok = np.isfinite(r2) & (r2 > 1.0 + _NUM_EPS)
                sig2 = np.where(
                    r2_ok,
                    (s2 * s2 - r2 * s1 * s1) / np.where(r2_ok, r2 - 1.0, 1.0),
                    0.0,
                )
            r2_min = STEP1_ZHUOSIM_MIN_R2
            ok_pair = (snr1 >= STEP1_RAYLEIGH_Z) & (snr2 >= STEP1_ZHUOSIM_MIN_SNR2) & np.isfinite(r2) & (r2 >= r2_min)
            sig_est = np.sqrt(np.maximum(np.where(np.isfinite(sig2), sig2, 0.0), 0.0))
            # Lower clip 0.0 px (Defect 3) matches blur_width.py raw_width_px range [0.0, max_width].
            sig_est = np.clip(sig_est, 0.0, STEP1_ZHUOSIM_MAX_SIGMA_PX)
            # Matched-scale hierarchy: trust finest reliable octave (1, 2) whenever sig_est <= 2.0 px;
            # ONLY promote to (2, 4) when (1, 2) was invalid OR already measured sig_est > 2.0 px!
            use_this = ok_pair & ((~np.isfinite(sig_fb)) | ((s1 == 2.0) & (sig_fb > 2.0)))
            if np.any(use_this):
                sig_fb[use_this] = sig_est[use_this]
                conf_fb[use_this] = np.clip(np.minimum(snr1[use_this], snr2[use_this]) / STEP1_ZHUOSIM_SNR_NORM, STEP1_MIN_CONFIDENCE, 1.0)

        fb_ok = np.isfinite(sig_fb)
        if np.any(fb_ok):
            idx_fb = mi[fb_ok]
            sig_e[idx_fb] = sig_fb[fb_ok]
            conf_e[idx_fb] = conf_fb[fb_ok]


    if dyn_bank is not None and N > 0:
        best_c_sig, best_c_conf = _eval_coarse_dominant_promotion(
            dyn_bank,
            grads,
            sigma_n_map,
            y_sub.astype(np.float64),
            x_sub.astype(np.float64),
            ny.astype(np.float64),
            nx.astype(np.float64),
            sig_e,
            H=H,
            W=W,
        )
        prom_c = np.isfinite(best_c_sig)
        if np.any(prom_c):
            sig_e[prom_c] = best_c_sig[prom_c]
            conf_e[prom_c] = best_c_conf[prom_c]
            hit[prom_c] = True

    return sig_e, conf_e, near_tjunc


# ==============================================================================
# Step 1C: Normal-Direction Step NMS & Connected Edge-Stretch Grouping
# ==============================================================================
def _suppress_parallel_step_echoes(
    H: int,
    W: int,
    y_int: np.ndarray,
    x_int: np.ndarray,
    ny: np.ndarray,
    nx: np.ndarray,
    is_sudden: np.ndarray,
    step_z: np.ndarray,
    delta_sudden: np.ndarray,
    sign_j: np.ndarray,
    rank_weight: Optional[np.ndarray] = None,
    sig_edge: Optional[np.ndarray] = None,
) -> np.ndarray:
    """Suppress interior echo steps running parallel to a stronger true depth-step boundary.

    Uses direct normal-ray competition against other `is_sudden` pixels with aligned normal and
    matching step polarity within the transition's own blur scale (`max(2, min(8, ceil(2*sig_edge)))`),
    so a stronger same-polarity contour does not erase a distinct narrow object's seam outside the halo.
    """
    sud_idx = np.flatnonzero(is_sudden)
    if sud_idx.size == 0:
        return np.zeros(is_sudden.shape, dtype=bool)

    # Map strongest sudden-step score onto a 2D scratch grid for O(1) normal-ray lookup
    score_grid = np.zeros((H, W), dtype=np.float32)
    ny_grid = np.zeros((H, W), dtype=np.float32)
    nx_grid = np.zeros((H, W), dtype=np.float32)
    sign_grid = np.zeros((H, W), dtype=np.float32)
    # Deterministic ascending-score fill so the strongest candidate wins any integer-pixel collision
    rank_score = (step_z[sud_idx] * np.sqrt(np.maximum(delta_sudden[sud_idx], 0.0))).astype(np.float64)
    if rank_weight is not None:
        rank_score = rank_score * rank_weight[sud_idx].astype(np.float64)
    order = np.argsort(rank_score, kind="mergesort")
    si_ord = sud_idx[order]
    score_grid[y_int[si_ord], x_int[si_ord]] = rank_score[order].astype(np.float32)
    ny_grid[y_int[si_ord], x_int[si_ord]] = ny[si_ord]
    nx_grid[y_int[si_ord], x_int[si_ord]] = nx[si_ord]
    sign_grid[y_int[si_ord], x_int[si_ord]] = sign_j[si_ord].astype(np.float32)

    sy = y_int[sud_idx].astype(np.float64)
    sx = x_int[sud_idx].astype(np.float64)
    sny = ny[sud_idx].astype(np.float64)
    snx = nx[sud_idx].astype(np.float64)
    my_sign = sign_j[sud_idx].astype(np.float64)
    my_sc = rank_score
    if sig_edge is not None:
        se_sub = np.where(np.isfinite(sig_edge[sud_idx]), sig_edge[sud_idx], 1.0)
        max_k_sub = np.clip(np.ceil(STEP1_CLEAR_SIGMA_MULT * se_sub).astype(np.int32), 2, STEP1_SIDE_BOX_HALF_PX)
    else:
        max_k_sub = np.full(sud_idx.size, STEP1_SIDE_BOX_HALF_PX, dtype=np.int32)
    suppressed_sub = np.zeros(sud_idx.size, dtype=bool)

    # Check competing sudden-step pixels along the normal within +-max_k_sub (excluding +-1 px same-crest neighbors)
    for k in range(2, STEP1_SIDE_BOX_HALF_PX + 1):
        k_active = max_k_sub >= k
        if not np.any(k_active):
            break
        for sign in (-1.0, 1.0):
            yk = np.clip(np.rint(sy + sign * float(k) * sny).astype(np.intp), 0, H - 1)
            xk = np.clip(np.rint(sx + sign * float(k) * snx).astype(np.intp), 0, W - 1)
            nb_sc = score_grid[yk, xk]
            if not np.any(nb_sc > 0.0):
                continue
            # Polarity-aware dot product: invariant to canonical normal sign flip because sign_j flips too.
            dot_pol = (ny_grid[yk, xk] * sny + nx_grid[yk, xk] * snx) * (sign_grid[yk, xk] * my_sign)
            # Suppress strictly weaker parallel echo of the same step polarity
            beat = k_active & (nb_sc > 0.0) & (dot_pol >= STEP1_NORMAL_ALIGN_COS_MIN) & (nb_sc > my_sc * (1.0 + 1e-6))
            suppressed_sub |= beat

    echo_mask = np.zeros(is_sudden.shape, dtype=bool)
    echo_mask[sud_idx[suppressed_sub]] = True
    return echo_mask


# ==============================================================================
# Change Log #55 Point 6(a)/(b)/(c): Certainty Measure ("probability side is right")
# ==============================================================================
def classify_blur_grain_regime(
    blur_gap_px: float,
    grain_sigma_10bit: float,
) -> Tuple[str, str]:
    """Classify a stretch or piece into coarse (blur_class, grain_class) bins for error-rate lookup.

    Thresholds derived from Nyquist/quantization & 10-bit grain levels (0.5 / 2.0 / 5.0 codes):
      - grain_class: low (<= 1.0), med (<= 3.5), high (> 3.5)
      - blur_class:  wide (gap >= 2.0 px), moderate (gap < 2.0 px)
    """
    g = float(grain_sigma_10bit) if math.isfinite(float(grain_sigma_10bit)) else 2.0
    gap = float(blur_gap_px) if math.isfinite(float(blur_gap_px)) else 1.0
    grain_cls = "low" if g <= 1.0 else ("med" if g <= 3.5 else "high")
    blur_cls = "wide" if gap >= 2.0 else "moderate"
    return blur_cls, grain_cls


def calibrate_error_rate_table(
    wrong_counts: Dict[Tuple[str, str], int],
    total_counts: Dict[Tuple[str, str], int],
    *,
    prior_alpha: float = 1.0,
    prior_beta: float = 1.0,
) -> Dict[Tuple[str, str], float]:
    """Build a Laplace/Beta-smoothed synthetic error-rate table e(grain_class, blur_class).

    Clamped strictly to `[STEP1_MIN_SINGLE_VOTE_ERROR, STEP1_MAX_SINGLE_VOTE_ERROR]` so no class
    produces infinite log-odds or exceeds chance (0.5).
    """
    out: Dict[Tuple[str, str], float] = dict(DEFAULT_SYNTHETIC_ERROR_RATE_TABLE)
    for key, tot in sorted(total_counts.items()):
        n_tot = max(0, int(tot))
        n_err = max(0, min(n_tot, int(wrong_counts.get(key, 0))))
        if n_tot > 0:
            rate = (float(n_err) + float(prior_alpha)) / (float(n_tot) + float(prior_alpha) + float(prior_beta))
            out[key] = float(np.clip(rate, STEP1_MIN_SINGLE_VOTE_ERROR, STEP1_MAX_SINGLE_VOTE_ERROR))
    return out


def lookup_single_vote_error(
    blur_gap_px: float,
    grain_sigma_10bit: float,
    error_table: Optional[Dict[Tuple[str, str], float]] = None,
) -> Tuple[float, str, str]:
    """Return `(e, blur_class, grain_class)` from synthetic-calibrated table."""
    blur_cls, grain_cls = classify_blur_grain_regime(blur_gap_px, grain_sigma_10bit)
    tbl = error_table if error_table is not None else DEFAULT_SYNTHETIC_ERROR_RATE_TABLE
    e_raw = float(tbl.get((grain_cls, blur_cls), DEFAULT_SYNTHETIC_ERROR_RATE_TABLE[(grain_cls, blur_cls)]))
    e_clamped = float(np.clip(e_raw, STEP1_MIN_SINGLE_VOTE_ERROR, STEP1_MAX_SINGLE_VOTE_ERROR))
    return e_clamped, blur_cls, grain_cls


def estimate_vote_correlation_length(
    ordered_votes: np.ndarray,
    *,
    physical_floor_px: float = STEP1_CERTAINTY_FLOOR_PX,
) -> float:
    """Measure spatial correlation length along an ordered 1D sequence of decided votes in `{-1, +1}`.

    Uses the Bartlett-windowed empirical integral autocorrelation length:
        tau_int = 1 + 2 * sum_{k=1}^{K} (1 - k/(K+1)) * rho_emp(k)
    where `rho_emp(k) = mean(v_t * v_{t+k})` on the zero-centered or sign-agreement sequence
    (measured via empirical run-length agreement when all votes share one sign so a homogeneous
    run of length M does not collapse `Var(v) == 0` into `tau = 1`!), floored strictly by
    `physical_floor_px` (at least the 16-px side-probe overlap width!).
    """
    v = np.asarray(ordered_votes, dtype=np.float64).reshape(-1)
    valid = np.isfinite(v) & (v != 0.0)
    v_valid = v[valid]
    floor_l = max(1.0, float(physical_floor_px))
    if int(v_valid.size) <= 1:
        return floor_l

    # Empirical run-sign check on decided samples along the ordered contour (while preserving
    # silent-pixel spacing in `v` for true spatial-lag autocovariance below).
    flips = np.flatnonzero(v_valid[1:] != v_valid[:-1])
    if flips.size == 0:
        # Unanimous contour votes agree due to true signal, not filter overlap; keep physical floor.
        return floor_l

    # Measure empirical zero-mean Bartlett autocorrelation time over true contour-index lags,
    # masking autocovariance strictly to pairs where both samples are valid (non-silent).
    mu = float(np.mean(v_valid))
    vc = np.where(valid, v - mu, 0.0)
    var = float(np.mean((v_valid - mu) * (v_valid - mu)))
    if var <= _NUM_EPS:
        return floor_l
    k_max = min(int(v.size) - 1, max(1, int(math.ceil(2.0 * floor_l))))
    tau = 1.0
    for lag in range(1, k_max + 1):
        pair_mask = valid[:-lag] & valid[lag:]
        if not np.any(pair_mask):
            continue
        cov = float(np.mean(vc[:-lag][pair_mask] * vc[lag:][pair_mask]))
        rho = cov / var
        if rho <= 0.0:
            break
        w_bartlett = 1.0 - float(lag) / float(k_max + 1)
        tau += 2.0 * w_bartlett * rho
    return max(floor_l, float(tau))


def compute_order_certainty(
    n_outline_total: int,
    n_pos: int,
    n_neg: int,
    *,
    ordered_votes: Optional[np.ndarray] = None,
    corr_len_px: Optional[float] = None,
    physical_floor_px: float = STEP1_CERTAINTY_FLOOR_PX,
    blur_gap_px: float = 2.0,
    grain_sigma_10bit: float = 2.0,
    error_table: Optional[Dict[Tuple[str, str], float]] = None,
    decide_prob: float = STEP1_CERTAINTY_DECIDE_PROB,
) -> Step1CertaintyResult:
    """Compute Change Log #55 Point 6(a) Bayesian posterior "probability that the side is right".

    Zero arbitrary minimum vote counts! Combines three physical/statistical quantities:
      1. `answer_share = (n_pos + n_neg) / max(n_outline_total, 1)` (share of outline that answered at all),
      2. `n_eff = (n_pos + n_neg) / corr_len_px` (effective independent samples after accounting for
         spatial autocorrelation `corr_len_px >= physical_floor_px`),
      3. `e = e(blur_class, grain_class)` (single-vote error rate calibrated on synthetic made pictures).

    Evaluates exact 3-hypothesis Bayesian posterior over:
      - H_+: Side 0 is truly in front  (likelihood (1-e)^k_+ * e^k_-)
      - H_-: Side 1 is truly in front  (likelihood e^k_+ * (1-e)^k_-)
      - H_0: Chance / silent null      (likelihood 0.5^(k_+ + k_-))
    with coverage-informed null prior:
      P(H_0) = max(1/3, 1 - answer_share),  P(H_+) = P(H_-) = (1 - P(H_0)) / 2.
    """
    n_tot = max(int(n_outline_total), int(n_pos) + int(n_neg), 0)
    np_i = max(0, int(n_pos))
    nn_i = max(0, int(n_neg))
    n_ans = np_i + nn_i
    n_sil = max(0, n_tot - n_ans)
    ans_share = float(n_ans) / float(n_tot) if n_tot > 0 else 0.0

    e_rate, blur_cls, grain_cls = lookup_single_vote_error(blur_gap_px, grain_sigma_10bit, error_table=error_table)
    if corr_len_px is not None and math.isfinite(float(corr_len_px)) and float(corr_len_px) > 0.0:
        l_eff = max(float(corr_len_px), max(1.0, float(physical_floor_px)))
    elif ordered_votes is not None:
        l_eff = estimate_vote_correlation_length(ordered_votes, physical_floor_px=physical_floor_px)
    else:
        l_eff = max(1.0, float(physical_floor_px))

    if n_ans == 0:
        return Step1CertaintyResult(
            n_outline_total=n_tot,
            n_pos=0,
            n_neg=0,
            n_silent=n_sil,
            answer_share=0.0,
            corr_len_px=l_eff,
            n_eff=0.0,
            k_pos_eff=0.0,
            k_neg_eff=0.0,
            single_vote_error=e_rate,
            winning_side=0,
            decided_vote=0,
            prob_right=0.0,
            prob_opposite=0.0,
            prob_chance=1.0,
            blur_class=blur_cls,
            grain_class=grain_cls,
            silence_reason="NO_VOTES",
        )

    k_pos = float(np_i) / l_eff
    k_neg = float(nn_i) / l_eff
    n_eff = k_pos + k_neg

    # Coverage-informed null prior: tiny answered share on a huge piece puts strong prior weight on H_0,
    # reaching uninformative 3-way symmetry (1/3, 1/3, 1/3) at half-perimeter coverage (ans_share = 0.5),
    # since corners, T-junctions, and parallel motion naturally silence ~half of real 4K outlines:
    #   slope = (1 - 1/3) / (1/2) = 4/3 => P_prior(H_0) = max(1/3, 1 - (4/3) * ans_share).
    p0_prior = min(1.0 - 1e-9, max(STEP1_NULL_PRIOR_FLOOR, 1.0 - (4.0 / 3.0) * ans_share))
    p_side_prior = 0.5 * (1.0 - p0_prior)

    if not math.isfinite(e_rate):
        raise ValueError(f"e_rate must be finite, got {e_rate!r}")
    e_rate = min(max(float(e_rate), _NUM_EPS), 0.5 - _NUM_EPS)
    span = 0.5 - e_rate
    # Composite 3-hypothesis Bayesian test (Defect 5):
    #   H_+: p in (0.5, 1 - e] with uniform density 1 / (0.5 - e)
    #   H_-: p in [e, 0.5)     with uniform density 1 / (0.5 - e)
    #   H_0: p = 0.5           (exact point null)
    # Evaluated via exact deterministic 64-point Gauss-Legendre quadrature with Jacobian cancellation:
    # dp = 0.5 * (0.5 - e) * dt => (1 / (0.5 - e)) * dp = 0.5 * dt.
    if span <= _NUM_EPS:
        post_pos, post_neg, post_null = 0.0, 0.0, 1.0
    else:
        u_grid = 0.5 * (_GL_NODES_GL + 1.0)
        p_pos_grid = 0.5 + span * u_grid
        p_neg_grid = 1.0 - p_pos_grid
        log_ml_pos = float(
            np.logaddexp.reduce(_GL_LOG_HALF_WEIGHTS_GL + k_pos * np.log(p_pos_grid) + k_neg * np.log(p_neg_grid))
        )
        log_ml_neg = float(
            np.logaddexp.reduce(_GL_LOG_HALF_WEIGHTS_GL + k_pos * np.log(p_neg_grid) + k_neg * np.log(p_pos_grid))
        )
        log_ml_null = n_eff * math.log(0.5)

        lp_pos = math.log(max(p_side_prior, 1e-300)) + log_ml_pos
        lp_neg = math.log(max(p_side_prior, 1e-300)) + log_ml_neg
        lp_null = math.log(max(p0_prior, 1e-300)) + log_ml_null

        m_max = max(lp_pos, lp_neg, lp_null)
        w_pos = math.exp(lp_pos - m_max)
        w_neg = math.exp(lp_neg - m_max)
        w_null = math.exp(lp_null - m_max)
        z_sum = w_pos + w_neg + w_null

        post_pos = w_pos / z_sum
        post_neg = w_neg / z_sum
        post_null = w_null / z_sum

    if np_i > nn_i:
        win = 1
        p_right, p_opp = post_pos, post_neg
    elif nn_i > np_i:
        win = -1
        p_right, p_opp = post_neg, post_pos
    else:
        win = 0
        p_right, p_opp = max(post_pos, post_neg), min(post_pos, post_neg)

    if win == 0:
        decided = 0
        s_reason = "TIED"
    elif p_right >= float(decide_prob):
        decided = win
        s_reason = "NONE"
    else:
        decided = 0
        s_reason = "LOW_CERTAINTY"

    return Step1CertaintyResult(
        n_outline_total=n_tot,
        n_pos=np_i,
        n_neg=nn_i,
        n_silent=n_sil,
        answer_share=ans_share,
        corr_len_px=l_eff,
        n_eff=n_eff,
        k_pos_eff=k_pos,
        k_neg_eff=k_neg,
        single_vote_error=e_rate,
        winning_side=win,
        decided_vote=decided,
        prob_right=float(p_right),
        prob_opposite=float(p_opp),
        prob_chance=float(post_null),
        blur_class=blur_cls,
        grain_class=grain_cls,
        silence_reason=s_reason,
    )


def check_temporal_order_dispute(
    cert_k: Step1CertaintyResult,
    cert_k1: Step1CertaintyResult,
) -> Dict[str, Any]:
    """Change Log #55 Point 6(c): Same thing with opposite decided answers in neighbouring frames = DISPUTE (no cut)."""
    vk = 1 if int(cert_k.decided_vote) > 0 else (-1 if int(cert_k.decided_vote) < 0 else 0)
    vk1 = 1 if int(cert_k1.decided_vote) > 0 else (-1 if int(cert_k1.decided_vote) < 0 else 0)
    dispute = (vk * vk1) < 0
    return {
        "dispute": dispute,
        "vote_k": vk,
        "vote_k1": vk1,
        "prob_right_k": float(cert_k.prob_right),
        "prob_right_k1": float(cert_k1.prob_right),
        "resolved_vote": 0 if dispute else (vk if vk != 0 else vk1),
        "reason": "TEMPORAL_DISPUTE" if dispute else ("AGREE" if (vk != 0 and vk == vk1) else ("ONE_SIDED" if (vk != 0 or vk1 != 0) else "BOTH_SILENT")),
    }


def _group_and_orient_stretches(
    H: int,
    W: int,
    y: np.ndarray,
    x: np.ndarray,
    y_int: np.ndarray,
    x_int: np.ndarray,
    ny: np.ndarray,
    nx: np.ndarray,
    sigma_side0: np.ndarray,
    sigma_side1: np.ndarray,
    spread_side0: np.ndarray,
    spread_side1: np.ndarray,
    sigma_edge: np.ndarray,
    is_sudden: np.ndarray,
    vote: np.ndarray,
    confidence: np.ndarray,
    silence_reason: np.ndarray,
    grain_sigma_10bit: float = 2.0,
) -> Tuple[np.ndarray, np.ndarray, List[Step1EdgeStretch]]:
    """Group sudden-step pixels into coherent 8-connected edge stretches (splitting at T-junctions/corners),
    enforce consistent normal sign along every stretch, and compute per-stretch pooled votes."""
    N = int(y.size)
    stretch_id = np.zeros(N, dtype=np.int32)
    stretch_vote = np.zeros(N, dtype=np.int8)
    stretches: List[Step1EdgeStretch] = []

    sud_idx = np.flatnonzero(is_sudden)
    if sud_idx.size == 0:
        return stretch_id, stretch_vote, stretches

    # Symmetric O(H*W + N_sudden * alpha) union-find connecting aligned contour neighbors up to a
    # 2-px tangent / 1-px normal step (bridges 2-px half-res contour stride AND 1-px NMS gaps without
    # bridging across separate parallel lines >= 2 px apart or merging crossing perpendicular arms).
    n_sud = int(sud_idx.size)
    parent = np.arange(n_sud, dtype=np.int32)
    rank = np.zeros(n_sud, dtype=np.int8)

    def _uf_find(a: int) -> int:
        root = a
        while parent[root] != root:
            root = int(parent[root])
        while parent[a] != root:
            nxt = int(parent[a])
            parent[a] = root
            a = nxt
        return root

    def _uf_union(a: int, b: int) -> None:
        ra = _uf_find(a)
        rb = _uf_find(b)
        if ra == rb:
            return
        if rank[ra] < rank[rb]:
            parent[ra] = rb
        elif rank[ra] > rank[rb]:
            parent[rb] = ra
        else:
            parent[rb] = ra
            rank[ra] = np.int8(int(rank[ra]) + 1)

    # Map winning sudden-step local index (1-based into `sud_idx`, 0 = none)
    # Deterministic order: stronger confidence wins if two localized sub-pixel points share an integer pixel.
    loc_grid = np.zeros((H, W), dtype=np.int32)
    ord_c = np.argsort(confidence[sud_idx], kind="mergesort")
    for rank_i in ord_c:
        li = int(rank_i)
        gi = int(sud_idx[li])
        loc_grid[int(y_int[gi]), int(x_int[gi])] = li + 1

    half_offsets = tuple(
        (dy, dx)
        for dy in range(-STEP1_STRETCH_LINK_RADIUS, STEP1_STRETCH_LINK_RADIUS + 1)
        for dx in range(-STEP1_STRETCH_LINK_RADIUS, STEP1_STRETCH_LINK_RADIUS + 1)
        if dy > 0 or (dy == 0 and dx > 0)
    )
    ny_sud = ny[sud_idx].astype(np.float64)
    nx_sud = nx[sud_idx].astype(np.float64)
    yi_sud = y_int[sud_idx]
    xi_sud = x_int[sud_idx]

    # Only link the unique winning pixel owner at each integer cell to keep stretch IDs deterministic.
    active_local = np.flatnonzero(loc_grid[yi_sud, xi_sud] == (np.arange(n_sud, dtype=np.int32) + 1))
    for li_np in active_local:
        li = int(li_np)
        cy0 = int(yi_sud[li])
        cx0 = int(xi_sud[li])
        nyi = float(ny_sud[li])
        nxi = float(nx_sud[li])
        for dy, dx in half_offsets:
            ny_p = cy0 + dy
            nx_p = cx0 + dx
            if 0 <= ny_p < H and 0 <= nx_p < W:
                lj = int(loc_grid[ny_p, nx_p]) - 1
                if lj < 0:
                    continue
                nyj = float(ny_sud[lj])
                nxj = float(nx_sud[lj])
                dot_n = nxi * nxj + nyi * nyj
                if abs(dot_n) < STEP1_STRETCH_CORNER_COS_MIN:
                    continue
                sgn = 1.0 if dot_n >= 0.0 else -1.0
                anx = nxi + sgn * nxj
                any_ = nyi + sgn * nyj
                anorm = math.hypot(anx, any_)
                if anorm <= _NUM_EPS:
                    continue
                anx /= anorm
                any_ /= anorm
                n_proj = abs(float(dx) * anx + float(dy) * any_)
                if n_proj > STEP1_STRETCH_N_PROJ_MAX + STEP1_PROJ_EPS:
                    continue
                t_proj = abs(float(dx) * (-any_) + float(dy) * anx)
                if t_proj > STEP1_STRETCH_T_PROJ_MAX + STEP1_PROJ_EPS:
                    continue
                _uf_union(li, lj)

    # Remap union-find roots to contiguous IDs sorted deterministically by (min_y, min_x).
    cc_vals = np.array([_uf_find(int(loc_grid[int(yi_sud[li]), int(xi_sud[li])] - 1)) for li in range(n_sud)], dtype=np.int32)
    s_valid = sud_idx
    lex = np.lexsort((x_int[s_valid], y_int[s_valid], cc_vals))
    s_sorted = s_valid[lex]
    c_sorted = cc_vals[lex]
    split_pos = np.flatnonzero(np.diff(c_sorted)) + 1
    starts = np.concatenate(([0], split_pos))
    ends = np.concatenate((split_pos, [s_sorted.size]))
    # Sort components by their lexicographically first pixel (y_int, x_int) for deterministic stretch IDs
    comp_spans = sorted(
        ((int(y_int[s_sorted[st_i]]), int(x_int[s_sorted[st_i]]), int(st_i), int(en_i)) for st_i, en_i in zip(starts, ends)),
        key=lambda item: (item[0], item[1]),
    )

    next_sid = 1
    for _, _, st_i, en_i in comp_spans:
        pts = s_sorted[st_i:en_i]
        if pts.size < STEP1_MIN_STRETCH_PX:
            # Mark isolated 1-2 px sudden flecks explicitly
            for gi in pts:
                if vote[gi] == 0 and silence_reason[gi] == int(Step1SilenceReason.NONE):
                    silence_reason[gi] = int(Step1SilenceReason.INSUFFICIENT_STRETCH)
            continue

        # Enforce consistent normal sign along curved stretches via deterministic BFS from root pts[0]
        # (only swaps Side 0 <-> Side 1 + negates n + negates vote when dot < 0 along an adjacent step).
        ny_p = ny[pts]
        nx_p = nx[pts]
        dots_root = ny_p * ny_p[0] + nx_p * nx_p[0]
        if float(np.min(dots_root)) < STEP1_CURVED_DOT_ROOT_MIN:
            # Build tiny local pixel lookup for this curved stretch
            pos_map: Dict[Tuple[int, int], int] = {}
            for li in range(pts.size):
                gi = int(pts[li])
                pos_map[(int(y_int[gi]), int(x_int[gi]))] = li
            visited = np.zeros(pts.size, dtype=bool)
            visited[0] = True
            q_bfs: deque = deque([0])
            while q_bfs:
                cur_li = q_bfs.popleft()
                cur_gi = int(pts[cur_li])
                cy0, cx0 = int(y_int[cur_gi]), int(x_int[cur_gi])
                cny, cnx = float(ny[cur_gi]), float(nx[cur_gi])
                for dy in range(-STEP1_STRETCH_LINK_RADIUS, STEP1_STRETCH_LINK_RADIUS + 1):
                    for dx in range(-STEP1_STRETCH_LINK_RADIUS, STEP1_STRETCH_LINK_RADIUS + 1):
                        if dy == 0 and dx == 0:
                            continue
                        nb_li = pos_map.get((cy0 + dy, cx0 + dx))
                        if nb_li is None or visited[nb_li]:
                            continue
                        nb_gi = int(pts[nb_li])
                        dot_nb = float(ny[nb_gi]) * cny + float(nx[nb_gi]) * cnx
                        if abs(dot_nb) < STEP1_STRETCH_CORNER_COS_MIN:
                            continue  # do not propagate across sharp >60 deg corner
                        visited[nb_li] = True
                        if dot_nb < 0.0:
                            ny[nb_gi] = -ny[nb_gi]
                            nx[nb_gi] = -nx[nb_gi]
                            sigma_side0[nb_gi], sigma_side1[nb_gi] = sigma_side1[nb_gi], sigma_side0[nb_gi]
                            spread_side0[nb_gi], spread_side1[nb_gi] = spread_side1[nb_gi], spread_side0[nb_gi]
                            vote[nb_gi] = np.int8(-int(vote[nb_gi]))
                        q_bfs.append(nb_li)

        # Pool stretch vote & compute Point 6(a) Bayesian certainty ("probability that the side is right")
        v_pts = vote[pts]
        c_pts = confidence[pts]
        pos_m = v_pts > 0
        neg_m = v_pts < 0
        n_pos = int(np.sum(pos_m))
        n_neg = int(np.sum(neg_m))
        n_sil = int(pts.size - n_pos - n_neg)
        w_pos = float(np.sum(c_pts[pos_m], dtype=np.float64))
        w_neg = float(np.sum(c_pts[neg_m], dtype=np.float64))
        w_tot = w_pos + w_neg

        def _safe_med(arr_p: np.ndarray) -> float:
            return float(np.nanmedian(arr_p)) if np.any(np.isfinite(arr_p)) else float("nan")

        med_s0 = _safe_med(sigma_side0[pts])
        med_s1 = _safe_med(sigma_side1[pts])
        med_sp0 = _safe_med(spread_side0[pts])
        med_sp1 = _safe_med(spread_side1[pts])
        med_se = _safe_med(sigma_edge[pts])
        med_gap = abs(med_s1 - med_s0) if (math.isfinite(med_s0) and math.isfinite(med_s1)) else 1.0
        phys_floor = max(float(STEP1_TILE_PX), 2.0 * max(med_s0 if math.isfinite(med_s0) else 1.0, med_s1 if math.isfinite(med_s1) else 1.0))

        cert_s = compute_order_certainty(
            n_outline_total=int(pts.size),
            n_pos=n_pos,
            n_neg=n_neg,
            ordered_votes=v_pts,
            physical_floor_px=phys_floor,
            blur_gap_px=med_gap,
            grain_sigma_10bit=grain_sigma_10bit,
        )

        if (n_pos + n_neg) >= STEP1_MIN_STRETCH_PX and w_tot > _NUM_EPS:
            margin_s = (w_pos - w_neg) / w_tot
            # Decide stretches strictly by Point 6 Bayesian posterior certainty (no legacy fixed 0.20 margin).
            if margin_s != 0.0 and cert_s.prob_right >= STEP1_STRETCH_DECIDE_PROB:
                sv = 1 if margin_s > 0.0 else -1
                sconf = float(np.clip(cert_s.prob_right, 0.0, 1.0))
                s_reason = int(Step1SilenceReason.NONE)
            else:
                sv = 0
                sconf = float(np.clip(cert_s.prob_right, 0.0, 1.0))
                s_reason = int(Step1SilenceReason.AMBIGUOUS_WIDTH)
        else:
            sv = 0
            sconf = float(np.clip(cert_s.prob_right, 0.0, 1.0))
            s_reason = int(Step1SilenceReason.INSUFFICIENT_STRETCH)

        sid = next_sid
        next_sid += 1
        stretch_id[pts] = sid
        stretch_vote[pts] = np.int8(sv)

        mny = float(np.mean(ny[pts], dtype=np.float64))
        mnx = float(np.mean(nx[pts], dtype=np.float64))
        mnrm = math.hypot(mny, mnx)
        if mnrm > _NUM_EPS:
            mny /= mnrm
            mnx /= mnrm

        stretches.append(
            Step1EdgeStretch(
                stretch_id=sid,
                n_points=int(pts.size),
                centroid_y=float(np.mean(y[pts], dtype=np.float64)),
                centroid_x=float(np.mean(x[pts], dtype=np.float64)),
                mean_ny=mny,
                mean_nx=mnx,
                pos_votes=n_pos,
                neg_votes=n_neg,
                silent_votes=n_sil,
                vote=sv,
                confidence=sconf,
                silence_reason=s_reason,
                sigma_side0=med_s0,
                sigma_side1=med_s1,
                spread_side0=med_sp0,
                spread_side1=med_sp1,
                sigma_edge=med_se,
                answer_share=cert_s.answer_share,
                corr_len_px=cert_s.corr_len_px,
                n_eff=cert_s.n_eff,
                single_vote_error=cert_s.single_vote_error,
                prob_right=cert_s.prob_right,
                prob_chance=cert_s.prob_chance,
            )
        )

    return stretch_id, stretch_vote, stretches


# ==============================================================================
# Main Entry Point: Single-Frame Step 1 Depth Measurement
# ==============================================================================
def run_step1_depth_frame(
    Y_full: Any,
    *,
    sigma_grain: Optional[Union[float, np.ndarray]] = None,
    rough_edges_yx: Optional[Tuple[np.ndarray, np.ndarray]] = None,
    rough_normals_nyx: Optional[Tuple[np.ndarray, np.ndarray]] = None,
    search_radius_full_px: Optional[int] = None,
    cut_before: Optional[bool] = None,
    temporal_state: Optional[Step1DepthTemporalState] = None,
    dissolve_active: bool = False,
    intensity_range: Optional[float] = None,
    quantization_step: float = 0.0,
    blur_width_result: Optional[BlurWidthResult] = None,
) -> Step1DepthResult:
    """Run depth-first Step 1 on ONE film frame, BEFORE any motion (Change Logs #54 & #55).

    Args:
      Y_full: Full-res 2D luma plane (NumPy or CPU Torch tensor; 10-bit [0,1023], uint8, or [0,1]).
      sigma_grain: Optional grain noise std (scalar or 2D map in same units as Y_full). When None,
                   computed directly from the picture using VP-V GrainSplit v5 (`compute_vpv_grain_split_N`).
      rough_edges_yx: Optional `(ys, xs)` rough edge coordinates to snap to the true picture edge along
                      the normal (`+-16 full-px = +-8 half-px` by default). When None, edges are extracted
                      purely from the picture itself (no piece map!).
      rough_normals_nyx: Optional `(ny, nx)` unit normals corresponding to `rough_edges_yx`.
      search_radius_full_px: Normal peak-search half-window in full-res pixels (defaults to 16 when
                             `rough_edges_yx` is given, 2 for picture-native NMS crests).
      cut_before: Caller scene-cut verdict (`True` = cut before this frame, `None` = unknown verdict,
                  `False` = same shot). Step 1 has NO cut detector of its own; `True` or `None`
                  unconditionally clears `temporal_state` so the first frame after a cut is bit-equal
                  to running alone.
      temporal_state: Optional `Step1DepthTemporalState` (starting hint only, NEVER a vote!).
      dissolve_active: Optional caller indicator that this frame is inside a dissolve (returns silent).
      intensity_range: Optional explicit full-scale range (e.g., 1023.0, 255.0, 1.0).
      quantization_step: Optional explicit quantization step in Y_full units.
      blur_width_result: Optional precomputed single-frame `BlurWidthResult` (must have `motion_xy=None`).
    """
    t0 = time.perf_counter()
    y10, sg10, scale_10, scale_bucket = _normalize_to_10bit(Y_full, sigma_grain, intensity_range, quantization_step)
    H, W = int(y10.shape[0]), int(y10.shape[1])

    # 0. Strict Cut / Unknown-Verdict Temporal State Reset (Design point 31 & Change Log #54 addition)
    cut_reset_applied = False
    if temporal_state is not None:
        if cut_before is True:
            temporal_state.reset(reason="cut_before_true")
            cut_reset_applied = True
        elif cut_before is None:
            temporal_state.reset(reason="cut_before_unknown")
            cut_reset_applied = True
        elif temporal_state.last_shape is not None and temporal_state.last_shape != (H, W):
            temporal_state.reset(reason="shape_changed")
            cut_reset_applied = True

    # Handle explicit dissolve immediately (and reset carried hints so mixed planes never leak forward)
    if dissolve_active:
        if temporal_state is not None:
            temporal_state.reset(reason="dissolve")
        return _empty_step1_result(
            H,
            W,
            grain_med=float("nan"),
            frame_reason=Step1SilenceReason.DISSOLVE,
            elapsed_ms=(time.perf_counter() - t0) * 1000.0,
            extra_diag={
                "scale_bucket": scale_bucket,
                "cut_reset_applied": cut_reset_applied,
                "temporal_frames_since_reset": 0 if temporal_state is None else temporal_state.frames_since_reset,
                "used_rough_edges": rough_edges_yx is not None,
            },
        )

    # 1. Grain Noise Floor Directly from the Picture (VP-V GrainSplit v5 when sigma_grain is None)
    fin_mask = np.isfinite(y10)
    y10_safe = np.where(fin_mask, y10, 0.0).astype(np.float32)
    grain_var_N: Optional[np.ndarray] = None
    if sg10 is None:
        grain_var_N, _ = compute_vpv_grain_split_N(y10_safe)
        if grain_var_N is not None and grain_var_N.size > 0 and H >= 12 and W >= 12:
            # Per-block unbiased quietest-4-of-16 Immerkaer 3x3 Laplacian variance [F2-High-2]
            # Exact kernel [[1,-2,1],[-2,4,-2],[1,-2,1]] has sum of squares = 36.
            _imm_k = np.array([[1.0, -2.0, 1.0], [-2.0, 4.0, -2.0], [1.0, -2.0, 1.0]], dtype=np.float32)
            _lap_sq = (cv2.filter2D(y10_safe, cv2.CV_32F, _imm_k, borderType=cv2.BORDER_REFLECT_101) ** 2) * np.float32(1.0 / 36.0)
            _bh_n, _bw_n = grain_var_N.shape
            _sub_r = _bh_n * 4
            _sub_c = _bw_n * 4
            _s_resized = cv2.resize(_lap_sq, (_sub_c, _sub_r), interpolation=cv2.INTER_AREA)
            _s_blk = _s_resized.reshape(_bh_n, 4, _bw_n, 4).transpose(0, 2, 1, 3).reshape(_bh_n, _bw_n, 16)
            _s_ord = np.sort(_s_blk, axis=2)[:, :, :4]
            # Closed-form finite-window Wilson-Hilferty expectation for the mean of the
            # smallest 4 of 16 sub-block variances from the 3x3 Immerkaer Laplacian kernel.
            _sr_px = max(float(H) / max(float(_sub_r), 1.0), 1.0)
            _sc_px = max(float(W) / max(float(_sub_c), 1.0), 1.0)
            _imm_n = _imm_k * np.float32(1.0 / 6.0)
            _sum_ov = 0.0
            for _dy in range(-2, 3):
                _oy = max(0.0, _sr_px - float(abs(_dy)))
                if _oy <= 0.0:
                    continue
                for _dx in range(-2, 3):
                    _ox = max(0.0, _sc_px - float(abs(_dx)))
                    if _ox <= 0.0:
                        continue
                    _r_val = 0.0
                    for _ky in range(3):
                        _yy = _ky + _dy
                        if 0 <= _yy < 3:
                            for _kx in range(3):
                                _xx = _kx + _dx
                                if 0 <= _xx < 3:
                                    _r_val += float(_imm_n[_ky, _kx] * _imm_n[_yy, _xx])
                    _sum_ov += _oy * _ox * (_r_val * _r_val)
            _n_sub_px = _sr_px * _sc_px
            _df_eff = max((_n_sub_px * _n_sub_px) / max(_sum_ov, 1e-12), 1.0)
            _wh_t = 2.0 / (9.0 * _df_eff)
            _wh_sq_t = math.sqrt(_wh_t)
            _imm_acc = 0.0
            for _kk in (1, 2, 3, 4):
                _pk = (float(_kk) - 0.375) / 16.25
                _z_lo, _z_hi = -8.0, 8.0
                for _ in range(48):
                    _z_m = 0.5 * (_z_lo + _z_hi)
                    if 0.5 * (1.0 + math.erf(_z_m / math.sqrt(2.0))) < _pk:
                        _z_lo = _z_m
                    else:
                        _z_hi = _z_m
                _zk = 0.5 * (_z_lo + _z_hi)
                _imm_acc += max(0.05, 1.0 - _wh_t + _zk * _wh_sq_t) ** 3
            _imm_exp = _imm_acc * 0.25
            _blk_var_raw = np.mean(_s_ord, axis=2) / np.float32(_imm_exp)
            # 3x3 block median smoothing to reject isolated textures
            _imm_floor = cv2.medianBlur(_blk_var_raw.astype(np.float32), 3) if min(_bh_n, _bw_n) >= 3 else _blk_var_raw.astype(np.float32)
            grain_var_N = np.maximum(grain_var_N, _imm_floor.astype(grain_var_N.dtype))
        sg_block = np.sqrt(np.maximum(grain_var_N.astype(np.float64), 0.0))
        grain_med = float(np.median(sg_block)) if sg_block.size > 0 else 0.0
        sigma_n_map = (
            np.full((H, W), grain_med, dtype=np.float32)
            if (sg_block.size == 0 or H == 0 or W == 0)
            else cv2.resize(sg_block.astype(np.float32), (W, H), interpolation=cv2.INTER_LINEAR)
        )
    elif isinstance(sg10, (int, float)):
        grain_med = float(sg10)
        sigma_n_map = np.full((H, W), grain_med, dtype=np.float32)
    else:
        sg_arr_f = sg10.astype(np.float32, copy=False)
        grain_med = float(np.median(sg_arr_f[np.isfinite(sg_arr_f)])) if np.any(np.isfinite(sg_arr_f)) else 0.0
        sigma_n_map = (
            sg_arr_f
            if sg_arr_f.shape == (H, W)
            else cv2.resize(sg_arr_f, (W, H), interpolation=cv2.INTER_LINEAR)
        )

    # 2. Fade-to-Black / Below-Grain-Limit Frame Gate (MUST return SILENT, NEVER "blurred"!)
    # Check 1st-to-99th percentile dynamic range directly against 6*sigma_grain & 8.0 10-bit contrast floor.
    fin_vals = y10[fin_mask]
    if fin_vals.size < 16:
        if temporal_state is not None:
            temporal_state.reset(reason="fade_below_grain")
            temporal_state.last_shape = (H, W)
        return _empty_step1_result(
            H, W, grain_med, Step1SilenceReason.FADE_BELOW_GRAIN, (time.perf_counter() - t0) * 1000.0
        )
    p01, p99 = float(np.percentile(fin_vals, 1.0)), float(np.percentile(fin_vals, 99.0))
    frame_span = p99 - p01
    # Note: pure zero-mean Gaussian noise N(0, sigma^2) has P99 - P01 = 2 * 2.32635 * sigma = 4.6527 * sigma.
    # Requiring frame_span >= max(STEP1_GRAIN_SPAN * grain_med, STEP1_MIN_CONTRAST_10BIT) cleanly gates
    # pure-noise fades and sub-grain black frames (silent, never "blurred")!
    fade_gate = max(STEP1_GRAIN_SPAN * grain_med, STEP1_MIN_CONTRAST_10BIT)
    if frame_span < fade_gate:
        if temporal_state is not None:
            temporal_state.reset(reason="fade_below_grain")
            temporal_state.last_shape = (H, W)
        return _empty_step1_result(
            H,
            W,
            grain_med,
            Step1SilenceReason.FADE_BELOW_GRAIN,
            (time.perf_counter() - t0) * 1000.0,
            extra_diag={
                "frame_span_10bit": frame_span,
                "fade_gate_10bit": fade_gate,
                "scale_bucket": scale_bucket,
                "cut_reset_applied": cut_reset_applied,
                "temporal_frames_since_reset": 0 if temporal_state is None else temporal_state.frames_since_reset,
                "used_rough_edges": rough_edges_yx is not None,
            },
        )

    # 3. Single-Frame Total Blur Width Map (motion_xy=None -> lens blur OR motion smear both measured!)
    if blur_width_result is not None and (int(blur_width_result.height), int(blur_width_result.width)) == (H, W):
        bw_ed = blur_width_result.edges
        if getattr(bw_ed, "raw_width_px", None) is None:
            raise ValueError("blur_width_result.edges.raw_width_px must not be None for Step 1 single-frame depth")
        bw_diag = getattr(blur_width_result, "diagnostics", None) or {}
        if int(bw_diag.get("motion_swamped_edge_count", 0)) > 0 or int(bw_diag.get("untrusted_motion_edge_count", 0)) > 0:
            raise ValueError("blur_width_result must be computed with motion_xy=None for Step 1 single-frame depth")
        bw = blur_width_result
    else:
        bw = compute_blur_width(
            y10,
            sigma_noise=sg10 if sg10 is not None else None,
            grain_var_N=grain_var_N if sg10 is None else None,
            motion_xy=None,
            piece_labels=None,
        )

    # Multi-scale separable derivatives (s = 1, 2, 4 px) for sub-pixel true-edge localization
    grads = _compute_multiscale_gradients(y10_safe)

    # Half-octave dyadic _Step1DynGradBank built BEFORE rough_edges branch [F2-High-3 / F3-High-5]
    class _Step1DynGradBank:
        __slots__ = ("scales", "grads")
        def __init__(self, scales_list: List[float], grads_dict: Dict[float, Tuple[np.ndarray, np.ndarray, float, int]]) -> None:
            self.scales = scales_list
            self.grads = grads_dict

    _sqrt2_s1 = math.sqrt(2.0)
    _dyn_grads: Dict[float, Tuple[np.ndarray, np.ndarray, float, int]] = {}
    if 4.0 in grads:
        _gx4, _gy4, _c4 = grads[4.0]
        _dyn_grads[4.0] = (_gx4, _gy4, float(_c4), 1)
    _s_tgt_a = math.sqrt(4.0 - 1.0 / 12.0)
    _g_1da = _gauss_1d(_s_tgt_a).astype(np.float32)
    _dg_1da = _gauss_d1_corr_1d(_s_tgt_a).astype(np.float32)
    _c_k2a = float(np.sum(_dg_1da * _dg_1da) * np.sum(_g_1da * _g_1da))
    _s_tgt_b = math.sqrt(8.0 - 1.0 / 12.0)
    _g_1db = _gauss_1d(_s_tgt_b).astype(np.float32)
    _dg_1db = _gauss_d1_corr_1d(_s_tgt_b).astype(np.float32)
    _c_k2b = float(np.sum(_dg_1db * _dg_1db) * np.sum(_g_1db * _g_1db))
    _rk_a = len(_g_1da) // 2
    _rk_b = len(_g_1db) // 2
    _y_cur = y10_safe
    _d_cur = 1
    _var_gain = 1.0
    while True:
        _hc, _wc = _y_cur.shape
        _h2, _w2 = _hc // 2, _wc // 2
        if min(_h2, _w2) < 8 or max(_h2, _w2) < _rk_a + 4:
            break
        _y_cur = _y_cur[: _h2 * 2, : _w2 * 2].reshape(_h2, 2, _w2, 2).mean(axis=(1, 3)).astype(np.float32)
        _d_cur *= 2
        _var_gain *= 0.25
        if _d_cur >= 4:
            _s_eff_a = 2.0 * float(_d_cur)
            _gx_a = (cv2.sepFilter2D(_y_cur, cv2.CV_32F, _dg_1da, _g_1da, borderType=cv2.BORDER_REPLICATE) / float(_d_cur)).astype(np.float32)
            _gy_a = (cv2.sepFilter2D(_y_cur, cv2.CV_32F, _g_1da, _dg_1da, borderType=cv2.BORDER_REPLICATE) / float(_d_cur)).astype(np.float32)
            _c_a = float(_c_k2a * _var_gain / float(_d_cur * _d_cur))
            _dyn_grads[_s_eff_a] = (_gx_a, _gy_a, _c_a, _d_cur)
        if min(_h2, _w2) >= 8 and max(_h2, _w2) >= _rk_b + 4:
            _s_eff_b = 2.0 * _sqrt2_s1 * float(_d_cur)
            _gx_b = (cv2.sepFilter2D(_y_cur, cv2.CV_32F, _dg_1db, _g_1db, borderType=cv2.BORDER_REPLICATE) / float(_d_cur)).astype(np.float32)
            _gy_b = (cv2.sepFilter2D(_y_cur, cv2.CV_32F, _g_1db, _dg_1db, borderType=cv2.BORDER_REPLICATE) / float(_d_cur)).astype(np.float32)
            _c_b = float(_c_k2b * _var_gain / float(_d_cur * _d_cur))
            _dyn_grads[_s_eff_b] = (_gx_b, _gy_b, _c_b, _d_cur)
    del _y_cur
    _dyn_scales = sorted(_dyn_grads.keys())
    _dyn_bank = _Step1DynGradBank(_dyn_scales, _dyn_grads) if len(_dyn_scales) >= 2 else None

    # 4. Candidate Edges (Picture-Native OR Caller Rough Edges) + True-Edge Sub-Pixel Localization
    ed = bw.edges
    rw_map = ed.raw_width_px
    rc_map = ed.raw_confidence_px if ed.raw_confidence_px is not None else ed.confidence
    used_rough = rough_edges_yx is not None

    if rough_edges_yx is not None:
        ry_in = np.asarray(rough_edges_yx[0], dtype=np.float64).reshape(-1)
        rx_in = np.asarray(rough_edges_yx[1], dtype=np.float64).reshape(-1)
        if ry_in.size == 0:
            if temporal_state is not None:
                temporal_state.reset(reason="empty_rough_edges")
                temporal_state.last_shape = (H, W)
            return _empty_step1_result(H, W, grain_med, Step1SilenceReason.PLAIN_SIDE, (time.perf_counter() - t0) * 1000.0)
        if rough_normals_nyx is not None:
            rny = np.asarray(rough_normals_nyx[0], dtype=np.float64).reshape(-1)
            rnx = np.asarray(rough_normals_nyx[1], dtype=np.float64).reshape(-1)
            if rny.size != ry_in.size or rnx.size != ry_in.size:
                raise ValueError(
                    f"rough_normals_nyx length mismatch: ry_in={ry_in.size}, rny={rny.size}, rnx={rnx.size}"
                )
            nrm = np.sqrt(rny * rny + rnx * rnx)
            ok_n = nrm > _NUM_EPS
            rny = np.where(ok_n, rny / np.where(ok_n, nrm, 1.0), 0.0)
            rnx = np.where(ok_n, rnx / np.where(ok_n, nrm, 1.0), 1.0)
            preserve_sign = True
        else:
            gx2, gy2, c2_n = grads[2.0]
            yi_r = np.clip(np.rint(ry_in).astype(np.intp), 0, H - 1)
            xi_r = np.clip(np.rint(rx_in).astype(np.intp), 0, W - 1)
            rnx = gx2[yi_r, xi_r].astype(np.float64)
            rny = gy2[yi_r, xi_r].astype(np.float64)
            nrm = np.sqrt(rny * rny + rnx * rnx)
            # Fall back to coarsest/highest-SNR Rayleigh-passing scale in _dyn_bank when grad(2.0) fails [F2-High-3]
            sn_r = np.maximum(sigma_n_map[yi_r, xi_r].astype(np.float64), _QUANT_STD_10BIT)
            fail_g2 = nrm < (STEP1_RAYLEIGH_Z * math.sqrt(max(float(c2_n), 1e-18)) * sn_r)
            if np.any(fail_g2) and _dyn_bank is not None:
                fi = np.flatnonzero(fail_g2)
                best_snr_fb = np.full(fi.size, -1.0, dtype=np.float64)
                yf_fb = ry_in[fi]
                xf_fb = rx_in[fi]
                sn_fb = sn_r[fi]
                for s_fb in sorted(_dyn_bank.scales):
                    gxf, gyf, cf, df = _dyn_bank.grads[s_fb]
                    off_f = 0.5 * float(df - 1)
                    gx_v = _bilinear_sample(gxf, (yf_fb - off_f) / float(df), (xf_fb - off_f) / float(df))
                    gy_v = _bilinear_sample(gyf, (yf_fb - off_f) / float(df), (xf_fb - off_f) / float(df))
                    mag_v = np.hypot(gx_v, gy_v)
                    snr_v = mag_v / (math.sqrt(max(float(cf), 1e-18)) * sn_fb + _NUM_EPS)
                    upd_fb = (snr_v >= STEP1_RAYLEIGH_Z) & (snr_v >= best_snr_fb)
                    if np.any(upd_fb):
                        ui = fi[upd_fb]
                        best_snr_fb[upd_fb] = snr_v[upd_fb]
                        rnx[ui] = gx_v[upd_fb]
                        rny[ui] = gy_v[upd_fb]
                        nrm[ui] = mag_v[upd_fb]
            rnx = np.where(nrm > _NUM_EPS, rnx / np.where(nrm > _NUM_EPS, nrm, 1.0), 1.0)
            rny = np.where(nrm > _NUM_EPS, rny / np.where(nrm > _NUM_EPS, nrm, 1.0), 0.0)
            rny, rnx = _canonical_normal_orientation(rny, rnx)
            preserve_sign = False

        r_srch = STEP1_DEFAULT_ROUGH_SEARCH_PX if search_radius_full_px is None else int(search_radius_full_px)
        y_sub, x_sub, ny, nx, loc_snr, loc_found = _localize_edges_along_normal(
            ry_in,
            rx_in,
            rny,
            rnx,
            grads,
            sigma_n_map,
            search_radius=r_srch,
            preserve_normal_sign=preserve_sign,
            edge_width_hint=None,
        )
    else:
        # Picture-native edges directly from Y_full (ZERO piece map!).
        # Union `ed.candidate_edge_mask` when present ONLY where the Difference-of-Gaussian-Gradient
        # `|(grad_1 - grad_2) . n|` clears the Rayleigh grain floor: this identically annihilates
        # 0th/1st-order smooth illumination ramps (0 edges on linear ramps!) while admitting genuine
        # crowded structural edges (tight stripes, internal post seams) that failed `passes_course`.
        base_cand = (
            (ed.edge_mask | ed.motion_swamped_mask)
            & np.isfinite(rw_map)
            & (rc_map >= STEP1_MIN_CONFIDENCE)
        )
        cand_mask = base_cand.copy()
        extra_cand = getattr(ed, "candidate_edge_mask", None)
        if extra_cand is not None:
            extra_bool = np.asarray(extra_cand, dtype=bool)
            if extra_bool.shape != (H, W):
                raise ValueError(f"candidate_edge_mask shape {extra_bool.shape} != {(H, W)}")
            extra_only = extra_bool & (~base_cand) & np.isfinite(ed.normal_x) & np.isfinite(ed.normal_y)
            if np.any(extra_only):
                gx1_c, gy1_c, c1_c = grads[1.0]
                gx2_c, gy2_c, c2_c = grads[2.0]
                gx4_c, gy4_c, _ = grads[4.0]
                ey_x, ex_x = np.nonzero(extra_only)
                nx_x = ed.normal_x[ey_x, ex_x].astype(np.float64)
                ny_x = ed.normal_y[ey_x, ex_x].astype(np.float64)
                dog12_n = np.abs(
                    (gx1_c[ey_x, ex_x].astype(np.float64) - gx2_c[ey_x, ex_x].astype(np.float64)) * nx_x
                    + (gy1_c[ey_x, ex_x].astype(np.float64) - gy2_c[ey_x, ex_x].astype(np.float64)) * ny_x
                )
                dog24_n = np.abs(
                    (gx2_c[ey_x, ex_x].astype(np.float64) - gx4_c[ey_x, ex_x].astype(np.float64)) * nx_x
                    + (gy2_c[ey_x, ex_x].astype(np.float64) - gy4_c[ey_x, ex_x].astype(np.float64)) * ny_x
                )
                sn_x = np.maximum(sigma_n_map[ey_x, ex_x].astype(np.float64), _QUANT_STD_10BIT)
                keep_x = (
                    (dog12_n >= (STEP1_RAYLEIGH_Z * math.sqrt(c1_c) * sn_x))
                    | (dog24_n >= (STEP1_RAYLEIGH_Z * math.sqrt(c2_c) * sn_x))
                )
                if np.any(keep_x):
                    cand_mask[ey_x[keep_x], ex_x[keep_x]] = True
        cand_mask = cand_mask & np.isfinite(ed.normal_x) & np.isfinite(ed.normal_y)
        ey, ex = np.nonzero(cand_mask)
        if ey.size == 0:
            if temporal_state is not None:
                temporal_state.reset(reason="empty_native_edges")
                temporal_state.last_shape = (H, W)
            return _empty_step1_result(
                H,
                W,
                grain_med,
                Step1SilenceReason.LOW_CONTRAST,
                (time.perf_counter() - t0) * 1000.0,
                extra_diag={
                    "scale_bucket": scale_bucket,
                    "cut_reset_applied": cut_reset_applied,
                    "used_rough_edges": False,
                },
            )
        rny, rnx = _canonical_normal_orientation(ed.normal_y[ey, ex], ed.normal_x[ey, ex])
        r_srch = STEP1_NATIVE_LOCAL_SEARCH_PX if search_radius_full_px is None else int(search_radius_full_px)
        y_sub, x_sub, ny, nx, loc_snr, loc_found = _localize_edges_along_normal(
            ey.astype(np.float64),
            ex.astype(np.float64),
            rny,
            rnx,
            grads,
            sigma_n_map,
            search_radius=r_srch,
            preserve_normal_sign=False,
            edge_width_hint=rw_map[ey, ex].astype(np.float64),
        )
        # Preserve native blur_width edge width directly when localized crest stayed on the same pixel
        # (Euclidean <= 1.0 px; prevents a nearby sharp bg stripe from overwriting a soft foreground edge).
        native_sig_e = rw_map[ey, ex].astype(np.float64)
        native_conf_e = rc_map[ey, ex].astype(np.float64)
        native_close = (
            (((y_sub - ey) ** 2 + (x_sub - ex) ** 2) <= (STEP1_NATIVE_CLOSE_R2_MAX + STEP1_PROJ_EPS))
            & np.isfinite(native_sig_e)
            & np.isfinite(native_conf_e)
            & (native_conf_e >= STEP1_MIN_CONFIDENCE)
        )

    N = int(y_sub.size)
    y_int = np.clip(np.rint(y_sub).astype(np.int32), 0, H - 1)
    x_int = np.clip(np.rint(x_sub).astype(np.int32), 0, W - 1)

    # 5. Measure Outline's Own Total Blur Width `sigma_edge` at Localized Sub-Pixel Positions
    sig_edge_64, conf_edge_64, near_tjunc = _sample_outline_width_at_points(bw, y10_safe, grads, y_sub, x_sub, ny, nx, sigma_n_map, dyn_bank=_dyn_bank)
    if used_rough and _dyn_bank is not None:
        # On heavily blurred outlines (20..100 px) over sharp textured background, fine (1,2,4) localization
        # can snap (y_sub, x_sub) onto a sharp bg seam; check coarse promotion at caller's (ry_in, rx_in, rny, rnx).
        sig_r, conf_r, near_tr = _sample_outline_width_at_points(bw, y10_safe, grads, ry_in, rx_in, rny, rnx, sigma_n_map, dyn_bank=_dyn_bank)
        cand_r = np.isfinite(sig_r) & (sig_r > STEP1_COARSE_HANDOFF_MIN_PX) & ((~np.isfinite(sig_edge_64)) | (sig_r > (1.0 + STEP1_MIN_GAP_REL) * sig_edge_64))
        use_r = np.zeros_like(cand_r, dtype=bool)
        if np.any(cand_r):
            use_r = cand_r & ((~loc_found) | (~np.isfinite(sig_edge_64)))
            chk_dom = cand_r & (~use_r)
            if np.any(chk_dom):
                di = np.flatnonzero(chk_dom)
                c_sig_d, _ = _eval_coarse_dominant_promotion(
                    _dyn_bank,
                    grads,
                    sigma_n_map,
                    ry_in[di].astype(np.float64),
                    rx_in[di].astype(np.float64),
                    rny[di].astype(np.float64),
                    rnx[di].astype(np.float64),
                    sig_edge_64[di],
                    H=H,
                    W=W,
                    yf_fine_ref=y_sub[di].astype(np.float64),
                    xf_fine_ref=x_sub[di].astype(np.float64),
                    nyf_fine_ref=ny[di].astype(np.float64),
                    nxf_fine_ref=nx[di].astype(np.float64),
                )
                dom_d = np.isfinite(c_sig_d)
                if np.any(dom_d):
                    use_r[di[dom_d]] = True
        if np.any(use_r):
            y_sub = np.where(use_r, ry_in, y_sub)
            x_sub = np.where(use_r, rx_in, x_sub)
            ny = np.where(use_r, rny, ny)
            nx = np.where(use_r, rnx, nx)
            y_int = np.clip(np.rint(y_sub).astype(np.int32), 0, H - 1)
            x_int = np.clip(np.rint(x_sub).astype(np.int32), 0, W - 1)
            sig_edge_64 = np.where(use_r, sig_r, sig_edge_64)
            conf_edge_64 = np.where(use_r, conf_r, conf_edge_64)
            near_tjunc = np.where(use_r, near_tr, near_tjunc)
            loc_found = loc_found | use_r
    if not used_rough:
        use_native = native_close & (~near_tjunc)
        sig_edge_64 = np.where(use_native, native_sig_e, sig_edge_64)
        conf_edge_64 = np.where(use_native, native_conf_e, conf_edge_64)

    # First-principles 1D normal-line Zhuo-Sim (1.0, 2.0) cross-check against 2D/coarse-scale width inflation:
    chk_1d = loc_found & np.isfinite(sig_edge_64) & (sig_edge_64 > STEP1_MIN_GAP_PX) & (~near_tjunc)
    if np.any(chk_1d):
        ci = np.flatnonzero(chk_1d)
        zs12, c12 = _eval_1d_normal_zhuosim(
            y10_safe,
            y_sub[ci].astype(np.float64),
            x_sub[ci].astype(np.float64),
            ny[ci].astype(np.float64),
            nx[ci].astype(np.float64),
            sigma_n_map,
            pairs=((1.0, 2.0),),
            snr1_min=2.0 * STEP1_RAYLEIGH_Z,
            snr2_min=2.0 * STEP1_ZHUOSIM_MIN_SNR2,
        )
        ok_zs = np.isfinite(zs12)
        if np.any(ok_zs):
            se_cur = sig_edge_64[ci]
            excess = np.where(ok_zs, se_cur - np.where(ok_zs, zs12, 0.0), 0.0)
            rel_exc = np.where(ok_zs, excess / np.maximum(np.where(ok_zs, zs12, 0.0), _NYQUIST_HALF_PX), 0.0)
            inflated = ok_zs & (excess > STEP1_MIN_GAP_PX) & (rel_exc >= STEP1_MIN_GAP_REL)
            if np.any(inflated):
                if _dyn_bank is not None and 1.0 in grads:
                    inf_idx = np.flatnonzero(inflated)
                    wide_inf = inf_idx[se_cur[inf_idx] > STEP1_COARSE_HANDOFF_MIN_PX]
                    if wide_inf.size > 0:
                        gi_w = ci[wide_inf]
                        c_sig_w, _ = _eval_coarse_dominant_promotion(
                            _dyn_bank,
                            grads,
                            sigma_n_map,
                            y_sub[gi_w].astype(np.float64),
                            x_sub[gi_w].astype(np.float64),
                            ny[gi_w].astype(np.float64),
                            nx[gi_w].astype(np.float64),
                            zs12[wide_inf],
                            H=H,
                            W=W,
                        )
                        has_dom_coarse = np.isfinite(c_sig_w)
                        if np.any(has_dom_coarse):
                            inflated[wide_inf[has_dom_coarse]] = False
                if np.any(inflated):
                    gi = ci[inflated]
                    sig_edge_64[gi] = zs12[inflated]
                    conf_edge_64[gi] = np.maximum(conf_edge_64[gi], c12[inflated])

    # 6. Build O(H*W) Coherent Orientation-Matched Total-Blur Integral Bank (ONCE for the whole frame!)
    bank = _build_side_integral_bank(bw)
    obins = _orient_bin_from_normal(ny, nx)

    # Geometry-exact non-crossing side clearance along normal:
    ny64 = ny.astype(np.float64)
    nx64 = nx.astype(np.float64)
    l1_norm = np.abs(nx64) + np.abs(ny64)  # in [1.0, sqrt(2)]
    sig_e_safe = np.where(np.isfinite(sig_edge_64), sig_edge_64, 1.0)
    clear_px = np.clip(STEP1_CLEAR_SIGMA_MULT * sig_e_safe, STEP1_MIN_CLEAR_PX, STEP1_MAX_CLEAR_PX)

    y64 = y_sub.astype(np.float64)
    x64 = x_sub.astype(np.float64)

    # Build Design-37 region blur field when any side needs ray-stop clearance (> 8 px) or fallback
    reg_field: Optional[_RegionBlurField] = None
    if np.any(clear_px > float(STEP1_SIDE_BOX_HALF_PX)):
        reg_field = _build_region_blur_field(bank, grads, sigma_n_map, stride=4, normal_yx=(ed.normal_y, ed.normal_x))
        cl_side0 = _ray_stop_clearance(reg_field, y64, x64, ny64, nx64, -1.0, clear_px)
        cl_side1 = _ray_stop_clearance(reg_field, y64, x64, ny64, nx64, +1.0, clear_px)
    else:
        cl_side0 = clear_px
        cl_side1 = clear_px

    # Query Side 0 (-n) and Side 1 (+n) strictly in normal-aligned channel (8 -> 16 -> 24 px, non-orth only if all 3 empty)
    w0_near, sp0_near, cnt0_near, v0_near, d0_near, r0_used, iso0 = _query_side_multiscale_aligned(
        bank, y64, x64, ny64, nx64, -1.0, l1_norm, cl_side0, obins
    )
    w1_near, sp1_near, cnt1_near, v1_near, d1_near, r1_used, iso1 = _query_side_multiscale_aligned(
        bank, y64, x64, ny64, nx64, +1.0, l1_norm, cl_side1, obins
    )

    # Matched non-overlapping FAR probes using the EXACT same box half-size `r_used` per side!
    w0_far, v0_far, d0_step = _query_side_matched_far(
        bank, y64, x64, ny64, nx64, -1.0, l1_norm, d0_near, r0_used, iso0, v0_near, obins
    )
    w1_far, v1_far, d1_step = _query_side_matched_far(
        bank, y64, x64, ny64, nx64, +1.0, l1_norm, d1_near, r1_used, iso1, v1_near, obins
    )

    # Design-37 quarter-resolution (stride=4) barrier-stopped region blur field fallback:
    rem0 = (~v0_near) & loc_found
    rem1 = (~v1_near) & loc_found
    d0_near_course = d0_near.copy()
    d1_near_course = d1_near.copy()
    used_reg_0 = np.zeros(N, dtype=bool)
    used_reg_1 = np.zeros(N, dtype=bool)
    if np.any(rem0) or np.any(rem1):
        if reg_field is None:
            reg_field = _build_region_blur_field(bank, grads, sigma_n_map, stride=4, normal_yx=(ed.normal_y, ed.normal_x))
        for s_idx, (s_sign, rem_s, cl_s, w_n, sp_n, cnt_n, v_n, d_n, d_nc, iso_s, u_reg, w_f, v_f, d_st) in enumerate(
            (
                (-1.0, rem0, cl_side0, w0_near, sp0_near, cnt0_near, v0_near, d0_near, d0_near_course, iso0, used_reg_0, w0_far, v0_far, d0_step),
                (+1.0, rem1, cl_side1, w1_near, sp1_near, cnt1_near, v1_near, d1_near, d1_near_course, iso1, used_reg_1, w1_far, v1_far, d1_step),
            )
        ):
            if not np.any(rem_s):
                continue
            ri_all = np.flatnonzero(rem_s)
            cl_stop = cl_s if reg_field.hp_full is not None else _ray_stop_clearance(reg_field, y64, x64, ny64, nx64, s_sign, clear_px)
            # First pass: strictly aligned orientation bin
            wr, spr, cnr, vr, dr = _query_region_field(
                reg_field, y64, x64, ny64, nx64, s_sign, cl_stop, obins, ri_all, allow_nonorth=False
            )
            if np.any(vr):
                gi_r = ri_all[vr]
                w_n[gi_r] = wr[vr]
                sp_n[gi_r] = spr[vr]
                cnt_n[gi_r] = cnr[vr]
                v_n[gi_r] = True
                d_n[gi_r] = dr[vr]
                d_nc[gi_r] = cl_stop[gi_r]
                iso_s[gi_r] = False
                u_reg[gi_r] = True
                # Matched far probe strictly aligned
                cl_far = cl_stop[gi_r] + STEP1_CLEAR_SIGMA_MULT * np.maximum(wr[vr], float(STEP1_SIDE_BOX_WIDE_HALF_PX))
                cl_far_full = clear_px.copy()
                cl_far_full[gi_r] = cl_far
                wf_r, _spf_r, _cnf_r, vf_r, df_r = _query_region_field(
                    reg_field, y64, x64, ny64, nx64, s_sign, cl_far_full, obins, gi_r, allow_nonorth=False
                )
                if np.any(vf_r):
                    gi_rf = gi_r[vf_r]
                    w_f[gi_rf] = wf_r[vf_r]
                    v_f[gi_rf] = True
                    d_st[gi_rf] = np.maximum(df_r[vf_r] - dr[vr][vf_r], 1.0)
    if reg_field is not None:
        del reg_field

    # 7. Step 2: SUDDEN vs GRADUAL Depth Step Classification (WITHOUT a side!)
    both_valid = v0_near & v1_near & loc_found
    raw_jump = np.where(both_valid, w1_near - w0_near, 0.0)
    abs_jump = np.abs(raw_jump)
    sign_j = np.where(raw_jump >= 0.0, 1.0, -1.0)

    m0 = np.where(both_valid & v0_far & (d0_step > 0.0), sign_j * (w0_near - w0_far) / np.maximum(d0_step, 1.0), 0.0)
    m1 = np.where(both_valid & v1_far & (d1_step > 0.0), sign_j * (w1_far - w1_near) / np.maximum(d1_step, 1.0), 0.0)
    both_far = v0_far & (d0_step > 0.0) & v1_far & (d1_step > 0.0)
    both_pos_slope = both_far & (m0 > 0.0) & (m1 > 0.0)
    course_jump = np.where(
        both_pos_slope,
        (d0_near_course + d1_near_course) * np.maximum(m0, m1),
        d0_near_course * np.maximum(0.0, m0) + d1_near_course * np.maximum(0.0, m1),
    )
    delta_sudden = np.where(both_valid, np.maximum(0.0, abs_jump - course_jump), 0.0)

    f0 = _zhuosim_scale_spread_floor(w0_near, cnt0_near)
    f1 = _zhuosim_scale_spread_floor(w1_near, cnt1_near)
    c0_crowd = _cauchy_crofton_crowding_floor(
        bank, y64 - d0_near * ny64, x64 - d0_near * nx64, r0_used, w0_near
    )
    c1_crowd = _cauchy_crofton_crowding_floor(
        bank, y64 + d1_near * ny64, x64 + d1_near * nx64, r1_used, w1_near
    )
    sp0_s = np.where(v0_near, sp0_near, 0.0)
    sp1_s = np.where(v1_near, sp1_near, 0.0)
    se0 = np.where(
        used_reg_0 & (d0_near > float(STEP1_SIDE_BOX_XL_HALF_PX)),
        np.maximum(sp0_s, f0),
        np.maximum.reduce([sp0_s, c0_crowd, f0]),
    )
    se1 = np.where(
        used_reg_1 & (d1_near > float(STEP1_SIDE_BOX_XL_HALF_PX)),
        np.maximum(sp1_s, f1),
        np.maximum.reduce([sp1_s, c1_crowd, f1]),
    )
    spread_comb = np.sqrt(se0 * se0 + se1 * se1)
    step_z = np.where(both_valid, delta_sudden / np.maximum(spread_comb, _NUM_EPS), 0.0)

    w_min = np.minimum(np.where(both_valid, w0_near, 1.0), np.where(both_valid, w1_near, 1.0))
    raw_gap_sig = (
        both_valid
        & (abs_jump >= STEP1_MIN_GAP_PX)
        & ((abs_jump / np.maximum(w_min, _NYQUIST_HALF_PX)) >= STEP1_MIN_GAP_REL)
    )
    sudden_gap_sig = (
        both_valid
        & (delta_sudden >= STEP1_MIN_GAP_PX)
        & ((delta_sudden / np.maximum(w_min, _NYQUIST_HALF_PX)) >= STEP1_MIN_GAP_REL)
    )

    # Measured-only bystander hump guard with normal-ray region continuity:
    # If the outline itself is closer to the sharper side (`~edge_closer_to_soft`) AND the
    # matched adjacent far probe on the softer side drops sharply back below `w_soft_near`,
    # then `w_soft_near` swallowed a blurred matte halo sitting between this sharp bystander
    # edge and the softer interior.
    # HOWEVER, if the normal ray between `d_near` and `d_far + r_used * l1_norm` crosses a
    # sharp aligned boundary (width significantly below `w_soft_near`), the far box crossed
    # out of a narrow blurred/smeared post into a separate sharp foreground object — never
    # treat an across-boundary sharp object as an interior drop of the soft side.
    side1_softer = w1_near >= w0_near
    w_sharp_near = np.where(side1_softer, w0_near, w1_near)
    w_soft_near = np.where(side1_softer, w1_near, w0_near)
    v_soft_far = np.where(side1_softer, v1_far, v0_far)
    w_soft_far_safe = np.where(v_soft_far, np.where(side1_softer, w1_far, w0_far), 0.0)
    edge_closer_to_soft = (
        np.isfinite(sig_edge_64)
        & np.isfinite(w_sharp_near)
        & np.isfinite(w_soft_near)
        & (np.abs(sig_edge_64 - w_soft_near) < np.abs(sig_edge_64 - w_sharp_near))
    )
    w_soft_far_chk = w_soft_far_safe.copy()
    v_soft_far_chk = v_soft_far.copy()
    d_step_sf_chk = np.where(side1_softer, d1_step, d0_step)
    r_sf_chk = np.where(side1_softer, r1_used, r0_used).astype(np.float64)
    miss_sf_far = raw_gap_sig & (~edge_closer_to_soft) & (~v_soft_far_chk)
    if np.any(miss_sf_far):
        mi = np.flatnonzero(miss_sf_far)
        s_sgn_m = np.where(side1_softer[mi], 1.0, -1.0)
        r_sf_m = r_sf_chk[mi]
        d_sf_nm = np.where(side1_softer[mi], d1_near[mi], d0_near[mi])
        found_m = np.zeros(mi.size, dtype=bool)
        for r_chk in (STEP1_SIDE_BOX_WIDE_HALF_PX, STEP1_SIDE_BOX_XL_HALF_PX):
            rem_m = ~found_m
            if not np.any(rem_m):
                break
            sm = np.flatnonzero(rem_m)
            mg = mi[sm]
            d_step_m = (r_sf_m[sm] + float(r_chk)) * l1_norm[mg]
            d_chk = d_sf_nm[sm] + d_step_m
            wc_m, _, _, vc_m = _query_side_box_stats(
                bank,
                y64[mg] + s_sgn_m[sm] * d_chk * ny64[mg],
                x64[mg] + s_sgn_m[sm] * d_chk * nx64[mg],
                obins[mg],
                r_chk,
                allow_isotropic_fallback=False,
            )
            if np.any(vc_m):
                hit_s = sm[vc_m]
                hit_g = mi[hit_s]
                found_m[hit_s] = True
                v_soft_far_chk[hit_g] = True
                w_soft_far_chk[hit_g] = wc_m[vc_m]
                d_step_sf_chk[hit_g] = d_step_m[vc_m]
                r_sf_chk[hit_g] = float(r_chk)

    sp_soft_near_h = np.where(side1_softer, sp1_near, sp0_near)
    se_soft_hump = np.maximum(np.where(both_valid, sp_soft_near_h, 0.0), STEP1_MEAS_SPREAD_FLOOR_PX)
    hump_drop = w_soft_near - w_soft_far_chk
    hump_cand = (
        both_valid
        & v_soft_far_chk
        & (~edge_closer_to_soft)
        & (hump_drop > np.maximum(STEP1_MIN_STEP_Z * se_soft_hump, STEP1_MIN_GAP_PX))
    )
    # Normal-ray sharp-boundary continuity check strictly on `hump_cand` indices.
    crossed_sharp_bnd = np.zeros(N, dtype=bool)
    if np.any(hump_cand):
        hi = np.flatnonzero(hump_cand)
        s_sgn_h = np.where(side1_softer[hi], 1.0, -1.0)
        d_start_h = np.where(side1_softer[hi], d1_near[hi], d0_near[hi])
        d_end_h = d_start_h + d_step_sf_chk[hi] + r_sf_chk[hi] * l1_norm[hi]
        rw_grid = ed.raw_width_px
        em_grid = ed.edge_mask
        eny_grid = ed.normal_y
        enx_grid = ed.normal_x
        w_thr_h = w_sharp_near[hi] + STEP1_MIN_GAP_PX
        max_span_h = int(np.ceil(np.max(d_end_h - d_start_h)))
        hy0 = y64[hi]
        hx0 = x64[hi]
        hny = ny64[hi]
        hnx = nx64[hi]
        hit_h = np.zeros(hi.size, dtype=bool)
        for off in range(1, max_span_h + 1):
            t_cur = d_start_h + float(off)
            act = (~hit_h) & (t_cur <= d_end_h)
            if not np.any(act):
                continue
            yq = np.clip(np.rint(hy0[act] + s_sgn_h[act] * t_cur[act] * hny[act]).astype(np.intp), 0, H - 1)
            xq = np.clip(np.rint(hx0[act] + s_sgn_h[act] * t_cur[act] * hnx[act]).astype(np.intp), 0, W - 1)
            rw_q = rw_grid[yq, xq]
            al_q = np.abs(eny_grid[yq, xq] * hny[act] + enx_grid[yq, xq] * hnx[act]) >= STEP1_NORMAL_ALIGN_COS_MIN
            sharp_q = em_grid[yq, xq] & al_q & np.isfinite(rw_q) & (rw_q < w_thr_h[act])
            if np.any(sharp_q):
                act_idx = np.flatnonzero(act)
                hit_h[act_idx[sharp_q]] = True
        crossed_sharp_bnd[hi[hit_h]] = True

    is_soft_hump = hump_cand & (~crossed_sharp_bnd)

    # Mixed-corner guard: if the sharp side's sample spread exceeds its own width (CV > 1.0),
    # the box mixed a corner/shading edge with uniform interior and cannot confirm a depth step.
    sp_sharp_near = np.where(side1_softer, sp0_near, sp1_near)
    spread_unreliable = (
        both_valid
        & np.isfinite(sp_sharp_near)
        & (np.maximum(np.where(both_valid, w_sharp_near, 0.0), _NYQUIST_HALF_PX) < sp_sharp_near)
    )

    is_gradual = raw_gap_sig & (~is_soft_hump) & (~spread_unreliable) & (course_jump > STEP1_GRADUAL_COURSE_KEEP_FRAC * abs_jump) & (step_z < STEP1_MIN_STEP_Z)
    # Require `both_valid` (each side already holds >= STEP1_MIN_SIDE_EDGES measured interior edges)
    # and a finite outline blur width `sig_edge_64` (unmeasurable outlines cannot confirm a step).
    # Do NOT discard high-z sharp-foreground steps merely because a sparse/narrow far box had < 4 edges.
    is_sudden_raw = (
        sudden_gap_sig
        & (~is_soft_hump)
        & (~spread_unreliable)
        & np.isfinite(sig_edge_64)
        & (step_z >= STEP1_MIN_STEP_Z)
        & (~is_gradual)
    )

    # Normal-direction 2D grid echo suppression bounded to each transition's own blur scale.
    # Skipped when `rough_edges_yx` was supplied (`used_rough=True`), since caller query points
    # are an independent 1D list rather than a dense 2D NMS edge map.
    if used_rough:
        echo_mask = np.zeros(N, dtype=bool)
    else:
        echo_mask = _suppress_parallel_step_echoes(
            H, W, y_int, x_int, ny, nx, is_sudden_raw, step_z, delta_sudden, sign_j,
            sig_edge=sig_edge_64,
        )
    is_sudden = is_sudden_raw & (~echo_mask)

    # 8. Step 3: Side Determination ("outline is as sharp as the thing in front, lens OR pan")
    vote = np.zeros(N, dtype=np.int8)
    confidence = np.zeros(N, dtype=np.float32)
    silence_reason = np.full(N, int(Step1SilenceReason.NONE), dtype=np.int8)

    # Classify non-sudden silence reasons explicitly
    silence_reason[~loc_found] = int(Step1SilenceReason.LOW_CONTRAST)
    silence_reason[loc_found & (~both_valid)] = int(Step1SilenceReason.PLAIN_SIDE)
    silence_reason[both_valid & (~raw_gap_sig)] = int(Step1SilenceReason.EQUAL_SHARPNESS)
    silence_reason[both_valid & raw_gap_sig & is_soft_hump] = int(Step1SilenceReason.ECHO_SUPPRESSED)
    silence_reason[is_gradual] = int(Step1SilenceReason.GRADUAL_COURSE)
    is_partial_course = (
        both_valid
        & raw_gap_sig
        & (~is_soft_hump)
        & (~spread_unreliable)
        & (~is_gradual)
        & (~is_sudden_raw)
        & (course_jump > 0.0)
    )
    silence_reason[is_partial_course] = int(Step1SilenceReason.GRADUAL_COURSE)
    silence_reason[
        both_valid
        & raw_gap_sig
        & (~is_soft_hump)
        & (~is_gradual)
        & (~is_sudden_raw)
        & (~is_partial_course)
    ] = int(Step1SilenceReason.HIGH_SPREAD)
    silence_reason[echo_mask] = int(Step1SilenceReason.ECHO_SUPPRESSED)

    # Decide side strictly on `is_sudden` points (distinguish T-junction abstention from low contrast)
    sud_edge_ok = is_sudden & np.isfinite(sig_edge_64) & (conf_edge_64 >= STEP1_MIN_CONFIDENCE)
    silence_reason[is_sudden & (~sud_edge_ok) & near_tjunc] = int(Step1SilenceReason.AMBIGUOUS_WIDTH)
    silence_reason[is_sudden & (~sud_edge_ok) & (~near_tjunc)] = int(Step1SilenceReason.LOW_CONTRAST)

    if np.any(sud_edge_ok):
        si = np.flatnonzero(sud_edge_ok)
        # Change Log #56 one-sided, spread-weighted side evidence (ZERO symmetric .10/.60 outer cap,
        # ZERO fixed .20 gap dead-zone):
        #   1. Between [w_sharp, w_soft]: standardized Gaussian distance in units of BOTH sides' spreads
        #      (z_sharp = (sig_e - w_sharp) / se_sharp, z_soft = (w_soft - sig_e) / se_soft).
        #   2. Wider than both (sig_e > w_soft): strong evidence AGAINST the sharper side as owner
        #      (a sharp object cannot physically own a wide blurred outline); votes for the blurrier
        #      side weighted by how trusted the blurrier side's width is (spread & inner edge count).
        #      Smooth shading without a real depth step is already silenced in Step 2 via spread & course.
        #   3. Narrower than both (sig_e < w_sharp): weak evidence against the blurrier side (capped <= 0.5
        #      and smoothly attenuated by exp(-0.5 * z_below^2), abstaining when z_below >= STEP1_MIN_STEP_Z).
        s1_soft = w1_near[si] >= w0_near[si]
        w_sh = np.where(s1_soft, w0_near[si], w1_near[si])
        w_sf = np.where(s1_soft, w1_near[si], w0_near[si])
        se0_v = np.maximum(np.where(v0_near[si], sp0_near[si], 0.0), STEP1_MEAS_SPREAD_FLOOR_PX)
        se1_v = np.maximum(np.where(v1_near[si], sp1_near[si], 0.0), STEP1_MEAS_SPREAD_FLOOR_PX)
        se_sh = np.where(s1_soft, se0_v, se1_v)
        se_sf = np.where(s1_soft, se1_v, se0_v)
        cnt_sf = np.where(s1_soft, cnt1_near[si], cnt0_near[si])
        v_sh_dir = np.where(s1_soft, 1, -1).astype(np.int8)
        v_sf_dir = (-v_sh_dir).astype(np.int8)
        se_val = sig_edge_64[si]

        is_wider = se_val > w_sf
        is_narrower = se_val < w_sh
        is_between = (~is_wider) & (~is_narrower)

        v_cand = np.zeros(si.size, dtype=np.int8)
        ev_strength = np.zeros(si.size, dtype=np.float64)
        decided_s = np.zeros(si.size, dtype=bool)

        # Regime A: Between [w_sharp, w_soft] — distance from midpoint weighted in units of
        # combined spread of both sides (`spread_comb = hypot(se_sharp, se_soft)`, Change Log #56 #3:
        # "Between: as now, weight by distance in units of the spreads of both sides, no fixed .20 or .60").
        # Exact 1-sigma separation dead-zone (`|(d_sf - d_sh) / spread_comb| >= 1.0`, i.e. |se - mid| >= 0.5 * spread_comb).
        if np.any(is_between):
            bi = np.flatnonzero(is_between)
            d_sh_b = se_val[bi] - w_sh[bi]
            d_sf_b = w_sf[bi] - se_val[bi]
            sp_comb_b = np.hypot(se_sh[bi], se_sf[bi])
            z_mid_b = (d_sf_b - d_sh_b) / np.maximum(sp_comb_b, _NUM_EPS)
            ok_b = np.abs(z_mid_b) >= 1.0
            v_cand[bi] = np.where(z_mid_b >= 0.0, v_sh_dir[bi], v_sf_dir[bi])
            ev_strength[bi] = np.tanh(np.abs(z_mid_b) / STEP1_MIN_STEP_Z)
            decided_s[bi] = ok_b

        # Regime B: Wider than both (sig_e > w_soft) — strong evidence AGAINST sharper side,
        # trust-weighted for the blurrier side by its inner edge count & relative spread
        if np.any(is_wider):
            wi = np.flatnonzero(is_wider)
            sp_comb_w = np.hypot(se_sh[wi], se_sf[wi])
            z_sh_w = (se_val[wi] - w_sh[wi]) / np.maximum(sp_comb_w, _NUM_EPS)
            ev_against_sh = 1.0 - np.exp(-0.5 * np.minimum(z_sh_w * z_sh_w, 100.0))
            n_trust_sf = cnt_sf[wi] / (cnt_sf[wi] + float(STEP1_MIN_SIDE_EDGES))
            sp_trust_sf = np.maximum(w_sf[wi], _NYQUIST_HALF_PX) / (
                np.maximum(w_sf[wi], _NYQUIST_HALF_PX) + se_sf[wi]
            )
            soft_trust = np.sqrt(np.clip(n_trust_sf * sp_trust_sf, 0.0, 1.0))
            ok_w = (z_sh_w >= STEP1_MIN_STEP_Z) & (cnt_sf[wi] >= float(STEP1_MIN_SIDE_EDGES))
            v_cand[wi] = v_sf_dir[wi]
            ev_strength[wi] = ev_against_sh * soft_trust
            decided_s[wi] = ok_w

        # Regime C: Narrower than both (sig_e < w_sharp) — weak evidence against the blurrier side.
        # Within the Nyquist half-pixel floor (w_sharp - sig_e <= 0.5 px, e.g. crisp 0.0 px edge beside
        # 0.31 px sharp side), the outline matches the sharper side directly; deeper undershoots below
        # (w_sharp - 0.5 px) are smoothly attenuated as weak evidence (<= 0.5).
        if np.any(is_narrower):
            ni = np.flatnonzero(is_narrower)
            sp_comb_n = np.hypot(se_sh[ni], se_sf[ni])
            z_sf_n = (w_sf[ni] - se_val[ni]) / np.maximum(sp_comb_n, _NUM_EPS)
            excess_below = np.maximum(0.0, (w_sh[ni] - se_val[ni]) - _NYQUIST_HALF_PX)
            z_below_n = excess_below / np.maximum(sp_comb_n, _NUM_EPS)
            ev_against_sf = 1.0 - np.exp(-0.5 * np.minimum(z_sf_n * z_sf_n, 100.0))
            att_below = np.exp(-0.5 * np.minimum(z_below_n * z_below_n, 100.0))
            ok_n = z_sf_n >= STEP1_MIN_STEP_Z
            v_cand[ni] = v_sh_dir[ni]
            ev_strength[ni] = STEP1_MIDPOINT_FRAC * ev_against_sf * att_below
            decided_s[ni] = ok_n

        dec_i = si[decided_s]
        amb_i = si[~decided_s]
        if dec_i.size > 0:
            vote[dec_i] = v_cand[decided_s]
            # Confidence scales cleanly with spread-weighted evidence, step_z saturation, and edge confidence
            z_factor = np.clip((step_z[dec_i] - STEP1_MIN_STEP_Z) / STEP1_MIN_STEP_Z + STEP1_MIDPOINT_FRAC, STEP1_Z_SAT_FLOOR, 1.0)
            c_dec = np.clip(ev_strength[decided_s] * z_factor * conf_edge_64[dec_i], 0.0, 1.0)
            confidence[dec_i] = c_dec.astype(np.float32)
            silence_reason[dec_i] = int(Step1SilenceReason.NONE)
        if amb_i.size > 0:
            silence_reason[amb_i] = int(Step1SilenceReason.AMBIGUOUS_WIDTH)

    # 9. Group Sudden Steps into Coherent Edge Stretches (for Stage 2 temporal steadiness & Stage 4)
    w0_f32 = w0_near.astype(np.float32)
    w1_f32 = w1_near.astype(np.float32)
    sp0_f32 = sp0_near.astype(np.float32)
    sp1_f32 = sp1_near.astype(np.float32)
    se_f32 = sig_edge_64.astype(np.float32)

    stretch_id, stretch_vote, stretches = _group_and_orient_stretches(
        H,
        W,
        y_sub,
        x_sub,
        y_int,
        x_int,
        ny,
        nx,
        w0_f32,
        w1_f32,
        sp0_f32,
        sp1_f32,
        se_f32,
        is_sudden,
        vote,
        confidence,
        silence_reason,
        grain_sigma_10bit=grain_med,
    )

    # Prune isolated 1-2 px sudden flecks (`stretch_id == 0`, component size < STEP1_MIN_STRETCH_PX = 3)
    # and stretches with zero decided votes (`pos_votes == 0 and neg_votes == 0`, `prob_chance == 1.0`):
    # a stretch where every pixel abstained carries zero depth-step confirmation evidence.
    empty_sids = {int(st.stretch_id) for st in stretches if (st.pos_votes + st.neg_votes) == 0}
    if empty_sids:
        empty_mask = np.isin(stretch_id, list(empty_sids))
        stretches = [st for st in stretches if int(st.stretch_id) not in empty_sids]
    else:
        empty_mask = np.zeros(is_sudden.shape, dtype=bool)
    isolated_fleck = is_sudden & ((stretch_id == 0) | empty_mask)
    if np.any(isolated_fleck):
        is_sudden[isolated_fleck] = False
        vote[isolated_fleck] = 0
        confidence[isolated_fleck] = 0.0
        silence_reason[isolated_fleck] = int(Step1SilenceReason.INSUFFICIENT_STRETCH)
        if np.any(empty_mask):
            stretch_id[empty_mask] = 0
            stretch_vote[empty_mask] = 0

    # 10. Update Optional Temporal State (STARTING HINT ONLY — NEVER A VOTE!)
    if temporal_state is not None:
        temporal_state.frames_since_reset += 1
        temporal_state.last_shape = (H, W)
        dec_mask = is_sudden & (vote != 0)
        temporal_state.prior_step_y = y_sub[dec_mask].copy()
        temporal_state.prior_step_x = x_sub[dec_mask].copy()
        temporal_state.prior_step_ny = ny[dec_mask].copy()
        temporal_state.prior_step_nx = nx[dec_mask].copy()
        temporal_state.prior_step_vote = vote[dec_mask].copy()
        if np.any(dec_mask):
            front_w = np.where(vote[dec_mask] > 0, w0_f32[dec_mask], w1_f32[dec_mask])
            fin_fw = front_w[np.isfinite(front_w)]
            temporal_state.prior_focal_sigma_px = float(np.median(fin_fw)) if fin_fw.size > 0 else None
        else:
            temporal_state.prior_focal_sigma_px = None

    counts = {r.name: int(np.sum(silence_reason == int(r))) for r in Step1SilenceReason}
    # Edges propose, steps confirm (Change Log #54 addition):
    #   PROPOSED = every localized picture edge (`loc_found`)
    #   CONFIRMED = proposed AND confirmed by a sudden blur step (`is_sudden`)
    #   OPEN = proposed AND NOT confirmed by blur (`loc_found & ~is_sudden`; awaits Stage 4 motion)
    proposal_state = np.full(N, int(Step1ProposalState.NONE), dtype=np.int8)
    proposal_state[loc_found] = int(Step1ProposalState.OPEN)
    proposal_state[loc_found & is_sudden] = int(Step1ProposalState.CONFIRMED)
    n_proposed = int(np.sum(loc_found))
    n_confirmed = int(np.sum(is_sudden))
    n_open = int(np.sum(loc_found & (~is_sudden)))

    n_sud = n_confirmed
    n_grad = int(np.sum(is_gradual))
    n_pos = int(np.sum(is_sudden & (vote > 0)))
    n_neg = int(np.sum(is_sudden & (vote < 0)))
    n_sil = int(N - n_pos - n_neg)
    elapsed_ms = (time.perf_counter() - t0) * 1000.0

    # Determine dominant frame-level silence summary when fewer than STEP1_MIN_STRETCH_PX sudden steps fired
    if n_sud >= STEP1_MIN_STRETCH_PX:
        frame_reason = Step1SilenceReason.NONE
    else:
        # Deterministic priority order on exact ties: optical flatness / ramp / spread / plain / ambiguity / low contrast / echo / fleck.
        dom_candidates = (
            (counts[Step1SilenceReason.EQUAL_SHARPNESS.name], Step1SilenceReason.EQUAL_SHARPNESS),
            (counts[Step1SilenceReason.GRADUAL_COURSE.name], Step1SilenceReason.GRADUAL_COURSE),
            (counts[Step1SilenceReason.HIGH_SPREAD.name], Step1SilenceReason.HIGH_SPREAD),
            (counts[Step1SilenceReason.PLAIN_SIDE.name], Step1SilenceReason.PLAIN_SIDE),
            (counts[Step1SilenceReason.AMBIGUOUS_WIDTH.name], Step1SilenceReason.AMBIGUOUS_WIDTH),
            (counts[Step1SilenceReason.LOW_CONTRAST.name], Step1SilenceReason.LOW_CONTRAST),
            (counts[Step1SilenceReason.ECHO_SUPPRESSED.name], Step1SilenceReason.ECHO_SUPPRESSED),
            (counts[Step1SilenceReason.INSUFFICIENT_STRETCH.name], Step1SilenceReason.INSUFFICIENT_STRETCH),
        )
        best_cnt, frame_reason = max(dom_candidates, key=lambda item: item[0])
        if best_cnt == 0:
            frame_reason = Step1SilenceReason.PLAIN_SIDE

    return Step1DepthResult(
        y=y_sub,
        x=x_sub,
        y_int=y_int,
        x_int=x_int,
        ny=ny,
        nx=nx,
        sigma_side0=w0_f32,
        sigma_side1=w1_f32,
        spread_side0=sp0_f32,
        spread_side1=sp1_f32,
        sigma_edge=se_f32,
        is_sudden_step=is_sudden,
        is_gradual=is_gradual,
        proposal_state=proposal_state,
        delta_sudden=delta_sudden.astype(np.float32),
        step_z=step_z.astype(np.float32),
        vote=vote,
        stretch_vote=stretch_vote,
        stretch_id=stretch_id,
        confidence=confidence,
        silence_reason=silence_reason,
        stretches=stretches,
        height=H,
        width=W,
        grain_sigma_median_10bit=float(grain_med),
        frame_silence_reason=frame_reason,
        silence_counts=counts,
        diagnostics={
            "n_points": N,
            "n_proposed": n_proposed,
            "n_confirmed": n_confirmed,
            "n_open": n_open,
            "n_sudden_steps": n_sud,
            "n_gradual": n_grad,
            "n_decided_pos": n_pos,
            "n_decided_neg": n_neg,
            "n_silent": n_sil,
            "n_stretches": len(stretches),
            "n_decided_stretches": sum(1 for st in stretches if st.vote != 0),
            "elapsed_ms": float(elapsed_ms),
            "scale_bucket": scale_bucket,
            "frame_span_10bit": float(frame_span),
            "fade_gate_10bit": float(fade_gate),
            "cut_reset_applied": bool(cut_reset_applied),
            "temporal_frames_since_reset": 0 if temporal_state is None else int(temporal_state.frames_since_reset),
            "used_rough_edges": bool(used_rough),
            "frame_silence_reason": frame_reason.name,
        },
    )


# ==============================================================================
# Change Log #55 Point 5: Steady-Over-Time Measure (Strictly a Measure, NOT a Rule!)
# ==============================================================================
def measure_stretch_steadiness_over_time(
    res_k: Step1DepthResult,
    res_k1: Step1DepthResult,
    flow_k_to_k1: Any,
    *,
    flow_unit: str = "half_px",
    match_radius_px: float = 4.0,
) -> Dict[str, Any]:
    """Measure the share of decided edge stretches in frame k that get the SAME side in frame k+1,
    following each stretch along `flow_k_to_k1` ONLY for this check (Change Log #55 #5).

    `flow_k_to_k1`: `(2, Hf, Wf)` displacement `[dx, dy]` from frame `k` to `k+1`
                    (`flow_unit="half_px"` multiplies by 2.0 to full-res pixels; `"full_px"` uses 1.0).
    """
    if hasattr(flow_k_to_k1, "detach") and callable(flow_k_to_k1.detach):
        flow_np = flow_k_to_k1.detach().cpu().numpy().astype(np.float64, copy=False)
    else:
        flow_np = np.asarray(flow_k_to_k1, dtype=np.float64)
    if flow_np.ndim != 3 or flow_np.shape[0] != 2:
        raise ValueError(f"Expected flow shape (2, Hf, Wf), got {tuple(flow_np.shape)}")

    H, W = int(res_k.height), int(res_k.width)
    Hf, Wf = int(flow_np.shape[1]), int(flow_np.shape[2])
    fu = str(flow_unit)
    if fu == "half_px":
        unit_scale = 2.0
    elif fu == "full_px":
        unit_scale = 1.0
    else:
        raise ValueError(f"Unsupported flow_unit {flow_unit!r}; expected 'half_px' or 'full_px'")
    sx_f = float(Wf) / float(max(W, 1))
    sy_f = float(Hf) / float(max(H, 1))

    # Build fast 2D lookup of frame k+1 sudden-step points & their stretch votes / normals
    k1_sid_grid = np.zeros((H, W), dtype=np.int32)
    k1_sv_grid = np.zeros((H, W), dtype=np.int8)
    k1_ny_grid = np.zeros((H, W), dtype=np.float32)
    k1_nx_grid = np.zeros((H, W), dtype=np.float32)
    sud_k1 = np.flatnonzero(res_k1.is_sudden_step & (res_k1.stretch_id > 0))
    if sud_k1.size > 0:
        # Ascending deterministic sort so decided and higher-confidence pixels win integer-cell collisions.
        conf_k1 = res_k1.confidence[sud_k1]
        conf_k1_sort = np.where(np.isfinite(conf_k1), conf_k1, -np.inf)
        ord_k1 = np.lexsort((conf_k1_sort, (res_k1.stretch_vote[sud_k1] != 0).astype(np.int8)))
        sk1 = sud_k1[ord_k1]
        k1_sid_grid[res_k1.y_int[sk1], res_k1.x_int[sk1]] = res_k1.stretch_id[sk1]
        k1_sv_grid[res_k1.y_int[sk1], res_k1.x_int[sk1]] = res_k1.stretch_vote[sk1]
        k1_ny_grid[res_k1.y_int[sk1], res_k1.x_int[sk1]] = res_k1.ny[sk1]
        k1_nx_grid[res_k1.y_int[sk1], res_k1.x_int[sk1]] = res_k1.nx[sk1]

    rad = max(1, int(math.ceil(float(match_radius_px))))
    dec_stretches_k = [st for st in res_k.stretches if st.vote != 0]
    n_dec_k = len(dec_stretches_k)
    n_matched_any = 0
    n_matched_decided = 0
    n_same_side = 0
    n_opp_side = 0
    n_became_silent = 0
    n_unmatched = 0

    # Pre-group point indices by stretch_id in frame k
    pts_by_sid: Dict[int, np.ndarray] = {}
    if n_dec_k > 0:
        valid_s = np.flatnonzero(res_k.stretch_id > 0)
        if valid_s.size > 0:
            sids_v = res_k.stretch_id[valid_s]
            ord_s = np.argsort(sids_v, kind="mergesort")
            vs = valid_s[ord_s]
            ss = sids_v[ord_s]
            cuts = np.flatnonzero(np.diff(ss)) + 1
            for a, b in zip(np.concatenate(([0], cuts)), np.concatenate((cuts, [ss.size]))):
                pts_by_sid[int(ss[a])] = vs[a:b]

    for st in dec_stretches_k:
        pidx = pts_by_sid.get(st.stretch_id)
        if pidx is None or pidx.size == 0:
            n_unmatched += 1
            continue
        # Sample motion on the FRONT side of the outline (outline moves with the thing in front!)
        # vote = +1 => Side 0 (-n) is front; vote = -1 => Side 1 (+n) is front
        front_sign = -float(st.vote)
        y_src = res_k.y[pidx].astype(np.float64)
        x_src = res_k.x[pidx].astype(np.float64)
        ny_src = res_k.ny[pidx].astype(np.float64)
        nx_src = res_k.nx[pidx].astype(np.float64)

        y_samp = np.clip((y_src + STEP1_FRONT_SAMPLE_OFFSET_PX * front_sign * ny_src) * sy_f, 0.0, float(Hf - 1))
        x_samp = np.clip((x_src + STEP1_FRONT_SAMPLE_OFFSET_PX * front_sign * nx_src) * sx_f, 0.0, float(Wf - 1))
        dx_f = _bilinear_sample(flow_np[0], y_samp, x_samp) * unit_scale
        dy_f = _bilinear_sample(flow_np[1], y_samp, x_samp) * unit_scale

        # Check median stretch motion (robust to single bad flow cell)
        fin_fl = np.isfinite(dx_f) & np.isfinite(dy_f)
        if not np.any(fin_fl):
            n_unmatched += 1
            continue
        med_dx = float(np.median(dx_f[fin_fl]))
        med_dy = float(np.median(dy_f[fin_fl]))
        yp = np.rint(y_src + med_dy).astype(np.intp)
        xp = np.rint(x_src + med_dx).astype(np.intp)

        same_pts = 0
        opp_pts = 0
        sil_pts = 0
        for ii in range(pidx.size):
            yy, xx = int(yp[ii]), int(xp[ii])
            if yy < 0 or yy >= H or xx < 0 or xx >= W:
                continue
            y_lo, y_hi = max(0, yy - rad), min(H - 1, yy + rad)
            x_lo, x_hi = max(0, xx - rad), min(W - 1, xx + rad)
            sub_sid = k1_sid_grid[y_lo : y_hi + 1, x_lo : x_hi + 1]
            if not np.any(sub_sid > 0):
                continue
            sub_ny = k1_ny_grid[y_lo : y_hi + 1, x_lo : x_hi + 1]
            sub_nx = k1_nx_grid[y_lo : y_hi + 1, x_lo : x_hi + 1]
            sub_sv = k1_sv_grid[y_lo : y_hi + 1, x_lo : x_hi + 1]
            dots = sub_ny * ny_src[ii] + sub_nx * nx_src[ii]
            ok_m = (sub_sid > 0) & (np.abs(dots) >= STEP1_NORMAL_ALIGN_COS_MIN)
            if not np.any(ok_m):
                continue
            # Pick nearest aligned k+1 step pixel
            ry_m, rx_m = np.nonzero(ok_m)
            d2 = (ry_m + y_lo - yy) ** 2 + (rx_m + x_lo - xx) ** 2
            best_j = int(np.argmin(d2))
            by_j, bx_j = int(ry_m[best_j]), int(rx_m[best_j])
            sv1 = int(sub_sv[by_j, bx_j])
            if sv1 == 0:
                sil_pts += 1
            else:
                sgn = 1 if float(dots[by_j, bx_j]) >= 0.0 else -1
                if int(st.vote) == sgn * sv1:
                    same_pts += 1
                else:
                    opp_pts += 1

        if (same_pts + opp_pts + sil_pts) == 0:
            n_unmatched += 1
            continue
        n_matched_any += 1
        if (same_pts + opp_pts) == 0:
            n_became_silent += 1
        else:
            n_matched_decided += 1
            if same_pts > opp_pts:
                n_same_side += 1
            elif opp_pts > same_pts:
                n_opp_side += 1
            else:
                n_became_silent += 1

    return {
        "n_decided_stretches_k": n_dec_k,
        "n_decided_stretches_k1": sum(1 for st in res_k1.stretches if st.vote != 0),
        "n_matched_any": n_matched_any,
        "n_matched_decided": n_matched_decided,
        "n_same_side": n_same_side,
        "n_opposite_side": n_opp_side,
        "n_became_silent": n_became_silent,
        "n_unmatched": n_unmatched,
        "same_side_share_of_matched_decided": (float(n_same_side) / float(n_matched_decided)) if n_matched_decided > 0 else float("nan"),
        "same_side_share_of_matched_any": (float(n_same_side) / float(n_matched_any)) if n_matched_any > 0 else float("nan"),
        "same_side_share_of_all_k": (float(n_same_side) / float(n_dec_k)) if n_dec_k > 0 else float("nan"),
    }


# ==============================================================================
# Stage 2 Visual Sheet Renderer ("steps drawn as lines, colour = side in front")
# ==============================================================================
def render_step1_depth_sheet(
    Y_full: Any,
    res: Step1DepthResult,
    *,
    crop_xywh: Optional[Tuple[int, int, int, int]] = None,
    title: str = "",
    out_path: Optional[str] = None,
    use_stretch_vote: bool = False,
) -> np.ndarray:
    """Render a clear diagnostic sheet with sudden depth steps drawn as colored lines on the picture.

    Colour encodes the PHYSICAL direction of the side in front (front-side vector `f = -vote * n`):
      - GREEN   (0, 235, 80)  : Left / Up-left side is in front (`fx < 0` or `fx == 0 & fy < 0`)
      - MAGENTA (255, 60, 220): Right / Down-right side is in front (`fx > 0` or `fx == 0 & fy > 0`)
      - YELLOW  (255, 220, 0) : Sudden step detected, side silent (`vote == 0`)
    Plus a subtle 1-px bright front-side tick shifted by `+2 * f` toward the front thing so anyone
    inspecting the sheet can immediately read which side of every line is in front.
    """
    y10, _, _, _ = _normalize_to_10bit(Y_full, None, None, 0.0)
    H, W = int(y10.shape[0]), int(y10.shape[1])
    y8 = np.clip(np.rint(np.nan_to_num(y10, nan=0.0) * (255.0 / 1023.0)), 0.0, 255.0).astype(np.uint8)
    # Darken base slightly (85%) so colored step lines pop crisply without losing picture detail
    base_rgb = np.stack([(y8.astype(np.float32) * STEP1_DIAG_BG_DIM_FACTOR).astype(np.uint8)] * 3, axis=-1)

    if crop_xywh is not None:
        cx0, cy0, cw, ch = (int(v) for v in crop_xywh)
        cx0 = max(0, min(W - 1, cx0))
        cy0 = max(0, min(H - 1, cy0))
        cx1 = max(cx0 + 1, min(W, cx0 + cw))
        cy1 = max(cy0 + 1, min(H, cy0 + ch))
    else:
        cx0, cy0, cx1, cy1 = 0, 0, W, H

    canvas = base_rgb[cy0:cy1, cx0:cx1].copy()
    ch_out, cw_out = canvas.shape[:2]

    votes_use = res.stretch_vote if use_stretch_vote else res.vote
    sud = np.flatnonzero(res.is_sudden_step)
    n_green = 0
    n_magenta = 0
    n_yellow = 0

    if sud.size > 0:
        sy = res.y_int[sud]
        sx = res.x_int[sud]
        in_crop = (sy >= cy0) & (sy < cy1) & (sx >= cx0) & (sx < cx1)
        sud_c = sud[in_crop]
        if sud_c.size > 0:
            ry = (res.y_int[sud_c] - cy0).astype(np.intp)
            rx = (res.x_int[sud_c] - cx0).astype(np.intp)
            v_c = votes_use[sud_c]
            ny_c = res.ny[sud_c]
            nx_c = res.nx[sud_c]

            # Front-side unit vector f = -vote * (nx, ny) points INTO the thing in front
            fx = -v_c.astype(np.float32) * nx_c
            fy = -v_c.astype(np.float32) * ny_c
            is_sil = v_c == 0
            is_left_front = (~is_sil) & ((fx < 0.0) | ((fx == 0.0) & (fy < 0.0)))
            is_right_front = (~is_sil) & (~is_left_front)

            n_yellow = int(np.sum(is_sil))
            n_green = int(np.sum(is_left_front))
            n_magenta = int(np.sum(is_right_front))

            # Draw crisp 1-px front-side indicator first, then the main step line on top
            for mask_col, rgb_line, rgb_halo in (
                (is_sil, (255, 220, 0), None),
                (is_left_front, (0, 235, 80), (140, 255, 180)),
                (is_right_front, (255, 60, 220), (255, 170, 240)),
            ):
                if not np.any(mask_col):
                    continue
                if rgb_halo is not None:
                    hy = np.clip(np.rint(ry[mask_col] + 2.0 * fy[mask_col]).astype(np.intp), 0, ch_out - 1)
                    hx = np.clip(np.rint(rx[mask_col] + 2.0 * fx[mask_col]).astype(np.intp), 0, cw_out - 1)
                    canvas[hy, hx] = np.array(rgb_halo, dtype=np.uint8)
                # Slight 1-px thickening for readability on 4K sheets while staying tight on true edge
                canvas[ry[mask_col], rx[mask_col]] = np.array(rgb_line, dtype=np.uint8)

    # Top header banner with clear color legend & counts
    banner_h = 44
    out = np.zeros((ch_out + banner_h, cw_out, 3), dtype=np.uint8)
    out[:banner_h, :] = np.array([22, 24, 30], dtype=np.uint8)
    out[banner_h:, :] = canvas

    # Convert RGB -> BGR for cv2.putText / imwrite
    out_bgr = out[:, :, ::-1].copy()
    hdr = f"{title} | sudden={n_green + n_magenta + n_yellow} (GREEN left/up-front={n_green}, MAGENTA right/down-front={n_magenta}, YELLOW step-silent={n_yellow})"
    cv2.putText(out_bgr, hdr, (10, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.48, (235, 235, 235), 1, cv2.LINE_AA)
    cv2.putText(
        out_bgr,
        "Line = Step 1 sudden depth step (picture-native, 1 frame, no motion); bright halo sits 2 px inside FRONT side",
        (10, 36),
        cv2.FONT_HERSHEY_SIMPLEX,
        0.42,
        (180, 210, 230),
        1,
        cv2.LINE_AA,
    )
    if out_path is not None:
        import os

        os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
        cv2.imwrite(out_path, out_bgr)
    return out_bgr[:, :, ::-1]
