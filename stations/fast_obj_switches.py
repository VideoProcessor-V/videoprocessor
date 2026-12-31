"""fast_obj_switches.py: Entry #22 switches ported from fast_objects methods + shutter/blur candidate.

Implements pure-PyTorch, device- and resolution-agnostic methods (no small-blob caps, no clip names,
no place IDs, no hardcoded frame sizes):
  - Item 8 (`cam_residual`): 3-frame camera-compensated same-polarity symmetric residual
    with 3-frame null-hypothesis gradient floor, bilinear curvature bound, explicit near-fence
    parallax depth-step allowance, hidden-mask respect, and bounded Station 3 soft votes.
  - Item 9 (`face_whole`): `kFaceMask` (16-px cell product id 37) file/tensor reader and
    confidence-weighted Station 3 continuity/threshold hint with covering-override and
    plain/camera-consistent wall negative-control safety (never a hard ban).
  - Item 10 (`thing_ids`): persistent cross-frame thing IDs using carried centroid/mask overlap,
    motion, and size with exact Kuhn-Munkres Hungarian optimal bipartite assignment (no 32-blob cap),
    split/join uncertainty marking, bounded `"expected, not seen"` occlusion hold (zero render weight),
    hard reset at scene cuts, and `id_retention_10f` metric.
  - Candidate for Item 7 (`rim_ramp`): `estimate_shutter_and_blur_length` porting the exact
    boxcar PSF second-moment deconvolution (`sqrt(12 * var)`) and online median shutter duty
    estimator along local image motion for direct comparison against `rim_ramp`.
"""
from __future__ import annotations

from dataclasses import dataclass, field
import math
import os
import struct
from typing import Any, Dict, List, Optional, Sequence, Tuple, Union

import numpy as np
import torch
import torch.nn.functional as Fn

try:
    import cv2 as _cv2
except ImportError:
    _cv2 = None

import ops


# ==============================================================================
# Derived Physics, Statistical & Product Contract Constants (Rule 1)
# ==============================================================================
# Normal MAD-to-sigma conversion 1 / Phi^-1(0.75) (FastObjectTypes.h kMadToSigma).
K_MAD_TO_SIGMA: float = 1.4826022185056020
# Uniform quantization variance law sigma_q = delta / sqrt(12) (FastObjectTypes.h kInvSqrt12).
K_INV_SQRT12: float = 1.0 / math.sqrt(12.0)
# VP-V universal 3-sigma confirmation floor (FastObjectTypes.h kGrowSigma).
K_GROW_SIGMA: float = 3.0
# dj-base Station 3 photometric mismatch onset (station3_things_order.py e > 1.5).
K_MISMATCH_FLOOR_SC: float = 1.5
# Nyquist half-source-pixel camera registration floor in half-res pixels (0.5 src px / 2 = 0.25 half-px).
K_DEFAULT_CAM_SIGMA_HALF_PX: float = 0.25
# Elementary 1/3 maximum vote share so cam_residual can never be the sole judge (< 1/2 majority).
K_MAX_CAM_RESIDUAL_VOTE_WEIGHT: float = 1.0 / 3.0
# Elementary 1/2 probability midpoint P(face) >= P(non-face) (FaceMask.h DecodeParams::scoreThreshold = 0.5f).
K_FACE_SCORE_MIDPOINT: float = 0.5
# Canonical YuNet high-confidence anchor cited directly in FaceMask.h:187 (OpenCV FaceDetectorYN 0.9f cutoff).
K_FACE_HIGH_CONFIDENCE: float = 0.9
# Elementary 1/4 minimum confidence floor (FastObjectTypes.h kDefaultMinConfidence).
K_MIN_CONFIDENCE_FLOOR: float = 0.25
# Shared product kFaceMask (id 37, FaceMask.h) binary layout constants.
FACE_MASK_MAGIC: int = 0x45434146  # 'FACE'
FACE_MASK_VERSION: int = 1
FACE_MASK_CELL_PX: int = 16
FACE_MASK_SOFT_PX: int = 4
FACE_MASK_MAX_FACES: int = 32
FACE_MASK_HEADER_BYTES: int = 16
FACE_MASK_BOX_BYTES: int = 20
FACE_MASK_FIXED_BYTES: int = FACE_MASK_HEADER_BYTES + FACE_MASK_MAX_FACES * FACE_MASK_BOX_BYTES  # 656
FACE_MASK_FLAG_DETECTOR_RAN: int = 1 << 0
FACE_MASK_FLAG_SOFT_MASK: int = 1 << 1
FACE_MASK_FLAG_TRUNCATED: int = 1 << 2
# Default occlusion coasting hold cap matching FastObjectTypes.h P8-occlusion 4-frame ceiling.
K_DEFAULT_OCCLUSION_HOLD_FRAMES: int = 4
# Exact 2x2 Nyquist sampling minimum in half-res samples (FastObjectTypes.h kMinBlobAreaHalfPx).
K_MIN_COMPONENT_AREA_HALF_PX: int = 4
# Exact boxcar PSF variance factor (Var(Uniform[-L/2, L/2]) = L^2 / 12).
K_BOXCAR_VAR_FACTOR: float = 12.0
# Sinusoidal texture at quarter-cycle shift produces same-polarity residual on ~1/2 of pixels -> 2x piece gain.
K_PIECE_TEXTURE_EXTREMA_GAIN: float = 2.0
# Elementary 1/4 overlap share for split/join detection and 1-ring cleavage boundary slack (1/4 + 1/10).
K_SPLIT_OVERLAP_MIN: float = 0.25
K_SPLIT_DILATED_OVERLAP_MIN: float = 0.35
# Join vs occlusion discrimination: 1/2 majority exclusively outside winner, or (1/4 track & 3/20 component).
K_JOIN_EXCL_TRK_STRONG: float = 0.5
K_JOIN_EXCL_TRK_MIN: float = 0.25
K_JOIN_EXCL_COMP_MIN: float = 0.15
# Elementary 2^2 = 4x 2D area ratio matching FastObjectTrajectory's 2x linear radius ratio, and 1/5 IoU floor.
K_HUNGARIAN_AREA_RATIO_MAX: float = 4.0
K_HUNGARIAN_IOU_FLOOR: float = 0.2
# Elementary 1/4 projection floor |u . n| >= 1/4 rejecting nearly-tangent moving edges.
K_EDGE_TANGENT_COS_MIN: float = 0.25
# Elementary 1/8 orthogonality ceiling |u . n| <= 1/8 for motion-parallel edges (<= (1/8)^2 = 1/64 motion blur leak).
K_EDGE_ORTHO_COS_MAX: float = 0.5 * K_EDGE_TANGENT_COS_MIN
# 2-sigma per-step noise floor on 1D shutter transects (never inverted below noise floor) & 5% wing trim.
K_RAMP_NOISE_SIGMA: float = 2.0
K_RAMP_RELATIVE_TRIM: float = 0.05
# Finite upper bound on SNR score when sc == 0 on noise-free synthetic frames.
K_SCORE_MAX_CLAMP: float = 1e6
# Numerical singularity guard strictly for division by zero.
K_EPS: float = 1e-9


def _derive_3frame_gaussian_thing_vote_null_moments_sq(t_lo: float, t_hi: float) -> Tuple[float, float, float]:
    """Exact analytical (mean, std, skewness) of V^2 under 3-frame i.i.d. N(0, sigma^2) grain with sc = sigma.

    For dm = X - Y, dp = X - Z with X, Y, Z ~ i.i.d. N(0, 1), the same-polarity residual magnitude
    R = 1(dm*dp > 0) * min(|dm|, |dp|) satisfies P(R > t) = 2 * integral phi(x) * Phi(x - t)^2 dx.
    By the layer-cake identity on V = clamp((R - t_lo) / (t_hi - t_lo), 0, 1), for any k > 0:
      E[V^k] = integral_0^1 k * u^(k-1) * P(V > u) du
             = (k / span^k) * integral_{t_lo}^{t_hi} (t - t_lo)^(k-1) * P(R > t) dt.
    Evaluating k in {2, 4, 6} yields exact first three moments of Z = V^2 under H0 (for [1.5, 3.0]:
    mu ~ 0.02181, sd ~ 0.11034, skewness gamma_1 ~ 6.704). Using L2 vote energy V^2 suppresses weak
    noise-tail votes quadratically while preserving sparse high-confidence texture-extrema mover votes.
    """
    inv_sqrt2 = 1.0 / math.sqrt(2.0)
    inv_sqrt2pi = 1.0 / math.sqrt(2.0 * math.pi)
    span = t_hi - t_lo
    n_t = 64
    n_x = 320
    x_min, x_max = -7.0, 9.0
    dx = (x_max - x_min) / float(n_x)
    dt = span / float(n_t)
    du = dt / span
    m2 = 0.0
    m4 = 0.0
    m6 = 0.0
    for it in range(n_t):
        t_val = t_lo + (it + 0.5) * dt
        p_gt = 0.0
        for ix in range(n_x):
            x_val = x_min + (ix + 0.5) * dx
            phi_x = inv_sqrt2pi * math.exp(-0.5 * x_val * x_val)
            cdf = 0.5 * (1.0 + math.erf((x_val - t_val) * inv_sqrt2))
            p_gt += phi_x * cdf * cdf
        p_r_gt_t = 2.0 * p_gt * dx
        u = (t_val - t_lo) / span
        u2 = u * u
        m2 += 2.0 * u * p_r_gt_t * du
        m4 += 4.0 * u2 * u * p_r_gt_t * du
        m6 += 6.0 * u2 * u2 * u * p_r_gt_t * du
    var_sq = max(0.0, m4 - m2 * m2)
    sd_sq = math.sqrt(var_sq)
    c3_sq = m6 - 3.0 * m2 * m4 + 2.0 * (m2 ** 3)
    skew_sq = (c3_sq / (sd_sq ** 3)) if sd_sq > 0.0 else 0.0
    return m2, sd_sq, skew_sq


# Derived 3-frame i.i.d. Gaussian grain null moments of cam_residual.thing_vote^2 (zero magic thresholds).
(
    K_CAM_RES_GRAIN_NULL_MEAN_SQ,
    K_CAM_RES_GRAIN_NULL_STD_SQ,
    K_CAM_RES_GRAIN_NULL_SKEW_SQ,
) = _derive_3frame_gaussian_thing_vote_null_moments_sq(K_MISMATCH_FLOOR_SC, K_GROW_SIGMA)


# ==============================================================================
# Entry #23 Switch Metadata (Honest card_form, card_ms_est, card_ms_basis)
# ==============================================================================
@dataclass(frozen=True)
class SwitchCardMeta:
    """Hardware-form and honest cost declaration aligned with settings.py VALID_CARD_FORMS."""

    name: str
    station: int
    card_form: str
    card_ms_est: float
    card_ms_basis: str
    marked_only: bool = False


SWITCH_METADATA: Dict[str, SwitchCardMeta] = {
    "cam_residual": SwitchCardMeta(
        name="cam_residual",
        station=3,
        card_form="half size",
        card_ms_est=0.55,
        card_ms_basis=(
            "Half-res 3-frame camera-warped bilinear sampling (prev/next onto cur), same-polarity "
            "symmetric residual, 3-frame min-gradient & bilinear curvature floor, plus bounded "
            "epipolar depth-step parallax guard and soft vote reduction (~20 MB traffic on 4K "
            "RTX 3050 Ti at 192 GB/s, ~0.55 ms; consistent with FastObjectGpu Stage A cost)."
        ),
    ),
    "face_whole": SwitchCardMeta(
        name="face_whole",
        station=3,
        card_form="cells",
        card_ms_est=0.15,
        card_ms_basis=(
            "Reads shared kFaceMask 16-px cell confidence grid (product id 37 already resident "
            "in system RAM) and applies confidence-weighted, wall-guarded, occlusion-overridden "
            "threshold/cut hints on the cell grid (< 1 MB traffic, ~0.15 ms on 4K RTX 3050 Ti; "
            "excludes upstream detector cost amortized in shared kFaceMask)."
        ),
    ),
    "thing_ids": SwitchCardMeta(
        name="thing_ids",
        station=3,
        card_form="cells",
        card_ms_est=0.35,
        card_ms_basis=(
            "Cell-grid connected-component descriptor reduction (carried centroid, overlap, mean "
            "motion, area) + compact exact Kuhn-Munkres Hungarian bipartite matching on active "
            "components (typically <= 64 objects; O(N^3) < 0.05 ms) + split/join/occlusion-hold "
            "bookkeeping (~0.35 ms total on 4K RTX 3050 Ti; marked & measured only)."
        ),
        marked_only=True,
    ),
}

SHUTTER_BLUR_CANDIDATE_META = SwitchCardMeta(
    name="rim_ramp_shutter_candidate",
    station=6,
    card_form="outline tiles",
    card_ms_est=0.25,
    card_ms_basis=(
        "Sparse 1D directional transect sampling along local motion across strong moving rim "
        "edges + exact boxcar PSF second-moment width sqrt(12*Var) and median shutter duty "
        "(active outline tiles only, ~5-10% of frame, ~0.25 ms on 4K RTX 3050 Ti)."
    ),
)


# ==============================================================================
# Shared Internal Helpers (Pure PyTorch, Device- and Resolution-Agnostic)
# ==============================================================================
def _finite_float(val: float, default: float) -> float:
    """Return float(val) if finite, else float(default) (guards Python max(nan, x) -> nan)."""
    v = float(val)
    return v if math.isfinite(v) else float(default)


def _sanitize_unit_interval(t: torch.Tensor) -> Tuple[torch.Tensor, int]:
    """Clamp finite values to [0, 1] and map ALL non-finite values (NaN/+Inf/-Inf) to 0.0 (safe abstain).

    Returns `(sanitized_float32_tensor, nonfinite_count)` so callers surface Rule 4 diagnostics.
    """
    tf = t.float()
    fin = torch.isfinite(tf)
    nf_count = int((~fin).sum().item())
    if nf_count == 0:
        return tf.clamp(0.0, 1.0), 0
    return torch.where(fin, tf.clamp(0.0, 1.0), torch.zeros_like(tf)), nf_count


def _to_safe_bool_mask(
    t: torch.Tensor, device: torch.device, target_h: int, target_w: int
) -> Tuple[torch.Tensor, int]:
    """Convert a 2D mask to bool at `(target_h, target_w)`, treating floating-point NaN/Inf as False."""
    td = t.to(device)
    if td.is_floating_point():
        fin = torch.isfinite(td)
        nf_count = int((~fin).sum().item())
        b = fin & (td != 0.0)
    else:
        nf_count = 0
        b = td.bool()
    return _match_2d_resolution(b, target_h, target_w, mode="nearest"), nf_count


def _to_safe_label_map(
    t: torch.Tensor, device: torch.device, target_h: int, target_w: int
) -> Tuple[torch.Tensor, int]:
    """Convert a 2D integer/float label map to int64 at `(target_h, target_w)`, mapping NaN/Inf to 0."""
    td = t.to(device)
    if td.is_floating_point():
        fin = torch.isfinite(td)
        nf_count = int((~fin).sum().item())
        clean = torch.where(fin, td.float(), torch.zeros_like(td.float()))
        return _match_2d_resolution(clean, target_h, target_w, mode="nearest").long(), nf_count
    if td.ndim == 2 and td.shape[0] == target_h and td.shape[1] == target_w:
        return td.long(), 0
    return _match_2d_resolution(td.float(), target_h, target_w, mode="nearest").long(), 0


def _as_chw(img: torch.Tensor) -> torch.Tensor:
    """Normalize (H, W) or (C, H, W) tensor to float32 (C, H, W)."""
    if img.ndim == 2:
        return img.float().unsqueeze(0)
    if img.ndim == 3:
        return img.float()
    raise ValueError(f"Expected 2D (H, W) or 3D (C, H, W) tensor, got shape {tuple(img.shape)}")


def _channel_weights(channels: int, device: torch.device) -> torch.Tensor:
    """Channel weights matching dj-base ops.Grid.WT = (1.0, 0.7, 0.7) for YUV or 1.0 for Y."""
    if channels == 3:
        return torch.tensor([1.0, 0.7, 0.7], dtype=torch.float32, device=device)[:, None, None]
    return torch.ones((channels, 1, 1), dtype=torch.float32, device=device)


def _match_flow_resolution(flow: torch.Tensor, target_h: int, target_w: int) -> torch.Tensor:
    """Ensure a (2, h, w) half-px displacement field matches (2, target_h, target_w)."""
    if flow.ndim != 3 or flow.shape[0] != 2:
        raise ValueError(f"Expected flow shape (2, H, W), got {tuple(flow.shape)}")
    f = flow.float()
    if f.shape[1] == target_h and f.shape[2] == target_w:
        return f
    return Fn.interpolate(f.unsqueeze(0), size=(target_h, target_w), mode="bilinear", align_corners=False)[0]


def _match_2d_resolution(
    t: torch.Tensor, target_h: int, target_w: int, *, mode: str = "nearest"
) -> torch.Tensor:
    """Resize a 2D (h, w) tensor to (target_h, target_w) preserving bool when requested."""
    if t.ndim != 2:
        raise ValueError(f"Expected 2D tensor, got shape {tuple(t.shape)}")
    if t.shape[0] == target_h and t.shape[1] == target_w:
        return t
    is_bool = t.dtype == torch.bool
    kw: Dict[str, Any] = {"mode": mode}
    if mode in ("bilinear", "bicubic"):
        kw["align_corners"] = False
    out = Fn.interpolate(t.float()[None, None], size=(target_h, target_w), **kw)[0, 0]
    return (out > 0.5) if is_bool else out


def _centered_grad_mag(img_chw: torch.Tensor) -> torch.Tensor:
    """4-tap centered gradient magnitude per channel (FastObjectResidualRef::ContGradInt)."""
    gx = 0.5 * (ops.shift(img_chw, 0, 1) - ops.shift(img_chw, 0, -1))
    gy = 0.5 * (ops.shift(img_chw, 1, 0) - ops.shift(img_chw, -1, 0))
    return torch.sqrt(gx * gx + gy * gy + 1e-18)


def _bilinear_curvature_bound(img_chw: torch.Tensor, x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
    """Exact 2nd-order Taylor truncation bound for bilinear sampling (FastObjectResidualRef.cpp).

    |I_bilin(x0+fx, y0+fy) - I(x, y)| <= 0.5 * min(fx, 1-fx) * |I_xx| + 0.5 * min(fy, 1-fy) * |I_yy|.
    Identically zero at integer-pixel alignments (x - 0.5 integer). Sanitizes non-finite inputs safely.
    """
    H, W = img_chw.shape[-2:]
    img_clean = torch.nan_to_num(img_chw, nan=0.0, posinf=0.0, neginf=0.0)
    x_safe = torch.where(torch.isfinite(x), x, torch.full_like(x, 0.5))
    y_safe = torch.where(torch.isfinite(y), y, torch.full_like(y, 0.5))
    sx = (x_safe - 0.5).clamp(0.0, float(W - 1))
    sy = (y_safe - 0.5).clamp(0.0, float(H - 1))
    x0 = sx.floor().long()
    y0 = sy.floor().long()
    fx = sx - x0.float()
    fy = sy - y0.float()
    wx = 0.5 * torch.minimum(fx, 1.0 - fx)
    wy = 0.5 * torch.minimum(fy, 1.0 - fy)

    d2x_map = (ops.shift(img_clean, 0, -1) - 2.0 * img_clean + ops.shift(img_clean, 0, 1)).abs()
    d2y_map = (ops.shift(img_clean, -1, 0) - 2.0 * img_clean + ops.shift(img_clean, 1, 0)).abs()

    x1 = (x0 + 1).clamp(max=W - 1)
    y1 = (y0 + 1).clamp(max=H - 1)

    max_d2x = torch.maximum(
        torch.maximum(d2x_map[:, y0, x0], d2x_map[:, y0, x1]),
        torch.maximum(d2x_map[:, y1, x0], d2x_map[:, y1, x1]),
    )
    max_d2y = torch.maximum(
        torch.maximum(d2y_map[:, y0, x0], d2y_map[:, y0, x1]),
        torch.maximum(d2y_map[:, y1, x0], d2y_map[:, y1, x1]),
    )
    return wx[None] * max_d2x + wy[None] * max_d2y


def _same_polarity_residual(dm: torch.Tensor, dp: torch.Tensor) -> torch.Tensor:
    """Exact 3-frame same-polarity symmetric residual (FastObjectResidualRef::SamePolarityResidual).

    Returns sign(dm) * min(|dm|, |dp|) when dm * dp > 0, else identically 0.
    Eliminates single-frame noise, single-sided occlusions, and opposite-sign flicker.
    """
    same = (dm * dp) > 0.0
    mag = torch.minimum(dm.abs(), dp.abs())
    return torch.where(same, torch.where(dm > 0.0, mag, -mag), torch.zeros_like(dm))


# ==============================================================================
# Item 8 — cam_residual
# ==============================================================================
@dataclass
class CamResidualOutput:
    """Output of Item 8 (`cam_residual`) — soft Station 3 vote, never the sole judge."""

    thing_vote: torch.Tensor              # (H, W) float32 in [0, 1]: independent-mover evidence
    scene_vote: torch.Tensor              # (H, W) float32 in [0, 1]: static-scene evidence (0 when hidden)
    residual_score: torch.Tensor          # (H, W) float32 >= 0: post-guard SNR score
    raw_residual_score: torch.Tensor      # (H, W) float32 >= 0: pre-depth-guard SNR score (diagnostic)
    signed_luma_residual: torch.Tensor    # (H, W) float32: signed same-polarity luma residual
    near_fence_depth_guard: torch.Tensor  # (H, W) bool: residual explained by near parallax within depth_step_px
    valid_mask: torch.Tensor              # (H, W) bool: in-bounds in both camera-warped neighbours
    hidden_mask: torch.Tensor             # (H, W) bool: caller-provided occluded/hidden mask respected
    max_vote_weight: float                # Bounded Station 3 vote ceiling (< 0.5, never sole judge)
    piece_votes: Dict[int, Dict[str, float]] = field(default_factory=dict)
    card_form: str = SWITCH_METADATA["cam_residual"].card_form
    card_ms_est: float = SWITCH_METADATA["cam_residual"].card_ms_est
    card_ms_basis: str = SWITCH_METADATA["cam_residual"].card_ms_basis
    diagnostics: Dict[str, Any] = field(default_factory=dict)


def run_cam_residual(
    I_prev: torch.Tensor,
    I_cur: torch.Tensor,
    I_next: torch.Tensor,
    cam_to_prev: torch.Tensor,
    cam_to_next: torch.Tensor,
    sc: float,
    *,
    hidden_mask: Optional[torch.Tensor] = None,
    depth_step_px: Union[float, torch.Tensor] = 0.0,
    piece_labels: Optional[torch.Tensor] = None,
    cam_sigma_px: float = K_DEFAULT_CAM_SIGMA_HALF_PX,
    max_vote_weight: float = K_MAX_CAM_RESIDUAL_VOTE_WEIGHT,
) -> CamResidualOutput:
    """Item 8 (`cam_residual`): 3-frame camera-compensated same-polarity residual vote for Station 3.

    Parameters
    ----------
    I_prev, I_cur, I_next : Tensor
        Three consecutive film frames (I_{k-1}, I_k, I_{k+1}), shape (C, H, W) or (H, W).
    cam_to_prev : Tensor
        Camera displacement field k -> k-1 in frame-pixel units (e.g. half-px), shape (2, H, W) or (2, HC, WC).
    cam_to_next : Tensor
        Camera displacement field k -> k+1 in frame-pixel units (e.g. half-px), shape (2, H, W) or (2, HC, WC).
    sc : float
        Noise scale (same units as weighted channel differences, e.g. FrameCutState.sc).
    hidden_mask : Optional[Tensor]
        (H, W) bool mask of hidden/covered pixels (`un`). Hidden pixels NEVER vote `scene`.
    depth_step_px : float or Tensor
        Allowed near-parallax depth step along camera motion direction (in pixel units matching
        cam_to_prev/cam_to_next). Static near fences whose residual vanishes at a consistent
        forward+backward parallax shift s in (0, depth_step_px] are flagged in
        `near_fence_depth_guard` and do not vote as independent movers.
    piece_labels : Optional[Tensor]
        Optional (H, W) integer piece-ID map (> 0) for per-piece vote summaries.
    cam_sigma_px : float
        Camera warp registration uncertainty std (default 0.25 half-px = 0.5 source px).
    max_vote_weight : float
        Upper bound on Station 3 vote authority (strictly clamped to (0, 0.5) so cam_residual
        can never be the sole judge).
    """
    Ip = _as_chw(I_prev)
    Ic = _as_chw(I_cur).to(device=Ip.device)
    In = _as_chw(I_next).to(device=Ip.device)
    if Ip.shape != Ic.shape or In.shape != Ic.shape:
        raise ValueError(f"Frame shapes must match: prev={tuple(Ip.shape)}, cur={tuple(Ic.shape)}, next={tuple(In.shape)}")
    C, H, W = Ic.shape
    if H <= 0 or W <= 0:
        raise ValueError(f"Expected non-empty spatial dimensions, got {(H, W)}")
    dev = Ic.device
    sc_eff = max(_finite_float(sc, K_EPS), K_EPS)
    cam_sig = max(_finite_float(cam_sigma_px, K_DEFAULT_CAM_SIGMA_HALF_PX), 0.0)
    bounded_weight = min(max(_finite_float(max_vote_weight, K_MAX_CAM_RESIDUAL_VOTE_WEIGHT), K_EPS), 0.5 - 1e-3)

    wb = _match_flow_resolution(cam_to_prev.to(dev), H, W)
    wa = _match_flow_resolution(cam_to_next.to(dev), H, W)
    grid = ops.get_grid(H, W, dev)
    wt = _channel_weights(C, dev)

    if hidden_mask is None:
        hid = torch.zeros((H, W), dtype=torch.bool, device=dev)
        nf_hid = 0
    else:
        hid, nf_hid = _to_safe_bool_mask(hidden_mask, dev, H, W)

    # 1. Warp I_{k-1} and I_{k+1} onto frame k using background camera warps (NaN/Inf-safe).
    fin_p = torch.isfinite(Ip).all(dim=0)
    fin_c = torch.isfinite(Ic).all(dim=0)
    fin_n = torch.isfinite(In).all(dim=0)
    Ip_safe = torch.where(fin_p[None], Ip, torch.zeros_like(Ip))
    Ic_safe = torch.where(fin_c[None], Ic, torch.zeros_like(Ic))
    In_safe = torch.where(fin_n[None], In, torch.zeros_like(In))

    wb_fin = torch.isfinite(wb).all(dim=0)
    wa_fin = torch.isfinite(wa).all(dim=0)
    wb_safe = torch.where(wb_fin[None], wb, torch.zeros_like(wb))
    wa_safe = torch.where(wa_fin[None], wa, torch.zeros_like(wa))
    nf_inputs = (
        int((~fin_p).sum().item())
        + int((~fin_c).sum().item())
        + int((~fin_n).sum().item())
        + int((~wb_fin).sum().item())
        + int((~wa_fin).sum().item())
        + nf_hid
        + int(not math.isfinite(float(sc)))
        + int(not math.isfinite(float(cam_sigma_px)))
        + int(not math.isfinite(float(max_vote_weight)))
    )

    xp = grid.X + wb_safe[0]
    yp = grid.Y + wb_safe[1]
    xn = grid.X + wa_safe[0]
    yn = grid.Y + wa_safe[1]

    coords_finite = wb_fin & wa_fin & torch.isfinite(xp) & torch.isfinite(yp) & torch.isfinite(xn) & torch.isfinite(yn)
    xp_safe = torch.where(coords_finite, xp, torch.full_like(xp, 0.5))
    yp_safe = torch.where(coords_finite, yp, torch.full_like(yp, 0.5))
    xn_safe = torch.where(coords_finite, xn, torch.full_like(xn, 0.5))
    yn_safe = torch.where(coords_finite, yn, torch.full_like(yn, 0.5))

    valid_prev = (xp_safe > 0.0) & (xp_safe < float(W)) & (yp_safe > 0.0) & (yp_safe < float(H))
    valid_next = (xn_safe > 0.0) & (xn_safe < float(W)) & (yn_safe > 0.0) & (yn_safe < float(H))

    # Propagate input pixel finiteness across the 2x2 bilinear sampling stencil.
    fin_p_w = ops.bil(fin_p.float()[None], xp_safe, yp_safe)[0] > 0.9999
    fin_n_w = ops.bil(fin_n.float()[None], xn_safe, yn_safe)[0] > 0.9999
    valid = coords_finite & valid_prev & valid_next & fin_c & fin_p_w & fin_n_w

    Ip_w = ops.bil(Ip_safe, xp_safe, yp_safe)
    In_w = ops.bil(In_safe, xn_safe, yn_safe)

    dm = Ic_safe - Ip_w
    dp = Ic_safe - In_w
    r_signed = _same_polarity_residual(dm, dp)
    r_signed = torch.where(valid[None], r_signed, torch.zeros_like(r_signed))

    # 2. Physics-derived 3-frame null-hypothesis local floor (FastObjectResidualRef.cpp:1316-1565):
    #    sigma_tot^2 = sc^2 + (cam_sigma * g_min)^2 + bilin_err^2.
    g_cur = _centered_grad_mag(Ic_safe)
    g_prev = ops.bil(_centered_grad_mag(Ip_safe), xp_safe, yp_safe)
    g_next = ops.bil(_centered_grad_mag(In_safe), xn_safe, yn_safe)
    g_min = torch.minimum(g_cur, torch.minimum(g_prev, g_next))

    b_prev = _bilinear_curvature_bound(Ip_safe, xp_safe, yp_safe)
    b_next = _bilinear_curvature_bound(In_safe, xn_safe, yn_safe)
    bilin_err = torch.minimum(b_prev, b_next)

    r_comb = (r_signed.abs() * wt).sum(dim=0)
    grad_comb = (g_min * wt).sum(dim=0)
    bilin_comb = (bilin_err * wt).sum(dim=0)

    floor_comb = torch.sqrt(
        torch.full((H, W), sc_eff * sc_eff, dtype=torch.float32, device=dev)
        + (cam_sig * grad_comb) ** 2
        + bilin_comb ** 2
    ).clamp(min=1e-6)

    score_ok = valid & torch.isfinite(r_comb) & torch.isfinite(floor_comb)
    raw_score = torch.where(
        score_ok,
        (r_comb / floor_comb).clamp(0.0, K_SCORE_MAX_CLAMP),
        torch.zeros((H, W), dtype=torch.float32, device=dev),
    )

    # 3. Near-fence parallax depth-step guard parameterized by proportional inverse-depth excess
    #    alpha = (Z_bg / Z_fence) - 1 > 0:
    #    Under general (including accelerating!) camera translation (wb, wa), a rigid 3D near fence
    #    shifts by (1 + alpha) * wb backward and (1 + alpha) * wa forward simultaneously.
    #    Two-tier fine+coarse grid keeps 0.5-px parallax resolution immune to single-pixel outliers.
    if torch.is_tensor(depth_step_px) and depth_step_px.ndim > 0:
        depth_raw = _match_2d_resolution(depth_step_px.to(dev).float(), H, W, mode="bilinear")
        depth_fin = torch.isfinite(depth_raw)
        nf_inputs += int((~depth_fin).sum().item())
        depth_map = torch.where(depth_fin, depth_raw.clamp(min=0.0), torch.zeros_like(depth_raw))
        max_depth = float(depth_map.max().item()) if depth_map.numel() > 0 else 0.0
    else:
        d_raw = float(depth_step_px)
        if not math.isfinite(d_raw):
            nf_inputs += 1
            max_depth = 0.0
        else:
            max_depth = max(0.0, d_raw)
        depth_map = torch.full((H, W), max_depth, dtype=torch.float32, device=dev)

    near_guard = torch.zeros((H, W), dtype=torch.bool, device=dev)
    cam_mag_a = torch.hypot(wa_safe[0], wa_safe[1])
    cam_mag_b = torch.hypot(wb_safe[0], wb_safe[1])
    cam_mag_max = torch.maximum(cam_mag_a, cam_mag_b)
    cam_moving = (
        score_ok
        & torch.isfinite(cam_mag_max)
        & (cam_mag_a > K_DEFAULT_CAM_SIGMA_HALF_PX)
        & (cam_mag_b > K_DEFAULT_CAM_SIGMA_HALF_PX)
    )
    cand_guard = cam_moving & (raw_score > K_MISMATCH_FLOOR_SC) & (depth_map > 1e-3)

    if max_depth > 1e-3 and bool(cand_guard.any()):
        # Bound parallax search depth by the geometric frame diagonal (no in-frame shift can exceed hypot(H, W)).
        frame_diag = math.hypot(float(H), float(W))
        depth_eff = depth_map.clamp(max=frame_diag)
        alpha_max_map = depth_eff / cam_mag_max.clamp(min=K_EPS)
        alpha_cand = alpha_max_map[cand_guard]
        alpha_hi = float(alpha_cand.max().item())
        q_in = alpha_cand
        if q_in.numel() > (1 << 24):
            stride = (q_in.numel() + (1 << 24) - 1) // (1 << 24)
            q_in = q_in[::stride]
        alpha_p95 = float(torch.quantile(q_in, 0.95).item())
        spd_med = max(float(cam_mag_max[cand_guard].median().item()), 0.5)

        # Tier 1: fine 0.5-px steps up to p95 / 8 px (never coarsened by a single outlier pixel).
        fine_top = min(alpha_hi, max(alpha_p95, 8.0 / spd_med))
        n_fine = max(1, min(16, int(math.ceil(fine_top * spd_med * 2.0))))
        step_fine = fine_top / float(n_fine)
        # (alpha_val, step_alpha, is_tier2)
        alpha_schedule: List[Tuple[float, float, bool]] = [
            (float(k) * step_fine, step_fine, False) for k in range(1, n_fine + 1)
        ]
        # Tier 2: coarse extension for high-depth outliers beyond fine_top (never overshoots alpha_max_map).
        if alpha_hi > fine_top + 1e-6:
            n_coarse = 8
            step_coarse = (alpha_hi - fine_top) / float(n_coarse)
            alpha_schedule.extend(
                (fine_top + float(k) * step_coarse, step_coarse, True) for k in range(1, n_coarse + 1)
            )

        g_cur_w = (g_cur * wt).sum(dim=0)
        avg3 = lambda t: Fn.avg_pool2d(Fn.pad(t[None, None], (1, 1, 1, 1), mode="replicate"), 3, 1)[0, 0]
        for alpha_val, step_alpha, is_tier2 in alpha_schedule:
            if is_tier2:
                within_depth = cand_guard & (alpha_val <= alpha_max_map)
            else:
                within_depth = cand_guard & (alpha_val <= alpha_max_map + 0.5 * step_alpha)
            if not bool(within_depth.any()):
                continue
            xp_s = xp_safe + alpha_val * wb_safe[0]
            yp_s = yp_safe + alpha_val * wb_safe[1]
            xn_s = xn_safe + alpha_val * wa_safe[0]
            yn_s = yn_safe + alpha_val * wa_safe[1]
            # Evaluate geometric/finiteness validity across the full frame (not gated by within_depth)
            # so every 3x3 patch neighbor around a candidate pixel warps at the exact same trial shift!
            geom_in = (
                coords_finite
                & fin_c
                & torch.isfinite(xp_s) & torch.isfinite(yp_s)
                & torch.isfinite(xn_s) & torch.isfinite(yn_s)
                & (xp_s > 0.0) & (xp_s < float(W)) & (yp_s > 0.0) & (yp_s < float(H))
                & (xn_s > 0.0) & (xn_s < float(W)) & (yn_s > 0.0) & (yn_s < float(H))
            )
            xp_ss = torch.where(geom_in, xp_s, torch.full_like(xp_s, 0.5))
            yp_ss = torch.where(geom_in, yp_s, torch.full_like(yp_s, 0.5))
            xn_ss = torch.where(geom_in, xn_s, torch.full_like(xn_s, 0.5))
            yn_ss = torch.where(geom_in, yn_s, torch.full_like(yn_s, 0.5))

            fin_ps = ops.bil(fin_p.float()[None], xp_ss, yp_ss)[0] > 0.9999
            fin_ns = ops.bil(fin_n.float()[None], xn_ss, yn_ss)[0] > 0.9999
            geom_ok = geom_in & fin_ps & fin_ns
            geom_ok_3x3 = avg3(geom_ok.float()) > 0.9999

            err_p = ((Ic_safe - ops.bil(Ip_safe, xp_ss, yp_ss)).abs() * wt).sum(dim=0)
            err_n = ((Ic_safe - ops.bil(In_safe, xn_ss, yn_ss)).abs() * wt).sum(dim=0)
            bilin_s = torch.maximum(
                (_bilinear_curvature_bound(Ip_safe, xp_ss, yp_ss) * wt).sum(dim=0),
                (_bilinear_curvature_bound(In_safe, xn_ss, yn_ss) * wt).sum(dim=0),
            )
            # Cap discrete half-step slack at 1.0 half-px (Nyquist unit step) so coarse Tier-2
            # or slow-camera outliers never over-inflate match_floor on fast independent movers.
            half_step_px = (0.5 * step_alpha * cam_mag_max).clamp(max=1.0)
            step_reg_sig = torch.sqrt(torch.full_like(cam_mag_max, cam_sig * cam_sig) + half_step_px ** 2)
            match_floor = torch.sqrt(
                torch.full((H, W), (K_MISMATCH_FLOOR_SC * sc_eff) ** 2, dtype=torch.float32, device=dev)
                + (step_reg_sig * g_cur_w) ** 2
                + bilin_s ** 2
            )
            # 3x3 patch residual & matching 3x3 patch floor prevent 1x1 scalar collisions with
            # 1-px textured background features (e.g. periodic mortar lines) from swallowing thin movers.
            err_p_3x3 = avg3(torch.where(geom_ok, err_p, torch.zeros_like(err_p)))
            err_n_3x3 = avg3(torch.where(geom_ok, err_n, torch.zeros_like(err_n)))
            match_floor_3x3 = avg3(torch.where(geom_ok, match_floor, torch.zeros_like(match_floor)))
            # BOTH directions must match simultaneously at both center pixel and 3x3 patch at alpha_val.
            explained_both = (
                within_depth
                & geom_ok
                & geom_ok_3x3
                & torch.isfinite(err_p)
                & torch.isfinite(err_n)
                & torch.isfinite(match_floor)
                & torch.isfinite(err_p_3x3)
                & torch.isfinite(err_n_3x3)
                & torch.isfinite(match_floor_3x3)
                & (torch.maximum(err_p, err_n) <= match_floor)
                & (torch.maximum(err_p_3x3, err_n_3x3) <= match_floor_3x3)
            )
            near_guard = near_guard | explained_both

    eff_score = torch.where(score_ok & (~near_guard), raw_score, torch.zeros_like(raw_score))

    # 4. Soft Station 3 votes:
    #    - thing_vote ramps smoothly from K_MISMATCH_FLOOR_SC (1.5) to K_GROW_SIGMA (3.0).
    #    - scene_vote ramps smoothly from 1.0 (zero residual) to 0.0 at K_MISMATCH_FLOOR_SC,
    #      STRICTLY zero on hidden (`un`), invalid/non-finite, or near_fence_depth_guard pixels.
    span = max(K_GROW_SIGMA - K_MISMATCH_FLOOR_SC, K_EPS)
    thing_vote = ((eff_score - K_MISMATCH_FLOOR_SC) / span).clamp(0.0, 1.0)
    thing_vote = torch.where(score_ok & (~near_guard) & (~hid), thing_vote, torch.zeros_like(thing_vote))

    scene_vote = ((K_MISMATCH_FLOOR_SC - eff_score) / K_MISMATCH_FLOOR_SC).clamp(0.0, 1.0)
    scene_vote = torch.where(score_ok & (~near_guard) & (~hid), scene_vote, torch.zeros_like(scene_vote))

    # 5. Optional per-piece summary ("a piece without residual votes scene unless hidden").
    piece_votes: Dict[int, Dict[str, float]] = {}
    if piece_labels is not None:
        plab, nf_plab = _to_safe_label_map(piece_labels, dev, H, W)
        nf_inputs += nf_plab
        unique_ids = [int(pid) for pid in torch.unique(plab).tolist() if int(pid) > 0]
        for pid in unique_ids:
            pmask = plab == pid
            n_tot = int(pmask.sum().item())
            if n_tot <= 0:
                continue
            hid_frac = float(hid[pmask].float().mean().item())
            guard_frac = float(near_guard[pmask].float().mean().item())
            vis = pmask & score_ok & (~hid) & (~near_guard)
            n_vis = int(vis.sum().item())
            if n_vis == 0 or hid_frac >= K_FACE_SCORE_MIDPOINT or guard_frac >= K_FACE_SCORE_MIDPOINT:
                # Mostly hidden or near-fence parallax guarded: abstain from voting scene/mover.
                p_thing = float(thing_vote[vis].mean().item()) if (n_vis > 0 and guard_frac < K_FACE_SCORE_MIDPOINT) else 0.0
                p_scene = 0.0
            else:
                # Textured movers fire on peaks/troughs (~1/2 of pixels); stationary pieces fire ~0%.
                mean_tv = float(thing_vote[vis].mean().item())
                p_thing = min(1.0, K_PIECE_TEXTURE_EXTREMA_GAIN * mean_tv)
                mean_sv = float(scene_vote[vis].mean().item())
                p_scene = max(0.0, (1.0 - hid_frac) * (1.0 - guard_frac) * mean_sv * (1.0 - p_thing))
            piece_votes[pid] = {
                "area_px": float(n_tot),
                "visible_px": float(n_vis),
                "hidden_frac": hid_frac,
                "depth_guarded_frac": guard_frac,
                "thing_vote": p_thing,
                "scene_vote": p_scene,
                "mean_residual_score": float(eff_score[vis].mean().item()) if n_vis > 0 else 0.0,
            }

    diagnostics: Dict[str, Any] = {
        "valid_frac": float(score_ok.float().mean().item()),
        "hidden_frac": float(hid.float().mean().item()),
        "depth_guarded_frac": float(near_guard.float().mean().item()),
        "near_fence_patch_size": 3,
        "max_depth_step_px": max_depth,
        "sc_used": sc_eff,
        "cam_sigma_px": cam_sig,
        "max_vote_weight": bounded_weight,
        "nonfinite_input_count": int(nf_inputs),
        "had_nonfinite_inputs": bool(nf_inputs > 0),
    }

    return CamResidualOutput(
        thing_vote=thing_vote,
        scene_vote=scene_vote,
        residual_score=eff_score,
        raw_residual_score=raw_score,
        signed_luma_residual=torch.where(score_ok, r_signed[0], torch.zeros_like(r_signed[0])),
        near_fence_depth_guard=near_guard,
        valid_mask=score_ok,
        hidden_mask=hid,
        max_vote_weight=bounded_weight,
        piece_votes=piece_votes,
        diagnostics=diagnostics,
    )


def combine_cam_residual_station3_vote(
    base_thing_evidence: torch.Tensor,
    cam_res: CamResidualOutput,
    *,
    vote_weight: Optional[float] = None,
) -> torch.Tensor:
    """Blend `cam_residual` into Station 3 thing evidence with bounded weight (< 0.5, never sole judge).

    `base_thing_evidence` is in [0, 1] (0 = strong scene, 0.5 = borderline, 1 = strong thing).
    The bounded vote weight guarantees that an overwhelming Station 3 verdict (0.0 or 1.0)
    cannot be overturned by `cam_residual` alone, while borderline evidence is nudged cleanly.
    """
    base = torch.nan_to_num(base_thing_evidence.float(), nan=0.5, posinf=1.0, neginf=0.0).clamp(0.0, 1.0)
    H, W = base.shape[-2:]
    tv_raw = _match_2d_resolution(cam_res.thing_vote.to(base.device).float(), H, W, mode="bilinear")
    sv_raw = _match_2d_resolution(cam_res.scene_vote.to(base.device).float(), H, W, mode="bilinear")
    tv, _ = _sanitize_unit_interval(tv_raw)
    sv, _ = _sanitize_unit_interval(sv_raw)
    w_raw = cam_res.max_vote_weight if vote_weight is None else _finite_float(vote_weight, cam_res.max_vote_weight)
    w = min(max(_finite_float(w_raw, K_MAX_CAM_RESIDUAL_VOTE_WEIGHT), 0.0), 0.5 - 1e-3)
    # Net signed directional evidence in [-1, +1]: +1 = thing, -1 = scene, 0 = abstain (hidden/guarded).
    signed_vote = tv - sv
    has_vote = (tv + sv).clamp(0.0, 1.0)
    # Convex blend capped at weight w < 0.5.
    target = 0.5 + 0.5 * signed_vote
    eff_w = w * has_vote
    return ((1.0 - eff_w) * base + eff_w * target).clamp(0.0, 1.0)


# ==============================================================================
# Item 9 — face_whole (`kFaceMask` 16-px product id 37)
# ==============================================================================
@dataclass
class FaceMaskRecord:
    """Decoded `kFaceMask` product (per 16-px cell, matching FaceMask.h)."""

    valid: bool
    detector_ran: bool
    absence_reason: str
    cells_w: int
    cells_h: int
    face_prob: torch.Tensor              # (cells_h, cells_w) float32 in [0, 1]
    confidence: torch.Tensor             # (cells_h, cells_w) float32 in [0, 1]
    boxes: List[Tuple[float, float, float, float, float]] = field(default_factory=list)
    soft_mask: Optional[torch.Tensor] = None  # optional (soft_h, soft_w) float32 in [0, 1]
    truncated: bool = False
    single_plane: bool = False           # True when loaded from single cell plane (score*cover; never squared!)
    nonfinite_sanitized_count: int = 0   # Rule 4 diagnostic count of NaN/Inf values sanitized to 0.0


def pack_kfacemask_bytes(
    src_w: int,
    src_h: int,
    boxes: Sequence[Tuple[float, float, float, float, float]],
    *,
    detector_ran: bool = True,
    include_soft: bool = True,
) -> bytes:
    """Pack a `kFaceMask` binary payload matching FaceMask.h (`Pack`, id 37) byte-for-byte."""
    if src_w < 32 or src_h < 32:
        raise ValueError(f"FaceMask.h requires src geometry >= 32x32, got {src_w}x{src_h}")
    cells_w = (src_w + FACE_MASK_CELL_PX - 1) // FACE_MASK_CELL_PX
    cells_h = (src_h + FACE_MASK_CELL_PX - 1) // FACE_MASK_CELL_PX
    soft_w = (src_w + FACE_MASK_SOFT_PX - 1) // FACE_MASK_SOFT_PX
    soft_h = (src_h + FACE_MASK_SOFT_PX - 1) // FACE_MASK_SOFT_PX

    finite_boxes = [
        b for b in boxes
        if len(b) == 5 and all(math.isfinite(float(v)) for v in b)
    ]
    trunc = len(finite_boxes) > FACE_MASK_MAX_FACES
    kept = list(finite_boxes[:FACE_MASK_MAX_FACES])
    flags = (
        (FACE_MASK_FLAG_DETECTOR_RAN if detector_ran else 0)
        | (FACE_MASK_FLAG_SOFT_MASK if include_soft else 0)
        | (FACE_MASK_FLAG_TRUNCATED if trunc else 0)
    )
    buf = bytearray(FACE_MASK_FIXED_BYTES + cells_w * cells_h + soft_w * soft_h)
    struct.pack_into(
        "<IHBBHHHBB",
        buf,
        0,
        FACE_MASK_MAGIC,
        FACE_MASK_VERSION,
        FACE_MASK_CELL_PX,
        flags,
        cells_w,
        cells_h,
        len(kept),
        FACE_MASK_SOFT_PX,
        0,
    )
    for i, (x0, y0, x1, y1, score) in enumerate(kept):
        struct.pack_into("<5f", buf, FACE_MASK_HEADER_BYTES + i * FACE_MASK_BOX_BYTES, x0, y0, x1, y1, score)

    # Rasterize 16-px cells: max over faces of score * cell coverage (FaceMask.h:RasterCells).
    cells_off = FACE_MASK_FIXED_BYTES
    for x0, y0, x1, y1, score in kept:
        cx0 = max(0, int(math.floor(x0)) // FACE_MASK_CELL_PX)
        cx1 = min(cells_w - 1, (int(math.ceil(x1)) - 1) // FACE_MASK_CELL_PX)
        cy0 = max(0, int(math.floor(y0)) // FACE_MASK_CELL_PX)
        cy1 = min(cells_h - 1, (int(math.ceil(y1)) - 1) // FACE_MASK_CELL_PX)
        for cy in range(cy0, cy1 + 1):
            py0 = float(cy * FACE_MASK_CELL_PX)
            py1 = float(min(src_h, (cy + 1) * FACE_MASK_CELL_PX))
            iy = max(0.0, min(py1, y1) - max(py0, y0))
            for cx in range(cx0, cx1 + 1):
                px0 = float(cx * FACE_MASK_CELL_PX)
                px1 = float(min(src_w, (cx + 1) * FACE_MASK_CELL_PX))
                ix = max(0.0, min(px1, x1) - max(px0, x0))
                cell_area = max((px1 - px0) * (py1 - py0), K_EPS)
                cover = (ix * iy) / cell_area
                val = int(round(min(255.0, max(0.0, float(score) * cover * 255.0))))
                idx = cells_off + cy * cells_w + cx
                if val > buf[idx]:
                    buf[idx] = val

    if include_soft:
        soft_off = cells_off + cells_w * cells_h
        feather = 0.25  # FaceMask.h kSoftFeather = 0.25f
        for x0, y0, x1, y1, score in kept:
            ax = 0.5 * (x1 - x0)
            ay = 0.5 * (y1 - y0)
            if ax <= 0.0 or ay <= 0.0:
                continue
            cx_f = 0.5 * (x0 + x1)
            cy_f = 0.5 * (y0 + y1)
            reach = 1.0 + feather
            tx0 = max(0, int(math.floor((cx_f - ax * reach) / FACE_MASK_SOFT_PX)))
            tx1 = min(soft_w - 1, int(math.ceil((cx_f + ax * reach) / FACE_MASK_SOFT_PX)))
            ty0 = max(0, int(math.floor((cy_f - ay * reach) / FACE_MASK_SOFT_PX)))
            ty1 = min(soft_h - 1, int(math.ceil((cy_f + ay * reach) / FACE_MASK_SOFT_PX)))
            for ty in range(ty0, ty1 + 1):
                py = (float(ty) + 0.5) * FACE_MASK_SOFT_PX
                dy = (py - cy_f) / ay
                for tx in range(tx0, tx1 + 1):
                    px = (float(tx) + 0.5) * FACE_MASK_SOFT_PX
                    dx = (px - cx_f) / ax
                    d = math.hypot(dx, dy)
                    w_soft = 1.0 if d <= 1.0 else max(0.0, 1.0 - (d - 1.0) / feather)
                    val = int(round(min(255.0, max(0.0, float(score) * w_soft * 255.0))))
                    idx = soft_off + ty * soft_w + tx
                    if val > buf[idx]:
                        buf[idx] = val
    return bytes(buf)


def load_kfacemask(
    source: Union[None, str, os.PathLike, bytes, bytearray, torch.Tensor, FaceMaskRecord],
    *,
    device: torch.device = torch.device("cpu"),
    fallback_hw: Tuple[int, int] = (1, 1),
    src_hw: Optional[Tuple[int, int]] = None,
) -> FaceMaskRecord:
    """Load `kFaceMask` (16-px cell product) from binary file, tensor file, raw bytes, or tensor.

    Never fails silently on missing/corrupt/mismatched payloads: returns `valid=False` with an
    explicit `absence_reason`. When `src_hw = (src_h, src_w)` is provided, exact `soft_mask`
    dimensions `ceil(src_h / 4) x ceil(src_w / 4)` are enforced; otherwise the unique valid
    `(sh, sw)` within `[4*(cells-1)+1 .. 4*cells]` matching the remaining payload is inferred.
    """
    fh, fw = max(1, int(fallback_hw[0])), max(1, int(fallback_hw[1]))

    def _absent(reason: str) -> FaceMaskRecord:
        z = torch.zeros((fh, fw), dtype=torch.float32, device=device)
        return FaceMaskRecord(
            valid=False,
            detector_ran=False,
            absence_reason=reason,
            cells_w=fw,
            cells_h=fh,
            face_prob=z,
            confidence=z.clone(),
        )

    if source is None:
        return _absent("no_face_mask_provided")
    if isinstance(source, FaceMaskRecord):
        fp_clean, nf_fp = _sanitize_unit_interval(source.face_prob.to(device))
        cf_clean, nf_cf = _sanitize_unit_interval(source.confidence.to(device))
        if source.soft_mask is None:
            sm_clean: Optional[torch.Tensor] = None
            nf_sm = 0
        else:
            sm_clean, nf_sm = _sanitize_unit_interval(source.soft_mask.to(device))
        return FaceMaskRecord(
            valid=source.valid,
            detector_ran=source.detector_ran,
            absence_reason=source.absence_reason,
            cells_w=source.cells_w,
            cells_h=source.cells_h,
            face_prob=fp_clean,
            confidence=cf_clean,
            boxes=list(source.boxes),
            soft_mask=sm_clean,
            truncated=source.truncated,
            single_plane=source.single_plane,
            nonfinite_sanitized_count=int(source.nonfinite_sanitized_count) + nf_fp + nf_cf + nf_sm,
        )

    if torch.is_tensor(source):
        t = source.to(device)
        if t.ndim == 2:
            val_raw = (t.float() / 255.0) if t.dtype == torch.uint8 else t.float()
            val, nf_cnt = _sanitize_unit_interval(val_raw)
            return FaceMaskRecord(
                valid=True,
                detector_ran=True,
                absence_reason="present",
                cells_w=int(val.shape[1]),
                cells_h=int(val.shape[0]),
                face_prob=val,
                confidence=val.clone(),
                single_plane=True,
                nonfinite_sanitized_count=nf_cnt,
            )
        if t.ndim == 3 and t.shape[0] == 2:
            val_raw = (t.float() / 255.0) if t.dtype == torch.uint8 else t.float()
            val, nf_cnt = _sanitize_unit_interval(val_raw)
            return FaceMaskRecord(
                valid=True,
                detector_ran=True,
                absence_reason="present",
                cells_w=int(val.shape[2]),
                cells_h=int(val.shape[1]),
                face_prob=val[0],
                confidence=val[1],
                single_plane=False,
                nonfinite_sanitized_count=nf_cnt,
            )
        return _absent(f"bad_tensor_shape_{tuple(t.shape)}")

    raw_bytes: Optional[bytes] = None
    if isinstance(source, (bytes, bytearray)):
        raw_bytes = bytes(source)
    elif isinstance(source, (str, os.PathLike)):
        path = os.fspath(source)
        if not os.path.isfile(path):
            return _absent("file_not_found")
        ext = os.path.splitext(path)[1].lower()
        if ext == ".npy":
            try:
                arr = np.load(path, allow_pickle=False)
                return load_kfacemask(torch.from_numpy(np.asarray(arr)), device=device, fallback_hw=fallback_hw)
            except (OSError, ValueError, EOFError, TypeError):
                return _absent("corrupt_npy_file")
        if ext == ".npz":
            try:
                with np.load(path, allow_pickle=False) as z:
                    if "face_prob" in z and "confidence" in z:
                        stacked = np.stack([z["face_prob"], z["confidence"]], axis=0)
                        return load_kfacemask(torch.from_numpy(stacked), device=device, fallback_hw=fallback_hw)
                    if "cells" in z:
                        return load_kfacemask(torch.from_numpy(np.asarray(z["cells"])), device=device, fallback_hw=fallback_hw)
                    return _absent("npz_missing_face_keys")
            except (OSError, ValueError, EOFError, KeyError, TypeError):
                return _absent("corrupt_npz_file")
        with open(path, "rb") as f_in:
            raw_bytes = f_in.read()
    else:
        return _absent(f"unsupported_source_type_{type(source).__name__}")

    if raw_bytes is None or len(raw_bytes) < FACE_MASK_FIXED_BYTES:
        return _absent("truncated_header")
    magic, ver, cell_px, flags, cells_w, cells_h, face_cnt, soft_px, _ = struct.unpack_from(
        "<IHBBHHHBB", raw_bytes, 0
    )
    if magic != FACE_MASK_MAGIC or ver != FACE_MASK_VERSION or cell_px != FACE_MASK_CELL_PX:
        return _absent("invalid_kfacemask_header")
    if face_cnt > FACE_MASK_MAX_FACES or cells_w <= 0 or cells_h <= 0:
        return _absent("invalid_kfacemask_geometry")
    cells_bytes = cells_w * cells_h
    if len(raw_bytes) < FACE_MASK_FIXED_BYTES + cells_bytes:
        return _absent("truncated_cells_payload")

    boxes: List[Tuple[float, float, float, float, float]] = []
    for i in range(face_cnt):
        box = struct.unpack_from("<5f", raw_bytes, FACE_MASK_HEADER_BYTES + i * FACE_MASK_BOX_BYTES)
        if all(math.isfinite(v) for v in box):
            boxes.append(box)

    cells_arr = np.frombuffer(raw_bytes, dtype=np.uint8, count=cells_bytes, offset=FACE_MASK_FIXED_BYTES)
    cells_t = torch.from_numpy(cells_arr.copy()).to(device=device, dtype=torch.float32).reshape(cells_h, cells_w) / 255.0

    soft_t: Optional[torch.Tensor] = None
    record_reason = "present"
    rem = len(raw_bytes) - (FACE_MASK_FIXED_BYTES + cells_bytes)
    has_soft_flag = (flags & FACE_MASK_FLAG_SOFT_MASK) != 0
    # FaceMask.h Grid::PayloadBytes() ALWAYS allocates kFixedBytes + Cells() + SoftCells()
    # (zero-filled when kSoftMask == 0), and View::Valid() enforces bytes == grid.PayloadBytes().
    if int(soft_px) != FACE_MASK_SOFT_PX:
        return _absent("invalid_soft_px")
    ratio = FACE_MASK_CELL_PX // FACE_MASK_SOFT_PX  # 4
    soft_offset = FACE_MASK_FIXED_BYTES + cells_bytes
    if src_hw is not None:
        src_h_v, src_w_v = int(src_hw[0]), int(src_hw[1])
        if src_h_v < 32 or src_w_v < 32:
            return _absent("invalid_src_hw")
        exp_cw = (src_w_v + FACE_MASK_CELL_PX - 1) // FACE_MASK_CELL_PX
        exp_ch = (src_h_v + FACE_MASK_CELL_PX - 1) // FACE_MASK_CELL_PX
        if exp_cw != cells_w or exp_ch != cells_h:
            return _absent("src_hw_cells_mismatch")
        sw_est = (src_w_v + FACE_MASK_SOFT_PX - 1) // FACE_MASK_SOFT_PX
        sh_est = (src_h_v + FACE_MASK_SOFT_PX - 1) // FACE_MASK_SOFT_PX
        if rem != sw_est * sh_est:
            return _absent("truncated_or_mismatched_soft_payload")
        s_arr = np.frombuffer(raw_bytes, dtype=np.uint8, count=rem, offset=soft_offset)
        if has_soft_flag:
            soft_t = torch.from_numpy(s_arr.copy()).to(device=device, dtype=torch.float32).reshape(sh_est, sw_est) / 255.0
        elif bool(np.any(s_arr != 0)):
            return _absent("nonzero_soft_plane_with_ksoftmask_zero")
    else:
        # Validate exact FaceMask.h ceil(src / 4) payload byte count within [4*(cells-1)+1 .. 4*cells].
        sw_lo = max(1, (cells_w - 1) * ratio + 1)
        sw_hi = cells_w * ratio
        sh_lo = max(1, (cells_h - 1) * ratio + 1)
        sh_hi = cells_h * ratio
        matches: List[Tuple[int, int]] = []
        for sw_c in range(sw_lo, sw_hi + 1):
            if rem > 0 and (rem % sw_c) == 0:
                sh_c = rem // sw_c
                if sh_lo <= sh_c <= sh_hi:
                    matches.append((sw_c, sh_c))
        if len(matches) == 0:
            return _absent("truncated_or_mismatched_soft_payload")
        s_arr = np.frombuffer(raw_bytes, dtype=np.uint8, count=rem, offset=soft_offset)
        if has_soft_flag:
            if len(matches) > 1:
                # 16-px cells & boxes are unambiguous and valid; never guess a scrambled soft stride,
                # and surface an explicit diagnostic note (Rule 4: no silent degraded path).
                soft_t = None
                record_reason = "ambiguous_soft_geometry_pass_src_hw"
            else:
                sw_est, sh_est = matches[0]
                soft_t = torch.from_numpy(s_arr.copy()).to(device=device, dtype=torch.float32).reshape(sh_est, sw_est) / 255.0
        elif bool(np.any(s_arr != 0)):
            return _absent("nonzero_soft_plane_with_ksoftmask_zero")

    return FaceMaskRecord(
        valid=True,
        detector_ran=(flags & FACE_MASK_FLAG_DETECTOR_RAN) != 0,
        absence_reason=record_reason,
        cells_w=int(cells_w),
        cells_h=int(cells_h),
        face_prob=cells_t,
        confidence=cells_t.clone(),
        boxes=boxes,
        soft_mask=soft_t,
        truncated=(flags & FACE_MASK_FLAG_TRUNCATED) != 0,
        single_plane=True,
    )


def _sample_face_cells_to_target(
    cell_map: torch.Tensor,
    target_h: int,
    target_w: int,
    *,
    src_hw: Optional[Tuple[int, int]] = None,
    soft_hw: Optional[Tuple[int, int]] = None,
) -> torch.Tensor:
    """Map 16-px FaceMask.h cell grid onto target_hw via exact floor(coord_src / 16) indexing.

    Eliminates the upward/leftward boundary bleed that F.interpolate(..., mode='nearest') introduces
    whenever source height or width is not a multiple of 16 (partial last cell row/column).
    """
    if cell_map.shape[0] == target_h and cell_map.shape[1] == target_w:
        return cell_map
    cells_h, cells_w = int(cell_map.shape[0]), int(cell_map.shape[1])
    eff_src_hw: Optional[Tuple[int, int]] = None
    if src_hw is not None:
        sh_v, sw_v = int(src_hw[0]), int(src_hw[1])
        if (
            sh_v > 0
            and sw_v > 0
            and ((sh_v + FACE_MASK_CELL_PX - 1) // FACE_MASK_CELL_PX) == cells_h
            and ((sw_v + FACE_MASK_CELL_PX - 1) // FACE_MASK_CELL_PX) == cells_w
        ):
            eff_src_hw = (sh_v, sw_v)
    else:
        for scale_k in (2, 1, 4):
            cand_sh = target_h * scale_k
            cand_sw = target_w * scale_k
            if (
                ((cand_sh + FACE_MASK_CELL_PX - 1) // FACE_MASK_CELL_PX) == cells_h
                and ((cand_sw + FACE_MASK_CELL_PX - 1) // FACE_MASK_CELL_PX) == cells_w
            ):
                if soft_hw is not None:
                    if (
                        ((cand_sh + FACE_MASK_SOFT_PX - 1) // FACE_MASK_SOFT_PX) != soft_hw[0]
                        or ((cand_sw + FACE_MASK_SOFT_PX - 1) // FACE_MASK_SOFT_PX) != soft_hw[1]
                    ):
                        continue
                eff_src_hw = (cand_sh, cand_sw)
                break

    if eff_src_hw is None:
        return _match_2d_resolution(cell_map, target_h, target_w, mode="nearest")

    eff_sh, eff_sw = eff_src_hw
    y_src = (torch.arange(target_h, dtype=torch.float64, device=cell_map.device) + 0.5) * (
        float(eff_sh) / float(target_h)
    )
    x_src = (torch.arange(target_w, dtype=torch.float64, device=cell_map.device) + 0.5) * (
        float(eff_sw) / float(target_w)
    )
    cy = torch.floor(y_src / float(FACE_MASK_CELL_PX)).long().clamp(0, cells_h - 1)
    cx = torch.floor(x_src / float(FACE_MASK_CELL_PX)).long().clamp(0, cells_w - 1)
    return cell_map[cy[:, None], cx[None, :]]


def _connected_components_4(mask_2d: torch.Tensor) -> Tuple[torch.Tensor, int]:
    """Fast exact 4-connected component labeling via horizontal run-length union-find (O(runs)).

    Returns `(label_map, num_components)` where `label_map` is `(H, W)` int64 on `mask_2d.device`
    with 0 for background and 1..num_components for each disjoint 4-connected foreground region.
    """
    H, W = int(mask_2d.shape[0]), int(mask_2d.shape[1])
    dev = mask_2d.device
    if H == 0 or W == 0 or not bool(mask_2d.any().item()):
        return torch.zeros((H, W), dtype=torch.int64, device=dev), 0
    if bool(mask_2d.all().item()):
        return torch.ones((H, W), dtype=torch.int64, device=dev), 1

    m_np = mask_2d.detach().cpu().numpy().astype(bool)
    padded = np.zeros((H, W + 2), dtype=np.int8)
    padded[:, 1 : W + 1] = m_np
    diffs = np.diff(padded, axis=1)
    ys_s, xs_s = np.nonzero(diffs == 1)
    _, xs_e = np.nonzero(diffs == -1)
    n_runs = int(len(ys_s))
    if n_runs == 0:
        return torch.zeros((H, W), dtype=torch.int64, device=dev), 0

    parent = list(range(n_runs))

    def _find(x: int) -> int:
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    def _union(a: int, b: int) -> None:
        ra, rb = _find(a), _find(b)
        if ra != rb:
            if ra < rb:
                parent[rb] = ra
            else:
                parent[ra] = rb

    prev_y = -2
    prev_runs: List[Tuple[int, int, int]] = []
    cur_y = int(ys_s[0])
    cur_runs: List[Tuple[int, int, int]] = []

    def _link_rows(p_runs: List[Tuple[int, int, int]], c_runs: List[Tuple[int, int, int]]) -> None:
        i, j = 0, 0
        np_r, nc_r = len(p_runs), len(c_runs)
        while i < np_r and j < nc_r:
            pr, px0, px1 = p_runs[i]
            cr, cx0, cx1 = c_runs[j]
            if cx1 <= px0:
                j += 1
            elif px1 <= cx0:
                i += 1
            else:
                _union(pr, cr)
                if px1 < cx1:
                    i += 1
                else:
                    j += 1

    for r_idx in range(n_runs):
        y_r = int(ys_s[r_idx])
        if y_r != cur_y:
            if cur_y == prev_y + 1:
                _link_rows(prev_runs, cur_runs)
            prev_y = cur_y
            prev_runs = cur_runs
            cur_y = y_r
            cur_runs = []
        cur_runs.append((r_idx, int(xs_s[r_idx]), int(xs_e[r_idx])))
    if cur_y == prev_y + 1:
        _link_rows(prev_runs, cur_runs)

    root_to_id: Dict[int, int] = {}
    lab_np = np.zeros((H, W), dtype=np.int64)
    for r_idx in range(n_runs):
        root = _find(r_idx)
        cid = root_to_id.get(root)
        if cid is None:
            cid = len(root_to_id) + 1
            root_to_id[root] = cid
        lab_np[int(ys_s[r_idx]), int(xs_s[r_idx]) : int(xs_e[r_idx])] = cid
    return torch.from_numpy(lab_np).to(device=dev, dtype=torch.int64), len(root_to_id)


@dataclass
class FaceWholeOutput:
    """Output of Item 9 (`face_whole`) — confidence-weighted Station 3 hint, never a hard ban."""

    effective_weight: torch.Tensor              # (H, W) float32 in [0, 1]: post-guard face hint weight
    scene_drop_threshold_scale: torch.Tensor    # (H, W) float32 in [1, 2]: raises scene-drop barrier on faces
    fg_motion_threshold_scale: torch.Tensor     # (H, W) float32 in [0.5, 1]: lowers motion-alone floor on faces
    cut_suppression: torch.Tensor               # (H, W) float32 in [0, 1]: interior cut damping (0 when covered!)
    wall_guard_suppressed: torch.Tensor         # (H, W) bool: false-positive face cells suppressed on static/plain wall
    covering_override_mask: torch.Tensor        # (H, W) bool: face cells where covering/occlusion overrode continuity
    updated_fg: Optional[torch.Tensor] = None   # (H, W) bool: optional updated foreground mask if inputs provided
    updated_interior_cut: Optional[torch.Tensor] = None  # (H, W) bool: optional damped interior-cut mask
    face_record_valid: bool = False
    absence_reason: str = "present"
    card_form: str = SWITCH_METADATA["face_whole"].card_form
    card_ms_est: float = SWITCH_METADATA["face_whole"].card_ms_est
    card_ms_basis: str = SWITCH_METADATA["face_whole"].card_ms_basis
    diagnostics: Dict[str, Any] = field(default_factory=dict)


def run_face_whole(
    face_mask: Union[None, str, os.PathLike, bytes, bytearray, torch.Tensor, FaceMaskRecord],
    target_hw: Tuple[int, int],
    *,
    motion_diff: Optional[torch.Tensor] = None,
    motion_tol: Optional[Union[float, torch.Tensor]] = None,
    base_fg: Optional[torch.Tensor] = None,
    proposed_interior_cut: Optional[torch.Tensor] = None,
    covering_evidence: Optional[torch.Tensor] = None,
    luma: Optional[torch.Tensor] = None,
    cam_photometric_err: Optional[torch.Tensor] = None,
    cam_residual_thing_vote: Optional[torch.Tensor] = None,
    sc: float = 8.0,
    cam_sigma_px: float = K_DEFAULT_CAM_SIGMA_HALF_PX,
    src_hw: Optional[Tuple[int, int]] = None,
    device: Optional[torch.device] = None,
) -> FaceWholeOutput:
    """Item 9 (`face_whole`): confidence-weighted Station 3 hint with covering-override & wall safety.

    Contract guarantees:
      1. Never a hard ban: raises scene-reclassification threshold smoothly up to 2.0x and damps
         spurious interior cuts smoothly by `cut_suppression` (0.0 wherever covering overrides).
      2. Covering overrides face continuity consistently: wherever `covering_evidence > 0.25`,
         `covering_override_mask` is True, `cut_suppression == 0.0`, and `updated_interior_cut`
         preserves the occluder cut cleanly.
      3. Wrong-mask safety: low-confidence cells (`conf <= 0.25`), plain static walls, AND
         textured static walls with static camera consistency (`cam_residual_thing_vote == 0` or
         low `cam_photometric_err` without `base_fg`, even under noisy sub-threshold matcher flow)
         receive `effective_weight = 0.0` and cause ZERO spurious foreground ghosting.
    """
    H, W = int(target_hw[0]), int(target_hw[1])
    if device is None:
        for cand in (motion_diff, base_fg, proposed_interior_cut, covering_evidence, luma):
            if torch.is_tensor(cand):
                device = cand.device
                break
        if device is None:
            device = face_mask.device if torch.is_tensor(face_mask) else torch.device("cpu")

    rec = load_kfacemask(face_mask, device=device, fallback_hw=(max(1, H // 8), max(1, W // 8)), src_hw=src_hw)
    zeros_f = torch.zeros((H, W), dtype=torch.float32, device=device)
    ones_f = torch.ones((H, W), dtype=torch.float32, device=device)
    zeros_b = torch.zeros((H, W), dtype=torch.bool, device=device)

    nf_face_mask = int(rec.nonfinite_sanitized_count)
    nf_aux = int(not math.isfinite(float(sc))) + int(not math.isfinite(float(cam_sigma_px)))

    if not rec.valid or not rec.detector_ran:
        abs_reason = rec.absence_reason if not rec.valid else "detector_did_not_run"
        if base_fg is None:
            upd_fg_abs: Optional[torch.Tensor] = None
        else:
            upd_fg_abs, nf_fg_abs = _to_safe_bool_mask(base_fg, device, H, W)
            upd_fg_abs = upd_fg_abs.clone()
            nf_aux += nf_fg_abs
        if proposed_interior_cut is None:
            upd_cut_abs: Optional[torch.Tensor] = None
        else:
            upd_cut_abs, nf_cut_abs = _to_safe_bool_mask(proposed_interior_cut, device, H, W)
            upd_cut_abs = upd_cut_abs.clone()
            nf_aux += nf_cut_abs
        return FaceWholeOutput(
            effective_weight=zeros_f,
            scene_drop_threshold_scale=ones_f,
            fg_motion_threshold_scale=ones_f,
            cut_suppression=zeros_f,
            wall_guard_suppressed=zeros_b,
            covering_override_mask=zeros_b,
            updated_fg=upd_fg_abs,
            updated_interior_cut=upd_cut_abs,
            face_record_valid=rec.valid,
            absence_reason=abs_reason,
            diagnostics={
                "abstained": True,
                "reason": abs_reason,
                "nonfinite_face_mask_count": nf_face_mask,
                "nonfinite_aux_input_count": nf_aux,
                "had_nonfinite_face_mask": bool(nf_face_mask > 0),
                "had_nonfinite_inputs": bool((nf_face_mask + nf_aux) > 0),
            },
        )

    # Map 16-px FaceMask.h cell grid onto target resolution via exact floor(coord_src / 16) indexing
    # (eliminates partial-edge upward/leftward bleed on non-multiple-of-16 frames; defense-in-depth NaN guard).
    soft_hw_opt = None if rec.soft_mask is None else (int(rec.soft_mask.shape[0]), int(rec.soft_mask.shape[1]))
    f_prob, nf_fp_up = _sanitize_unit_interval(
        _sample_face_cells_to_target(rec.face_prob, H, W, src_hw=src_hw, soft_hw=soft_hw_opt)
    )
    f_conf, nf_cf_up = _sanitize_unit_interval(
        _sample_face_cells_to_target(rec.confidence, H, W, src_hw=src_hw, soft_hw=soft_hw_opt)
    )
    nf_face_mask += nf_fp_up + nf_cf_up

    # Confidence ramp:
    # - Single-plane kFaceMask cells encode YuNet `score * cover` whose detection floor is
    #   K_FACE_SCORE_MIDPOINT (0.50, FaceMask.h:189) and whose canonical high-confidence anchor is
    #   K_FACE_HIGH_CONFIDENCE (0.90, FaceMask.h:187): remap [0.50, 0.90] linearly to [0.0, 1.0] so
    #   marginal detections just above 0.50 receive only weak proportional hint weight while ~0.90
    #   true faces receive strong protection.
    # - Explicit 2-plane (face_prob, confidence) inputs gate confidence over [0.25, 0.50] and combine
    #   jointly as face_prob * confidence * gate.
    if rec.single_plane:
        s_cell = torch.minimum(f_prob, f_conf)
        raw_weight = (
            (s_cell - K_FACE_SCORE_MIDPOINT) / (K_FACE_HIGH_CONFIDENCE - K_FACE_SCORE_MIDPOINT)
        ).clamp(0.0, 1.0)
    else:
        conf_gate = (
            (f_conf - K_MIN_CONFIDENCE_FLOOR) / (K_FACE_SCORE_MIDPOINT - K_MIN_CONFIDENCE_FLOOR)
        ).clamp(0.0, 1.0)
        raw_weight = (f_prob * f_conf * conf_gate).clamp(0.0, 1.0)
    has_face_mask = raw_weight > 0.0
    # Label each disjoint 4-connected candidate face region once so grain-tolerant camera-consistency
    # tests run resolution-agnostically per face candidate (zero fixed-window corner truncation and zero
    # multiple-comparisons inflation across overlapping sub-windows within a single face detection).
    face_comp_ids, n_face_comps = _connected_components_4(has_face_mask)
    flat_comp_ids = face_comp_ids.reshape(-1)
    n_comp_bins = n_face_comps + 1
    comp_counts_i = torch.bincount(flat_comp_ids, minlength=n_comp_bins)

    # --- Wrong-mask safety guard 1: Plain-wall guard ---
    # A genuine face carries structural contrast (eyes, brows, mouth, outline) well above 2 * sc
    # (ops.py:954 strong = |grad| > 2 * P.s). A plain featureless wall matching the camera has zero
    # face structure and must never be turned into foreground even if a false mask falls on it.
    sc_eff = max(_finite_float(sc, 8.0), K_EPS)
    if cam_photometric_err is None:
        e_cam = None
        e_cam_fin = zeros_b
        comp_e_mean = None
        comp_e_all_fin = None
    else:
        e_cam_in = cam_photometric_err.to(device).float()
        nf_aux += int((~torch.isfinite(e_cam_in)).sum().item())
        e_cam = _match_2d_resolution(e_cam_in, H, W, mode="bilinear")
        e_cam_fin = torch.isfinite(e_cam)
        if n_face_comps > 0:
            e_cam_clean = torch.where(e_cam_fin, e_cam, zeros_f)
            e_fin_counts_i = torch.bincount(flat_comp_ids[e_cam_fin.reshape(-1)], minlength=n_comp_bins)
            e_sums = torch.bincount(flat_comp_ids, weights=e_cam_clean.reshape(-1).double(), minlength=n_comp_bins)
            comp_e_all_fin = (comp_counts_i > 0) & (comp_counts_i == e_fin_counts_i)
            comp_e_all_fin[0] = False
            comp_e_mean = (e_sums / comp_counts_i.clamp(min=1).double()).float()
        else:
            comp_e_all_fin = torch.zeros((n_comp_bins,), dtype=torch.bool, device=device)
            comp_e_mean = torch.zeros((n_comp_bins,), dtype=torch.float32, device=device)
    plain_wall = torch.zeros((H, W), dtype=torch.bool, device=device)
    if luma is not None:
        y_raw = _as_chw(luma.to(device))[:1]
        y_fin_raw = torch.isfinite(y_raw[0])
        nf_aux += int((~y_fin_raw).sum().item())
        y_img = torch.where(y_fin_raw[None], y_raw, torch.zeros_like(y_raw))
        if y_img.shape[-2:] != (H, W):
            y_img = Fn.interpolate(y_img.unsqueeze(0), size=(H, W), mode="bilinear", align_corners=False)[0]
            y_fin = Fn.interpolate(y_fin_raw.float()[None, None], size=(H, W), mode="bilinear", align_corners=False)[0, 0] > 0.9999
        else:
            y_fin = y_fin_raw
        # Require finite pixels across the exact 5x5 + 9x9 contrast stencil so NaN luma never masquerades as a plain wall.
        y_fin_5 = Fn.avg_pool2d(Fn.pad(y_fin.float()[None, None], (2, 2, 2, 2), mode="replicate"), 5, 1) > 0.9999
        y_win_fin = Fn.avg_pool2d(Fn.pad(y_fin_5.float(), (4, 4, 4, 4), mode="replicate"), 9, 1)[0, 0] > 0.9999
        # Local 5x5 peak-to-peak contrast & gradient energy over cell neighborhood.
        pad2 = Fn.pad(y_img.unsqueeze(0), (2, 2, 2, 2), mode="replicate")
        local_range = (Fn.max_pool2d(pad2, 5, 1) + Fn.max_pool2d(-pad2, 5, 1))[0, 0]
        # Smooth over 9x9 window so smooth cheek interiors inside a real face inherit eye/mouth/rim contrast.
        pad4 = Fn.pad(local_range[None, None], (4, 4, 4, 4), mode="replicate")
        region_contrast = Fn.max_pool2d(pad4, 9, 1)[0, 0]
        is_plain = y_win_fin & torch.isfinite(region_contrast) & (region_contrast <= (2.0 * sc_eff))
        if comp_e_mean is not None and comp_e_all_fin is not None:
            comp_e_plain = comp_e_all_fin & (comp_e_mean <= K_MISMATCH_FLOOR_SC * sc_eff)
            plain_wall = is_plain & comp_e_plain[face_comp_ids]
        else:
            plain_wall = is_plain

    # --- Wrong-mask safety guard 2: Grain-tolerant camera-consistent static-wall guard ---
    # Vetoes false face masks on static walls (plain OR textured!) when not supported by an existing
    # foreground body: either motion matches camera within 2*cam_sigma, OR per-face-component
    # camera-consistency evidence (tolerant to 3-frame i.i.d. Gaussian film grain!) confirms staticness.
    if base_fg is None:
        fg_b = None
    else:
        fg_b, nf_fg = _to_safe_bool_mask(base_fg, device, H, W)
        nf_aux += nf_fg
    if motion_diff is None:
        md_t = None
    else:
        md_in = motion_diff.to(device).float()
        nf_aux += int((~torch.isfinite(md_in)).sum().item())
        md_t = _match_2d_resolution(md_in, H, W, mode="bilinear")
    if cam_residual_thing_vote is None:
        cr_tv = None
        cr_upsample_area = 1.0
    else:
        cr_in = cam_residual_thing_vote.to(device).float()
        nf_aux += int((~torch.isfinite(cr_in)).sum().item())
        # Nearest-neighbor upsampling of a coarser cam_residual map replicates each independent sample
        # by (H / h_in) * (W / w_in); deflate N_eff by this factor so the null tail stays exact.
        cr_upsample_area = max(1.0, float(H) / float(max(1, int(cr_in.shape[-2])))) * max(
            1.0, float(W) / float(max(1, int(cr_in.shape[-1])))
        )
        cr_tv = _match_2d_resolution(cr_in, H, W, mode="nearest")
    tol_t: Optional[torch.Tensor] = None
    if motion_tol is not None:
        if torch.is_tensor(motion_tol):
            tol_in = motion_tol.to(device).float()
            nf_aux += int((~torch.isfinite(tol_in)).sum().item())
            tol_t = _match_2d_resolution(tol_in, H, W, mode="bilinear")
        elif math.isfinite(float(motion_tol)):
            tol_t = torch.full((H, W), float(motion_tol), dtype=torch.float32, device=device)
        else:
            nf_aux += 1

    no_fg_body = torch.ones((H, W), dtype=torch.bool, device=device) if fg_b is None else (~ops.mx(fg_b, 2))
    if cr_tv is None:
        cam_res_static = zeros_b
        cr_fin = None
        cr_clean = None
    else:
        # Per-face-component 3-sigma Cornish-Fisher upper confidence bound on mean(thing_vote^2 | H0):
        # For N_eff independent samples of V^2 in [0, 1] under 3-frame i.i.d. N(0, sigma^2) grain with
        # exact null cumulants (mu, sigma, gamma_1), the Cornish-Fisher (1937) 3rd-order upper quantile
        # at z = K_GROW_SIGMA = 3.0 is:
        #   UCB(N_eff) = mu + (z * sigma) / sqrt(N_eff) + ((z^2 - 1) * gamma_1 * sigma) / (6 * N_eff)
        # (clamped strictly below 1.0 so a degenerate 1-pixel V == 1.0 mover is never vetoed).
        # This rigorously absorbs finite-sample realizations of pure 3-frame Gaussian grain (0-sigma
        # population mean E[V^2] fails ~50% of the time!) while keeping genuine sparse/textured movers
        # well above UCB(N_eff); NaN pixels inside a component safely disable veto on that component.
        cr_fin = torch.isfinite(cr_tv)
        cr_clean = torch.where(cr_fin, cr_tv.clamp(0.0, 1.0), zeros_f)
        if n_face_comps > 0:
            cr_fin_counts_i = torch.bincount(flat_comp_ids[cr_fin.reshape(-1)], minlength=n_comp_bins)
            cr_sq_sums = torch.bincount(
                flat_comp_ids,
                weights=(cr_clean * cr_clean).reshape(-1).double(),
                minlength=n_comp_bins,
            )
            comp_cr_all_fin = (comp_counts_i > 0) & (comp_counts_i == cr_fin_counts_i)
            comp_cr_all_fin[0] = False
            comp_cr_mean_sq = cr_sq_sums / comp_counts_i.clamp(min=1).double()
            comp_cr_n_eff = (comp_counts_i.double() / float(cr_upsample_area)).clamp(min=1.0)
            z_cf = float(K_GROW_SIGMA)
            comp_cr_ucb = (
                float(K_CAM_RES_GRAIN_NULL_MEAN_SQ)
                + (z_cf * float(K_CAM_RES_GRAIN_NULL_STD_SQ)) / torch.sqrt(comp_cr_n_eff)
                + ((z_cf * z_cf - 1.0) * float(K_CAM_RES_GRAIN_NULL_SKEW_SQ) * float(K_CAM_RES_GRAIN_NULL_STD_SQ))
                / (6.0 * comp_cr_n_eff)
            ).clamp(max=1.0 - K_EPS)
            comp_cr_static = comp_cr_all_fin & (comp_cr_mean_sq <= comp_cr_ucb)
            cam_res_static = comp_cr_static[face_comp_ids]
        else:
            cam_res_static = zeros_b
    # Under 3-frame i.i.d. Gaussian grain, E[|r_signed|] = (1 / sqrt(pi)) * sc (~0.5642 * sc) with
    # std ~ 0.6810 * sc; component-pooled mean <= 1.0 * sc separates static grainy walls from moving
    # faces at > 5 sigma even on an 8x8 single cell and > 20 sigma on a 32x32 face (no corner leaks).
    if comp_e_mean is None or comp_e_all_fin is None:
        cam_err_static = zeros_b
    else:
        comp_e_static = comp_e_all_fin & (comp_e_mean <= sc_eff)
        cam_err_static = comp_e_static[face_comp_ids]
    direct_cam_static = cam_res_static | cam_err_static

    cam_sig_eff = max(_finite_float(cam_sigma_px, K_DEFAULT_CAM_SIGMA_HALF_PX), 0.0)
    cam_eps = max(2.0 * cam_sig_eff, K_DEFAULT_CAM_SIGMA_HALF_PX)
    if md_t is not None:
        md_fin = torch.isfinite(md_t)
        cam_aligned = md_fin & (md_t <= cam_eps)
        no_cam_res = (
            torch.ones((H, W), dtype=torch.bool, device=device)
            if cr_tv is None
            else (cam_res_static | (cr_fin & (cr_clean < K_MIN_CONFIDENCE_FLOOR)))
        )
        sub_tol = (
            torch.ones((H, W), dtype=torch.bool, device=device)
            if tol_t is None
            else (md_fin & torch.isfinite(tol_t) & (md_t <= tol_t))
        )
        static_wall = no_fg_body & ((cam_aligned & no_cam_res) | (sub_tol & direct_cam_static))
    else:
        static_wall = no_fg_body & direct_cam_static

    wall_suppressed = has_face_mask & (plain_wall | static_wall)
    eff_w = torch.where(wall_suppressed, zeros_f, raw_weight)

    # --- Covering / occlusion override (NOT a hard ban; single consistent rule!) ---
    if covering_evidence is not None:
        cov_in = covering_evidence.to(device).float()
        nf_aux += int((~torch.isfinite(cov_in)).sum().item())
        cov, _ = _sanitize_unit_interval(_match_2d_resolution(cov_in, H, W, mode="bilinear"))
    else:
        cov = zeros_f
    covering_override = (eff_w > 0.0) & (cov > K_MIN_CONFIDENCE_FLOOR)

    # Confidence-weighted Station 3 hints:
    # - scene_drop_threshold_scale in [1.0, 2.0]: raises barrier against demoting a face to scene
    #   (attenuated smoothly to 1.0 under covering).
    # - fg_motion_threshold_scale in [0.5, 1.0]: relaxes motion-alone cut threshold for slow faces
    #   (attenuated back to 1.0 under covering).
    # - cut_suppression in [0.0, 1.0]: damps spurious interior cuts ONLY when covering is absent;
    #   reaches strictly 0.0 at cov >= K_MIN_CONFIDENCE_FLOOR so covering_override_mask and
    #   updated_interior_cut are guaranteed 100% consistent (zero contradiction!).
    uncovered_w = eff_w * (1.0 - cov)
    scene_drop_scale = 1.0 + uncovered_w
    fg_motion_scale = 1.0 / (1.0 + uncovered_w)
    cut_supp = eff_w * (1.0 - cov / K_MIN_CONFIDENCE_FLOOR).clamp(0.0, 1.0)

    # Optional direct application to foreground mask and proposed interior cut when supplied.
    updated_fg: Optional[torch.Tensor] = None
    if fg_b is not None:
        updated_fg = fg_b.clone()
        if md_t is not None and tol_t is not None:
            # Protect slow-moving confident faces whose motion is genuine (> 2*cam_sigma) yet
            # dipped below motion_tol, while NEVER promoting plain/static walls or covered regions.
            face_kept = (
                (uncovered_w > K_MIN_CONFIDENCE_FLOOR)
                & torch.isfinite(md_t)
                & torch.isfinite(tol_t)
                & (md_t > (tol_t * fg_motion_scale))
                & (md_t > cam_eps)
            )
            updated_fg = updated_fg | face_kept

    updated_cut: Optional[torch.Tensor] = None
    if proposed_interior_cut is not None:
        prop_c, nf_cut = _to_safe_bool_mask(proposed_interior_cut, device, H, W)
        nf_aux += nf_cut
        # Smooth proportional cut damping (no binary 0.50 hard cut ban!): a proposed interior cut
        # survives whenever its post-damping residual (1 - cut_supp) remains above K_MIN_CONFIDENCE_FLOOR
        # (1/4), so only high-confidence uncovered faces (cut_supp >= 3/4) extinguish spurious interior cuts
        # while covering_override (cut_supp == 0.0) and marginal detections preserve cuts 100%.
        updated_cut = prop_c & ((1.0 - cut_supp) > K_MIN_CONFIDENCE_FLOOR)

    return FaceWholeOutput(
        effective_weight=eff_w,
        scene_drop_threshold_scale=scene_drop_scale,
        fg_motion_threshold_scale=fg_motion_scale,
        cut_suppression=cut_supp,
        wall_guard_suppressed=wall_suppressed,
        covering_override_mask=covering_override,
        updated_fg=updated_fg,
        updated_interior_cut=updated_cut,
        face_record_valid=rec.valid,
        absence_reason=rec.absence_reason,
        diagnostics={
            "face_cells_active": int((rec.face_prob > 0).sum().item()),
            "wall_suppressed_px": int(wall_suppressed.sum().item()),
            "covering_override_px": int(covering_override.sum().item()),
            "mean_effective_weight": float(eff_w[has_face_mask].mean().item()) if bool(has_face_mask.any()) else 0.0,
            "nonfinite_face_mask_count": nf_face_mask,
            "nonfinite_aux_input_count": nf_aux,
            "had_nonfinite_face_mask": bool(nf_face_mask > 0),
            "had_nonfinite_inputs": bool((nf_face_mask + nf_aux) > 0),
        },
    )


# ==============================================================================
# Item 10 — thing_ids (Optimal Hungarian Assignment, Splits/Joins, Occlusion Hold)
# ==============================================================================
def solve_hungarian(cost_matrix: Sequence[Sequence[float]], forbidden_cost: float = 1e9) -> List[int]:
    """Exact O(N^3) Kuhn-Munkres / Jonker-Volgenant Hungarian minimum-cost assignment.

    Ported from FastObjectTrajectory::SolveHungarian32 WITHOUT the 32-object cap.
    Validates rectangular shape, rejects non-finite `forbidden_cost`, sanitizes any NaN/Inf or
    >= forbidden_cost entries to a bounded finite sentinel so dual potentials never overflow,
    and returns list of length n_rows where out[r] is the assigned column index or -1 if unmatched.
    """
    forb = float(forbidden_cost)
    if not math.isfinite(forb):
        raise ValueError(f"forbidden_cost must be finite, got {forbidden_cost!r}")
    n_rows = len(cost_matrix)
    if n_rows == 0:
        return []
    n_cols = len(cost_matrix[0])
    for r_idx, row in enumerate(cost_matrix):
        if len(row) != n_cols:
            raise ValueError(f"Ragged cost_matrix at row {r_idx}: expected {n_cols} cols, got {len(row)}")
    out = [-1] * n_rows
    if n_cols == 0:
        return out

    # Sanitize every cell to finite values and collect exact feasibility + scale.
    feasible: List[List[bool]] = [[False] * n_cols for _ in range(n_rows)]
    raw_clean: List[List[float]] = [[forb] * n_cols for _ in range(n_rows)]
    any_feasible = False
    max_feasible_abs = 0.0
    for r in range(n_rows):
        row = cost_matrix[r]
        for c in range(n_cols):
            val = float(row[c])
            if math.isfinite(val) and val < forb:
                feasible[r][c] = True
                raw_clean[r][c] = val
                any_feasible = True
                av = abs(val)
                if av > max_feasible_abs:
                    max_feasible_abs = av
    if not any_feasible:
        return out

    # Replace forbidden sentinel with a compact, strictly dominating finite penalty so arbitrary huge
    # caller forbidden_cost values (e.g. 1e35) or near-DBL_MAX finite costs (e.g. 1e307) NEVER overflow.
    dim = max(n_rows, n_cols)
    scale_base = max(1.0, max_feasible_abs)
    if scale_base > 1e6:
        inv_scale = 1.0 / scale_base
        # Compute normalized forbidden penalty directly without multiplying by scale_base first!
        norm_forb = float(dim + 1) * 2.0 + 1.0
    else:
        inv_scale = 1.0
        norm_forb = float(dim + 1) * (2.0 * scale_base) + scale_base
    clean: List[List[float]] = [
        [(raw_clean[r][c] * inv_scale) if feasible[r][c] else norm_forb for c in range(n_cols)]
        for r in range(n_rows)
    ]

    if dim > 64:
        try:
            from scipy.optimize import linear_sum_assignment as _lsa
        except ImportError:
            _lsa = None
        if _lsa is not None:
            row_ind, col_ind = _lsa(np.asarray(clean, dtype=np.float64))
            for r_i, c_j in zip(row_ind.tolist(), col_ind.tolist()):
                if 0 <= r_i < n_rows and 0 <= c_j < n_cols and feasible[r_i][c_j]:
                    out[r_i] = c_j
            return out

    u = [0.0] * (dim + 1)
    v = [0.0] * (dim + 1)
    p = [0] * (dim + 1)
    way = [0] * (dim + 1)
    inf_val = max(1e12, 16.0 * float(dim + 1) * norm_forb)

    for i in range(1, dim + 1):
        p[0] = i
        j0 = 0
        minv = [inf_val] * (dim + 1)
        used = [False] * (dim + 1)
        while True:
            used[j0] = True
            i0 = p[j0]
            delta = inf_val
            j1 = 0
            row_vals = clean[i0 - 1] if i0 <= n_rows else None
            for j in range(1, dim + 1):
                if used[j]:
                    continue
                cval = row_vals[j - 1] if (row_vals is not None and j <= n_cols) else norm_forb
                cur = cval - u[i0] - v[j]
                if cur < minv[j]:
                    minv[j] = cur
                    way[j] = j0
                if minv[j] < delta:
                    delta = minv[j]
                    j1 = j
            for j in range(dim + 1):
                if used[j]:
                    u[p[j]] += delta
                    v[j] -= delta
                else:
                    minv[j] -= delta
            j0 = j1
            if p[j0] == 0:
                break
        while True:
            j1 = way[j0]
            p[j0] = p[j1]
            j0 = j1
            if j0 == 0:
                break

    for j in range(1, n_cols + 1):
        r = p[j] - 1
        if 0 <= r < n_rows and feasible[r][j - 1]:
            out[r] = j - 1
    return out


@dataclass
class ThingComponent:
    """Descriptor for one connected thing component in a film frame."""

    comp_idx: int
    centroid_x: float
    centroid_y: float
    vx: float
    vy: float
    area: int
    bbox: Tuple[int, int, int, int]  # (y0, x0, y1, x1) exclusive end
    mask: torch.Tensor               # bbox-cropped (bh, bw) bool on tracker device


@dataclass
class ThingTrackState:
    """Persistent tracked thing record across film frames (MARKED & MEASURED ONLY)."""

    thing_id: int
    status: str                  # "seen" | "expected, not seen"
    render_weight: float         # 1.0 when seen, STRICTLY 0.0 when "expected, not seen" (gives no picture!)
    unsure: bool                 # True when involved in split/join ambiguity
    centroid_x: float
    centroid_y: float
    vx: float
    vy: float
    area: int
    last_seen_frame: int
    hold_frames: int
    scene_epoch: int
    last_mask: torch.Tensor      # bbox-cropped (bh, bw) bool (or legacy (H, W) bool)


@dataclass
class ThingIdsFrameOutput:
    """Per-frame output of Item 10 (`thing_ids`) — marked & measured only."""

    frame_idx: int
    scene_epoch: int
    is_cut_reset: bool
    id_map: torch.Tensor                       # (H, W) int64 persistent thing IDs (0 = scene)
    unsure_mask: torch.Tensor                  # (H, W) bool components marked unsure (splits/joins)
    active_ids: List[int]                      # Visible IDs on this frame
    expected_not_seen_ids: List[int]           # Briefly hidden IDs keeping number (render_weight == 0.0!)
    expected_not_seen_states: Dict[int, ThingTrackState]
    split_ids: List[int]                       # IDs marked unsure due to split
    join_ids: List[int]                        # IDs marked unsure due to join
    carried_from_prev_count: int               # Strictly 0 on is_cut=True!
    marked_only: bool = True
    card_form: str = SWITCH_METADATA["thing_ids"].card_form
    card_ms_est: float = SWITCH_METADATA["thing_ids"].card_ms_est
    card_ms_basis: str = SWITCH_METADATA["thing_ids"].card_ms_basis


def _shift_bool_mask(mask: torch.Tensor, dy: int, dx: int) -> torch.Tensor:
    """Translate a 2D bool mask by (dy, dx) pixels with zero-padding outside frame bounds."""
    H, W = mask.shape
    if dy == 0 and dx == 0:
        return mask
    out = torch.zeros_like(mask)
    src_y0 = max(0, -dy)
    src_y1 = min(H, H - dy)
    src_x0 = max(0, -dx)
    src_x1 = min(W, W - dx)
    if src_y1 <= src_y0 or src_x1 <= src_x0:
        return out
    out[src_y0 + dy : src_y1 + dy, src_x0 + dx : src_x1 + dx] = mask[src_y0:src_y1, src_x0:src_x1]
    return out


def _connected_components_8_rle(fg_np: np.ndarray) -> Tuple[np.ndarray, int]:
    """Fallback exact 8-connected component labeling via horizontal run-length union-find (O(runs))."""
    H, W = int(fg_np.shape[0]), int(fg_np.shape[1])
    if H == 0 or W == 0 or not bool(fg_np.any()):
        return np.zeros((H, W), dtype=np.int32), 1
    padded = np.zeros((H, W + 2), dtype=np.int8)
    padded[:, 1 : W + 1] = fg_np
    diffs = np.diff(padded, axis=1)
    ys_s, xs_s = np.nonzero(diffs == 1)
    _, xs_e = np.nonzero(diffs == -1)
    n_runs = int(len(ys_s))
    if n_runs == 0:
        return np.zeros((H, W), dtype=np.int32), 1

    parent = list(range(n_runs))

    def _find(x: int) -> int:
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    def _union(a: int, b: int) -> None:
        ra, rb = _find(a), _find(b)
        if ra != rb:
            if ra < rb:
                parent[rb] = ra
            else:
                parent[ra] = rb

    def _link_rows_8(p_runs: List[Tuple[int, int, int]], c_runs: List[Tuple[int, int, int]]) -> None:
        # Two half-open runs [px0, px1) and [cx0, cx1) on adjacent rows are 8-connected iff
        # cx0 <= px1 and px0 <= cx1 (strictly disjoint iff cx1 < px0 or px1 < cx0).
        i, j = 0, 0
        np_r, nc_r = len(p_runs), len(c_runs)
        while i < np_r and j < nc_r:
            pr, px0, px1 = p_runs[i]
            cr, cx0, cx1 = c_runs[j]
            if cx1 < px0:
                j += 1
            elif px1 < cx0:
                i += 1
            else:
                _union(pr, cr)
                if px1 < cx1:
                    i += 1
                else:
                    j += 1

    prev_y = -2
    prev_runs: List[Tuple[int, int, int]] = []
    cur_y = int(ys_s[0])
    cur_runs: List[Tuple[int, int, int]] = []
    for r_idx in range(n_runs):
        y_r = int(ys_s[r_idx])
        if y_r != cur_y:
            if cur_y == prev_y + 1:
                _link_rows_8(prev_runs, cur_runs)
            prev_y = cur_y
            prev_runs = cur_runs
            cur_y = y_r
            cur_runs = []
        cur_runs.append((r_idx, int(xs_s[r_idx]), int(xs_e[r_idx])))
    if cur_y == prev_y + 1:
        _link_rows_8(prev_runs, cur_runs)

    root_to_id: Dict[int, int] = {}
    lab_np = np.zeros((H, W), dtype=np.int32)
    for r_idx in range(n_runs):
        root = _find(r_idx)
        cid = root_to_id.get(root)
        if cid is None:
            cid = len(root_to_id) + 1
            root_to_id[root] = cid
        lab_np[int(ys_s[r_idx]), int(xs_s[r_idx]) : int(xs_e[r_idx])] = cid
    return lab_np, len(root_to_id) + 1


def _tight_bbox_and_area(mask: torch.Tensor) -> Tuple[Optional[Tuple[int, int, int, int]], int]:
    """Return `((y0, x0, y1, x1), area)` for a 2D bool mask, or `(None, 0)` if empty."""
    if mask.device.type == "cpu":
        ys_nz, xs_nz = np.nonzero(mask.detach().numpy())
        area = int(len(ys_nz))
        if area == 0:
            return None, 0
        return (int(ys_nz.min()), int(xs_nz.min()), int(ys_nz.max()) + 1, int(xs_nz.max()) + 1), area
    nz = torch.nonzero(mask, as_tuple=False)
    area = int(nz.shape[0])
    if area == 0:
        return None, 0
    return (
        int(nz[:, 0].min().item()),
        int(nz[:, 1].min().item()),
        int(nz[:, 0].max().item()) + 1,
        int(nz[:, 1].max().item()) + 1,
    ), area


def _dilate_crop_to_intersection(
    cm_crop: torch.Tensor,
    carried_bbox: Tuple[int, int, int, int],
    radius: int,
    iy0: int,
    ix0: int,
    iy1: int,
    ix1: int,
) -> torch.Tensor:
    """Exact bit-for-bit equivalent of `ops.mx(full_carried_mask, radius)[iy0:iy1, ix0:ix1]` on a tight crop."""
    ih = iy1 - iy0
    iw = ix1 - ix0
    ay0, ax0, ay1, ax1 = carried_bbox
    hy0, hx0, hy1, hx1 = iy0 - radius, ix0 - radius, iy1 + radius, ix1 + radius
    oy0 = max(hy0, ay0)
    ox0 = max(hx0, ax0)
    oy1 = min(hy1, ay1)
    ox1 = min(hx1, ax1)
    if oy1 <= oy0 or ox1 <= ox0:
        return torch.zeros((ih, iw), dtype=torch.bool, device=cm_crop.device)
    buf = torch.zeros((ih + 2 * radius, iw + 2 * radius), dtype=torch.bool, device=cm_crop.device)
    buf[oy0 - hy0 : oy1 - hy0, ox0 - hx0 : ox1 - hx0] = cm_crop[oy0 - ay0 : oy1 - ay0, ox0 - ax0 : ox1 - ax0]
    return Fn.max_pool2d(buf[None, None].float(), 2 * radius + 1, 1, 0)[0, 0] > 0


def _compute_crop_mean_motion(
    mf: Optional[torch.Tensor],
    crop_np: np.ndarray,
    crop_t: Optional[torch.Tensor],
    y0: int,
    x0: int,
    y1: int,
    x1: int,
    dev: torch.device,
) -> Tuple[float, float]:
    """Compute NaN/Inf-safe float64 mean (vx, vy) strictly inside a component's tight bbox crop."""
    if mf is None:
        return 0.0, 0.0
    mf_crop = mf[:, y0:y1, x0:x1]
    if dev.type == "cpu":
        vx_m = mf_crop[0].detach().numpy()[crop_np]
        vy_m = mf_crop[1].detach().numpy()[crop_np]
        v_ok = np.isfinite(vx_m) & np.isfinite(vy_m)
        if np.any(v_ok):
            vx = _finite_float(float(vx_m[v_ok].astype(np.float64).mean()), 0.0)
            vy = _finite_float(float(vy_m[v_ok].astype(np.float64).mean()), 0.0)
            return vx, vy
        return 0.0, 0.0
    assert crop_t is not None
    vx_m = mf_crop[0][crop_t]
    vy_m = mf_crop[1][crop_t]
    v_ok = torch.isfinite(vx_m) & torch.isfinite(vy_m)
    if bool(v_ok.any()):
        vx = _finite_float(vx_m[v_ok].double().mean().item(), 0.0)
        vy = _finite_float(vy_m[v_ok].double().mean().item(), 0.0)
        return vx, vy
    return 0.0, 0.0


def _extract_components(
    fg_mask: torch.Tensor,
    motion_fwd: Optional[torch.Tensor],
    *,
    thing_labels: Optional[torch.Tensor],
    min_area: int,
) -> List[ThingComponent]:
    """Extract connected thing components with centroid, mean motion, bbox, and binary mask.

    Uses C-level `cv2.connectedComponentsWithStats(..., connectivity=8)` (with exact 8-connected
    run-length union-find fallback when `cv2` is unavailable) and strictly bbox-cropped descriptor
    reductions — zero per-pixel Python DFS and zero full-frame `meshgrid` / `nonzero` scans.
    """
    dev = fg_mask.device
    H, W = int(fg_mask.shape[0]), int(fg_mask.shape[1])
    if H == 0 or W == 0:
        return []
    mf = None if motion_fwd is None else _match_flow_resolution(motion_fwd.to(dev), H, W)
    comps: List[ThingComponent] = []

    if thing_labels is not None:
        lab_safe, _ = _to_safe_label_map(thing_labels, dev, H, W)
        lab_np = lab_safe.detach().cpu().numpy().astype(np.int64, copy=False)
        ys_nz, xs_nz = np.nonzero(lab_np > 0)
        if len(ys_nz) == 0:
            return []
        vals_nz = lab_np[ys_nz, xs_nz]
        order = np.argsort(vals_nz, kind="stable")
        vals_s = vals_nz[order]
        ys_s = ys_nz[order]
        xs_s = xs_nz[order]
        uniq, start_idx, counts = np.unique(vals_s, return_index=True, return_counts=True)
        for k in range(len(uniq)):
            area = int(counts[k])
            if area < min_area:
                continue
            raw_lbl = int(uniq[k])
            s = int(start_idx[k])
            e = s + area
            ys_l = ys_s[s:e]
            xs_l = xs_s[s:e]
            y0 = int(ys_l.min())
            y1 = int(ys_l.max()) + 1
            x0 = int(xs_l.min())
            x1 = int(xs_l.max()) + 1
            # Pixel-center convention matches grid coordinates `arange + 0.5`.
            cx = float(xs_l.mean()) + 0.5
            cy = float(ys_l.mean()) + 0.5
            crop_np = np.ascontiguousarray(lab_np[y0:y1, x0:x1] == raw_lbl)
            crop_t = torch.from_numpy(crop_np).to(dev)
            vx, vy = _compute_crop_mean_motion(mf, crop_np, crop_t, y0, x0, y1, x1, dev)
            comps.append(
                ThingComponent(
                    comp_idx=len(comps),
                    centroid_x=cx,
                    centroid_y=cy,
                    vx=vx,
                    vy=vy,
                    area=area,
                    bbox=(y0, x0, y1, x1),
                    mask=crop_t,
                )
            )
        return comps

    fg_u8 = np.ascontiguousarray(fg_mask.detach().cpu().numpy(), dtype=np.uint8)
    if not bool(fg_u8.any()):
        return []

    if _cv2 is not None:
        num_labels, lab_np, stats, centroids = _cv2.connectedComponentsWithStats(
            fg_u8, connectivity=8, ltype=_cv2.CV_32S
        )
        for raw_lbl in range(1, int(num_labels)):
            area = int(stats[raw_lbl, _cv2.CC_STAT_AREA])
            if area < min_area:
                continue
            x0 = int(stats[raw_lbl, _cv2.CC_STAT_LEFT])
            y0 = int(stats[raw_lbl, _cv2.CC_STAT_TOP])
            x1 = x0 + int(stats[raw_lbl, _cv2.CC_STAT_WIDTH])
            y1 = y0 + int(stats[raw_lbl, _cv2.CC_STAT_HEIGHT])
            # OpenCV centroids are 0-based pixel indices; add +0.5 for pixel-center convention.
            cx = float(centroids[raw_lbl, 0]) + 0.5
            cy = float(centroids[raw_lbl, 1]) + 0.5
            crop_np = np.ascontiguousarray(lab_np[y0:y1, x0:x1] == raw_lbl)
            crop_t = torch.from_numpy(crop_np).to(dev)
            vx, vy = _compute_crop_mean_motion(mf, crop_np, crop_t, y0, x0, y1, x1, dev)
            comps.append(
                ThingComponent(
                    comp_idx=len(comps),
                    centroid_x=cx,
                    centroid_y=cy,
                    vx=vx,
                    vy=vy,
                    area=area,
                    bbox=(y0, x0, y1, x1),
                    mask=crop_t,
                )
            )
        return comps

    # Exact 8-connected run-length union-find fallback when cv2 is absent.
    lab_np, _ = _connected_components_8_rle(fg_u8)
    ys_nz, xs_nz = np.nonzero(lab_np > 0)
    if len(ys_nz) == 0:
        return []
    vals_nz = lab_np[ys_nz, xs_nz]
    order = np.argsort(vals_nz, kind="stable")
    vals_s = vals_nz[order]
    ys_s = ys_nz[order]
    xs_s = xs_nz[order]
    uniq, start_idx, counts = np.unique(vals_s, return_index=True, return_counts=True)
    for k in range(len(uniq)):
        area = int(counts[k])
        if area < min_area:
            continue
        raw_lbl = int(uniq[k])
        s = int(start_idx[k])
        e = s + area
        ys_l = ys_s[s:e]
        xs_l = xs_s[s:e]
        y0 = int(ys_l.min())
        y1 = int(ys_l.max()) + 1
        x0 = int(xs_l.min())
        x1 = int(xs_l.max()) + 1
        cx = float(xs_l.mean()) + 0.5
        cy = float(ys_l.mean()) + 0.5
        crop_np = np.ascontiguousarray(lab_np[y0:y1, x0:x1] == raw_lbl)
        crop_t = torch.from_numpy(crop_np).to(dev)
        vx, vy = _compute_crop_mean_motion(mf, crop_np, crop_t, y0, x0, y1, x1, dev)
        comps.append(
            ThingComponent(
                comp_idx=len(comps),
                centroid_x=cx,
                centroid_y=cy,
                vx=vx,
                vy=vy,
                area=area,
                bbox=(y0, x0, y1, x1),
                mask=crop_t,
            )
        )
    return comps


class ThingIdTracker:
    """Item 10 (`thing_ids`): persistent cross-frame thing ID tracker (MARKED & MEASURED ONLY).

    Features:
      - Optimal global Hungarian bipartite assignment using carried position, carried mask overlap
        (IoU), motion vector agreement, and area/size consistency (no small-blob cap).
      - Splits and joins explicitly detected and marked `unsure` (`split_ids`, `join_ids`).
      - Short occlusion memory: temporarily hidden things retain their exact ID marked
        `"expected, not seen"` with strictly `render_weight = 0.0` (gives no picture) for up to
        `max_occlusion_hold_frames`, then retire cleanly.
      - Hard reset to zero carried state at a scene cut (`is_cut=True`), assigning strictly fresh
        non-overlapping IDs with zero leakage across the cut.
      - Computes `id_retention_10f` across every non-cut 10-frame window in the sequence.
    """

    def __init__(
        self,
        *,
        max_occlusion_hold_frames: int = K_DEFAULT_OCCLUSION_HOLD_FRAMES,
        min_area: int = K_MIN_COMPONENT_AREA_HALF_PX,
    ) -> None:
        self.max_occlusion_hold_frames = max(0, int(max_occlusion_hold_frames))
        self.min_area = max(1, int(min_area))
        self._next_id: int = 1
        self._scene_epoch: int = 0
        self._tracks: Dict[int, ThingTrackState] = {}
        # Cache (mask_ref, bbox, area) per track_id to avoid recomputing tight bboxes every frame.
        self._track_bbox_cache: Dict[int, Tuple[torch.Tensor, Tuple[int, int, int, int], int, Tuple[int, int]]] = {}
        self._history: List[Tuple[int, int, set]] = []  # (frame_idx, scene_epoch, set_of_seen_ids)
        self._total_splits: int = 0
        self._total_joins: int = 0
        self._total_expected_not_seen_frames: int = 0

    def reset_all(self) -> None:
        """Full reset for a brand-new sequence."""
        self._next_id = 1
        self._scene_epoch = 0
        self._tracks.clear()
        self._track_bbox_cache.clear()
        self._history.clear()
        self._total_splits = 0
        self._total_joins = 0
        self._total_expected_not_seen_frames = 0

    def reset_at_cut(self) -> None:
        """Hard reset to zero carried tracks at a scene cut (preserves monotonic fresh IDs)."""
        self._tracks.clear()
        self._track_bbox_cache.clear()
        self._scene_epoch += 1

    def step(
        self,
        frame_idx: int,
        fg_mask: torch.Tensor,
        motion_fwd: Optional[torch.Tensor] = None,
        *,
        is_cut: bool = False,
        thing_labels: Optional[torch.Tensor] = None,
    ) -> ThingIdsFrameOutput:
        """Advance persistent thing IDs by one film frame."""
        if fg_mask.ndim != 2:
            raise ValueError(f"Expected 2D fg_mask (H, W), got shape {tuple(fg_mask.shape)}")
        if fg_mask.is_floating_point():
            fg_b = torch.isfinite(fg_mask) & (fg_mask != 0.0)
        else:
            fg_b = fg_mask.bool()
        H, W = fg_b.shape
        dev = fg_b.device

        if is_cut:
            self.reset_at_cut()

        comps = _extract_components(fg_b, motion_fwd, thing_labels=thing_labels, min_area=self.min_area)
        prev_tracks: List[ThingTrackState] = list(self._tracks.values())
        n_prev = len(prev_tracks)
        n_cur = len(comps)
        forbidden = 1e9

        # Precompute carried predictions & tight bbox-cropped mask views (zero full-frame shift allocs!).
        # Each entry is (carried_bbox_or_None, carried_crop_view_or_None, carried_area).
        carried_crops: List[Tuple[Optional[Tuple[int, int, int, int]], Optional[torch.Tensor], int]] = []
        pred_pos: List[Tuple[float, float]] = []
        dt_list: List[int] = []
        for trk in prev_tracks:
            dt = max(1, int(frame_idx) - int(trk.last_seen_frame))
            dt_list.append(dt)
            vx_s = trk.vx if math.isfinite(trk.vx) else 0.0
            vy_s = trk.vy if math.isfinite(trk.vy) else 0.0
            dx_f = dt * vx_s
            dy_f = dt * vy_s
            dx_f = dx_f if math.isfinite(dx_f) else 0.0
            dy_f = dy_f if math.isfinite(dy_f) else 0.0
            px = trk.centroid_x + dx_f
            py = trk.centroid_y + dy_f
            pred_pos.append((px, py))
            dy_i = int(round(dy_f))
            dx_i = int(round(dx_f))
            cm = trk.last_mask.to(dev)
            cached = self._track_bbox_cache.get(trk.thing_id)
            if cached is not None and cached[0] is trk.last_mask and cached[3] == (H, W):
                src_bbox, src_area = cached[1], cached[2]
                ty0, tx0, ty1, tx1 = src_bbox
                is_cropped = cm.shape == (ty1 - ty0, tx1 - tx0)
            elif cm.shape != (H, W):
                cm = _match_2d_resolution(cm, H, W, mode="nearest")
                src_bbox, src_area = _tight_bbox_and_area(cm)
                is_cropped = False
            else:
                src_bbox, src_area = _tight_bbox_and_area(cm)
                is_cropped = False
            if src_bbox is None or src_area == 0:
                carried_crops.append((None, None, 0))
                continue
            ty0, tx0, ty1, tx1 = src_bbox
            src_y0 = max(ty0, -dy_i)
            src_y1 = min(ty1, H - dy_i)
            src_x0 = max(tx0, -dx_i)
            src_x1 = min(tx1, W - dx_i)
            if src_y1 <= src_y0 or src_x1 <= src_x0:
                carried_crops.append((None, None, 0))
                continue
            if is_cropped:
                c_crop = cm[src_y0 - ty0 : src_y1 - ty0, src_x0 - tx0 : src_x1 - tx0]
            else:
                c_crop = cm[src_y0:src_y1, src_x0:src_x1]
            c_bbox = (src_y0 + dy_i, src_x0 + dx_i, src_y1 + dy_i, src_x1 + dx_i)
            # Only recount pixels if the carried bbox was clipped by the frame edge.
            if src_y0 == ty0 and src_y1 == ty1 and src_x0 == tx0 and src_x1 == tx1:
                c_area = src_area
            else:
                c_area = int(c_crop.sum().item())
            if c_area == 0:
                carried_crops.append((None, None, 0))
            else:
                carried_crops.append((c_bbox, c_crop, c_area))

        # Build exact bipartite cost matrix over (carried position, bbox-cropped IoU, motion, size).
        cost_mat: List[List[float]] = [[forbidden] * n_cur for _ in range(n_prev)]
        overlap_mat: List[List[int]] = [[0] * n_cur for _ in range(n_prev)]
        for i, trk in enumerate(prev_tracks):
            px, py = pred_pos[i]
            dt = dt_list[i]
            c_bbox, c_crop, c_area = carried_crops[i]
            r_trk = max(math.sqrt(max(float(trk.area), 1.0) / math.pi), float(K_MIN_COMPONENT_AREA_HALF_PX))
            trk_vx = _finite_float(trk.vx, 0.0)
            trk_vy = _finite_float(trk.vy, 0.0)
            v_trk_mag = math.hypot(trk_vx, trk_vy)
            for j, comp in enumerate(comps):
                inter = 0
                if c_bbox is not None and c_crop is not None:
                    ay0, ax0, ay1, ax1 = c_bbox
                    by0, bx0, by1, bx1 = comp.bbox
                    iy0 = max(ay0, by0)
                    ix0 = max(ax0, bx0)
                    iy1 = min(ay1, by1)
                    ix1 = min(ax1, bx1)
                    if iy1 > iy0 and ix1 > ix0:
                        cm_sub = c_crop[iy0 - ay0 : iy1 - ay0, ix0 - ax0 : ix1 - ax0]
                        comp_sub = comp.mask[iy0 - by0 : iy1 - by0, ix0 - bx0 : ix1 - bx0]
                        inter = int((cm_sub & comp_sub).sum().item())
                overlap_mat[i][j] = inter
                # Exact set identity: |A U B| = |A| + |B| - |A n B| (zero full-frame union allocation).
                union = c_area + comp.area - inter
                iou = (float(inter) / float(union)) if union > 0 else 0.0

                d_pos = math.hypot(px - comp.centroid_x, py - comp.centroid_y)
                r_comp = max(math.sqrt(max(float(comp.area), 1.0) / math.pi), float(K_MIN_COMPONENT_AREA_HALF_PX))
                l_scale = max(r_trk, r_comp) * (1.0 + 0.5 * float(dt - 1))
                gate_r = max(float(K_GROW_SIGMA) * l_scale, 2.0 * (v_trk_mag + float(K_MIN_COMPONENT_AREA_HALF_PX)) * float(dt))

                d_vel = math.hypot(trk_vx - comp.vx, trk_vy - comp.vy)
                v_max = max(v_trk_mag, math.hypot(comp.vx, comp.vy))
                v_scale = max(2.0, 0.25 * v_max + 2.0)

                area_ratio = float(max(trk.area, comp.area)) / float(max(1, min(trk.area, comp.area)))
                if inter == 0 and d_pos > gate_r:
                    continue
                if area_ratio > K_HUNGARIAN_AREA_RATIO_MAX and iou < K_HUNGARIAN_IOU_FLOOR:
                    continue
                if inter == 0 and d_vel > max(4.0 * v_scale, 16.0):
                    continue

                c_pos = (d_pos / l_scale) ** 2
                c_iou = 1.0 - iou
                c_vel = (d_vel / v_scale) ** 2
                c_size = (math.log(max(area_ratio, 1.0)) / math.log(2.0)) ** 2
                cost_mat[i][j] = c_pos + 2.0 * c_iou + c_vel + c_size

        row_to_col = solve_hungarian(cost_mat, forbidden_cost=forbidden) if (n_prev > 0 and n_cur > 0) else [-1] * n_prev
        col_to_row: Dict[int, int] = {}
        for r_i, c_j in enumerate(row_to_col):
            if c_j >= 0:
                col_to_row[c_j] = r_i

        # Detect splits and joins explicitly on bbox-cropped carried masks BEFORE finalizing states.
        comp_unsure: List[bool] = [False] * n_cur
        split_ids_set: set = set()
        join_ids_set: set = set()
        absorbed_track_rows: set = set()

        # 1) SPLIT detection: an unmatched new component whose mask substantially overlaps
        #    a previous track's carried mask (and that previous track was matched to another component).
        split_dil_r = 2  # 1-2 px cleavage gap right across carried mask
        split_parent_rows: Dict[int, int] = {}
        for j, comp in enumerate(comps):
            if j in col_to_row:
                continue
            by0, bx0, by1, bx1 = comp.bbox
            best_parent = -1
            best_cov = 0.0
            for i, trk in enumerate(prev_tracks):
                if trk.status != "seen":
                    continue
                inter = overlap_mat[i][j]
                cov = float(inter) / float(max(1, comp.area))
                if cov < K_SPLIT_OVERLAP_MIN:
                    cov_dil = 0.0
                    c_bbox, c_crop, _ = carried_crops[i]
                    if c_bbox is not None and c_crop is not None:
                        ay0, ax0, ay1, ax1 = c_bbox
                        iy0 = max(by0, max(0, ay0 - split_dil_r))
                        ix0 = max(bx0, max(0, ax0 - split_dil_r))
                        iy1 = min(by1, min(H, ay1 + split_dil_r))
                        ix1 = min(bx1, min(W, ax1 + split_dil_r))
                        if iy1 > iy0 and ix1 > ix0:
                            cm_dil_sub = _dilate_crop_to_intersection(
                                c_crop, c_bbox, split_dil_r, iy0, ix0, iy1, ix1
                            )
                            comp_sub = comp.mask[iy0 - by0 : iy1 - by0, ix0 - bx0 : ix1 - bx0]
                            cov_dil = float(int((cm_dil_sub & comp_sub).sum().item())) / float(max(1, comp.area))
                    cov = cov_dil if cov_dil >= K_SPLIT_DILATED_OVERLAP_MIN else 0.0
                if cov > best_cov:
                    best_cov = cov
                    best_parent = i
            if best_parent >= 0 and row_to_col[best_parent] >= 0:
                split_parent_rows[j] = best_parent
                win_j = row_to_col[best_parent]
                comp_unsure[win_j] = True
                comp_unsure[j] = True

        # 2) JOIN detection vs OCCLUSION discrimination:
        #    An unmatched previously-seen track `i` whose carried mask overlaps a matched component `j`
        #    is a JOIN if it explains a substantial EXCLUSIVE portion of `comp[j]` not already covered
        #    by the winning track `win_i` (two bodies merging into a larger combined silhouette).
        #    If instead `win_i` already covers `comp[j]` (track `i` passed BEHIND `win_i`), track `i`
        #    is NOT a join — it stays in occlusion hold as `"expected, not seen"`!
        join_dil_r = 1  # 1-px adjacency slack for touching/merging silhouettes
        for i, trk in enumerate(prev_tracks):
            if row_to_col[i] >= 0 or trk.status != "seen":
                continue
            c_bbox_i, c_crop_i, _ = carried_crops[i]
            if c_bbox_i is None or c_crop_i is None:
                continue
            ay0, ax0, ay1, ax1 = c_bbox_i
            dil_y0 = max(0, ay0 - join_dil_r)
            dil_x0 = max(0, ax0 - join_dil_r)
            dil_y1 = min(H, ay1 + join_dil_r)
            dil_x1 = min(W, ax1 + join_dil_r)
            for j, comp in enumerate(comps):
                if j not in col_to_row:
                    continue
                by0, bx0, by1, bx1 = comp.bbox
                iy0 = max(by0, dil_y0)
                ix0 = max(bx0, dil_x0)
                iy1 = min(by1, dil_y1)
                ix1 = min(bx1, dil_x1)
                if iy1 <= iy0 or ix1 <= ix0:
                    continue
                cm_i_dil_sub = _dilate_crop_to_intersection(
                    c_crop_i, c_bbox_i, join_dil_r, iy0, ix0, iy1, ix1
                )
                cand_sub = cm_i_dil_sub & comp.mask[iy0 - by0 : iy1 - by0, ix0 - bx0 : ix1 - bx0]
                excl_px = int(cand_sub.sum().item())
                if excl_px > 0:
                    win_i = col_to_row[j]
                    w_bbox, w_crop, _ = carried_crops[win_i]
                    if w_bbox is not None and w_crop is not None:
                        w_ay0, w_ax0, w_ay1, w_ax1 = w_bbox
                        wy0 = max(iy0, w_ay0)
                        wx0 = max(ix0, w_ax0)
                        wy1 = min(iy1, w_ay1)
                        wx1 = min(ix1, w_ax1)
                        if wy1 > wy0 and wx1 > wx0:
                            cand_win = cand_sub[wy0 - iy0 : wy1 - iy0, wx0 - ix0 : wx1 - ix0]
                            win_sub = w_crop[wy0 - w_ay0 : wy1 - w_ay0, wx0 - w_ax0 : wx1 - w_ax0]
                            excl_px -= int((cand_win & win_sub).sum().item())
                excl_frac_trk = float(excl_px) / float(max(1, trk.area))
                excl_frac_comp = float(excl_px) / float(max(1, comp.area))
                if excl_frac_trk >= K_JOIN_EXCL_TRK_STRONG or (
                    excl_frac_trk >= K_JOIN_EXCL_TRK_MIN and excl_frac_comp >= K_JOIN_EXCL_COMP_MIN
                ):
                    comp_unsure[j] = True
                    join_ids_set.add(prev_tracks[col_to_row[j]].thing_id)
                    join_ids_set.add(trk.thing_id)
                    absorbed_track_rows.add(i)
                    break

        # Assign IDs to current components and build next track table (bbox-cropped writes!).
        next_tracks: Dict[int, ThingTrackState] = {}
        next_bbox_cache: Dict[int, Tuple[torch.Tensor, Tuple[int, int, int, int], int, Tuple[int, int]]] = {}
        id_map = torch.zeros((H, W), dtype=torch.int64, device=dev)
        unsure_mask = torch.zeros((H, W), dtype=torch.bool, device=dev)
        active_ids: List[int] = []
        carried_count = 0

        for j, comp in enumerate(comps):
            if j in col_to_row:
                win_i = col_to_row[j]
                tid = prev_tracks[win_i].thing_id
                carried_count += 1
            else:
                tid = self._next_id
                self._next_id += 1
                if j in split_parent_rows:
                    parent_tid = prev_tracks[split_parent_rows[j]].thing_id
                    split_ids_set.add(parent_tid)
                    split_ids_set.add(tid)

            is_u = comp_unsure[j]
            state = ThingTrackState(
                thing_id=tid,
                status="seen",
                render_weight=1.0,
                unsure=is_u,
                centroid_x=comp.centroid_x,
                centroid_y=comp.centroid_y,
                vx=comp.vx,
                vy=comp.vy,
                area=comp.area,
                last_seen_frame=int(frame_idx),
                hold_frames=0,
                scene_epoch=self._scene_epoch,
                last_mask=comp.mask,
            )
            next_tracks[tid] = state
            next_bbox_cache[tid] = (comp.mask, comp.bbox, comp.area, (H, W))
            by0, bx0, by1, bx1 = comp.bbox
            comp_sub = comp.mask
            id_map[by0:by1, bx0:bx1].masked_fill_(comp_sub, tid)
            if is_u:
                unsure_mask[by0:by1, bx0:bx1] |= comp_sub
            active_ids.append(tid)

        # Short occlusion memory ("expected, not seen") with strictly zero render weight!
        expected_not_seen_ids: List[int] = []
        expected_not_seen_states: Dict[int, ThingTrackState] = {}
        for i, trk in enumerate(prev_tracks):
            if row_to_col[i] >= 0 or i in absorbed_track_rows:
                continue
            new_hold = trk.hold_frames + 1
            if new_hold > self.max_occlusion_hold_frames:
                continue  # Retired cleanly once bounded occlusion hold expires.
            px, py = pred_pos[i]
            # Retire if carried predicted position is non-finite or leaves the frame completely.
            if (not math.isfinite(px)) or (not math.isfinite(py)) or px < 0.0 or px >= float(W) or py < 0.0 or py >= float(H):
                continue
            occ_state = ThingTrackState(
                thing_id=trk.thing_id,
                status="expected, not seen",
                render_weight=0.0,  # Strictly gives NO picture!
                unsure=False,
                centroid_x=trk.centroid_x,
                centroid_y=trk.centroid_y,
                vx=trk.vx,
                vy=trk.vy,
                area=trk.area,
                last_seen_frame=trk.last_seen_frame,
                hold_frames=new_hold,
                scene_epoch=self._scene_epoch,
                last_mask=trk.last_mask,
            )
            next_tracks[trk.thing_id] = occ_state
            prev_cached = self._track_bbox_cache.get(trk.thing_id)
            if prev_cached is not None and prev_cached[0] is trk.last_mask:
                next_bbox_cache[trk.thing_id] = prev_cached
            expected_not_seen_ids.append(trk.thing_id)
            expected_not_seen_states[trk.thing_id] = occ_state

        self._tracks = next_tracks
        self._track_bbox_cache = next_bbox_cache
        self._history.append((int(frame_idx), self._scene_epoch, set(active_ids)))
        self._total_splits += int(len(split_ids_set) > 0)
        self._total_joins += int(len(join_ids_set) > 0)
        self._total_expected_not_seen_frames += len(expected_not_seen_ids)

        return ThingIdsFrameOutput(
            frame_idx=int(frame_idx),
            scene_epoch=self._scene_epoch,
            is_cut_reset=bool(is_cut),
            id_map=id_map,
            unsure_mask=unsure_mask,
            active_ids=sorted(active_ids),
            expected_not_seen_ids=sorted(expected_not_seen_ids),
            expected_not_seen_states=expected_not_seen_states,
            split_ids=sorted(split_ids_set),
            join_ids=sorted(join_ids_set),
            carried_from_prev_count=carried_count,
        )

    def compute_metrics(self, horizon_frames: int = 10) -> Dict[str, Any]:
        """Compute `id_retention_10f` (share of things keeping their exact ID over 10 frames).

        Evaluates every non-cut 10-frame window indexed by actual `frame_idx` (`t` to `t + horizon - 1`,
        inclusive span of 10 frames = step `horizon_frames - 1 = 9`). Windows crossing a scene cut or
        missing an endpoint frame are excluded cleanly.
        """
        span = max(1, int(horizon_frames) - 1)
        by_epoch_frame: Dict[Tuple[int, int], set] = {
            (ep, f_idx): ids for (f_idx, ep, ids) in self._history
        }
        eligible = 0
        retained = 0
        windows_eval = 0
        for f_idx, ep0, ids0 in self._history:
            ids1 = by_epoch_frame.get((ep0, f_idx + span))
            if ids1 is None:
                continue  # Never evaluate ID retention across a scene cut or missing frame gap.
            windows_eval += 1
            for tid in ids0:
                eligible += 1
                if tid in ids1:
                    retained += 1
        retention = (float(retained) / float(eligible)) if eligible > 0 else 0.0
        return {
            "id_retention_10f": retention,
            "horizon_frames": int(horizon_frames),
            "windows_evaluated": windows_eval,
            "eligible_thing_instances": eligible,
            "retained_thing_instances": retained,
            "split_events": self._total_splits,
            "join_events": self._total_joins,
            "expected_not_seen_frame_instances": self._total_expected_not_seen_frames,
            "marked_only": True,
        }


def run_thing_ids_sequence(
    fg_masks: Sequence[torch.Tensor],
    motions_fwd: Optional[Sequence[Optional[torch.Tensor]]] = None,
    *,
    cut_flags: Optional[Sequence[bool]] = None,
    thing_labels_seq: Optional[Sequence[Optional[torch.Tensor]]] = None,
    max_occlusion_hold_frames: int = K_DEFAULT_OCCLUSION_HOLD_FRAMES,
    min_area: int = K_MIN_COMPONENT_AREA_HALF_PX,
) -> Tuple[List[ThingIdsFrameOutput], Dict[str, Any]]:
    """Run Item 10 (`thing_ids`) across a sequence of film frames and return outputs + metrics."""
    tracker = ThingIdTracker(max_occlusion_hold_frames=max_occlusion_hold_frames, min_area=min_area)
    outputs: List[ThingIdsFrameOutput] = []
    for k, fg_k in enumerate(fg_masks):
        m_k = None if motions_fwd is None else motions_fwd[k]
        c_k = False if cut_flags is None else bool(cut_flags[k])
        l_k = None if thing_labels_seq is None else thing_labels_seq[k]
        outputs.append(tracker.step(k, fg_k, m_k, is_cut=c_k, thing_labels=l_k))
    return outputs, tracker.compute_metrics(horizon_frames=10)


# ==============================================================================
# Candidate for Item 7 (`rim_ramp`) — Shutter Duty & Motion-Blur Length Estimator
# ==============================================================================
@dataclass
class ShutterBlurEstimate:
    """Shutter duty `tau` and directional motion-blur length estimate for `rim_ramp` comparison."""

    valid: bool
    abstain_reason: str
    shutter_tau: float                      # Estimated median shutter duty in [0, 1]
    blur_length_px: float                   # Median measured blur length L along motion direction (px)
    blur_length_map: torch.Tensor           # (H, W) float32 estimated blur length |v| * tau (px)
    measured_edge_blur_map: torch.Tensor    # (H, W) float32 direct 1D moment blur length at valid moving edges
    valid_edge_mask: torch.Tensor           # (H, W) bool moving edge samples contributing to estimate
    sample_count: int
    card_form: str = SHUTTER_BLUR_CANDIDATE_META.card_form
    card_ms_est: float = SHUTTER_BLUR_CANDIDATE_META.card_ms_est
    card_ms_basis: str = SHUTTER_BLUR_CANDIDATE_META.card_ms_basis
    diagnostics: Dict[str, Any] = field(default_factory=dict)


def deconvolve_blob_blur_moments(
    mxx: float,
    myy: float,
    mxy: float,
    *,
    sample_pitch_px: float = 1.0,
) -> Tuple[float, float, float]:
    """Exact 2D covariance deconvolution from FastObjectResidualRef.cpp:2067-2076.

    Inverts uniform disc (r^2 / 4) convolved with 1D boxcar PSF (L^2 / 12) plus Sheppard's
    `sample_pitch_px^2 / 12` pixel-cell variance correction.
    Returns `(radius_px, blur_len_px, principal_angle_rad)`.
    """
    mxx_v, myy_v, mxy_v, pitch_v = float(mxx), float(myy), float(mxy), float(sample_pitch_px)
    if not (math.isfinite(mxx_v) and math.isfinite(myy_v) and math.isfinite(mxy_v) and math.isfinite(pitch_v)):
        return 0.0, 0.0, 0.0
    try:
        sheppard = (pitch_v ** 2) / K_BOXCAR_VAR_FACTOR
        cxx = mxx_v + sheppard
        cyy = myy_v + sheppard
        cxy = mxy_v
        tr = cxx + cyy
        diff = cxx - cyy
        disc = math.hypot(diff, 2.0 * cxy)
        lam1 = 0.5 * (tr + disc)
        lam2 = max(0.0, 0.5 * (tr - disc))
        r_est = 2.0 * math.sqrt(lam2)
        l_est = math.sqrt(K_BOXCAR_VAR_FACTOR * max(0.0, lam1 - lam2))
        angle = 0.5 * math.atan2(2.0 * cxy, diff)
    except (OverflowError, ValueError):
        return 0.0, 0.0, 0.0
    if not (math.isfinite(r_est) and math.isfinite(l_est) and math.isfinite(angle)):
        return 0.0, 0.0, 0.0
    return r_est, l_est, angle


def _measure_directional_edge_variances(
    img_safe: torch.Tensor,
    img_fin: torch.Tensor,
    dir_x: torch.Tensor,
    dir_y: torch.Tensor,
    cand_mask: torch.Tensor,
    *,
    sigma_diff: float,
    half_span: int,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, int]:
    """Measure bilinear-deconvolved 1D ramp second-moment variances along `(dir_x, dir_y)` at candidate edges.

    Returns `(var_deconv_good, ys_good, xs_good, total_candidates)` where every returned transect is
    strictly unclipped, finite, and in-bounds across its contiguous support plus 1-step margin.
    """
    H, W = img_safe.shape
    dev = img_safe.device
    ys_c, xs_c = torch.nonzero(cand_mask, as_tuple=True)
    n_cand = int(ys_c.numel())
    if n_cand == 0:
        return torch.empty(0, dtype=torch.float32, device=dev), ys_c, xs_c, 0

    x0_c = xs_c.float() + 0.5
    y0_c = ys_c.float() + 0.5
    ux_c = dir_x[ys_c, xs_c]
    uy_c = dir_y[ys_c, xs_c]

    offsets = torch.arange(-half_span, half_span + 1, dtype=torch.float32, device=dev)  # (S,)
    sx_mat = x0_c[:, None] + ux_c[:, None] * offsets[None, :]
    sy_mat = y0_c[:, None] + uy_c[:, None] * offsets[None, :]
    in_bounds = (sx_mat >= 0.5) & (sx_mat <= float(W) - 0.5) & (sy_mat >= 0.5) & (sy_mat <= float(H) - 0.5)

    grid_norm = torch.stack([sx_mat * (2.0 / float(W)) - 1.0, sy_mat * (2.0 / float(H)) - 1.0], dim=-1)
    prof = Fn.grid_sample(
        img_safe[None, None],
        grid_norm[None],
        mode="bilinear",
        padding_mode="border",
        align_corners=False,
    )[0, 0]  # (N_edges, S)
    prof_fin = Fn.grid_sample(
        img_fin.float()[None, None],
        grid_norm[None],
        mode="bilinear",
        padding_mode="border",
        align_corners=False,
    )[0, 0]
    sample_ok = in_bounds & (prof_fin > 0.9999)

    # Forward differences along direction (exact 1D derivative kernel).
    diffs = prof[:, 1:] - prof[:, :-1]  # (N_edges, S - 1), centered at midpoints offsets[:-1] + 0.5
    diff_ok = sample_ok[:, :-1] & sample_ok[:, 1:]
    mids = offsets[:-1] + 0.5
    center_idx = half_span

    center_pair = 0.5 * (diffs[:, center_idx - 1] + diffs[:, center_idx])
    edge_sign = torch.where(center_pair >= 0.0, 1.0, -1.0)
    signed_d = diffs * edge_sign[:, None]

    c_lo = max(0, center_idx - 2)
    c_hi = min(diffs.shape[1], center_idx + 2)
    peak_d, rel_idx = signed_d[:, c_lo:c_hi].max(dim=1)
    peak_pos = rel_idx + c_lo

    noise_floor = K_RAMP_NOISE_SIGMA * sigma_diff
    thr = torch.maximum(torch.full_like(peak_d, noise_floor), K_RAMP_RELATIVE_TRIM * peak_d)
    active = (signed_d > thr[:, None]) & diff_ok
    n_edges, n_d = active.shape
    idx_row = torch.arange(n_d, device=dev)[None, :]

    is_right = idx_row >= peak_pos[:, None]
    right_in = torch.where(is_right, active, torch.ones_like(active))
    right_contig = torch.cummin(right_in.int(), dim=1).values.bool() & is_right

    is_left = idx_row <= peak_pos[:, None]
    left_in = torch.where(is_left, active, torch.ones_like(active))
    left_contig = torch.cummin(left_in.flip(1).int(), dim=1).values.flip(1).bool() & is_left

    support = right_contig | left_contig
    # Require support PLUS its 1-step left/right stopping margins to be strictly in-bounds and finite
    # so no ramp truncated by an image border or NaN pixel is ever accepted as complete.
    sup_dil = support.clone()
    if n_d > 1:
        sup_dil[:, 1:] |= support[:, :-1]
        sup_dil[:, :-1] |= support[:, 1:]
    support_ok = (~(sup_dil & (~diff_ok)).any(dim=1)) & (~support[:, 0]) & (~support[:, -1]) & (peak_d > noise_floor)

    w_sup = torch.where(support, signed_d.clamp(min=0.0), torch.zeros_like(signed_d))
    w_sum = w_sup.sum(dim=1)
    good = support_ok & (w_sum >= K_GROW_SIGMA * sigma_diff)
    if not bool(good.any()):
        return torch.empty(0, dtype=torch.float32, device=dev), ys_c[:0], xs_c[:0], n_cand

    # Exact projected variance of 2D bilinear resampling along direction (ux, uy):
    # at fractional offsets (fx, fy), bilinear interpolation adds ux^2*fx*(1-fx) + uy^2*fy*(1-fy).
    fx_s = (sx_mat - 0.5) - torch.floor(sx_mat - 0.5)
    fy_s = (sy_mat - 0.5) - torch.floor(sy_mat - 0.5)
    var_bilin_pts = (ux_c[:, None] ** 2) * fx_s * (1.0 - fx_s) + (uy_c[:, None] ** 2) * fy_s * (1.0 - fy_s)
    var_bilin_mid = 0.5 * (var_bilin_pts[:, :-1] + var_bilin_pts[:, 1:])

    mu = (w_sup * mids[None, :]).sum(dim=1) / w_sum.clamp(min=K_EPS)
    var_s = (w_sup * (mids[None, :] - mu[:, None]) ** 2).sum(dim=1) / w_sum.clamp(min=K_EPS)
    var_bilin_eff = (w_sup * var_bilin_mid).sum(dim=1) / w_sum.clamp(min=K_EPS)
    var_deconv = (var_s - var_bilin_eff).clamp(min=0.0)

    good = good & torch.isfinite(var_deconv)
    return var_deconv[good], ys_c[good], xs_c[good], n_cand


def estimate_shutter_and_blur_length(
    image: torch.Tensor,
    motion: Union[torch.Tensor, Tuple[float, float]],
    *,
    edge_mask: Optional[torch.Tensor] = None,
    sc: Optional[float] = None,
    dt_frames: float = 1.0,
    max_blur_px: float = 32.0,
    min_speed_px: float = 1.0,
) -> ShutterBlurEstimate:
    """Estimate shutter duty `tau` in [0, 1] and directional motion-blur length along motion direction.

    Method ported from `fast_objects` (exact boxcar PSF second-moment law `L = sqrt(12 * Var)`
    and online median shutter ratio `tau = median(clamp(L / (|v| * dt), 0, 1))`) with orthogonal
    isotropic optical-defocus separation:
      - Samples 1D transects along the local image motion unit vector `u = v / |v|` across moving
        edges (`|u . n| >= 1/4`, orientation-invariant: avoids `cos(theta)` foreshortening).
      - Separately samples motion-parallel edges (`|u . n| <= 1/8`) along the orthogonal unit vector
        `u_perp = (-u_y, u_x)` where 1D directional motion blur adds ~0 variance, directly measuring
        the isotropic optical PSF variance `sigma_opt^2`.
      - Subtracts the exact projected isotropic optical variance `sigma_opt^2 / (u . n)^2` from each
        motion-crossing edge variance before applying `L_i = sqrt(12 * max(var_along - var_opt/(u.n)^2, 0))`.
      - Returns robust median `blur_length_px` and `shutter_tau = median(clamp(L_i / (|v_i|*dt), 0, 1))`
        plus dense `blur_length_map = shutter_tau * |v| * dt` for direct comparison in `rim_ramp`.
    """
    img = _as_chw(image)[0]  # luma plane (H, W)
    H, W = img.shape
    dev = img.device
    dt = max(_finite_float(dt_frames, 1.0), K_EPS)
    max_blur_eff = max(_finite_float(max_blur_px, 32.0), 1.0)
    min_speed_eff = max(_finite_float(min_speed_px, 1.0), K_EPS)

    if torch.is_tensor(motion):
        if motion.ndim == 1 and motion.numel() == 2:
            vx_v, vy_v = float(motion[0].item()), float(motion[1].item())
            v_field = torch.stack(
                [
                    torch.full((H, W), vx_v, dtype=torch.float32, device=dev),
                    torch.full((H, W), vy_v, dtype=torch.float32, device=dev),
                ],
                dim=0,
            )
        else:
            v_field = _match_flow_resolution(motion.to(dev), H, W)
    else:
        vx_v, vy_v = float(motion[0]), float(motion[1])
        v_field = torch.stack(
            [
                torch.full((H, W), vx_v, dtype=torch.float32, device=dev),
                torch.full((H, W), vy_v, dtype=torch.float32, device=dev),
            ],
            dim=0,
        )

    img_fin = torch.isfinite(img)
    v_fin = torch.isfinite(v_field).all(dim=0)
    nf_img_px = int((~img_fin).sum().item())
    nf_mot_px = int((~v_fin).sum().item())
    img_safe = torch.where(img_fin, img, torch.zeros_like(img))
    v_safe = torch.where(v_fin[None], v_field, torch.zeros_like(v_field))

    speed_raw = torch.hypot(v_safe[0], v_safe[1])
    v_fin = v_fin & torch.isfinite(speed_raw)
    v_safe = torch.where(v_fin[None], v_safe, torch.zeros_like(v_safe))
    speed = torch.where(v_fin, speed_raw, torch.zeros_like(speed_raw))
    u_vec = v_safe / speed.clamp(min=K_EPS)[None]
    u_perp_x = -u_vec[1]
    u_perp_y = u_vec[0]

    # Estimate luma noise std via full-frame spatial Laplacian MAD (Immerkaer 1996) when `sc` is None.
    # Uses strictly finite 5-tap Laplacian stencils and ALL valid pixels (never filtering out
    # zero-Laplacian flat background), floored at the quantization noise std delta / sqrt(12).
    if sc is not None and math.isfinite(float(sc)) and float(sc) > 0.0:
        sigma_diff = float(sc)
    else:
        fin_vals = img_safe[img_fin]
        img_span = float((fin_vals.max() - fin_vals.min()).item()) if fin_vals.numel() > 0 else 0.0
        quant_delta = (1.0 / 1023.0) if (math.isfinite(img_span) and img_span <= 2.0) else 1.0
        quant_floor = quant_delta * K_INV_SQRT12
        img_fin_f = img_fin.float()[None]
        lap_fin = (
            img_fin
            & (ops.shift(img_fin_f, 0, 1)[0] > 0.5)
            & (ops.shift(img_fin_f, 0, -1)[0] > 0.5)
            & (ops.shift(img_fin_f, 1, 0)[0] > 0.5)
            & (ops.shift(img_fin_f, -1, 0)[0] > 0.5)
        )
        lap = (
            ops.shift(img_safe[None], 0, 1)[0]
            + ops.shift(img_safe[None], 0, -1)[0]
            + ops.shift(img_safe[None], 1, 0)[0]
            + ops.shift(img_safe[None], -1, 0)[0]
            - 4.0 * img_safe
        ).abs()
        # Full-frame median |Laplacian| over finite stencils; std(Lap) = sqrt(20)*sigma_p, diff std = sqrt(2)*sigma_p.
        lap_valid = lap[lap_fin & torch.isfinite(lap)]
        mad_est = (
            float(lap_valid.median().item()) * K_MAD_TO_SIGMA * math.sqrt(2.0 / 20.0)
            if lap_valid.numel() > 0
            else 0.0
        )
        sigma_diff = max(mad_est if math.isfinite(mad_est) else 0.0, quant_floor)

    # Compute centered gradient and its projections along motion u and orthogonal axis u_perp.
    gx = 0.5 * (ops.shift(img_safe[None], 0, 1)[0] - ops.shift(img_safe[None], 0, -1)[0])
    gy = 0.5 * (ops.shift(img_safe[None], 1, 0)[0] - ops.shift(img_safe[None], -1, 0)[0])
    g_mag = torch.hypot(gx, gy)
    g_u = gx * u_vec[0] + gy * u_vec[1]
    g_p = gx * u_perp_x + gy * u_perp_y
    abs_gu = g_u.abs()
    abs_gp = g_p.abs()

    # Locate moving edge ridges along u (motion-crossing) and u_perp (motion-parallel optical baseline).
    grid = ops.get_grid(H, W, dev)
    gu_fwd = ops.bil(abs_gu[None], grid.X + u_vec[0], grid.Y + u_vec[1])[0]
    gu_bwd = ops.bil(abs_gu[None], grid.X - u_vec[0], grid.Y - u_vec[1])[0]
    is_local_ridge_u = (abs_gu >= 0.95 * torch.maximum(gu_fwd, gu_bwd)) & (abs_gu >= K_GROW_SIGMA * sigma_diff * 0.5)

    gp_fwd = ops.bil(abs_gp[None], grid.X + u_perp_x, grid.Y + u_perp_y)[0]
    gp_bwd = ops.bil(abs_gp[None], grid.X - u_perp_x, grid.Y - u_perp_y)[0]
    is_local_ridge_p = (abs_gp >= 0.95 * torch.maximum(gp_fwd, gp_bwd)) & (abs_gp >= K_GROW_SIGMA * sigma_diff * 0.5)

    half_span = max(3, int(math.ceil(min(max_blur_eff, float(min(H, W) // 3)))))
    # Minimal 2-px border margin for centered-gradient & 3-tap ridge validity; actual transect clipping
    # is enforced per edge against its measured support + 1-step stopping margin.
    valid_grad_interior = (
        (grid.X >= 2.0)
        & (grid.X <= float(W - 2))
        & (grid.Y >= 2.0)
        & (grid.Y <= float(H - 2))
    )
    base_cand = (
        valid_grad_interior
        & img_fin
        & v_fin
        & torch.isfinite(g_mag)
        & torch.isfinite(abs_gu)
        & torch.isfinite(abs_gp)
        & (speed >= min_speed_eff)
    )
    if edge_mask is not None:
        em, _ = _to_safe_bool_mask(edge_mask, dev, H, W)
        base_cand = base_cand & em

    cand_along = base_cand & (abs_gu >= K_EDGE_TANGENT_COS_MIN * g_mag) & is_local_ridge_u
    cand_perp = base_cand & (abs_gu <= K_EDGE_ORTHO_COS_MAX * g_mag) & is_local_ridge_p

    measured_map = torch.zeros((H, W), dtype=torch.float32, device=dev)
    empty_blur = torch.zeros((H, W), dtype=torch.float32, device=dev)
    valid_mask = torch.zeros((H, W), dtype=torch.bool, device=dev)

    var_along, ys_g, xs_g, n_edges = _measure_directional_edge_variances(
        img_safe, img_fin, u_vec[0], u_vec[1], cand_along, sigma_diff=sigma_diff, half_span=half_span
    )
    if n_edges == 0:
        return ShutterBlurEstimate(
            valid=False,
            abstain_reason="no_moving_edges",
            shutter_tau=0.0,
            blur_length_px=0.0,
            blur_length_map=empty_blur,
            measured_edge_blur_map=measured_map,
            valid_edge_mask=valid_mask,
            sample_count=0,
            diagnostics={
                "sigma_diff": sigma_diff,
                "half_span": half_span,
                "optical_var_estimated": False,
                "optical_var_px2": 0.0,
                "optical_sigma_px": 0.0,
                "perp_edge_samples": 0,
                "nonfinite_img_px": nf_img_px,
                "nonfinite_motion_px": nf_mot_px,
                "had_nonfinite_inputs": bool((nf_img_px + nf_mot_px) > 0),
            },
        )
    if var_along.numel() == 0:
        return ShutterBlurEstimate(
            valid=False,
            abstain_reason="no_valid_unclipped_ramps",
            shutter_tau=0.0,
            blur_length_px=0.0,
            blur_length_map=empty_blur,
            measured_edge_blur_map=measured_map,
            valid_edge_mask=valid_mask,
            sample_count=0,
            diagnostics={
                "sigma_diff": sigma_diff,
                "candidates": int(n_edges),
                "optical_var_estimated": False,
                "optical_var_px2": 0.0,
                "optical_sigma_px": 0.0,
                "perp_edge_samples": 0,
                "nonfinite_img_px": nf_img_px,
                "nonfinite_motion_px": nf_mot_px,
                "had_nonfinite_inputs": bool((nf_img_px + nf_mot_px) > 0),
            },
        )

    # Measure isotropic optical-defocus baseline variance on motion-parallel edges along u_perp
    # (require >= K_MIN_COMPONENT_AREA_HALF_PX = 4 valid orthogonal samples so isolated noise spikes
    # on a 1D edge never corrupt the baseline).
    var_perp, yp_g, xp_g, _ = _measure_directional_edge_variances(
        img_safe, img_fin, u_perp_x, u_perp_y, cand_perp, sigma_diff=sigma_diff, half_span=half_span
    )
    n_perp_valid = int(var_perp.numel())
    has_perp_opt = n_perp_valid >= K_MIN_COMPONENT_AREA_HALF_PX
    if has_perp_opt:
        cos_pn = (abs_gp[yp_g, xp_g] / g_mag[yp_g, xp_g].clamp(min=K_EPS)).clamp(min=K_EDGE_TANGENT_COS_MIN, max=1.0)
        var_opt_est = float((var_perp * (cos_pn ** 2)).median().item())
        if not math.isfinite(var_opt_est) or var_opt_est < 0.0:
            var_opt_est = 0.0
            has_perp_opt = False
    else:
        var_opt_est = 0.0

    # Orthogonal variance deconvolution: Var_along(n) = sigma_opt^2 / (u . n)^2 + L^2 / 12.
    cos_un = (abs_gu[ys_g, xs_g] / g_mag[ys_g, xs_g].clamp(min=K_EPS)).clamp(min=K_EDGE_TANGENT_COS_MIN, max=1.0)
    var_motion = (var_along - (var_opt_est / (cos_un ** 2))).clamp(min=0.0)
    l_good = torch.sqrt((K_BOXCAR_VAR_FACTOR * var_motion).clamp(min=0.0))

    fin_l = torch.isfinite(l_good)
    if not bool(fin_l.any()):
        return ShutterBlurEstimate(
            valid=False,
            abstain_reason="no_valid_unclipped_ramps",
            shutter_tau=0.0,
            blur_length_px=0.0,
            blur_length_map=empty_blur,
            measured_edge_blur_map=measured_map,
            valid_edge_mask=valid_mask,
            sample_count=0,
            diagnostics={
                "sigma_diff": sigma_diff,
                "candidates": int(n_edges),
                "optical_var_estimated": bool(has_perp_opt),
                "optical_var_px2": float(var_opt_est),
                "optical_sigma_px": float(math.sqrt(max(0.0, var_opt_est))),
                "perp_edge_samples": n_perp_valid,
                "nonfinite_img_px": nf_img_px,
                "nonfinite_motion_px": nf_mot_px,
                "had_nonfinite_inputs": bool((nf_img_px + nf_mot_px) > 0),
            },
        )

    ys_g = ys_g[fin_l]
    xs_g = xs_g[fin_l]
    l_good = l_good[fin_l]
    spd_good = speed[ys_g, xs_g]
    disp_good = (spd_good * dt).clamp(min=K_EPS)
    tau_good = (l_good / disp_good).clamp(0.0, 1.0)

    valid_mask[ys_g, xs_g] = True
    measured_map[ys_g, xs_g] = l_good

    shutter_tau = float(tau_good.median().item())
    blur_len_med = float(l_good.median().item())
    blur_raw = (shutter_tau * speed * dt).clamp(min=0.0, max=max_blur_eff)
    blur_map = torch.where(v_fin & torch.isfinite(blur_raw), blur_raw, empty_blur)

    return ShutterBlurEstimate(
        valid=True,
        abstain_reason="none",
        shutter_tau=shutter_tau,
        blur_length_px=blur_len_med,
        blur_length_map=blur_map,
        measured_edge_blur_map=measured_map,
        valid_edge_mask=valid_mask,
        sample_count=int(l_good.numel()),
        diagnostics={
            "sigma_diff": sigma_diff,
            "candidates": int(n_edges),
            "valid_samples": int(l_good.numel()),
            "optical_var_estimated": bool(has_perp_opt),
            "optical_var_px2": float(var_opt_est),
            "optical_sigma_px": float(math.sqrt(max(0.0, var_opt_est))),
            "perp_edge_samples": n_perp_valid,
            "blur_p25": float(torch.quantile(l_good, 0.25).item()),
            "blur_p75": float(torch.quantile(l_good, 0.75).item()),
            "tau_p25": float(torch.quantile(tau_good, 0.25).item()),
            "tau_p75": float(torch.quantile(tau_good, 0.75).item()),
            "nonfinite_img_px": nf_img_px,
            "nonfinite_motion_px": nf_mot_px,
            "had_nonfinite_inputs": bool((nf_img_px + nf_mot_px) > 0),
        },
    )
