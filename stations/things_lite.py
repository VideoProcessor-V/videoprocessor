"""things_lite.py: Fast GPU-native 5-step stand-in for Stations 3 & 4 (Rev 2 + Entry #25).

Fixed-round, pure-PyTorch implementation designed to run identically on CPU and CUDA
without host/device NumPy syncs, variable-iteration loops, clip names, place IDs,
or hardcoded image sizes.

Five fixed-round steps:
  1. Thing vs. Scene (8-px full-res / 4-px half-res cells) with `9x9` regional-median
     fallback when camera motion is absent.
  2. Connected Things (`thing_id`, 8-px cells) via 4-connected motion similarity and
     `R = 12` fixed rounds of local min-label + tree hooking + pointer jumping (`id = id[id]`),
     emitting chaining-drift diagnostics (top-K largest pieces with area and motion spread).
  3. Thing Motion (`ma, mb`, cells -> half-res): strictly non-rigid inside same `thing_id`
     (`scene = weight 0`), 2 fixed outlier rounds vs `3x3` & `7x7` same-ID median, fixed
     6-level coarse-to-fine same-ID pyramid refill, 2 separable `5x5` same-ID smooth passes,
     4-step rim extension, and same-ID bilinear upsampling.
  4. Outline Refinement on sparse `16x16` full-res (`8x8` half-res) active tiles ONLY,
     capped at 25% pool with visible overflow counter: `<= 4` unique candidates from `3x3`
     cells scored by `5x5` edge-weighted photometric match; Entry #25 #2 unseen-everywhere
     `unknown` guard (`> 3.0 * sc * scale`, no bad argmin, rim continuation else scene);
     Entry #25 #1 isolated-pixel-only cleanup (NO `3x3` majority passes; 1-3 px thin lines
     survive 100% intact).
  5. Front / Behind Order on sparse outline tiles: colour-blind motion-boundary carry
     (`k+1` and `k-1`) per side; undecided (neither, both, OOB, black bar) defaults to
     thing-before-scene and marks `undecided_order` visibly for Station 7.
"""
from __future__ import annotations

import math
from dataclasses import dataclass, field
from typing import Any, Dict, List, Optional, Sequence, Tuple

import torch
import torch.nn.functional as Fn

from contracts import (
    FrameCutState,
    FrameThingMotion,
    MotionInOutput,
    ThingMotionOutput,
    ThingsOrderOutput,
    TimeOutput,
)
import ops

# ==============================================================================
# Card Metadata & Derived Contract Constants (Rule 1: zero invented constants)
# ==============================================================================
CARD_FORM: str = "outline tiles"
CARD_MS_EST: float = 1.3
CARD_MS_BASIS: str = (
    "5 fixed-round GPU steps on 8-px cells, half-res thing motion, and <=25% sparse "
    "16x16 full-res outline tiles (~1.18-1.38 ms/film frame est.)"
)
THINGS_LITE_CONTRACT_META: Dict[str, Any] = {
    "card_form": CARD_FORM,
    "card_ms_est": CARD_MS_EST,
    "card_ms_basis": CARD_MS_BASIS,
}

# Structural grid ratios (dimensionless, resolution-agnostic)
CELL_HALF_PX: int = 4                      # Matches ops.get_grid: HC = H // 4, WC = W // 4
CELL_FULL_PX: int = 2 * CELL_HALF_PX       # 8 full-res px per cell
TILE_CELLS: int = 2                        # 2x2 cells per outline tile
TILE_HALF_PX: int = TILE_CELLS * CELL_HALF_PX  # 8 half-res px per tile
TILE_FULL_PX: int = TILE_CELLS * CELL_FULL_PX  # 16 full-res px per tile
DEFAULT_TILE_POOL_CAP_FRAC: float = 0.25   # Rev 2 contract: 25% active tile pool cap

# Step 1 constants (Rev 2 spec + ops.OWNER_P0 + station7 MATCHER_TRUST_MID)
DEPTH_RATIO: float = float(ops.OWNER_P0["lr"])   # 0.04 relative depth/parallax allowance
SCENE_HYST_FRAC: float = 0.75                    # Rev 2 hysteresis: Scene <= 0.75 * (e_c + depth_step)
TRUST_MIN: float = 0.5                           # Exact midpoint of [0, 1] matcher trust
NO_CAM_MEDIAN_K: int = 9                         # 9x9-cell regional median when no camera

# Step 2 constants (Rev 2 spec + Entry #25 #4: owner.py limits 2.2, 0.04 scaled by threshold_scale)
MOTION_LINK_BASE: float = 2.2                    # Entry #25 #4 half-px base motion similarity
MOTION_LINK_REL: float = float(ops.OWNER_P0["lr"])  # 0.04 relative motion similarity
CONNECT_ROUNDS: int = 12                         # Fixed R = 12 min-label + pointer-jump rounds

# Step 3 constants (Rev 2 spec: fixed rounds, zero variable iteration)
OUTLIER_ROUNDS: int = 2                          # 2 fixed outlier rounds vs 3x3 & 7x7 same-ID median
OUTLIER_MIN_3X3: int = 3                         # Minimum same-ID cells in 3x3 for meaningful median
OUTLIER_MIN_7X7: int = 5                         # Minimum same-ID cells in 7x7 for meaningful median
PYRAMID_LEVELS: int = 6                          # Fixed 6-level coarse-to-fine same-ID pyramid
SMOOTH_PASSES: int = 2                           # 2 separable 5x5 same-ID smooth passes
RIM_EXTEND_STEPS: int = 4                        # 4-step rim extension outside thing support
# Exact 4th-order Pascal binomial weights C(4, k) / 2^4 for separable 5x5 smoothing
BINOM5_WEIGHTS: Tuple[float, ...] = (1.0 / 16.0, 4.0 / 16.0, 6.0 / 16.0, 4.0 / 16.0, 1.0 / 16.0)

# Step 4 constants (Rev 2 spec + Entry #25 #1 & #2 + ops.OWNER_P0)
MAX_TILE_CANDS: int = 4                          # <= 4 unique candidates from 3x3 cell neighborhood
EDGE_WEIGHT_SIGMA_MULT: float = 2.0              # w = exp(-|I_c - I_nb| / (2 * sc))
UNSEEN_NOISE_MULT: float = float(ops.OWNER_P0["cap"])  # 3.0 * sc * scale unseen-everywhere cutoff
RIM_CONT_ROUNDS: int = CELL_FULL_PX              # 1-cell (8 full-res px) fixed rim-continuation reach for unknown pixels
PATCH_MIN_INBOUNDS_FRAC: float = 0.25            # Minimum in-bounds weight fraction for valid match
ISOLATED_SENTINEL: int = -999                    # Out-of-bounds sentinel (never matches label >= 0)

# Step 5 constants (Rev 2 spec + ops.OWN_PLAIN_D0["lev"] = 0.3)
ORDER_DECIDED_LEV: float = float(ops.OWN_PLAIN_D0["lev"])  # 0.3 order decision margin (matches Station 7)
UNDECIDED_DEFAULT_Q: float = 0.5 * ORDER_DECIDED_LEV       # +0.15: >0 (thing-before-scene) & <0.3 (undecided)
# 1 half-px = 2 full-res px boundary carry radius, strictly below half of MOTION_LINK_BASE (2.2 half-px)
CARRY_OUTLINE_TOL_PX4: int = 2
# Minimum decided normal-edge pixel support required to decide a pair when excluding tangential ties:
# derived from CELL_HALF_PX (4 full-res px = half of one 8-px cell, matching two 2-px thin-bar ends).
MIN_ORDER_NORMAL_EDGES: int = CELL_HALF_PX

# 10-bit dark-bar heuristic constants (exact contract from station3_things_order.py & pipeline.py)
BAR_RANGE_LIMIT_10B: float = 16.0
BAR_MEAN_LIMIT_10B: float = 96.0
BAR_MAX_AREA_FRAC: float = 0.6

# Numerical singularity floor (Rule 1: strictly numerical)
_EPS: float = 1e-6


# ==============================================================================
# Result Dataclasses
# ==============================================================================
@dataclass
class PieceDriftStat:
    """Chaining-drift diagnostic record for one connected thing component (Entry #25 #3)."""

    thing_id: int
    cell_count: int
    pixel_area_half: int
    pixel_area_full: int
    area_pct: float
    spread_max_min: float     # sqrt((vx_max-vx_min)^2 + (vy_max-vy_min)^2) in half-px
    spread_p95_p05: float     # sqrt((p95_vx-p05_vx)^2 + (p95_vy-p05_vy)^2) in half-px
    speed_max_min: float      # max(||v||) - min(||v||) in half-px
    speed_p95_p05: float      # p95(||v||) - p05(||v||) in half-px
    vx_span: float
    vy_span: float
    mean_vx: float
    mean_vy: float


@dataclass
class Step1Result:
    """Output of Step 1 — Thing vs. Scene (8-px cells)."""

    is_thing: torch.Tensor        # (HC, WC) bool
    is_scene: torch.Tensor        # (HC, WC) bool
    is_unsure: torch.Tensor       # (HC, WC) bool
    v_cam: torch.Tensor           # (2, HC, WC) float32
    used_regional_median: bool
    diff_norm: torch.Tensor       # (HC, WC) float32
    thresh: torch.Tensor          # (HC, WC) float32


@dataclass
class Step2Result:
    """Output of Step 2 — Connected Things (`thing_id`, 8-px cells)."""

    thing_id: torch.Tensor                 # (HC, WC) int64 (0 = scene/unsure, >0 = connected ID)
    num_pieces: int
    largest_pieces: List[PieceDriftStat]   # Top-K largest connected pieces (Entry #25 #3)
    rounds: int = CONNECT_ROUNDS


@dataclass
class Step3Result:
    """Output of Step 3 — Non-Rigid Thing Motion (`ma, mb`, cells -> half-res)."""

    ma: torch.Tensor              # (2, H, W) float32 half-res smooth thing motion -> i+1
    mb: torch.Tensor              # (2, H, W) float32 half-res smooth thing motion -> i-1
    ma_cell: torch.Tensor         # (2, HC, WC) float32 smoothed + rim-extended cell motion -> i+1
    mb_cell: torch.Tensor         # (2, HC, WC) float32 smoothed + rim-extended cell motion -> i-1
    ext_id: torch.Tensor          # (HC, WC) int64 rim-extended thing IDs
    rejected_mask: torch.Tensor   # (HC, WC) bool cells rejected in 2 outlier rounds
    thrown_pct: float


@dataclass
class Step4Result:
    """Output of Step 4 — Sparse Outline Refinement (`16x16` full-res active tiles)."""

    label4: torch.Tensor               # (H4, W4) int64 refined full-res label (0 = scene, >0 = thing_id)
    fg4_pre_pull: torch.Tensor         # (H4, W4) bool (label4 > 0)
    unknown4: torch.Tensor             # (H4, W4) bool Entry #25 #2 unseen-everywhere mark
    active_tile_mask: torch.Tensor     # (HT, WT) bool allocated active tiles
    all_active_tile_mask: torch.Tensor # (HT, WT) bool all candidate active tiles before pool cap
    overflow_tile_mask: torch.Tensor   # (HT, WT) bool active tiles dropped by pool cap
    active_tile_count: int
    total_active_tile_count: int
    tile_pool_cap: int
    tile_overflow_count: int
    unknown_pct: float
    isolated_removed_count: int


@dataclass
class Step5Result:
    """Output of Step 5 — Colour-Blind Front / Behind Order (sparse outline tiles)."""

    q_cell: torch.Tensor                 # (HC, WC) float32 thing-vs-scene order (>0 thing front, <0 scene front)
    order_map4: torch.Tensor             # (H4, W4) float32 per-pixel order map on active outline tiles
    undecided_order4: torch.Tensor       # (H4, W4) bool visible undecided mark for Station 7
    undecided_order_pct: float
    decided_front_tiles: int
    decided_back_tiles: int
    undecided_tiles: int
    pair_orders: Dict[Tuple[int, int], float] = field(default_factory=dict)


@dataclass
class ThingsLiteFrameOutput:
    """Per-frame output matching exact Station 3 & 4 contracts plus Rev 2 diagnostics."""

    frame_idx: int
    step1: Step1Result
    step2: Step2Result
    step3: Step3Result
    step4: Step4Result
    step5: Step5Result
    cut_state: FrameCutState
    thing_motion: FrameThingMotion
    fg_zone_un: Tuple[torch.Tensor, torch.Tensor, torch.Tensor]
    fg4_pre_pull: torch.Tensor
    ma_mb: Tuple[torch.Tensor, torch.Tensor]
    thing_id: torch.Tensor          # (HC, WC) int64 cell-level thing IDs
    T_mat: torch.Tensor             # (H, W) int64 half-res thing map
    undecided_order: torch.Tensor   # (H4, W4) bool
    unknown: torch.Tensor           # (H4, W4) bool
    card_form: str = CARD_FORM
    card_ms_est: float = CARD_MS_EST
    diagnostics: Dict[str, Any] = field(default_factory=dict)


@dataclass
class ThingsLiteStationsOutput:
    """Drop-in Stations 3 & 4 container compatible with Stations 5, 6, and 7."""

    things_out: ThingsOrderOutput
    thing_motion_out: ThingMotionOutput
    frames: Dict[int, ThingsLiteFrameOutput]
    card_form: str = CARD_FORM
    card_ms_est: float = CARD_MS_EST
    diagnostics: Dict[str, Any] = field(default_factory=dict)


# ==============================================================================
# Helpers (Pure PyTorch, Device- and Size-Agnostic)
# ==============================================================================
def _validate_scale(threshold_scale: float) -> float:
    scale = float(threshold_scale)
    if (not math.isfinite(scale)) or scale <= 0.0:
        raise ValueError(f"threshold_scale must be finite and > 0, got {threshold_scale!r}")
    return scale


def detect_dark_bars_half(Y4: torch.Tensor) -> Tuple[torch.Tensor, float]:
    """Pure-PyTorch dark-border bar mask matching station3_things_order.py / pipeline.py."""
    Yh = Fn.avg_pool2d(Y4[None, None].float(), 2)[0, 0]
    dark = lambda z: (z.amax(-1) - z.amin(-1) < BAR_RANGE_LIMIT_10B) & (z.mean(-1) < BAR_MEAN_LIMIT_10B)
    run_cum = lambda q: torch.cummin(q.int(), 0).values.bool()
    r_ = dark(Yh)
    c_ = dark(Yh.T)
    r_ = run_cum(r_) | run_cum(r_.flip(0)).flip(0)
    c_ = run_cum(c_) | run_cum(c_.flip(0)).flip(0)
    bar = r_[:, None] | c_[None]
    if float(bar.float().mean()) >= BAR_MAX_AREA_FRAC:
        bar = torch.zeros_like(bar)
    barp = 100.0 * float(bar.float().mean())
    return bar, barp


def estimate_noise_scale(
    I_half: torch.Tensor,
    J_half: Optional[torch.Tensor],
    K_half: Optional[torch.Tensor],
    va_cell: Optional[torch.Tensor],
    vb_cell: Optional[torch.Tensor],
    grid: ops.Grid,
) -> float:
    """Estimate photometric noise scale `sc` using exact ops.OWNER_P0 floor + k * median_residual."""
    floor_v = float(ops.OWNER_P0["floor"])
    k_v = float(ops.OWNER_P0["k"])
    H, W, dev = grid.H, grid.W, I_half.device
    d_min: Optional[torch.Tensor] = None
    for M, v_c in ((J_half, va_cell), (K_half, vb_cell)):
        if M is None or v_c is None:
            continue
        v_h = ops.u4(v_c.to(dev).float())[:, :H, :W]
        if v_h.shape[-2:] != (H, W):
            v_h = Fn.interpolate(v_c.to(dev).float()[None], size=(H, W), mode="nearest")[0]
        x = grid.X + v_h[0]
        y = grid.Y + v_h[1]
        ins = (x > 0.0) & (x < float(W)) & (y > 0.0) & (y < float(H)) & torch.isfinite(x) & torch.isfinite(y)
        x_s = torch.where(ins, x, grid.X)
        y_s = torch.where(ins, y, grid.Y)
        q = ops.bil(M.to(dev).float(), x_s, y_s)
        d = ((I_half.float() - q).abs() * grid.WT).sum(0)
        d = torch.where(ins, d, torch.full_like(d, float("nan")))
        d_min = d if d_min is None else torch.fmin(d_min, d)
    if d_min is None:
        return floor_v
    sampled = d_min[::CELL_HALF_PX, ::CELL_HALF_PX]
    finite = sampled[torch.isfinite(sampled)]
    if finite.numel() == 0:
        return floor_v
    noise = float(finite.median())
    if not math.isfinite(noise):
        return floor_v
    return floor_v + k_v * max(0.0, noise)


def _regional_median_2d(v_c: torch.Tensor, k: int = NO_CAM_MEDIAN_K) -> torch.Tensor:
    """Compute exact k x k regional median of a (2, HC, WC) vector field (pure PyTorch, NaN-safe)."""
    _, hc, wc = v_c.shape
    pad = k // 2
    out_ch = []
    for c_idx in range(2):
        ch = v_c[c_idx : c_idx + 1]  # (1, hc, wc)
        ch_pad = Fn.pad(ch[None], (pad, pad, pad, pad), mode="replicate")  # (1, 1, hc+2p, wc+2p)
        patches = Fn.unfold(ch_pad, kernel_size=k)[0]  # (k*k, hc*wc)
        patches = torch.where(torch.isfinite(patches), patches, torch.full_like(patches, float("nan")))
        med = torch.nanmedian(patches, dim=0).values.reshape(hc, wc)
        med = torch.nan_to_num(med, nan=0.0, posinf=0.0, neginf=0.0)
        out_ch.append(med)
    return torch.stack(out_ch, dim=0)


def _shift_int64_const(z: torch.Tensor, dy: int, dx: int, fill_value: int) -> torch.Tensor:
    """Shift a 2D int64 tensor by (dy, dx) with constant out-of-bounds fill (pure PyTorch)."""
    h, w = z.shape
    m = max(abs(dy), abs(dx))
    if m == 0:
        return z
    padded = Fn.pad(z[None, None], (m, m, m, m), mode="constant", value=fill_value)[0, 0]
    return padded[m + dy : m + dy + h, m + dx : m + dx + w]


def _shift_bool_false(z: torch.Tensor, dy: int, dx: int) -> torch.Tensor:
    """Shift a 2D bool tensor by (dy, dx) with False out-of-bounds fill."""
    h, w = z.shape
    m = max(abs(dy), abs(dx))
    if m == 0:
        return z
    padded = Fn.pad(z[None, None].to(torch.uint8), (m, m, m, m), mode="constant", value=0)[0, 0]
    return padded[m + dy : m + dy + h, m + dx : m + dx + w] > 0


def _shift_float_zero(z: torch.Tensor, dy: int, dx: int) -> torch.Tensor:
    """Shift a (C, H, W) float tensor by (dy, dx) with 0.0 out-of-bounds fill."""
    _, h, w = z.shape
    m = max(abs(dy), abs(dx))
    if m == 0:
        return z
    padded = Fn.pad(z[None], (m, m, m, m), mode="constant", value=0.0)[0]
    return padded[:, m + dy : m + dy + h, m + dx : m + dx + w]


def _sample_plane_at_coords(
    plane_chw: torch.Tensor,
    fx: torch.Tensor,
    fy: torch.Tensor,
    w4: int,
    h4: int,
) -> torch.Tensor:
    """Bilinear sample (C, H_in, W_in) at full-res align_corners=False pixel coords (fx, fy)."""
    gx = (fx + 0.5) * (2.0 / float(w4)) - 1.0
    gy = (fy + 0.5) * (2.0 / float(h4)) - 1.0
    grid = torch.stack([gx, gy], dim=-1)  # (..., 2)
    orig_shape = fx.shape
    grid_4d = grid.reshape(1, 1, -1, 2)
    sampled = Fn.grid_sample(
        plane_chw[None],
        grid_4d,
        mode="bilinear",
        padding_mode="border",
        align_corners=False,
    )
    return sampled[0, :, 0, :].reshape(plane_chw.shape[0], *orig_shape)


# ==============================================================================
# Step 1 — Thing vs. Scene (8-px cells)
# ==============================================================================
def step1_thing_vs_scene(
    v_c: torch.Tensor,
    v_cam: Optional[torch.Tensor],
    e_c: Optional[torch.Tensor],
    trust: Optional[torch.Tensor],
    *,
    threshold_scale: float = 1.0,
    bar_cell: Optional[torch.Tensor] = None,
) -> Step1Result:
    """Step 1: Classify 8-px cells into Thing, Scene, or Unsure.

    Rule (Rev 2 + Entry #25 #4):
      - Without camera (`v_cam is None`): use `9x9`-cell regional median of `v_c`.
      - `depth_step = 0.04 * threshold_scale * ||v_cam||`
      - `thresh = e_c + depth_step` (default `e_c = 2.2 * threshold_scale` when omitted)
      - Thing  iff trusted (`trust >= 0.5`) and `||v_c - v_cam|| > thresh`
      - Scene  iff trusted (`trust >= 0.5`) and `||v_c - v_cam|| <= 0.75 * thresh`
      - Unsure otherwise (hysteresis band, `trust < 0.5`, or non-finite inputs)
    """
    scale = _validate_scale(threshold_scale)
    dev = v_c.device
    v_f = v_c.float()
    if v_f.ndim != 3 or v_f.shape[0] != 2:
        raise ValueError(f"v_c must have shape (2, HC, WC), got {tuple(v_f.shape)}")
    hc, wc = v_f.shape[-2:]

    used_med = v_cam is None
    if v_cam is None:
        v_cam_f = _regional_median_2d(v_f, k=NO_CAM_MEDIAN_K)
    else:
        v_cam_f = v_cam.to(dev).float()
        if v_cam_f.shape != (2, hc, wc):
            raise ValueError(f"v_cam must have shape {(2, hc, wc)}, got {tuple(v_cam_f.shape)}")

    if e_c is None:
        e_c_f = torch.full((hc, wc), MOTION_LINK_BASE * scale, dtype=torch.float32, device=dev)
    elif torch.is_tensor(e_c):
        e_c_f = e_c.to(dev).float()
        if e_c_f.ndim == 0:
            e_c_f = e_c_f.expand(hc, wc)
        elif e_c_f.shape != (hc, wc):
            raise ValueError(f"e_c must have shape {(hc, wc)}, got {tuple(e_c_f.shape)}")
    else:
        e_c_f = torch.full((hc, wc), float(e_c), dtype=torch.float32, device=dev)

    if trust is None:
        trust_f = torch.ones((hc, wc), dtype=torch.float32, device=dev)
    else:
        trust_f = trust.to(dev).float()
        if trust_f.shape != (hc, wc):
            raise ValueError(f"trust must have shape {(hc, wc)}, got {tuple(trust_f.shape)}")

    cam_finite = torch.isfinite(v_cam_f[0]) & torch.isfinite(v_cam_f[1])
    cam_own_safe = torch.where(cam_finite[None], v_cam_f, torch.zeros_like(v_cam_f))

    finite_mask = (
        torch.isfinite(v_f[0])
        & torch.isfinite(v_f[1])
        & cam_finite
        & torch.isfinite(e_c_f)
        & torch.isfinite(trust_f)
    )
    v_safe = torch.where(finite_mask[None], v_f, torch.zeros_like(v_f))
    cam_safe = torch.where(finite_mask[None], v_cam_f, torch.zeros_like(v_cam_f))
    e_safe = torch.where(finite_mask, e_c_f.clamp(min=0.0), torch.zeros_like(e_c_f))

    cam_mag = cam_safe.norm(dim=0)
    depth_step = DEPTH_RATIO * scale * cam_mag
    thresh = e_safe + depth_step
    diff_norm = (v_safe - cam_safe).norm(dim=0)

    trusted = finite_mask & (trust_f >= TRUST_MIN)
    is_thing = trusted & (diff_norm > thresh)
    is_scene = trusted & (diff_norm <= SCENE_HYST_FRAC * thresh)
    is_unsure = (~is_thing) & (~is_scene)

    if bar_cell is not None:
        bar_b = bar_cell.to(dev).bool()
        is_thing = is_thing & (~bar_b)
        is_unsure = is_unsure & (~bar_b)
        is_scene = is_scene | bar_b

    return Step1Result(
        is_thing=is_thing,
        is_scene=is_scene,
        is_unsure=is_unsure,
        v_cam=cam_own_safe,
        used_regional_median=used_med,
        diff_norm=diff_norm,
        thresh=thresh,
    )


# ==============================================================================
# Step 2 — Connected Things (`thing_id`, 8-px cells, R = 12 fixed rounds)
# ==============================================================================
def compute_chaining_drift_stats(
    thing_id: torch.Tensor,
    v_c: torch.Tensor,
    *,
    top_k: int = 10,
) -> List[PieceDriftStat]:
    """Compute Entry #25 #3 chaining-drift diagnostics for top-K largest connected pieces."""
    hc, wc = thing_id.shape[-2:]
    total_cells = max(1, hc * wc)
    pos_mask = (thing_id > 0) & torch.isfinite(v_c[0]) & torch.isfinite(v_c[1])
    if not bool(pos_mask.any()):
        return []

    ids_pos = thing_id[pos_mask]
    # torch.unique returns uniq_ids sorted strictly ascending; stable-sorting counts descending
    # preserves ascending thing_id tie-break with zero int64 overflow even at INT64_MAX.
    uniq_ids, counts = torch.unique(ids_pos, return_counts=True)
    order = torch.argsort(counts, descending=True, stable=True)
    k_eff = min(int(top_k), int(order.numel()))

    vx_all = v_c[0].float()
    vy_all = v_c[1].float()
    stats: List[PieceDriftStat] = []
    for idx in range(k_eff):
        sel = int(order[idx].item())
        tid = int(uniq_ids[sel].item())
        cnt = int(counts[sel].item())
        m = pos_mask & (thing_id == tid)
        vx = vx_all[m]
        vy = vy_all[m]
        spd = torch.sqrt(vx * vx + vy * vy)

        vx_span = float(vx.max() - vx.min())
        vy_span = float(vy.max() - vy.min())
        spread_max_min = math.hypot(vx_span, vy_span)

        if cnt >= 2:
            q_vx = torch.quantile(vx, torch.tensor([0.05, 0.95], device=vx.device, dtype=torch.float32))
            q_vy = torch.quantile(vy, torch.tensor([0.05, 0.95], device=vy.device, dtype=torch.float32))
            q_sp = torch.quantile(spd, torch.tensor([0.05, 0.95], device=spd.device, dtype=torch.float32))
            spread_p95_p05 = math.hypot(float(q_vx[1] - q_vx[0]), float(q_vy[1] - q_vy[0]))
            speed_p95_p05 = float(q_sp[1] - q_sp[0])
        else:
            spread_p95_p05 = 0.0
            speed_p95_p05 = 0.0

        speed_max_min = float(spd.max() - spd.min())
        stats.append(
            PieceDriftStat(
                thing_id=tid,
                cell_count=cnt,
                pixel_area_half=cnt * (CELL_HALF_PX * CELL_HALF_PX),
                pixel_area_full=cnt * (CELL_FULL_PX * CELL_FULL_PX),
                area_pct=100.0 * float(cnt) / float(total_cells),
                spread_max_min=spread_max_min,
                spread_p95_p05=spread_p95_p05,
                speed_max_min=speed_max_min,
                speed_p95_p05=speed_p95_p05,
                vx_span=vx_span,
                vy_span=vy_span,
                mean_vx=float(vx.mean()),
                mean_vy=float(vy.mean()),
            )
        )
    return stats


def step2_connected_things(
    v_c: torch.Tensor,
    thing_mask: torch.Tensor,
    *,
    threshold_scale: float = 1.0,
    rounds: int = CONNECT_ROUNDS,
    top_k: int = 10,
) -> Step2Result:
    """Step 2: 4-connected motion similarity labeling with fixed R=12 min-label + pointer-jump rounds.

    Two 4-connected thing cells link iff:
      ||v_i - v_j|| <= (2.2 + 0.04 * min(||v_i||, ||v_j||)) * threshold_scale
    """
    scale = _validate_scale(threshold_scale)
    dev = v_c.device
    v_f = v_c.float()
    hc, wc = thing_mask.shape[-2:]
    n_cells = hc * wc

    finite = torch.isfinite(v_f[0]) & torch.isfinite(v_f[1])
    active = thing_mask.to(dev).bool() & finite
    if not bool(active.any()):
        zero_id = torch.zeros((hc, wc), dtype=torch.int64, device=dev)
        return Step2Result(thing_id=zero_id, num_pieces=0, largest_pieces=[], rounds=int(rounds))

    v_safe = torch.where(active[None], v_f, torch.zeros_like(v_f))
    v_mag = v_safe.norm(dim=0)

    # Precompute symmetric 4-connected edge links once before fixed rounds
    def _edge_link(va_1: torch.Tensor, vb_1: torch.Tensor, ma_1: torch.Tensor, mb_1: torch.Tensor, on_a: torch.Tensor, on_b: torch.Tensor) -> torch.Tensor:
        diff = (va_1 - vb_1).norm(dim=0)
        lim = (MOTION_LINK_BASE + MOTION_LINK_REL * torch.minimum(ma_1, mb_1)) * scale
        return on_a & on_b & (diff <= lim)

    link_up = torch.zeros((hc, wc), dtype=torch.bool, device=dev)
    link_dn = torch.zeros((hc, wc), dtype=torch.bool, device=dev)
    link_lt = torch.zeros((hc, wc), dtype=torch.bool, device=dev)
    link_rt = torch.zeros((hc, wc), dtype=torch.bool, device=dev)

    if hc > 1:
        v_edge = _edge_link(v_safe[:, 1:, :], v_safe[:, :-1, :], v_mag[1:, :], v_mag[:-1, :], active[1:, :], active[:-1, :])
        link_up[1:, :] = v_edge
        link_dn[:-1, :] = v_edge
    if wc > 1:
        h_edge = _edge_link(v_safe[:, :, 1:], v_safe[:, :, :-1], v_mag[:, 1:], v_mag[:, :-1], active[:, 1:], active[:, :-1])
        link_lt[:, 1:] = h_edge
        link_rt[:, :-1] = h_edge

    # 1-based canonical cell IDs in [1..N]; 0 strictly reserved for scene/unsure
    active_flat = active.reshape(-1)
    parent = torch.zeros((n_cells + 1,), dtype=torch.int64, device=dev)
    flat_1based = torch.arange(1, n_cells + 1, dtype=torch.int64, device=dev)
    parent[1:] = torch.where(active_flat, flat_1based, torch.zeros_like(flat_1based))

    sentinel = n_cells + 1
    sent_t = torch.full((hc, wc), sentinel, dtype=torch.int64, device=dev)

    # Fixed R rounds: local 4-neighbor min-label + monotone tree hooking + pointer jumping (id = id[id])
    for _ in range(int(rounds)):
        lbl = parent[1:].reshape(hc, wc)
        nb_min = torch.where(active, lbl, sent_t)

        if hc > 1:
            up_v = torch.where(link_up[1:, :], lbl[:-1, :], sent_t[1:, :])
            nb_min[1:, :] = torch.minimum(nb_min[1:, :], up_v)
            dn_v = torch.where(link_dn[:-1, :], lbl[1:, :], sent_t[:-1, :])
            nb_min[:-1, :] = torch.minimum(nb_min[:-1, :], dn_v)
        if wc > 1:
            lt_v = torch.where(link_lt[:, 1:], lbl[:, :-1], sent_t[:, 1:])
            nb_min[:, 1:] = torch.minimum(nb_min[:, 1:], lt_v)
            rt_v = torch.where(link_rt[:, :-1], lbl[:, 1:], sent_t[:, :-1])
            nb_min[:, :-1] = torch.minimum(nb_min[:, :-1], rt_v)

        lbl_flat = lbl.reshape(-1)
        nb_flat = nb_min.reshape(-1)
        improved = active_flat & (nb_flat < lbl_flat)

        p_next = parent.clone()
        # Local min-label update
        p_next[1:] = torch.where(improved, nb_flat, p_next[1:])
        # Strictly-decreasing monotone root hook (acyclic: new_min < old_root <= u; zero host sync)
        old_roots = torch.where(improved, lbl_flat, torch.zeros_like(lbl_flat))
        new_mins = torch.where(improved, nb_flat, torch.zeros_like(nb_flat))
        p_next.scatter_reduce_(0, old_roots, new_mins, reduce="amin", include_self=True)
        p_next[0] = 0
        # Pointer jumping: id = id[id] (two jumps compress simultaneous multi-hop hooks cleanly)
        parent = p_next[p_next]
        parent = parent[parent]
        parent[0] = 0
        parent[1:] = torch.where(active_flat, parent[1:], torch.zeros_like(flat_1based))

    thing_id = parent[1:].reshape(hc, wc)
    uniq = torch.unique(thing_id[active])
    largest = compute_chaining_drift_stats(thing_id, v_safe, top_k=top_k)
    return Step2Result(
        thing_id=thing_id,
        num_pieces=int(uniq.numel()),
        largest_pieces=largest,
        rounds=int(rounds),
    )


# ==============================================================================
# Step 3 — Thing Motion (`ma, mb`, 8-px cells -> half-res, strictly non-rigid)
# ==============================================================================
def _same_id_masked_median(
    v_cell: torch.Tensor,
    thing_id: torch.Tensor,
    valid: torch.Tensor,
    k: int,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Compute k x k same-ID median of valid cells (pure PyTorch, exact int64 IDs, zero host sync)."""
    hc, wc = thing_id.shape
    pad = k // 2
    id_pad = Fn.pad(thing_id[None, None], (pad, pad, pad, pad), mode="constant", value=0)
    val_pad = Fn.pad(valid[None, None].float(), (pad, pad, pad, pad), mode="constant", value=0.0)
    # Split positive int64 IDs across four 16-bit chunks (63 bits total, exact up to INT64_MAX, zero host sync)
    nb_id = torch.zeros((k * k, hc * wc), dtype=torch.int64, device=thing_id.device)
    for bit_shift, mask_u in ((0, 0xFFFF), (16, 0xFFFF), (32, 0xFFFF), (48, 0x7FFF)):
        chunk = ((id_pad >> bit_shift) & mask_u).float()
        nb_id = nb_id | (Fn.unfold(chunk, kernel_size=k)[0].long() << bit_shift)
    nb_id = nb_id.reshape(k * k, hc, wc)
    nb_val = Fn.unfold(val_pad, kernel_size=k)[0].reshape(k * k, hc, wc) > 0.5
    same = nb_val & (nb_id == thing_id[None]) & (thing_id[None] > 0)
    count = same.sum(dim=0)

    med_ch = []
    for c_idx in range(2):
        ch_pad = Fn.pad(v_cell[c_idx : c_idx + 1][None], (pad, pad, pad, pad), mode="replicate")
        nb_v = Fn.unfold(ch_pad, kernel_size=k)[0].reshape(k * k, hc, wc)
        masked = torch.where(same, nb_v, torch.full_like(nb_v, float("nan")))
        med_c = torch.nanmedian(masked, dim=0).values
        med_ch.append(med_c)
    return torch.stack(med_ch, dim=0), count


def _same_id_local_fill_3x3(
    v_cur: torch.Tensor,
    w_cur: torch.Tensor,
    id_cur: torch.Tensor,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """One fixed 3x3 same-ID neighbor fill step for missing cells inside `id_cur > 0`."""
    need = (id_cur > 0) & (w_cur <= 0.0)
    if not bool(need.any()):
        return v_cur, w_cur
    num = torch.zeros_like(v_cur)
    den = torch.zeros_like(w_cur)
    for dy, dx in ops.N8:
        sp = 1.0 if (dy == 0 or dx == 0) else 0.5
        nb_id = _shift_int64_const(id_cur, dy, dx, 0)
        nb_w = _shift_float_zero(w_cur[None], dy, dx)[0]
        nb_v = _shift_float_zero(v_cur, dy, dx)
        m = ((nb_id == id_cur) & (nb_w > 0.0)).float() * sp
        num = num + m[None] * nb_v
        den = den + m
    fill_ok = need & (den > 0.0)
    v_out = torch.where(fill_ok[None], num / den.clamp(min=_EPS)[None], v_cur)
    w_out = torch.where(fill_ok, torch.full_like(w_cur, 1e-2), w_cur)
    return v_out, w_out


def _same_id_pyramid_refill(
    v_cell: torch.Tensor,
    valid: torch.Tensor,
    thing_id: torch.Tensor,
    levels: int = PYRAMID_LEVELS,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Fixed 6-level coarse-to-fine same-ID pyramid refill (strictly zero cross-ID or scene bleed)."""
    cur_id = thing_id.clone()
    cur_w = (valid & (thing_id > 0)).float()
    cur_v = torch.where((cur_w > 0.0)[None], v_cell, torch.zeros_like(v_cell))

    pyr: List[Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = [(cur_id, cur_v, cur_w)]

    # Build fixed coarse pyramid (levels - 1 downsamples => total `levels` levels)
    for _ in range(levels - 1):
        h, w = cur_id.shape
        ph = h % 2
        pw = w % 2
        id_p = Fn.pad(cur_id[None, None], (0, pw, 0, ph), mode="constant", value=0)[0, 0]
        w_p = Fn.pad(cur_w[None, None], (0, pw, 0, ph), mode="constant", value=0.0)[0, 0]
        v_p = Fn.pad(cur_v[None], (0, pw, 0, ph), mode="constant", value=0.0)[0]

        hp, wp = id_p.shape
        h2, w2 = hp // 2, wp // 2
        # Reshape into 4 children per 2x2 block: (4, h2, w2)
        c_id = id_p.reshape(h2, 2, w2, 2).permute(1, 3, 0, 2).reshape(4, h2, w2)
        c_w = w_p.reshape(h2, 2, w2, 2).permute(1, 3, 0, 2).reshape(4, h2, w2)
        c_v = v_p.reshape(2, h2, 2, w2, 2).permute(0, 2, 4, 1, 3).reshape(2, 4, h2, w2)

        # Pick dominant positive ID by total valid weight inside each 2x2 block (zero mixing across IDs)
        same = (c_id[:, None] == c_id[None, :]) & (c_id[:, None] > 0) & (c_w[None, :] > 0.0)
        tot_w = (same.float() * c_w[None, :]).sum(dim=1)  # (4, h2, w2)
        win_slot = tot_w.argmax(dim=0)  # (h2, w2)
        win_w_sum = tot_w.gather(0, win_slot[None])[0]
        win_id = c_id.gather(0, win_slot[None])[0]
        has_valid = win_w_sum > 0.0
        p_id = torch.where(has_valid, win_id, torch.zeros_like(win_id))

        match_win = (c_id == p_id[None]) & (p_id[None] > 0) & (c_w > 0.0)
        mw = c_w * match_win.float()
        p_w = mw.sum(dim=0)
        p_v = (c_v * mw[None]).sum(dim=1) / p_w.clamp(min=_EPS)[None]
        p_v = torch.where((p_w > 0.0)[None], p_v, torch.zeros_like(p_v))

        cur_id, cur_v, cur_w = p_id, p_v, p_w
        pyr.append((cur_id, cur_v, cur_w))

    # Coarse-to-fine refill (fixed `levels` steps)
    c_id, c_v, c_w = pyr[-1]
    c_v, c_w = _same_id_local_fill_3x3(c_v, c_w, c_id)
    for lvl in range(levels - 2, -1, -1):
        f_id, f_v, f_w = pyr[lvl]
        hf, wf = f_id.shape
        hc_l, wc_l = c_id.shape
        need = (f_id > 0) & (f_w <= 0.0)
        if bool(need.any()):
            yc = torch.arange(hf, device=f_id.device) // 2
            xc = torch.arange(wf, device=f_id.device) // 2
            num = torch.zeros_like(f_v)
            den = torch.zeros_like(f_w)
            for dy in (-1, 0, 1):
                for dx in (-1, 0, 1):
                    sp = 1.0 if (dy == 0 and dx == 0) else (0.5 if (dy == 0 or dx == 0) else 0.25)
                    yy = yc + dy
                    xx = xc + dx
                    ins_y = (yy >= 0) & (yy < hc_l)
                    ins_x = (xx >= 0) & (xx < wc_l)
                    ins = ins_y[:, None] & ins_x[None, :]
                    yy_c = yy.clamp(0, hc_l - 1)
                    xx_c = xx.clamp(0, wc_l - 1)
                    cid_nb = c_id[yy_c[:, None], xx_c[None, :]]
                    cw_nb = c_w[yy_c[:, None], xx_c[None, :]]
                    cv_nb = c_v[:, yy_c[:, None], xx_c[None, :]]
                    m = (ins & (cid_nb == f_id) & (cw_nb > 0.0)).float() * sp
                    num = num + m[None] * cv_nb
                    den = den + m
            ok = need & (den > 0.0)
            f_v = torch.where(ok[None], num / den.clamp(min=_EPS)[None], f_v)
            f_w = torch.where(ok, torch.full_like(f_w, 1e-2), f_w)
        # Local 3x3 same-ID fill preserves 1-cell thin pieces that lost 2x2 majority
        f_v, f_w = _same_id_local_fill_3x3(f_v, f_w, f_id)
        c_id, c_v, c_w = f_id, f_v, f_w

    return c_v, c_w > 0.0


def _separable_5x5_same_id_smooth(
    v_cell: torch.Tensor,
    valid: torch.Tensor,
    thing_id: torch.Tensor,
    passes: int = SMOOTH_PASSES,
) -> torch.Tensor:
    """Two fixed separable 5x5 Pascal-binomial smoothing passes strictly inside same `thing_id`."""
    v = v_cell.clone()
    on = valid & (thing_id > 0)
    offsets = (-2, -1, 0, 1, 2)
    for _ in range(passes):
        # Horizontal pass
        num = torch.zeros_like(v)
        den = torch.zeros_like(v[0])
        for w_k, dx in zip(BINOM5_WEIGHTS, offsets):
            nb_id = _shift_int64_const(thing_id, 0, dx, 0)
            nb_on = _shift_bool_false(on, 0, dx)
            nb_v = _shift_float_zero(v, 0, dx)
            m = (on & nb_on & (nb_id == thing_id)).float() * w_k
            num = num + m[None] * nb_v
            den = den + m
        v = torch.where((den > 0.0)[None], num / den.clamp(min=_EPS)[None], v)

        # Vertical pass
        num = torch.zeros_like(v)
        den = torch.zeros_like(v[0])
        for w_k, dy in zip(BINOM5_WEIGHTS, offsets):
            nb_id = _shift_int64_const(thing_id, dy, 0, 0)
            nb_on = _shift_bool_false(on, dy, 0)
            nb_v = _shift_float_zero(v, dy, 0)
            m = (on & nb_on & (nb_id == thing_id)).float() * w_k
            num = num + m[None] * nb_v
            den = den + m
        v = torch.where((den > 0.0)[None], num / den.clamp(min=_EPS)[None], v)
    return v


def _rim_extend_cells(
    v_cell: torch.Tensor,
    valid: torch.Tensor,
    thing_id: torch.Tensor,
    steps: int = RIM_EXTEND_STEPS,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Fixed 4-step rim extension outside thing support without blending distinct thing IDs."""
    ext_id = torch.where(valid, thing_id, torch.zeros_like(thing_id))
    ext_v = torch.where(valid[None], v_cell, torch.zeros_like(v_cell))
    ext_on = valid & (thing_id > 0)
    cardinal = ((-1, 0), (1, 0), (0, -1), (0, 1))
    diagonal = ((-1, -1), (-1, 1), (1, -1), (1, 1))

    for _ in range(steps):
        need = ~ext_on
        if not bool(need.any()):
            break
        # Prefer cardinal neighbors over diagonals; explicit presence masks avoid INT64_MAX sentinel collision
        has_card = torch.zeros_like(ext_on)
        pick_card = torch.zeros_like(ext_id)
        for dy, dx in cardinal:
            nb_id = _shift_int64_const(ext_id, dy, dx, 0)
            nb_on = _shift_bool_false(ext_on, dy, dx)
            pick_card = torch.where(nb_on, torch.where(has_card, torch.minimum(pick_card, nb_id), nb_id), pick_card)
            has_card = has_card | nb_on

        has_diag = torch.zeros_like(ext_on)
        pick_diag = torch.zeros_like(ext_id)
        for dy, dx in diagonal:
            nb_id = _shift_int64_const(ext_id, dy, dx, 0)
            nb_on = _shift_bool_false(ext_on, dy, dx)
            pick_diag = torch.where(nb_on, torch.where(has_diag, torch.minimum(pick_diag, nb_id), nb_id), pick_diag)
            has_diag = has_diag | nb_on

        chosen_id = torch.where(has_card, pick_card, torch.where(has_diag, pick_diag, torch.zeros_like(ext_id)))
        can_fill = need & (chosen_id > 0)
        if not bool(can_fill.any()):
            break

        num = torch.zeros_like(ext_v)
        den = torch.zeros_like(ext_v[0])
        for dy, dx in cardinal + diagonal:
            sp = 1.0 if (dy == 0 or dx == 0) else 0.5
            nb_id = _shift_int64_const(ext_id, dy, dx, 0)
            nb_on = _shift_bool_false(ext_on, dy, dx)
            nb_v = _shift_float_zero(ext_v, dy, dx)
            m = (can_fill & nb_on & (nb_id == chosen_id)).float() * sp
            num = num + m[None] * nb_v
            den = den + m

        ok = can_fill & (den > 0.0)
        ext_v = torch.where(ok[None], num / den.clamp(min=_EPS)[None], ext_v)
        ext_id = torch.where(ok, chosen_id, ext_id)
        ext_on = ext_on | ok

    return ext_v, ext_id, ext_on


def _same_id_bilinear_upsample(
    ext_v: torch.Tensor,
    ext_id: torch.Tensor,
    ext_on: torch.Tensor,
    grid: ops.Grid,
) -> torch.Tensor:
    """Bilinearly upsample (2, HC, WC) cell motion to (2, H, W) strictly inside same-ID support."""
    H, W = grid.H, grid.W
    hc, wc = ext_id.shape
    dev = ext_v.device
    grid_Y = grid.Y.to(dev)
    grid_X = grid.X.to(dev)

    gy = (grid_Y - 2.0) / float(CELL_HALF_PX)
    gx = (grid_X - 2.0) / float(CELL_HALF_PX)
    cy0 = gy.floor().long()
    cx0 = gx.floor().long()
    fy = (gy - cy0.float()).clamp(0.0, 1.0)
    fx = (gx - cx0.float()).clamp(0.0, 1.0)

    oy = torch.div((grid_Y - 0.5).long(), CELL_HALF_PX, rounding_mode="floor").clamp(0, hc - 1)
    ox = torch.div((grid_X - 0.5).long(), CELL_HALF_PX, rounding_mode="floor").clamp(0, wc - 1)
    own_id = ext_id[oy, ox]
    own_on = ext_on[oy, ox]

    num = torch.zeros((2, H, W), dtype=torch.float32, device=dev)
    den = torch.zeros((H, W), dtype=torch.float32, device=dev)
    for j in (0, 1):
        wy = fy if j else (1.0 - fy)
        ccy = (cy0 + j).clamp(0, hc - 1)
        for i in (0, 1):
            wx = fx if i else (1.0 - fx)
            ccx = (cx0 + i).clamp(0, wc - 1)
            same = ext_on[ccy, ccx] & (ext_id[ccy, ccx] == own_id) & own_on
            w_eff = (wy * wx) * same.float()
            num = num + w_eff[None] * ext_v[:, ccy, ccx]
            den = den + w_eff

    nearest_v = ext_v[:, oy, ox]
    out = torch.where((den > _EPS)[None], num / den.clamp(min=_EPS)[None], nearest_v)
    return torch.where(own_on[None], out, torch.zeros_like(out))


def _step3_single_direction(
    v_cell: torch.Tensor,
    thing_id: torch.Tensor,
    trust_cell: torch.Tensor,
    grid: ops.Grid,
    scale: float,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Run Step 3 on one motion direction (forward or backward)."""
    dev = v_cell.device
    v_f = v_cell.to(dev).float()
    has_id = thing_id > 0
    finite = torch.isfinite(v_f[0]) & torch.isfinite(v_f[1])
    v_clean = torch.where(finite[None], v_f, torch.zeros_like(v_f))

    # Scene cells strictly carry weight 0; only trusted finite thing cells enter outlier filtering
    valid = has_id & finite & (trust_cell.to(dev).float() >= TRUST_MIN)
    init_valid = valid.clone()

    # 2 fixed outlier rounds vs 3x3 & 7x7 same-ID median
    for _ in range(OUTLIER_ROUNDS):
        med3, cnt3 = _same_id_masked_median(v_clean, thing_id, valid, 3)
        med7, cnt7 = _same_id_masked_median(v_clean, thing_id, valid, 7)

        med3_s = torch.nan_to_num(med3, nan=0.0)
        med7_s = torch.nan_to_num(med7, nan=0.0)
        tol3 = (MOTION_LINK_BASE + MOTION_LINK_REL * med3_s.norm(dim=0)) * scale
        tol7 = (MOTION_LINK_BASE + MOTION_LINK_REL * med7_s.norm(dim=0)) * scale

        out3 = (cnt3 >= OUTLIER_MIN_3X3) & ((v_clean - med3_s).norm(dim=0) > tol3)
        out7 = (cnt7 >= OUTLIER_MIN_7X7) & ((v_clean - med7_s).norm(dim=0) > tol7)
        valid = valid & (~(out3 | out7))

    rejected = init_valid & (~valid)

    # Fixed 6-level coarse-to-fine same-ID pyramid refill
    v_refill, valid_refill = _same_id_pyramid_refill(v_clean, valid, thing_id, levels=PYRAMID_LEVELS)

    # Safety fallback if an entire tiny component was invalidated: restore its finite cell vectors
    still_empty = has_id & (~valid_refill) & finite
    if bool(still_empty.any()):
        v_refill = torch.where(still_empty[None], v_clean, v_refill)
        valid_refill = valid_refill | still_empty

    # 2 separable 5x5 same-ID smooth passes
    v_smooth = _separable_5x5_same_id_smooth(v_refill, valid_refill, thing_id, passes=SMOOTH_PASSES)

    # 4-step rim extension (no cross-ID blending)
    ext_v, ext_id, ext_on = _rim_extend_cells(v_smooth, valid_refill, thing_id, steps=RIM_EXTEND_STEPS)

    # Bilinear upsample inside same-ID support to half-res (H, W)
    v_half = _same_id_bilinear_upsample(ext_v, ext_id, ext_on, grid)
    return v_half, ext_v, ext_id, rejected


def step3_thing_motion(
    v_a_cell: torch.Tensor,
    v_b_cell: Optional[torch.Tensor],
    thing_id: torch.Tensor,
    trust_cell: Optional[torch.Tensor],
    grid: ops.Grid,
    *,
    threshold_scale: float = 1.0,
) -> Step3Result:
    """Step 3: Smooth non-rigid per-pixel thing motion (`ma, mb`) strictly inside same `thing_id`."""
    scale = _validate_scale(threshold_scale)
    dev = v_a_cell.device
    thing_id = thing_id.to(dev).long()
    v_b_dev = v_b_cell.to(dev).float() if v_b_cell is not None else None
    hc, wc = thing_id.shape[-2:]
    trust_f = (
        trust_cell.to(dev).float()
        if trust_cell is not None
        else torch.ones((hc, wc), dtype=torch.float32, device=dev)
    )
    has_id = thing_id > 0
    if not bool(has_id.any()):
        z_h = torch.zeros((2, grid.H, grid.W), dtype=torch.float32, device=dev)
        z_c = torch.zeros((2, hc, wc), dtype=torch.float32, device=dev)
        z_id = torch.zeros((hc, wc), dtype=torch.int64, device=dev)
        z_rej = torch.zeros((hc, wc), dtype=torch.bool, device=dev)
        return Step3Result(ma=z_h, mb=z_h.clone(), ma_cell=z_c, mb_cell=z_c.clone(), ext_id=z_id, rejected_mask=z_rej, thrown_pct=0.0)

    a_has_fin = bool((has_id & torch.isfinite(v_a_cell[0]) & torch.isfinite(v_a_cell[1])).any())
    b_has_fin = (
        v_b_dev is not None
        and bool((has_id & torch.isfinite(v_b_dev[0]) & torch.isfinite(v_b_dev[1])).any())
    )
    if a_has_fin:
        ma, ma_cell, ext_id, rej_a = _step3_single_direction(v_a_cell, thing_id, trust_f, grid, scale)
        if b_has_fin:
            assert v_b_dev is not None
            mb, mb_cell, _, rej_b = _step3_single_direction(v_b_dev, thing_id, trust_f, grid, scale)
            rej = rej_a | rej_b
        else:
            mb = -ma
            mb_cell = -ma_cell
            rej = rej_a
    elif b_has_fin:
        assert v_b_dev is not None
        mb, mb_cell, ext_id, rej_b = _step3_single_direction(v_b_dev, thing_id, trust_f, grid, scale)
        ma = -mb
        ma_cell = -mb_cell
        rej = rej_b
    else:
        ma, ma_cell, ext_id, rej = _step3_single_direction(v_a_cell, thing_id, trust_f, grid, scale)
        mb = -ma
        mb_cell = -ma_cell

    denom = max(float(has_id.float().sum()), 1.0)
    thrown_pct = 100.0 * float(rej.float().sum()) / denom
    return Step3Result(
        ma=ma,
        mb=mb,
        ma_cell=ma_cell,
        mb_cell=mb_cell,
        ext_id=ext_id,
        rejected_mask=rej,
        thrown_pct=thrown_pct,
    )


# ==============================================================================
# Step 4 — Outline Refinement (Sparse 16x16 full-res active tiles ONLY)
# ==============================================================================
def isolated_pixel_cleanup(
    labels: torch.Tensor,
    active_mask: Optional[torch.Tensor] = None,
) -> Tuple[torch.Tensor, int]:
    """Entry #25 #1 isolated-pixel-only cleanup (ZERO 3x3 majority passes!).

    Removes a pixel ONLY if it is truly isolated — no 3-pixel smooth chain (A - B - C with
    matching labels and obtuse/straight interior angle >= 135 deg at B, i.e. (A-B).(C-B) < 0)
    contains it as either the center B or an endpoint A/C. This unifies all 4 collinear axes
    (0, 45, 90, 135 deg) with obtuse staircase/curve bends and preserves 100% of 1-4 px thin
    lines (including endpoints, 90 deg corners of arm length >= 2, and 1-px arbitrary-angle
    staircases including their endpoints) while cleanly removing truly isolated 1-px noise
    speckles, 2-px pairs (horizontal/vertical/diagonal), and 3-px 1-step L-blobs.

    Uses zero-copy slice views over the 12 unordered obtuse N8 pairs (O(H*W) bool peak memory,
    zero full-frame padded int64 copies) and performs 8-neighbor replacement strictly on sparse
    `torch.nonzero(isolated)` coordinates (O(K) memory, zero dense `(8, 8, H, W)` or `(8, H, W)`
    allocations).
    """
    lbl = labels.to(torch.int64)
    h, w = int(lbl.shape[0]), int(lbl.shape[1])
    has_chain = torch.zeros_like(lbl, dtype=torch.bool)

    # 12 unordered obtuse neighbor pairs (d1, d2) in N8 with d1 . d2 < 0
    # (turning angle <= 45 deg, equivalently interior angle >= 135 deg at center B).
    # Any matching triple A = B + d1, B, C = B + d2 marks all three pixels in_chain.
    n8 = ops.N8
    for i in range(len(n8)):
        dy1, dx1 = n8[i]
        for j in range(i + 1, len(n8)):
            dy2, dx2 = n8[j]
            if (dy1 * dy2 + dx1 * dx2) >= 0:
                continue
            by_lo = max(0, -dy1, -dy2)
            by_hi = h - max(0, dy1, dy2)
            bx_lo = max(0, -dx1, -dx2)
            bx_hi = w - max(0, dx1, dx2)
            if by_lo >= by_hi or bx_lo >= bx_hi:
                continue
            b_view = lbl[by_lo:by_hi, bx_lo:bx_hi]
            tri = (
                (b_view == lbl[by_lo + dy1 : by_hi + dy1, bx_lo + dx1 : bx_hi + dx1])
                & (b_view == lbl[by_lo + dy2 : by_hi + dy2, bx_lo + dx2 : bx_hi + dx2])
            )
            has_chain[by_lo:by_hi, bx_lo:bx_hi] |= tri
            has_chain[by_lo + dy1 : by_hi + dy1, bx_lo + dx1 : bx_hi + dx1] |= tri
            has_chain[by_lo + dy2 : by_hi + dy2, bx_lo + dx2 : bx_hi + dx2] |= tri

    isolated = ~has_chain
    if active_mask is not None:
        isolated = isolated & active_mask.to(lbl.device).bool()

    iy, ix = torch.nonzero(isolated, as_tuple=True)
    removed = int(iy.numel())
    if removed == 0:
        return lbl.clone(), 0

    # Replace truly isolated pixels ONLY at sparse K coordinates with the most common differing
    # valid 8-neighbor label (tie -> scene 0, then earliest N8 slot).
    cur = lbl[iy, ix]  # (K,)
    sent = torch.full_like(cur, ISOLATED_SENTINEL)
    nb_list: List[torch.Tensor] = []
    for dy, dx in n8:
        ny = iy + dy
        nx = ix + dx
        in_b = (ny >= 0) & (ny < h) & (nx >= 0) & (nx < w)
        ny_c = ny.clamp(0, h - 1)
        nx_c = nx.clamp(0, w - 1)
        nb_list.append(torch.where(in_b, lbl[ny_c, nx_c], sent))
    nb_k = torch.stack(nb_list, dim=0)  # (8, K)
    valid_nb = (nb_k >= 0) & (nb_k != cur[None])  # (8, K)

    # Exact lexicographic tie-break via binary radix weights (2^2=count, 2^1=scene_0, 2^0=valid),
    # iterating the 8 slots so no (8, 8, K) tensor is ever allocated.
    best_score = torch.zeros((removed,), dtype=torch.int64, device=lbl.device)
    best_lbl = torch.zeros((removed,), dtype=torch.int64, device=lbl.device)
    for slot in range(len(n8)):
        v_s = nb_k[slot]
        val_s = valid_nb[slot]
        cnt_s = ((nb_k == v_s[None]) & valid_nb & val_s[None]).sum(dim=0)
        zero_s = ((v_s == 0) & val_s).long()
        score_s = cnt_s * 4 + zero_s * 2 + val_s.long()
        take = val_s & (score_s > best_score)
        best_score = torch.where(take, score_s, best_score)
        best_lbl = torch.where(take, v_s, best_lbl)

    out = lbl.clone()
    out[iy, ix] = best_lbl
    return out, removed


def _extract_active_tiles(
    cell_label: torch.Tensor,
    bar_cell: Optional[torch.Tensor],
    tile_pool_cap_frac: float,
    max_active_tiles: Optional[int],
    h4: Optional[int] = None,
    w4: Optional[int] = None,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, int, int, int]:
    """Identify active 2x2-cell (+1-cell border) outline tiles and apply deterministic pool cap."""
    hc, wc = cell_label.shape
    dev = cell_label.device
    ht = (hc + TILE_CELLS - 1) // TILE_CELLS
    wt = (wc + TILE_CELLS - 1) // TILE_CELLS
    # Cover trailing border pixels cleanly when full-res H4/W4 is not a multiple of 8 (non-multiple-of-4 half-res)
    if h4 is not None:
        ht = max(ht, (int(h4) + TILE_FULL_PX - 1) // TILE_FULL_PX)
    if w4 is not None:
        wt = max(wt, (int(w4) + TILE_FULL_PX - 1) // TILE_FULL_PX)

    # Pad cell_label so 4x4 window centered on each 2x2 tile aligns exactly: [2*ty-1 .. 2*ty+2]
    pad_b = ht * TILE_CELLS - hc + 1
    pad_r = wt * TILE_CELLS - wc + 1
    padded = Fn.pad(cell_label[None, None], (1, pad_r, 1, pad_b), mode="replicate")[0, 0]

    # Exact int64 4x4 window extraction (zero float32 precision loss for arbitrary IDs)
    win_slices = []
    for dy in range(4):
        for dx in range(4):
            win_slices.append(padded[dy : dy + ht * TILE_CELLS : TILE_CELLS, dx : dx + wt * TILE_CELLS : TILE_CELLS])
    win = torch.stack(win_slices, dim=0)  # (16, ht, wt)

    # Active iff >= 2 distinct labels in 2x2 tile + 1-cell border OR contains any unsure (-1) cell
    all_active = (win.amax(dim=0) != win.amin(dim=0)) | (win == -1).any(dim=0)

    if bar_cell is not None:
        bar_b = bar_cell.to(dev).bool()
        bar_p = Fn.pad(bar_b[None, None].to(torch.uint8), (0, pad_r - 1, 0, pad_b - 1), mode="replicate")[0, 0] > 0
        # Exclude tiles whose entire 2x2 interior lies inside a black bar
        t_all_bar = (
            bar_p[0 : ht * 2 : 2, 0 : wt * 2 : 2]
            & bar_p[0 : ht * 2 : 2, 1 : wt * 2 : 2]
            & bar_p[1 : ht * 2 : 2, 0 : wt * 2 : 2]
            & bar_p[1 : ht * 2 : 2, 1 : wt * 2 : 2]
        )
        all_active = all_active & (~t_all_bar)

    total_tiles = ht * wt
    if max_active_tiles is not None:
        tile_cap = max(0, int(max_active_tiles))
    else:
        frac = float(tile_pool_cap_frac)
        if (not math.isfinite(frac)) or frac < 0.0:
            raise ValueError(f"tile_pool_cap_frac must be finite >= 0, got {tile_pool_cap_frac!r}")
        tile_cap = max(1, int(math.floor(frac * total_tiles))) if frac > 0.0 else 0

    flat_act = torch.nonzero(all_active.reshape(-1), as_tuple=False)[:, 0]
    total_active = int(flat_act.numel())
    if total_active > tile_cap:
        overflow_count = total_active - tile_cap
        kept_flat = flat_act[:tile_cap]
        drop_flat = flat_act[tile_cap:]
        allocated = torch.zeros((total_tiles,), dtype=torch.bool, device=dev)
        if tile_cap > 0:
            allocated[kept_flat] = True
        overflow_m = torch.zeros((total_tiles,), dtype=torch.bool, device=dev)
        overflow_m[drop_flat] = True
        allocated = allocated.reshape(ht, wt)
        overflow_m = overflow_m.reshape(ht, wt)
    else:
        overflow_count = 0
        allocated = all_active.clone()
        overflow_m = torch.zeros_like(all_active)

    return allocated, all_active, overflow_m, total_active, tile_cap, overflow_count


def _gather_unique_3x3_candidates(
    cell_y: torch.Tensor,
    cell_x: torch.Tensor,
    cell_label: torch.Tensor,
    ma_cell: torch.Tensor,
    mb_cell: torch.Tensor,
    wa_cell: torch.Tensor,
    wb_cell: torch.Tensor,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Gather up to 4 unique candidate (id, va, vb, on) per active cell from its 3x3 cell neighborhood."""
    dev = cell_label.device
    hc, wc = cell_label.shape
    n_ac = int(cell_y.numel())

    # Extract 3x3 neighborhood around each active cell (N_ac, 9)
    nb_ids_l = []
    nb_va_l = []
    nb_vb_l = []
    for dy in (-1, 0, 1):
        yy = (cell_y + dy).clamp(0, hc - 1)
        for dx in (-1, 0, 1):
            xx = (cell_x + dx).clamp(0, wc - 1)
            cid = cell_label[yy, xx]  # (N_ac,)
            is_sc = cid == 0
            va = torch.where(is_sc[:, None], wa_cell[:, yy, xx].T, ma_cell[:, yy, xx].T)
            vb = torch.where(is_sc[:, None], wb_cell[:, yy, xx].T, mb_cell[:, yy, xx].T)
            nb_ids_l.append(cid)
            nb_va_l.append(va)
            nb_vb_l.append(vb)

    nb_ids = torch.stack(nb_ids_l, dim=1)  # (N_ac, 9)
    nb_va = torch.stack(nb_va_l, dim=1)    # (N_ac, 9, 2)
    nb_vb = torch.stack(nb_vb_l, dim=1)    # (N_ac, 9, 2)

    # Valid donors have id >= 0 (0 = scene, >0 = thing_id) and finite motions
    nb_finite = (
        torch.isfinite(nb_va[:, :, 0])
        & torch.isfinite(nb_va[:, :, 1])
        & torch.isfinite(nb_vb[:, :, 0])
        & torch.isfinite(nb_vb[:, :, 1])
    )
    remaining = (nb_ids >= 0) & nb_finite

    cand_ids = torch.full((n_ac, MAX_TILE_CANDS), -1, dtype=torch.int64, device=dev)
    cand_va = torch.zeros((n_ac, MAX_TILE_CANDS, 2), dtype=torch.float32, device=dev)
    cand_vb = torch.zeros((n_ac, MAX_TILE_CANDS, 2), dtype=torch.float32, device=dev)
    cand_on = torch.zeros((n_ac, MAX_TILE_CANDS), dtype=torch.bool, device=dev)

    own_lbl = cell_label[cell_y, cell_x]  # (N_ac,)
    for slot in range(MAX_TILE_CANDS):
        eq = (nb_ids[:, :, None] == nb_ids[:, None, :]) & remaining[:, None, :]
        cnt = eq.sum(dim=2) * remaining.long()
        # Slot 0: prioritize cell's own decided label so exact photometric ties preserve Step 1/2 ownership;
        # Slot 0/1: guarantee Scene (0) is included whenever present in the 3x3 neighborhood.
        own_bonus = ((nb_ids == own_lbl[:, None]) & (own_lbl[:, None] >= 0) & remaining).long() * (32 if slot == 0 else 0)
        scene_bonus = ((nb_ids == 0) & remaining).long() * (16 if slot <= 1 else 0)
        score = cnt * 2 + own_bonus + scene_bonus
        best_score, best_idx = score.max(dim=1)
        has_any = best_score > 0
        picked_id = nb_ids.gather(1, best_idx[:, None])[:, 0]
        match_p = (nb_ids == picked_id[:, None]) & remaining
        w_m = match_p.float()
        w_sum = w_m.sum(dim=1, keepdim=True).clamp(min=1.0)
        va_p = (nb_va * w_m[:, :, None]).sum(dim=1) / w_sum
        vb_p = (nb_vb * w_m[:, :, None]).sum(dim=1) / w_sum

        cand_ids[:, slot] = torch.where(has_any, picked_id, cand_ids[:, slot])
        cand_on[:, slot] = has_any
        cand_va[:, slot] = torch.where(has_any[:, None], va_p, cand_va[:, slot])
        cand_vb[:, slot] = torch.where(has_any[:, None], vb_p, cand_vb[:, slot])
        remaining = remaining & (~match_p)

    # Ensure Scene (0) with local camera motion is tested if a 3x3 block had unsure cells and a free slot
    has_scene = ((cand_ids == 0) & cand_on).any(dim=1)
    has_free = (~cand_on).any(dim=1)
    need_scene = (~has_scene) & has_free
    if bool(need_scene.any()):
        free_slot = (~cand_on).long().argmax(dim=1)
        wa_c = wa_cell[:, cell_y, cell_x].T
        wb_c = wb_cell[:, cell_y, cell_x].T
        ok_cam = torch.isfinite(wa_c[:, 0]) & torch.isfinite(wa_c[:, 1]) & torch.isfinite(wb_c[:, 0]) & torch.isfinite(wb_c[:, 1])
        ins_sc = need_scene & ok_cam
        if bool(ins_sc.any()):
            row_idx = torch.nonzero(ins_sc, as_tuple=False)[:, 0]
            col_idx = free_slot[row_idx]
            cand_ids[row_idx, col_idx] = 0
            cand_on[row_idx, col_idx] = True
            cand_va[row_idx, col_idx] = wa_c[row_idx]
            cand_vb[row_idx, col_idx] = wb_c[row_idx]

    return cand_ids, cand_va, cand_vb, cand_on


def step4_outline_refinement(
    Y4: torch.Tensor,
    UV_half: Optional[torch.Tensor],
    J4: Optional[torch.Tensor],
    J_uv: Optional[torch.Tensor],
    K4: Optional[torch.Tensor],
    K_uv: Optional[torch.Tensor],
    thing_id: torch.Tensor,
    is_unsure: torch.Tensor,
    ma_cell: torch.Tensor,
    mb_cell: torch.Tensor,
    wa_cell: torch.Tensor,
    wb_cell: torch.Tensor,
    sc: float,
    *,
    threshold_scale: float = 1.0,
    bar4: Optional[torch.Tensor] = None,
    bar4_next: Optional[torch.Tensor] = None,
    bar4_prev: Optional[torch.Tensor] = None,
    tile_pool_cap_frac: float = DEFAULT_TILE_POOL_CAP_FRAC,
    max_active_tiles: Optional[int] = None,
) -> Step4Result:
    """Step 4: Sparse 16x16 full-res active-tile outline refinement with unseen guard & thin-line cleanup."""
    scale = _validate_scale(threshold_scale)
    dev = Y4.device
    Y4_f = Y4.float()
    thing_id = thing_id.to(dev).long()
    h4, w4 = Y4_f.shape[-2:]
    hc, wc = thing_id.shape[-2:]
    sc_safe = max(float(sc), 1.0)

    # Full-res bar masks
    bar4_b = bar4.to(dev).bool() if bar4 is not None else torch.zeros((h4, w4), dtype=torch.bool, device=dev)
    bar_next_b = bar4_next.to(dev).bool() if bar4_next is not None else torch.zeros((h4, w4), dtype=torch.bool, device=dev)
    bar_prev_b = bar4_prev.to(dev).bool() if bar4_prev is not None else torch.zeros((h4, w4), dtype=torch.bool, device=dev)
    bar_cell = (
        Fn.avg_pool2d(bar4_b[None, None].float(), CELL_FULL_PX)[0, 0] > 0.5
        if (bar4 is not None and h4 == hc * CELL_FULL_PX and w4 == wc * CELL_FULL_PX)
        else (
            Fn.interpolate(bar4_b[None, None].float(), size=(hc, wc), mode="area")[0, 0] > 0.5
            if bar4 is not None
            else None
        )
    )

    cell_label = torch.where(is_unsure.to(dev).bool() & (thing_id == 0), torch.full_like(thing_id, -1), thing_id)
    allocated_tiles, all_active_tiles, overflow_tiles, total_active, tile_cap, overflow_cnt = _extract_active_tiles(
        cell_label, bar_cell, tile_pool_cap_frac, max_active_tiles, h4=h4, w4=w4
    )
    active_cnt = int(allocated_tiles.sum().item())

    # Base coarse full-res label map (inactive/overflow tiles keep coarse cell label; unsure -> 0 + unknown)
    yy_all = torch.div(torch.arange(h4, device=dev), CELL_FULL_PX, rounding_mode="floor").clamp(0, hc - 1)
    xx_all = torch.div(torch.arange(w4, device=dev), CELL_FULL_PX, rounding_mode="floor").clamp(0, wc - 1)
    coarse_id4 = thing_id[yy_all[:, None], xx_all[None, :]].clone()
    coarse_unsure4 = is_unsure.to(dev).bool()[yy_all[:, None], xx_all[None, :]] & (coarse_id4 == 0)
    label4 = coarse_id4.clone()
    unknown4 = coarse_unsure4.clone()
    label4 = torch.where(bar4_b, torch.zeros_like(label4), label4)
    unknown4 = unknown4 & (~bar4_b)

    if active_cnt == 0:
        active_px = ~bar4_b
        denom = max(float(active_px.float().sum()), 1.0)
        unk_pct = 100.0 * float((unknown4 & active_px).float().sum()) / denom
        return Step4Result(
            label4=label4,
            fg4_pre_pull=label4 > 0,
            unknown4=unknown4,
            active_tile_mask=allocated_tiles,
            all_active_tile_mask=all_active_tiles,
            overflow_tile_mask=overflow_tiles,
            active_tile_count=0,
            total_active_tile_count=total_active,
            tile_pool_cap=tile_cap,
            tile_overflow_count=overflow_cnt,
            unknown_pct=unk_pct,
            isolated_removed_count=0,
        )

    # Active tile pixel coordinates: M tiles x (16 x 16) = M x 256
    ty_t, tx_t = torch.nonzero(allocated_tiles, as_tuple=True)  # (M,)
    m_tiles = int(ty_t.numel())

    # 4 sub-cells per tile -> shape (M, 2, 2) -> flattened (4*M,)
    sub_off = torch.tensor([0, 1], dtype=torch.int64, device=dev)
    cy_tile = (ty_t[:, None, None] * TILE_CELLS + sub_off[None, :, None]).expand(m_tiles, 2, 2).clamp(0, hc - 1)
    cx_tile = (tx_t[:, None, None] * TILE_CELLS + sub_off[None, None, :]).expand(m_tiles, 2, 2).clamp(0, wc - 1)

    c_ids_cell, c_va_cell, c_vb_cell, c_on_cell = _gather_unique_3x3_candidates(
        cy_tile.reshape(-1),
        cx_tile.reshape(-1),
        cell_label,
        ma_cell.to(dev).float(),
        mb_cell.to(dev).float(),
        wa_cell.to(dev).float(),
        wb_cell.to(dev).float(),
    )
    # Expand (M, 2, 2, 4) -> (M, 16, 16, 4) -> (P_act, 4)
    c_ids_px = (
        c_ids_cell.reshape(m_tiles, 2, 2, MAX_TILE_CANDS)
        .repeat_interleave(CELL_FULL_PX, dim=1)
        .repeat_interleave(CELL_FULL_PX, dim=2)
    )
    c_va_px = (
        c_va_cell.reshape(m_tiles, 2, 2, MAX_TILE_CANDS, 2)
        .repeat_interleave(CELL_FULL_PX, dim=1)
        .repeat_interleave(CELL_FULL_PX, dim=2)
    )
    c_vb_px = (
        c_vb_cell.reshape(m_tiles, 2, 2, MAX_TILE_CANDS, 2)
        .repeat_interleave(CELL_FULL_PX, dim=1)
        .repeat_interleave(CELL_FULL_PX, dim=2)
    )
    c_on_px = (
        c_on_cell.reshape(m_tiles, 2, 2, MAX_TILE_CANDS)
        .repeat_interleave(CELL_FULL_PX, dim=1)
        .repeat_interleave(CELL_FULL_PX, dim=2)
    )

    # Full-res pixel coords for each pixel in the M active tiles
    px_off = torch.arange(TILE_FULL_PX, dtype=torch.int64, device=dev)
    py_tile = ty_t[:, None, None] * TILE_FULL_PX + px_off[None, :, None]  # (M, 16, 1)
    px_tile = tx_t[:, None, None] * TILE_FULL_PX + px_off[None, None, :]  # (M, 1, 16)
    py_tile = py_tile.expand(m_tiles, TILE_FULL_PX, TILE_FULL_PX)
    px_tile = px_tile.expand(m_tiles, TILE_FULL_PX, TILE_FULL_PX)
    in_img = (py_tile < h4) & (px_tile < w4)
    py_c = py_tile.clamp(0, h4 - 1)
    px_c = px_tile.clamp(0, w4 - 1)

    valid_flat = in_img.reshape(-1)
    y_act = py_c.reshape(-1)[valid_flat]   # (P,)
    x_act = px_c.reshape(-1)[valid_flat]   # (P,)
    c_ids = c_ids_px.reshape(-1, MAX_TILE_CANDS)[valid_flat]      # (P, 4)
    c_va = c_va_px.reshape(-1, MAX_TILE_CANDS, 2)[valid_flat]     # (P, 4, 2)
    c_vb = c_vb_px.reshape(-1, MAX_TILE_CANDS, 2)[valid_flat]     # (P, 4, 2)
    c_on = c_on_px.reshape(-1, MAX_TILE_CANDS)[valid_flat]        # (P, 4)
    p_act = int(y_act.numel())

    # Center pixel luma (+ optional chroma weighted by ops.FIELD_WT = (1.0, 0.7, 0.7)).
    # Sample reference and warped 4:2:0 chroma via the identical bilinear align_corners=False
    # helper (`_sample_plane_at_coords`, matching `ops.bil` center coords `(x4+0.5)/2, (y4+0.5)/2`)
    # so zero motion and exact integer chroma shifts (dx, dy) = (2*kx, 2*ky) yield 0.0 residual.
    use_uv = UV_half is not None
    w_u, w_v = float(ops.FIELD_WT[1]), float(ops.FIELD_WT[2])
    y_center = Y4_f[y_act, x_act]
    if use_uv:
        UV_f = UV_half.to(dev).float()
        uv_center = _sample_plane_at_coords(UV_f, x_act.float(), y_act.float(), w4, h4)
        u_center = uv_center[0]
        v_center = uv_center[1]
    else:
        UV_f = None
        u_center = v_center = None

    J4_f = J4.to(dev).float() if J4 is not None else None
    K4_f = K4.to(dev).float() if K4 is not None else None
    J_uv_f = J_uv.to(dev).float() if (use_uv and J_uv is not None) else None
    K_uv_f = K_uv.to(dev).float() if (use_uv and K_uv is not None) else None

    # Precompute 5x5 edge weights once across all 4 candidates: w = exp(-|I_c - I_nb| / (2 * sc))
    offsets_5x5 = [(dy, dx) for dy in (-2, -1, 0, 1, 2) for dx in (-2, -1, 0, 1, 2)]
    inv_2sc = 1.0 / (EDGE_WEIGHT_SIGMA_MULT * sc_safe)

    num_j = torch.zeros((p_act, MAX_TILE_CANDS), dtype=torch.float32, device=dev)
    den_j = torch.zeros((p_act, MAX_TILE_CANDS), dtype=torch.float32, device=dev)
    num_k = torch.zeros((p_act, MAX_TILE_CANDS), dtype=torch.float32, device=dev)
    den_k = torch.zeros((p_act, MAX_TILE_CANDS), dtype=torch.float32, device=dev)
    den_tot = torch.zeros((p_act,), dtype=torch.float32, device=dev)

    for dy, dx in offsets_5x5:
        ny = (y_act + dy).clamp(0, h4 - 1)
        nx = (x_act + dx).clamp(0, w4 - 1)
        ny_f = ny.float()
        nx_f = nx.float()
        y_nb = Y4_f[ny, nx]
        d_edge = (y_center - y_nb).abs()
        if use_uv and UV_f is not None and u_center is not None and v_center is not None:
            if dy == 0 and dx == 0:
                u_nb = u_center
                v_nb = v_center
            else:
                uv_nb = _sample_plane_at_coords(UV_f, nx_f, ny_f, w4, h4)
                u_nb = uv_nb[0]
                v_nb = uv_nb[1]
            d_edge = d_edge + w_u * (u_center - u_nb).abs() + w_v * (v_center - v_nb).abs()
        else:
            u_nb = v_nb = None

        # Guard w_nb against non-finite d_edge so a single NaN Y4 pixel stays isolated
        w_nb = torch.where(torch.isfinite(d_edge), torch.exp(-d_edge * inv_2sc), torch.zeros_like(d_edge))  # (P,)
        den_tot = den_tot + w_nb
        for slot in range(MAX_TILE_CANDS):
            on_s = c_on[:, slot]
            if not bool(on_s.any()):
                continue
            if J4_f is not None:
                fx = nx_f + 2.0 * c_va[:, slot, 0]
                fy = ny_f + 2.0 * c_va[:, slot, 1]
                ins = on_s & (fx >= 0.0) & (fx <= float(w4 - 1)) & (fy >= 0.0) & (fy <= float(h4 - 1))
                ix_s = fx.round().long().clamp(0, w4 - 1)
                iy_s = fy.round().long().clamp(0, h4 - 1)
                ins = ins & (~bar_next_b[iy_s, ix_s])
                j_y = _sample_plane_at_coords(J4_f[None], fx, fy, w4, h4)[0]
                err = (y_nb - j_y).abs()
                if use_uv and J_uv_f is not None and u_nb is not None and v_nb is not None:
                    j_uv_s = _sample_plane_at_coords(J_uv_f, fx, fy, w4, h4)
                    err = err + w_u * (u_nb - j_uv_s[0]).abs() + w_v * (v_nb - j_uv_s[1]).abs()
                ins = ins & torch.isfinite(err)
                # Guard with torch.where so IEEE-754 0.0 * NaN / 0.0 * Inf never poisons accumulators
                num_j[:, slot] += torch.where(ins, w_nb * err, torch.zeros_like(err))
                den_j[:, slot] += torch.where(ins, w_nb, torch.zeros_like(w_nb))

            if K4_f is not None:
                bx = nx_f + 2.0 * c_vb[:, slot, 0]
                by = ny_f + 2.0 * c_vb[:, slot, 1]
                ins = on_s & (bx >= 0.0) & (bx <= float(w4 - 1)) & (by >= 0.0) & (by <= float(h4 - 1))
                ix_s = bx.round().long().clamp(0, w4 - 1)
                iy_s = by.round().long().clamp(0, h4 - 1)
                ins = ins & (~bar_prev_b[iy_s, ix_s])
                k_y = _sample_plane_at_coords(K4_f[None], bx, by, w4, h4)[0]
                err = (y_nb - k_y).abs()
                if use_uv and K_uv_f is not None and u_nb is not None and v_nb is not None:
                    k_uv_s = _sample_plane_at_coords(K_uv_f, bx, by, w4, h4)
                    err = err + w_u * (u_nb - k_uv_s[0]).abs() + w_v * (v_nb - k_uv_s[1]).abs()
                ins = ins & torch.isfinite(err)
                num_k[:, slot] += torch.where(ins, w_nb * err, torch.zeros_like(err))
                den_k[:, slot] += torch.where(ins, w_nb, torch.zeros_like(w_nb))

    inf_t = torch.full((p_act, MAX_TILE_CANDS), float("inf"), dtype=torch.float32, device=dev)
    min_den = (PATCH_MIN_INBOUNDS_FRAC * den_tot)[:, None]
    e_j = torch.where((den_j >= min_den) & (den_j > _EPS), num_j / den_j.clamp(min=_EPS), inf_t)
    e_k = torch.where((den_k >= min_den) & (den_k > _EPS), num_k / den_k.clamp(min=_EPS), inf_t)
    e_cand = torch.where(c_on, torch.minimum(e_j, e_k), inf_t)

    best_err, best_slot = e_cand.min(dim=1)
    best_id = c_ids.gather(1, best_slot[:, None])[:, 0]

    # Entry #25 #2: seen in NO neighbour frame -> mark `unknown`, take NO motion from bad match
    unseen_thresh = UNSEEN_NOISE_MULT * sc_safe * scale
    unseen_act = (~torch.isfinite(best_err)) | (best_err > unseen_thresh)
    bar_act = bar4_b[y_act, x_act]
    unseen_act = unseen_act & (~bar_act)

    # Write decided active-tile labels and unseen marks onto full-res canvas
    active_px_mask4 = torch.zeros((h4, w4), dtype=torch.bool, device=dev)
    active_px_mask4[y_act, x_act] = True

    decided_act = torch.where(bar_act, torch.zeros_like(best_id), torch.where(unseen_act, torch.full_like(best_id, -1), best_id))
    label4[y_act, x_act] = decided_act
    unknown4[y_act, x_act] = unseen_act

    # Rim continuation (RIM_CONT_ROUNDS = 1-cell fixed rounds strictly on active unseen pixels):
    # continue colour-matching rim, else fall back to scene (0) while keeping unknown4 = True.
    rim_tol = EDGE_WEIGHT_SIGMA_MULT * sc_safe * scale
    if bool(unseen_act.any()):
        u_idx = torch.nonzero(unseen_act, as_tuple=False)[:, 0]
        uy = y_act[u_idx]
        ux = x_act[u_idx]
        u_y0 = Y4_f[uy, ux]
        if use_uv and UV_f is not None:
            u_uv0 = _sample_plane_at_coords(UV_f, ux.float(), uy.float(), w4, h4)
            u_u0 = u_uv0[0]
            u_v0 = u_uv0[1]
        else:
            u_u0 = u_v0 = None

        for _ in range(RIM_CONT_ROUNDS):
            cur_u_lbl = label4[uy, ux]
            pending = cur_u_lbl < 0
            if not bool(pending.any()):
                break
            best_col_d = torch.full((uy.numel(),), float("inf"), dtype=torch.float32, device=dev)
            best_rim_lbl = torch.full_like(cur_u_lbl, -1)
            for dy, dx in ops.N8:
                ny = uy + dy
                nx = ux + dx
                ins = (ny >= 0) & (ny < h4) & (nx >= 0) & (nx < w4)
                ny_c = ny.clamp(0, h4 - 1)
                nx_c = nx.clamp(0, w4 - 1)
                nb_l = label4[ny_c, nx_c]
                nb_ok = pending & ins & (nb_l >= 0) & (~bar4_b[ny_c, nx_c])
                if not bool(nb_ok.any()):
                    continue
                d_c = (u_y0 - Y4_f[ny_c, nx_c]).abs()
                if use_uv and UV_f is not None and u_u0 is not None and u_v0 is not None:
                    nb_uv = _sample_plane_at_coords(UV_f, nx_c.float(), ny_c.float(), w4, h4)
                    d_c = d_c + w_u * (u_u0 - nb_uv[0]).abs() + w_v * (u_v0 - nb_uv[1]).abs()
                take = nb_ok & (d_c <= rim_tol) & (d_c < best_col_d)
                best_col_d = torch.where(take, d_c, best_col_d)
                best_rim_lbl = torch.where(take, nb_l, best_rim_lbl)
            found = pending & (best_rim_lbl >= 0)
            if not bool(found.any()):
                break
            label4[uy[found], ux[found]] = best_rim_lbl[found]

        # Any unknown pixel without a matching continuing rim defaults strictly to scene (0), staying marked unknown
        still_un = label4[uy, ux] < 0
        if bool(still_un.any()):
            label4[uy[still_un], ux[still_un]] = 0

    # Entry #25 #1: Isolated-pixel-only cleanup (NO 3x3 majority passes! Thin 1-3 px lines survive 100%!)
    label4, iso_removed = isolated_pixel_cleanup(label4, active_mask=active_px_mask4 & (~bar4_b))
    label4 = torch.where(bar4_b, torch.zeros_like(label4), label4)

    active_px = ~bar4_b
    denom = max(float(active_px.float().sum()), 1.0)
    unk_pct = 100.0 * float((unknown4 & active_px).float().sum()) / denom

    return Step4Result(
        label4=label4,
        fg4_pre_pull=label4 > 0,
        unknown4=unknown4,
        active_tile_mask=allocated_tiles,
        all_active_tile_mask=all_active_tiles,
        overflow_tile_mask=overflow_tiles,
        active_tile_count=active_cnt,
        total_active_tile_count=total_active,
        tile_pool_cap=tile_cap,
        tile_overflow_count=overflow_cnt,
        unknown_pct=unk_pct,
        isolated_removed_count=iso_removed,
    )


# ==============================================================================
# Step 5 — Front / Behind Order (Colour-Blind Motion-Boundary Carry)
# ==============================================================================
def _dilated_motion_outline(label4: torch.Tensor, bar4: Optional[torch.Tensor], r_tol: int = CARRY_OUTLINE_TOL_PX4) -> torch.Tensor:
    """Colour-blind motion boundary mask in full-res, dilated by r_tol pixels."""
    lbl = label4.long()
    dev = lbl.device
    bar_b = bar4.to(dev).bool() if bar4 is not None else torch.zeros_like(lbl, dtype=torch.bool)
    edge = torch.zeros_like(lbl, dtype=torch.bool)
    for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1)):
        nb = _shift_int64_const(lbl, dy, dx, ISOLATED_SENTINEL)
        nb_bar = _shift_bool_false(bar_b, dy, dx)
        edge |= (nb != ISOLATED_SENTINEL) & (nb != lbl) & (~bar_b) & (~nb_bar)
    if r_tol > 0 and bool(edge.any()):
        edge = Fn.max_pool2d(edge[None, None].float(), 2 * r_tol + 1, 1, r_tol)[0, 0] > 0.5
    return edge & (~bar_b)


def step5_front_behind_order(
    label4: torch.Tensor,
    label4_next: Optional[torch.Tensor],
    label4_prev: Optional[torch.Tensor],
    ma_half: torch.Tensor,
    mb_half: torch.Tensor,
    wa_half: torch.Tensor,
    wb_half: torch.Tensor,
    active_tile_mask: torch.Tensor,
    *,
    bar4: Optional[torch.Tensor] = None,
    bar4_next: Optional[torch.Tensor] = None,
    bar4_prev: Optional[torch.Tensor] = None,
    thing_id_cell: Optional[torch.Tensor] = None,
    ma_cell: Optional[torch.Tensor] = None,
    mb_cell: Optional[torch.Tensor] = None,
    ext_id_cell: Optional[torch.Tensor] = None,
) -> Step5Result:
    """Step 5: Colour-blind motion-boundary carry (`k+1` and `k-1`) on sparse outline tiles.

    NEVER reads image pixel luma or chroma!
    At every boundary pixel separating label A and label B inside active tiles:
      - Carry boundary coordinate by Side A's motion and Side B's motion into `k+1` and `k-1`.
      - Side whose motion lands on the neighbour motion outline while the other does not is in front.
      - Pure tangential tie edges (`hit_a & hit_b` on every present neighbour with zero bar/conflict)
        are excluded from the pair-decision denominator (gated on `MIN_ORDER_NORMAL_EDGES` decided
        normal-edge support) so elongated objects moving parallel to long edges are never diluted.
      - Undecided (neither, conflict, OOB, black bar, missing neighbour, or insufficient normal
        support) defaults to thing-before-scene (`+UNDECIDED_DEFAULT_Q`) and sets
        `undecided_order4 = True` for Station 7.
    """
    dev = label4.device
    lbl = label4.long()
    h4, w4 = lbl.shape[-2:]
    h_half, w_half = ma_half.shape[-2:]
    hc = thing_id_cell.shape[-2] if thing_id_cell is not None else max(1, h_half // CELL_HALF_PX)
    wc = thing_id_cell.shape[-1] if thing_id_cell is not None else max(1, w_half // CELL_HALF_PX)
    ht, wt = active_tile_mask.shape[-2:]

    bar_b = bar4.to(dev).bool() if bar4 is not None else torch.zeros((h4, w4), dtype=torch.bool, device=dev)
    bar_n = bar4_next.to(dev).bool() if bar4_next is not None else torch.zeros((h4, w4), dtype=torch.bool, device=dev)
    bar_p = bar4_prev.to(dev).bool() if bar4_prev is not None else torch.zeros((h4, w4), dtype=torch.bool, device=dev)

    out_n = _dilated_motion_outline(label4_next.to(dev), bar_n) if label4_next is not None else None
    out_p = _dilated_motion_outline(label4_prev.to(dev), bar_p) if label4_prev is not None else None

    tid_c_dev = thing_id_cell.to(dev).long() if thing_id_cell is not None else None
    ext_c_dev = ext_id_cell.to(dev).long() if ext_id_cell is not None else tid_c_dev

    # Default q_cell: +1.0 on scene cells, UNDECIDED_DEFAULT_Q (+0.15) on thing cells until decided by
    # actual Thing-vs-Scene motion-boundary carry (so border-only or bar-only things stay visibly undecided!).
    q_cell = torch.ones((hc, wc), dtype=torch.float32, device=dev)
    if tid_c_dev is not None:
        has_thing_cell = tid_c_dev > 0
    elif h4 == hc * CELL_FULL_PX and w4 == wc * CELL_FULL_PX:
        has_thing_cell = Fn.max_pool2d((lbl > 0)[None, None].float(), CELL_FULL_PX)[0, 0] > 0.5
    else:
        has_thing_cell = Fn.interpolate((lbl > 0)[None, None].float(), size=(hc, wc), mode="area")[0, 0] > 0.0
    q_cell = torch.where(has_thing_cell, torch.full_like(q_cell, UNDECIDED_DEFAULT_Q), q_cell)
    order_map4 = torch.zeros((h4, w4), dtype=torch.float32, device=dev)
    undecided_order4 = torch.zeros((h4, w4), dtype=torch.bool, device=dev)

    act_tiles = active_tile_mask.to(dev).bool()
    if not bool(act_tiles.any()):
        return Step5Result(
            q_cell=q_cell,
            order_map4=order_map4,
            undecided_order4=undecided_order4,
            undecided_order_pct=0.0,
            decided_front_tiles=0,
            decided_back_tiles=0,
            undecided_tiles=0,
            pair_orders={},
        )

    # Expand active tiles to exact full-res (h4, w4) mask (replicate-pad if direct caller passed smaller tile grid)
    act_mask4 = act_tiles.repeat_interleave(TILE_FULL_PX, dim=0).repeat_interleave(TILE_FULL_PX, dim=1)
    if act_mask4.shape[0] < h4 or act_mask4.shape[1] < w4:
        pad_b4 = max(0, h4 - act_mask4.shape[0])
        pad_r4 = max(0, w4 - act_mask4.shape[1])
        act_mask4 = Fn.pad(act_mask4[None, None].to(torch.uint8), (0, pad_r4, 0, pad_b4), mode="replicate")[0, 0] > 0
    act_mask4 = act_mask4[:h4, :w4]

    ma_f = ma_half.to(dev).float()
    mb_f = mb_half.to(dev).float()
    wa_f = wa_half.to(dev).float()
    wb_f = wb_half.to(dev).float()
    ma_c_dev = ma_cell.to(dev).float() if ma_cell is not None else None
    mb_c_dev = mb_cell.to(dev).float() if mb_cell is not None else None

    # Collect every edge's (tile, canonical_pair, vote, is_tang_tie) so neither Thing-vs-Thing ID-sign
    # votes nor two distinct Things meeting Scene in the same tile ever cancel each other!
    edge_records: List[
        Tuple[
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
        ]
    ] = []

    def _side_motion(y_px: torch.Tensor, x_px: torch.Tensor, side_lbl: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
        """Return exact motion (va, vb) for `side_lbl` at full-res (y_px, x_px) without cross-ID bleed."""
        yh = torch.div(y_px, 2, rounding_mode="floor").clamp(0, h_half - 1)
        xh = torch.div(x_px, 2, rounding_mode="floor").clamp(0, w_half - 1)
        is_sc = side_lbl == 0
        va = torch.where(is_sc[None], wa_f[:, yh, xh], ma_f[:, yh, xh])
        vb = torch.where(is_sc[None], wb_f[:, yh, xh], mb_f[:, yh, xh])
        # If Step 4 moved a sub-cell boundary across cells, fetch the exact matching ID from the 3x3 cell window
        if tid_c_dev is not None and ma_c_dev is not None and mb_c_dev is not None and ext_c_dev is not None:
            cy = torch.div(y_px, CELL_FULL_PX, rounding_mode="floor").clamp(0, hc - 1)
            cx = torch.div(x_px, CELL_FULL_PX, rounding_mode="floor").clamp(0, wc - 1)
            mismatch = (~is_sc) & (ext_c_dev[cy, cx] != side_lbl)
            if bool(mismatch.any()):
                num_a = torch.zeros_like(va)
                num_b = torch.zeros_like(vb)
                den = torch.zeros((y_px.numel(),), dtype=torch.float32, device=dev)
                for dy_c in (-1, 0, 1):
                    yy_c = (cy + dy_c).clamp(0, hc - 1)
                    for dx_c in (-1, 0, 1):
                        xx_c = (cx + dx_c).clamp(0, wc - 1)
                        m_id = mismatch & ((tid_c_dev[yy_c, xx_c] == side_lbl) | (ext_c_dev[yy_c, xx_c] == side_lbl))
                        mf = m_id.float()
                        num_a = num_a + mf[None] * ma_c_dev[:, yy_c, xx_c]
                        num_b = num_b + mf[None] * mb_c_dev[:, yy_c, xx_c]
                        den = den + mf
                fix = mismatch & (den > 0.0)
                va = torch.where(fix[None], num_a / den.clamp(min=_EPS)[None], va)
                vb = torch.where(fix[None], num_b / den.clamp(min=_EPS)[None], vb)
        return va, vb

    def _carry_vote(
        y_px: torch.Tensor,
        x_px: torch.Tensor,
        v_a: torch.Tensor,
        v_b: torch.Tensor,
        nb_outline: Optional[torch.Tensor],
        nb_bar: torch.Tensor,
    ) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        """Return (vote in {-1,0,+1}, valid_carry bool, both_hit bool) for one neighbour frame."""
        if nb_outline is None:
            z = torch.zeros((y_px.numel(),), dtype=torch.int8, device=dev)
            f = torch.zeros((y_px.numel(),), dtype=torch.bool, device=dev)
            return z, f, f
        xa = (x_px.float() + 2.0 * v_a[0]).round().long()
        ya = (y_px.float() + 2.0 * v_a[1]).round().long()
        xb = (x_px.float() + 2.0 * v_b[0]).round().long()
        yb = (y_px.float() + 2.0 * v_b[1]).round().long()
        fin = (
            torch.isfinite(v_a[0])
            & torch.isfinite(v_a[1])
            & torch.isfinite(v_b[0])
            & torch.isfinite(v_b[1])
        )
        in_a = (xa >= 0) & (xa < w4) & (ya >= 0) & (ya < h4)
        in_b = (xb >= 0) & (xb < w4) & (yb >= 0) & (yb < h4)
        xa_c, ya_c = xa.clamp(0, w4 - 1), ya.clamp(0, h4 - 1)
        xb_c, yb_c = xb.clamp(0, w4 - 1), yb.clamp(0, h4 - 1)
        valid = fin & in_a & in_b & (~nb_bar[ya_c, xa_c]) & (~nb_bar[yb_c, xb_c])
        hit_a = valid & nb_outline[ya_c, xa_c]
        hit_b = valid & nb_outline[yb_c, xb_c]
        both_hit = hit_a & hit_b
        vote = torch.where(
            hit_a & (~hit_b),
            torch.ones((y_px.numel(),), dtype=torch.int8, device=dev),
            torch.where(
                hit_b & (~hit_a),
                torch.full((y_px.numel(),), -1, dtype=torch.int8, device=dev),
                torch.zeros((y_px.numel(),), dtype=torch.int8, device=dev),
            ),
        )
        return vote, valid, both_hit

    # Evaluate only 2 directed half-edges (+row, +col) to count every undirected boundary edge once
    # Plus handle boundaries touching a black bar (bar boundary -> strictly undecided!)
    has_n = out_n is not None
    has_p = out_p is not None
    for dy, dx in ((0, 1), (1, 0)):
        nb_lbl = _shift_int64_const(lbl, dy, dx, ISOLATED_SENTINEL)
        nb_bar = _shift_bool_false(bar_b, dy, dx)
        in_nb = nb_lbl != ISOLATED_SENTINEL
        diff_edge = act_mask4 & in_nb & (nb_lbl != lbl) & (~(bar_b & nb_bar))
        if not bool(diff_edge.any()):
            continue

        ey, ex = torch.nonzero(diff_edge, as_tuple=True)
        ny = ey + dy
        nx = ex + dx
        la = lbl[ey, ex]
        lb = lbl[ny, nx]
        touches_bar = bar_b[ey, ex] | bar_b[ny, nx]

        va_a, vb_a = _side_motion(ey, ex, la)
        va_b, vb_b = _side_motion(ny, nx, lb)

        # Forward carry to k+1 uses (va_a, va_b); backward carry to k-1 uses (vb_a, vb_b)
        vote_n, _, both_n = _carry_vote(ey, ex, va_a, va_b, out_n, bar_n)
        vote_p, _, both_p = _carry_vote(ey, ex, vb_a, vb_b, out_p, bar_p)

        # Combine k+1 and k-1: disagreement -> 0 (hard undecided); bar touch -> 0 (hard undecided)
        conflict = (vote_n.int() * vote_p.int()) < 0
        v_sum = vote_n.int() + vote_p.int()
        edge_v = torch.where(
            touches_bar | conflict,
            torch.zeros_like(v_sum),
            torch.where(v_sum > 0, torch.ones_like(v_sum), torch.where(v_sum < 0, -torch.ones_like(v_sum), torch.zeros_like(v_sum))),
        )
        # Pure tangential tie: edge_v == 0, no bar/conflict, and every present neighbour hits BOTH outlines
        n_ok_tie = both_n if has_n else torch.ones_like(touches_bar)
        p_ok_tie = both_p if has_p else torch.ones_like(touches_bar)
        is_tang_tie = (
            (edge_v == 0)
            & (~touches_bar)
            & (~conflict)
            & (both_n | both_p)
            & n_ok_tie
            & p_ok_tie
        )

        # Canonical orientation:
        # Thing vs Scene: +1 = Thing before Scene, -1 = Scene before Thing; canonical pair (tid, 0)
        # Thing vs Thing: +1 = lower ID before higher ID, -1 = higher ID before lower ID; pair (id_lo, id_hi)
        is_ts = (la == 0) ^ (lb == 0)
        flip_sign = ((la == 0) & (lb > 0)) | ((la > 0) & (lb > 0) & (la > lb))
        orient_v = torch.where(flip_sign, -edge_v, edge_v)
        pa = torch.where(flip_sign, lb, la)
        pb = torch.where(flip_sign, la, lb)

        t_flat = torch.div(ey, TILE_FULL_PX, rounding_mode="floor").clamp(0, ht - 1) * wt + torch.div(
            ex, TILE_FULL_PX, rounding_mode="floor"
        ).clamp(0, wt - 1)

        edge_records.append((ey, ex, ny, nx, t_flat, pa, pb, orient_v, is_ts, is_tang_tie))

    pair_orders: Dict[Tuple[int, int], float] = {}
    tile_has_undec = torch.zeros((ht * wt,), dtype=torch.bool, device=dev)
    tile_has_dec_tt = torch.zeros((ht * wt,), dtype=torch.bool, device=dev)
    tile_has_ts = torch.zeros((ht * wt,), dtype=torch.bool, device=dev)
    tile_has_front_ts = torch.zeros((ht * wt,), dtype=torch.bool, device=dev)
    tile_has_back_ts = torch.zeros((ht * wt,), dtype=torch.bool, device=dev)

    # Cell-level positive thing ID reference for per-(tile, tid) q_cell assignment (zero cross-thing cancellation!)
    if tid_c_dev is not None:
        cell_tid_ref = tid_c_dev
    elif h4 == hc * CELL_FULL_PX and w4 == wc * CELL_FULL_PX:
        cell_tid_ref = lbl.reshape(hc, CELL_FULL_PX, wc, CELL_FULL_PX).amax(dim=(1, 3))
    else:
        yy_ref = (torch.arange(hc, device=dev) * CELL_FULL_PX + CELL_FULL_PX // 2).clamp(0, h4 - 1)
        xx_ref = (torch.arange(wc, device=dev) * CELL_FULL_PX + CELL_FULL_PX // 2).clamp(0, w4 - 1)
        cell_tid_ref = lbl[yy_ref[:, None], xx_ref[None, :]]
    cell_assigned_from_tile = torch.zeros((hc, wc), dtype=torch.bool, device=dev)

    if edge_records:
        all_ey = torch.cat([r[0] for r in edge_records])
        all_ex = torch.cat([r[1] for r in edge_records])
        all_ny = torch.cat([r[2] for r in edge_records])
        all_nx = torch.cat([r[3] for r in edge_records])
        all_tf = torch.cat([r[4] for r in edge_records])
        all_pa = torch.cat([r[5] for r in edge_records])
        all_pb = torch.cat([r[6] for r in edge_records])
        all_ov = torch.cat([r[7] for r in edge_records])
        all_is_ts = torch.cat([r[8] for r in edge_records])
        all_is_tang = torch.cat([r[9] for r in edge_records])

        # Group strictly by (tile_flat, pa, pb) — zero int64 overflow & zero cross-pair vote cancellation!
        tp_keys = torch.stack([all_tf, all_pa, all_pb], dim=1)  # (E, 3)
        uniq_tp, inv_tp = torch.unique(tp_keys, dim=0, return_inverse=True)
        n_grp = int(uniq_tp.shape[0])

        grp_pos = torch.zeros((n_grp,), dtype=torch.float32, device=dev)
        grp_neg = torch.zeros((n_grp,), dtype=torch.float32, device=dev)
        grp_hard = torch.zeros((n_grp,), dtype=torch.float32, device=dev)
        grp_tang = torch.zeros((n_grp,), dtype=torch.float32, device=dev)
        grp_pos.index_add_(0, inv_tp, (all_ov > 0).float())
        grp_neg.index_add_(0, inv_tp, (all_ov < 0).float())
        grp_hard.index_add_(0, inv_tp, ((all_ov == 0) & (~all_is_tang)).float())
        grp_tang.index_add_(0, inv_tp, all_is_tang.float())

        # Vectorized global per-pair (pa, pb) aggregation (ZERO per-tile Python host-sync loop!)
        uniq_pairs, grp_to_pair = torch.unique(uniq_tp[:, 1:3], dim=0, return_inverse=True)
        n_pairs = int(uniq_pairs.shape[0])
        p_pos = torch.zeros((n_pairs,), dtype=torch.float32, device=dev)
        p_neg = torch.zeros((n_pairs,), dtype=torch.float32, device=dev)
        p_hard = torch.zeros((n_pairs,), dtype=torch.float32, device=dev)
        p_pos.index_add_(0, grp_to_pair, grp_pos)
        p_neg.index_add_(0, grp_to_pair, grp_neg)
        p_hard.index_add_(0, grp_to_pair, grp_hard)

        # Exclude tangential ties from pair-decision denominator; gate on MIN_ORDER_NORMAL_EDGES support!
        p_normal = p_pos + p_neg
        p_eff_tot = p_normal + p_hard
        p_net = (p_pos - p_neg) / p_eff_tot.clamp(min=1.0)
        p_decided = (p_normal >= float(MIN_ORDER_NORMAL_EDGES)) & (p_net.abs() >= ORDER_DECIDED_LEV)
        p_is_ts = (uniq_pairs[:, 0] > 0) & (uniq_pairs[:, 1] == 0)
        p_final_val = torch.where(
            p_decided,
            p_net,
            torch.where(p_is_ts, torch.full_like(p_net, UNDECIDED_DEFAULT_Q), torch.zeros_like(p_net)),
        )

        # Per-(tile, pair) decision: exclude tangential ties from denominator; pure-tangential tiles
        # (zero normal edges AND zero hard-undecided edges) inherit their global pair's decided verdict!
        grp_normal = grp_pos + grp_neg
        grp_eff_tot = grp_normal + grp_hard
        grp_net_local = (grp_pos - grp_neg) / grp_eff_tot.clamp(min=1.0)
        grp_pure_tang = (grp_eff_tot == 0.0) & (grp_tang > 0.0)

        grp_pair_dec = p_decided[grp_to_pair]
        grp_pair_net = p_net[grp_to_pair]
        grp_local_dec = (grp_normal > 0.0) & (grp_net_local.abs() >= ORDER_DECIDED_LEV)

        grp_decided = torch.where(grp_pure_tang, grp_pair_dec, grp_local_dec)
        grp_net = torch.where(grp_pure_tang, grp_pair_net, grp_net_local)
        grp_undec = ~grp_decided
        grp_is_ts = (uniq_tp[:, 1] > 0) & (uniq_tp[:, 2] == 0)

        # Tile-level undecided, Thing-vs-Scene front/back, & decided Thing-vs-Thing summary
        grp_tiles = uniq_tp[:, 0]
        if bool(grp_undec.any()):
            tile_has_undec[grp_tiles[grp_undec]] = True
        if bool(grp_is_ts.any()):
            tile_has_ts[grp_tiles[grp_is_ts]] = True
        front_ts_mask = grp_is_ts & grp_decided & (grp_net > 0.0)
        if bool(front_ts_mask.any()):
            tile_has_front_ts[grp_tiles[front_ts_mask]] = True
        back_ts_mask = grp_is_ts & grp_decided & (grp_net < 0.0)
        if bool(back_ts_mask.any()):
            tile_has_back_ts[grp_tiles[back_ts_mask]] = True
        dec_tt_mask = grp_decided & (~grp_is_ts)
        if bool(dec_tt_mask.any()):
            tile_has_dec_tt[grp_tiles[dec_tt_mask]] = True

        # Scatter per-(tile, pair) verdicts onto their exact non-bar boundary pixels
        edge_dec = grp_decided[inv_tp]
        edge_und = grp_undec[inv_tp]
        edge_ord = torch.where(
            edge_dec,
            grp_net[inv_tp],
            torch.where(all_is_ts, torch.full_like(all_ov, UNDECIDED_DEFAULT_Q, dtype=torch.float32), torch.zeros_like(all_ov, dtype=torch.float32)),
        )
        ok_a = ~bar_b[all_ey, all_ex]
        ok_b = ~bar_b[all_ny, all_nx]
        if bool((edge_und & ok_a).any()):
            undecided_order4[all_ey[edge_und & ok_a], all_ex[edge_und & ok_a]] = True
        if bool((edge_und & ok_b).any()):
            undecided_order4[all_ny[edge_und & ok_b], all_nx[edge_und & ok_b]] = True
        if bool(ok_a.any()):
            order_map4[all_ey[ok_a], all_ex[ok_a]] = edge_ord[ok_a]
        if bool(ok_b.any()):
            order_map4[all_ny[ok_b], all_nx[ok_b]] = edge_ord[ok_b]

        # Vectorized per-(tile, tid) q_cell scatter (ZERO per-tile Python loop, zero cross-thing cancellation!)
        if bool(grp_is_ts.any()):
            ts_g_idx = torch.nonzero(grp_is_ts, as_tuple=False)[:, 0]
            t_ts = uniq_tp[ts_g_idx, 0]
            tid_ts = uniq_tp[ts_g_idx, 1]
            q_ts = torch.where(
                grp_decided[ts_g_idx],
                grp_net[ts_g_idx],
                torch.full((ts_g_idx.numel(),), UNDECIDED_DEFAULT_Q, dtype=torch.float32, device=dev),
            )
            ty_ts = torch.div(t_ts, wt, rounding_mode="floor")
            tx_ts = t_ts % wt
            off_y = torch.tensor([0, 0, 1, 1], dtype=torch.int64, device=dev)
            off_x = torch.tensor([0, 1, 0, 1], dtype=torch.int64, device=dev)
            cy_cand = ty_ts[:, None] * TILE_CELLS + off_y[None, :]  # (G_ts, 4)
            cx_cand = tx_ts[:, None] * TILE_CELLS + off_x[None, :]  # (G_ts, 4)
            in_c = (cy_cand < hc) & (cx_cand < wc)
            cy_s = cy_cand.clamp(0, hc - 1)
            cx_s = cx_cand.clamp(0, wc - 1)
            match_c = in_c & (cell_tid_ref[cy_s, cx_s] == tid_ts[:, None])
            if bool(match_c.any()):
                g_hit, s_hit = torch.nonzero(match_c, as_tuple=True)
                cy_hit = cy_s[g_hit, s_hit]
                cx_hit = cx_s[g_hit, s_hit]
                q_cell[cy_hit, cx_hit] = q_ts[g_hit]
                cell_assigned_from_tile[cy_hit, cx_hit] = True

        # Vectorized interior thing-cell fill from global Thing-vs-Scene pair verdicts
        if bool(p_is_ts.any()):
            ts_ids_sorted = uniq_pairs[p_is_ts, 0]  # strictly ascending (from torch.unique dim=0)
            ts_vals_sorted = p_final_val[p_is_ts]
            need_int = (cell_tid_ref > 0) & (~cell_assigned_from_tile)
            if bool(need_int.any()):
                int_ids = cell_tid_ref[need_int]
                pos_s = torch.searchsorted(ts_ids_sorted, int_ids)
                in_rng = pos_s < ts_ids_sorted.numel()
                pos_c = pos_s.clamp(0, ts_ids_sorted.numel() - 1)
                found_int = in_rng & (ts_ids_sorted[pos_c] == int_ids)
                if bool(found_int.any()):
                    ny_i, nx_i = torch.nonzero(need_int, as_tuple=True)
                    q_cell[ny_i[found_int], nx_i[found_int]] = ts_vals_sorted[pos_c[found_int]]

        # Compact pair_orders output dict (O(num_unique_pairs), never O(num_tiles))
        for (a_id_i, b_id_i), val_f in zip(uniq_pairs.tolist(), p_final_val.tolist()):
            a_id = int(a_id_i)
            b_id = int(b_id_i)
            v_f = float(val_f)
            pair_orders[(a_id, b_id)] = v_f
            pair_orders[(b_id, a_id)] = -v_f

    tile_front = (~tile_has_undec) & (tile_has_front_ts | ((~tile_has_ts) & tile_has_dec_tt))
    tile_back = (~tile_has_undec) & tile_has_back_ts
    tile_undecided = tile_has_undec

    active_px = ~bar_b
    denom = max(float(active_px.float().sum()), 1.0)
    undec_pct = 100.0 * float((undecided_order4 & active_px).float().sum()) / denom

    return Step5Result(
        q_cell=q_cell,
        order_map4=order_map4,
        undecided_order4=undecided_order4,
        undecided_order_pct=undec_pct,
        decided_front_tiles=int(tile_front.sum().item()),
        decided_back_tiles=int(tile_back.sum().item()),
        undecided_tiles=int(tile_undecided.sum().item()),
        pair_orders=pair_orders,
    )


# ==============================================================================
# End-to-End Frame & Station 3-4 Drop-In Assembly
# ==============================================================================
def _build_lite_owner_data(
    frame_idx: int,
    I_half: torch.Tensor,
    Y4: torch.Tensor,
    va_half: torch.Tensor,
    vb_half: torch.Tensor,
    wa_cell: torch.Tensor,
    wb_cell: torch.Tensor,
    ma_cell: torch.Tensor,
    mb_cell: torch.Tensor,
    thing_id_cell: torch.Tensor,
    trust_half: torch.Tensor,
    q_cell: torch.Tensor,
    sc: float,
    grid: ops.Grid,
) -> ops.OwnerData:
    """Build lightweight ops.OwnerData matching Station 5/6/7 contract fields (`va, vb, wa, wb, a, b, D, q, s, trust, n`)."""
    dev = I_half.device
    hc, wc = thing_id_cell.shape
    # 2-slot canonical motion table per cell: slot 0 = scene (camera), slot 1 = thing motion
    a_slots = torch.stack([wa_cell.to(dev).float(), ma_cell.to(dev).float()], dim=0)  # (2, 2, HC, WC)
    b_slots = torch.stack([wb_cell.to(dev).float(), mb_cell.to(dev).float()], dim=0)  # (2, 2, HC, WC)
    D_mat = torch.zeros((2, 2, hc, wc), dtype=torch.float32, device=dev)
    D_mat[1, 0] = q_cell.to(dev).float()
    D_mat[0, 1] = -q_cell.to(dev).float()
    S4 = ops.u2(torch.arange(grid.H * grid.W, dtype=torch.int64, device=dev).reshape(grid.H, grid.W))
    return ops.OwnerData(
        i=frame_idx,
        I=I_half,
        Y4=Y4,
        va=va_half,
        vb=vb_half,
        wa=wa_cell.to(dev).float(),
        wb=wb_cell.to(dev).float(),
        a=a_slots,
        b=b_slots,
        D=D_mat,
        q=q_cell.to(dev).float(),
        n=2,
        s=float(sc),
        trust=trust_half,
        ej=torch.zeros((grid.H, grid.W), dtype=torch.float32, device=dev),
        ek=torch.zeros((grid.H, grid.W), dtype=torch.float32, device=dev),
        S4=S4,
        bad4=None,
    )


def _half_owner_from_label4(lbl4: torch.Tensor, bar_half: torch.Tensor) -> torch.Tensor:
    """Downsample 4K refined `label4` to half-res `T_mat`, preserving thin lines & positive-ID majority."""
    h_even = (lbl4.shape[0] // 2) * 2
    w_even = (lbl4.shape[1] // 2) * 2
    lbl_e = lbl4[:h_even, :w_even]
    b_stack = torch.stack(
        [lbl_e[0::2, 0::2], lbl_e[0::2, 1::2], lbl_e[1::2, 0::2], lbl_e[1::2, 1::2]],
        dim=0,
    )  # (4, H, W)
    pos = b_stack > 0
    eq = (b_stack[:, None] == b_stack[None, :]) & pos[:, None] & pos[None, :]
    cnt = eq.sum(dim=1)  # (4, H, W), 0 on scene slots, 1..4 on positive-ID slots
    best_slot = cnt.argmax(dim=0)
    best_lbl = b_stack.gather(0, best_slot[None])[0]
    T_mat = torch.where(pos.any(dim=0), best_lbl, torch.zeros_like(best_lbl))
    bar_s = bar_half[: T_mat.shape[0], : T_mat.shape[1]]
    return torch.where(bar_s, torch.zeros_like(T_mat), T_mat)


def _refine_thing_motion_by_owner(
    ma_half: torch.Tensor,
    mb_half: torch.Tensor,
    T_mat: torch.Tensor,
    thing_id_cell: torch.Tensor,
    ext_id_cell: torch.Tensor,
    ma_cell: torch.Tensor,
    mb_cell: torch.Tensor,
    grid: ops.Grid,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Propagate Step 4 sub-cell owner motion onto half-res `(ma, mb)` wherever refined `T_mat`
    differs from coarse Step 3 cell ownership (`ext_id_cell[oy, ox]`).
    """
    dev = ma_half.device
    hc, wc = ext_id_cell.shape
    grid_Y = grid.Y.to(dev)
    grid_X = grid.X.to(dev)
    oy = torch.div((grid_Y - 0.5).long(), CELL_HALF_PX, rounding_mode="floor").clamp(0, hc - 1)
    ox = torch.div((grid_X - 0.5).long(), CELL_HALF_PX, rounding_mode="floor").clamp(0, wc - 1)

    tid_c = thing_id_cell.to(dev).long()
    ext_c = ext_id_cell.to(dev).long()
    mismatch = (T_mat > 0) & (ext_c[oy, ox] != T_mat)
    if not bool(mismatch.any()):
        return ma_half, mb_half

    ma_c = ma_cell.to(dev).float()
    mb_c = mb_cell.to(dev).float()
    my, mx = torch.nonzero(mismatch, as_tuple=True)
    m_tid = T_mat[my, mx]
    m_oy = oy[my, mx]
    m_ox = ox[my, mx]

    # 1. Exact same-ID bilinear lookup across the 2x2 enclosing cell corners (zero cross-ID bleed)
    gy = (grid_Y[my, mx] - 2.0) / float(CELL_HALF_PX)
    gx = (grid_X[my, mx] - 2.0) / float(CELL_HALF_PX)
    cy0 = gy.floor().long()
    cx0 = gx.floor().long()
    fy = (gy - cy0.float()).clamp(0.0, 1.0)
    fx = (gx - cx0.float()).clamp(0.0, 1.0)

    num_a = torch.zeros((2, my.numel()), dtype=torch.float32, device=dev)
    num_b = torch.zeros((2, my.numel()), dtype=torch.float32, device=dev)
    den = torch.zeros((my.numel(),), dtype=torch.float32, device=dev)
    for j in (0, 1):
        wy = fy if j else (1.0 - fy)
        ccy = (cy0 + j).clamp(0, hc - 1)
        for i in (0, 1):
            wx = fx if i else (1.0 - fx)
            ccx = (cx0 + i).clamp(0, wc - 1)
            same = (tid_c[ccy, ccx] == m_tid) | (ext_c[ccy, ccx] == m_tid)
            w_eff = (wy * wx) * same.float()
            num_a = num_a + w_eff[None] * ma_c[:, ccy, ccx]
            num_b = num_b + w_eff[None] * mb_c[:, ccy, ccx]
            den = den + w_eff

    # 2. Fallback 3x3 same-ID cell neighborhood for pixels shifted > 2 half-px from donor cell center
    need_nb = den <= _EPS
    if bool(need_nb.any()):
        nb_num_a = torch.zeros_like(num_a)
        nb_num_b = torch.zeros_like(num_b)
        nb_den = torch.zeros_like(den)
        for dy_c in (-1, 0, 1):
            yy_c = (m_oy + dy_c).clamp(0, hc - 1)
            for dx_c in (-1, 0, 1):
                xx_c = (m_ox + dx_c).clamp(0, wc - 1)
                sp = 1.0 if (dy_c == 0 or dx_c == 0) else 0.5
                is_core = tid_c[yy_c, xx_c] == m_tid
                is_ext = ext_c[yy_c, xx_c] == m_tid
                w_nb = torch.where(is_core, torch.full_like(den, 2.0 * sp), torch.where(is_ext, torch.full_like(den, sp), torch.zeros_like(den)))
                w_nb = torch.where(need_nb, w_nb, torch.zeros_like(w_nb))
                nb_num_a = nb_num_a + w_nb[None] * ma_c[:, yy_c, xx_c]
                nb_num_b = nb_num_b + w_nb[None] * mb_c[:, yy_c, xx_c]
                nb_den = nb_den + w_nb
        use_nb = need_nb & (nb_den > _EPS)
        num_a = torch.where(use_nb[None], nb_num_a, num_a)
        num_b = torch.where(use_nb[None], nb_num_b, num_b)
        den = torch.where(use_nb, nb_den, den)

    ok = den > _EPS
    if not bool(ok.any()):
        return ma_half, mb_half

    ma_out = ma_half.clone()
    mb_out = mb_half.clone()
    ma_out[:, my[ok], mx[ok]] = num_a[:, ok] / den[ok].clamp(min=_EPS)[None]
    mb_out[:, my[ok], mx[ok]] = num_b[:, ok] / den[ok].clamp(min=_EPS)[None]
    return ma_out, mb_out


def warp_frame_masks_to_shown(
    frame_masks4: Dict[int, torch.Tensor],
    fr: torch.Tensor,
    idx: torch.Tensor,
    pair_k: int,
    valid_mask4: Optional[torch.Tensor] = None,
) -> torch.Tensor:
    """Warp per-source-frame 4K boolean masks onto shown-frame coordinates via `(fr == slot)` and `idx`."""
    dev = fr.device
    h4, w4 = fr.shape[-2:]
    out = torch.zeros((h4, w4), dtype=torch.bool, device=dev)
    valid = (idx >= 0) & (idx < h4 * w4)
    if valid_mask4 is not None:
        valid = valid & valid_mask4.to(dev).bool()
    if not bool(valid.any()):
        return out
    idx_flat = idx.clamp(0, h4 * w4 - 1).reshape(-1)
    for slot, f_idx in ((0, pair_k), (1, pair_k + 1), (2, pair_k - 1), (3, pair_k + 2)):
        m = frame_masks4.get(f_idx)
        if m is None or not bool(m.any()):
            continue
        m_flat = m.to(dev).bool().reshape(-1)
        out |= valid & (fr == slot) & m_flat[idx_flat].reshape(h4, w4)
    return out


def _assemble_frame_output(
    frame_idx: int,
    Y4: torch.Tensor,
    I_half: torch.Tensor,
    s1: Step1Result,
    s2: Step2Result,
    s3: Step3Result,
    s4: Step4Result,
    s5: Step5Result,
    wa_cell: torch.Tensor,
    wb_cell: torch.Tensor,
    trust_cell: torch.Tensor,
    bar_half: torch.Tensor,
    barp: float,
    sc: float,
    threshold_scale: float,
    grid: ops.Grid,
    *,
    T_mat_override: Optional[torch.Tensor] = None,
    ma_half_override: Optional[torch.Tensor] = None,
    mb_half_override: Optional[torch.Tensor] = None,
) -> ThingsLiteFrameOutput:
    """Package Steps 1-5 into exact `FrameCutState`, `FrameThingMotion`, and Rev 2 metadata."""
    dev = Y4.device
    H, W = grid.H, grid.W

    # Half-res fg & T_mat from refined full-res label4 (preserves thin lines & positive-ID majority)
    T_mat = T_mat_override if T_mat_override is not None else _half_owner_from_label4(s4.label4, bar_half)
    fg_half = (T_mat > 0) & (~bar_half)

    # Sub-cell refined thing motions matching Step 4 owner boundaries (zero opposite-motion strip bleed!)
    if ma_half_override is not None and mb_half_override is not None:
        ma_ref, mb_ref = ma_half_override, mb_half_override
    else:
        ma_ref, mb_ref = _refine_thing_motion_by_owner(
            s3.ma, s3.mb, T_mat, s2.thing_id, s3.ext_id, s3.ma_cell, s3.mb_cell, grid
        )

    # Half-res camera motions (wa, wb)
    wa_half = Fn.interpolate(wa_cell.to(dev).float()[None], size=(H, W), mode="bilinear", align_corners=False)[0]
    wb_half = Fn.interpolate(wb_cell.to(dev).float()[None], size=(H, W), mode="bilinear", align_corners=False)[0]

    # Combined owner motion field (refined thing motion on fg, camera on scene)
    va_half = torch.where(fg_half[None], ma_ref, wa_half)
    vb_half = torch.where(fg_half[None], mb_ref, wb_half)

    # Unknown & unsure half-res masks (half-res so Station 7 warps via (fr == n_src) & idx!)
    unk_half = Fn.max_pool2d(s4.unknown4[None, None].float(), 2)[0, 0] > 0.5
    un_half = unk_half & (~fg_half) & (~bar_half)

    # Exclusion zone matching Station 3 contract (ops.PLAIN_D0["zone"] = 2, plus bar skirt)
    zone = ops.mx(fg_half, int(ops.PLAIN_D0["zone"]))
    if barp > 0.0:
        zone = zone | ops.mx(bar_half, 2)

    # Contract mats tuple (d_fp16, T_fp16, e_fp16, tr_fp16, va, vb)
    d_half = torch.minimum((va_half - wa_half).norm(dim=0), (vb_half - wb_half).norm(dim=0))
    T_thr = (MOTION_LINK_BASE + DEPTH_RATIO * wa_half.norm(dim=0)) * threshold_scale
    e_half = torch.where(unk_half, torch.full((H, W), UNSEEN_NOISE_MULT, device=dev), torch.zeros((H, W), device=dev))
    tr_half = Fn.interpolate(trust_cell.to(dev).float()[None, None], size=(H, W), mode="nearest")[0, 0]
    mats = (d_half.half(), T_thr.half(), e_half.half(), tr_half.half(), va_half, vb_half)

    P_owner = _build_lite_owner_data(
        frame_idx=frame_idx,
        I_half=I_half,
        Y4=Y4,
        va_half=va_half,
        vb_half=vb_half,
        wa_cell=wa_cell,
        wb_cell=wb_cell,
        ma_cell=s3.ma_cell,
        mb_cell=s3.mb_cell,
        thing_id_cell=s2.thing_id,
        trust_half=tr_half,
        q_cell=s5.q_cell,
        sc=sc,
        grid=grid,
    )

    cut_state = FrameCutState(
        frame_idx=frame_idx,
        owner_map=P_owner,
        fg=fg_half,
        fg4_pre_pull=s4.fg4_pre_pull,
        zone=zone,
        un=un_half,
        bar=bar_half,
        barp=barp,
        wa=wa_half,
        wb=wb_half,
        sc=float(sc),
        unk=unk_half,
        mats=mats,
        low="",
        unsure_pct=s4.unknown_pct,
        hook_unsure=unk_half,
    )

    thing_motion = FrameThingMotion(
        frame_idx=frame_idx,
        ma=ma_ref,
        mb=mb_ref,
        stiff_models=[],
        thrown_pct=s3.thrown_pct,
    )

    diag: Dict[str, Any] = {
        "frame_idx": frame_idx,
        "card_form": CARD_FORM,
        "card_ms_est": CARD_MS_EST,
        "threshold_scale": threshold_scale,
        "used_regional_median": s1.used_regional_median,
        "num_pieces": s2.num_pieces,
        "largest_pieces": [p.__dict__ for p in s2.largest_pieces],
        "thrown_pct": round(s3.thrown_pct, 4),
        "active_tile_count": s4.active_tile_count,
        "total_active_tile_count": s4.total_active_tile_count,
        "tile_pool_cap": s4.tile_pool_cap,
        "tile_overflow_count": s4.tile_overflow_count,
        "unknown_pct": round(s4.unknown_pct, 4),
        "isolated_removed_count": s4.isolated_removed_count,
        "undecided_order_pct": round(s5.undecided_order_pct, 4),
        "decided_front_tiles": s5.decided_front_tiles,
        "decided_back_tiles": s5.decided_back_tiles,
        "undecided_tiles": s5.undecided_tiles,
    }

    return ThingsLiteFrameOutput(
        frame_idx=frame_idx,
        step1=s1,
        step2=s2,
        step3=s3,
        step4=s4,
        step5=s5,
        cut_state=cut_state,
        thing_motion=thing_motion,
        fg_zone_un=(fg_half, zone, un_half),
        fg4_pre_pull=s4.fg4_pre_pull,
        ma_mb=(ma_ref, mb_ref),
        thing_id=s2.thing_id,
        T_mat=T_mat,
        undecided_order=s5.undecided_order4,
        unknown=s4.unknown4,
        card_form=CARD_FORM,
        card_ms_est=CARD_MS_EST,
        diagnostics=diag,
    )


def run_things_lite_frame(
    frame_idx: int,
    Y4: torch.Tensor,
    UV_half: torch.Tensor,
    I_half: torch.Tensor,
    v_a_cell: torch.Tensor,
    v_b_cell: Optional[torch.Tensor] = None,
    wa_cell: Optional[torch.Tensor] = None,
    wb_cell: Optional[torch.Tensor] = None,
    *,
    e_c: Optional[torch.Tensor] = None,
    trust_cell: Optional[torch.Tensor] = None,
    J4: Optional[torch.Tensor] = None,
    J_uv: Optional[torch.Tensor] = None,
    J_half: Optional[torch.Tensor] = None,
    K4: Optional[torch.Tensor] = None,
    K_uv: Optional[torch.Tensor] = None,
    K_half: Optional[torch.Tensor] = None,
    label4_next: Optional[torch.Tensor] = None,
    label4_prev: Optional[torch.Tensor] = None,
    bar4_next: Optional[torch.Tensor] = None,
    bar4_prev: Optional[torch.Tensor] = None,
    sc: Optional[float] = None,
    threshold_scale: float = 1.0,
    tile_pool_cap_frac: float = DEFAULT_TILE_POOL_CAP_FRAC,
    max_active_tiles: Optional[int] = None,
    top_k_pieces: int = 10,
) -> ThingsLiteFrameOutput:
    """Run all 5 fixed-round `things_lite` steps on a single frame tensor bundle."""
    scale = _validate_scale(threshold_scale)
    dev = Y4.device
    UV_half = UV_half.to(dev)
    I_half = I_half.to(dev)
    v_a_cell = v_a_cell.to(dev).float()
    v_b_cell = v_b_cell.to(dev).float() if v_b_cell is not None else None
    H, W = I_half.shape[-2:]
    grid = ops.get_grid(H, W, dev)

    bar_half, barp = detect_dark_bars_half(Y4)
    bar4 = ops.u2(bar_half)
    bar_cell = Fn.avg_pool2d(bar_half[None, None].float(), CELL_HALF_PX)[0, 0] > 0.5

    # Step 1 & Step 2: Thing vs Scene + Connected Things.
    # When `wb_cell is None` and `v_b_cell` is present, estimate backward pan via regional median
    # instead of defaulting `wb = -wa` (whip-pan coming to rest / asymmetric camera motion).
    # When forward `v_a_cell` is entirely non-finite (e.g. cut/end-of-shot) while `v_b_cell` is valid,
    # run Step 1 & Step 2 on `v_b_cell` against `wb_cell` (or its regional median).
    va_has_fin = bool((torch.isfinite(v_a_cell[0]) & torch.isfinite(v_a_cell[1])).any())
    vb_has_fin = (
        v_b_cell is not None
        and bool((torch.isfinite(v_b_cell[0]) & torch.isfinite(v_b_cell[1])).any())
    )
    if (not va_has_fin) and vb_has_fin:
        assert v_b_cell is not None
        s1 = step1_thing_vs_scene(
            v_b_cell, wb_cell, e_c, trust_cell, threshold_scale=scale, bar_cell=bar_cell
        )
        wb_eff = s1.v_cam
        wa_eff = wa_cell.to(dev).float() if wa_cell is not None else (-wb_eff)
        s2 = step2_connected_things(v_b_cell, s1.is_thing, threshold_scale=scale, top_k=top_k_pieces)
    else:
        s1 = step1_thing_vs_scene(
            v_a_cell, wa_cell, e_c, trust_cell, threshold_scale=scale, bar_cell=bar_cell
        )
        wa_eff = s1.v_cam
        if wb_cell is not None:
            wb_eff = wb_cell.to(dev).float()
        elif vb_has_fin:
            assert v_b_cell is not None
            wb_eff = _regional_median_2d(v_b_cell, k=NO_CAM_MEDIAN_K)
        else:
            wb_eff = -wa_eff
        s2 = step2_connected_things(v_a_cell, s1.is_thing, threshold_scale=scale, top_k=top_k_pieces)

    # Step 3: Non-rigid Thing Motion (cells -> half-res)
    s3 = step3_thing_motion(v_a_cell, v_b_cell, s2.thing_id, trust_cell, grid, threshold_scale=scale)

    # Noise scale sc
    sc_val = (
        float(sc)
        if sc is not None
        else estimate_noise_scale(I_half, J_half, K_half, v_a_cell, v_b_cell, grid)
    )

    # Step 4: Sparse 16x16 active-tile Outline Refinement
    s4 = step4_outline_refinement(
        Y4=Y4,
        UV_half=UV_half,
        J4=J4,
        J_uv=J_uv,
        K4=K4,
        K_uv=K_uv,
        thing_id=s2.thing_id,
        is_unsure=s1.is_unsure,
        ma_cell=s3.ma_cell,
        mb_cell=s3.mb_cell,
        wa_cell=wa_eff,
        wb_cell=wb_eff,
        sc=sc_val,
        threshold_scale=scale,
        bar4=bar4,
        bar4_next=bar4_next,
        bar4_prev=bar4_prev,
        tile_pool_cap_frac=tile_pool_cap_frac,
        max_active_tiles=max_active_tiles,
    )

    T_mat = _half_owner_from_label4(s4.label4, bar_half)
    ma_ref, mb_ref = _refine_thing_motion_by_owner(
        s3.ma, s3.mb, T_mat, s2.thing_id, s3.ext_id, s3.ma_cell, s3.mb_cell, grid
    )

    wa_half = Fn.interpolate(wa_eff[None], size=(H, W), mode="bilinear", align_corners=False)[0]
    wb_half = Fn.interpolate(wb_eff[None], size=(H, W), mode="bilinear", align_corners=False)[0]

    # Step 5: Colour-blind Front / Behind Order
    s5 = step5_front_behind_order(
        label4=s4.label4,
        label4_next=label4_next,
        label4_prev=label4_prev,
        ma_half=ma_ref,
        mb_half=mb_ref,
        wa_half=wa_half,
        wb_half=wb_half,
        active_tile_mask=s4.active_tile_mask,
        bar4=bar4,
        bar4_next=bar4_next,
        bar4_prev=bar4_prev,
        thing_id_cell=s2.thing_id,
        ma_cell=s3.ma_cell,
        mb_cell=s3.mb_cell,
        ext_id_cell=s3.ext_id,
    )

    trust_c = (
        trust_cell.to(dev).float()
        if trust_cell is not None
        else torch.ones_like(s2.thing_id, dtype=torch.float32)
    )
    return _assemble_frame_output(
        frame_idx=frame_idx,
        Y4=Y4,
        I_half=I_half,
        s1=s1,
        s2=s2,
        s3=s3,
        s4=s4,
        s5=s5,
        wa_cell=wa_eff,
        wb_cell=wb_eff,
        trust_cell=trust_c,
        bar_half=bar_half,
        barp=barp,
        sc=sc_val,
        threshold_scale=scale,
        grid=grid,
        T_mat_override=T_mat,
        ma_half_override=ma_ref,
        mb_half_override=mb_ref,
    )


def _resolve_frame_cell_motion_and_trust(
    fi: int,
    motion_in: MotionInOutput,
    hc: int,
    wc: int,
    device: torch.device,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Extract cell motions (va_cell, vb_cell) and trust_cell in [0, 1] from Station 2 MotionInOutput."""
    nx = motion_in.raw_pairs.get(fi)
    pv = motion_in.raw_pairs.get(fi - 1)
    tr_nx = motion_in.trust_pairs.get(fi)
    tr_pv = motion_in.trust_pairs.get(fi - 1)

    va = nx[0][:2].to(device).float() if nx is not None else None
    vb = pv[1][:2].to(device).float() if pv is not None else None
    if va is None and vb is None:
        z = torch.zeros((2, hc, wc), dtype=torch.float32, device=device)
        return z, z.clone(), torch.zeros((hc, wc), dtype=torch.float32, device=device)
    if va is None and vb is not None:
        va = -vb
    if vb is None and va is not None:
        vb = -va
    assert va is not None and vb is not None

    # Compute forward-backward visibility trust combined with optional matcher trust
    ta = ops.field_seen(nx[0].to(device).float(), nx[1].to(device).float()) if nx is not None else None
    tb = ops.field_seen(pv[1].to(device).float(), pv[0].to(device).float()) if pv is not None else None
    if tr_nx is not None and tr_nx[0] is not None:
        mt_a = tr_nx[0].to(device).float()
        if mt_a.shape != (hc, wc):
            mt_a = Fn.interpolate(mt_a[None, None], size=(hc, wc), mode="nearest")[0, 0]
        ta = mt_a if ta is None else torch.minimum(ta, mt_a)
    if tr_pv is not None and tr_pv[1] is not None:
        mt_b = tr_pv[1].to(device).float()
        if mt_b.shape != (hc, wc):
            mt_b = Fn.interpolate(mt_b[None, None], size=(hc, wc), mode="nearest")[0, 0]
        tb = mt_b if tb is None else torch.minimum(tb, mt_b)

    if ta is not None and tb is not None:
        # Where forward is occluded (ta < 0.5) but backward is clean (tb >= 0.5), use -vb on va!
        use_b = (ta < TRUST_MIN) & (tb >= TRUST_MIN)
        va = torch.where(use_b[None], -vb, va)
        use_a = (tb < TRUST_MIN) & (ta >= TRUST_MIN)
        vb = torch.where(use_a[None], -va, vb)
        trust = torch.maximum(ta, tb)
    elif ta is not None:
        trust = ta
    elif tb is not None:
        trust = tb
    else:
        trust = torch.ones((hc, wc), dtype=torch.float32, device=device)

    return va, vb, trust


def run_things_lite_stations34(
    eff_source: Any,
    time_out: TimeOutput,
    motion_in: MotionInOutput,
    switches: Optional[Dict[str, Any]],
    device: torch.device,
    *,
    threshold_scale: Optional[float] = None,
    tile_pool_cap_frac: float = DEFAULT_TILE_POOL_CAP_FRAC,
    max_active_tiles: Optional[int] = None,
    top_k_pieces: int = 10,
) -> ThingsLiteStationsOutput:
    """Drop-in stand-in executing Stations 3 & 4 together via `things_lite` across the full stencil."""
    sw = switches or {}
    scale = _validate_scale(
        threshold_scale if threshold_scale is not None else float(sw.get("things_lite_scale", 1.0))
    )
    dev = torch.device(device)
    k = time_out.pair_k
    Y_ref, _, I_ref = eff_source.frame(k)
    H, W = I_ref.shape[-2:]
    grid = ops.get_grid(H, W, dev)

    stencil = [fi for fi in time_out.stencil_indices if eff_source.lo <= fi <= eff_source.hi]
    if k not in stencil:
        stencil.append(k)
    if (k + 1) not in stencil and (k + 1) <= eff_source.hi:
        stencil.append(k + 1)
    stencil = sorted(set(stencil))

    # Load frames & run Steps 1-4 across all stencil frames first so Step 5 has neighbour outlines
    fr_data: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
    bar_data: Dict[int, Tuple[torch.Tensor, float, torch.Tensor, torch.Tensor]] = {}
    for fi in stencil:
        Yf, Uf, If = eff_source.frame(fi)
        Yf, Uf, If = Yf.to(dev), Uf.to(dev), If.to(dev)
        fr_data[fi] = (Yf, Uf, If)
        bh, bp = detect_dark_bars_half(Yf)
        b4 = ops.u2(bh)
        bc = Fn.avg_pool2d(bh[None, None].float(), CELL_HALF_PX)[0, 0] > 0.5
        bar_data[fi] = (bh, bp, b4, bc)

    stage14: Dict[int, Tuple[Step1Result, Step2Result, Step3Result, Step4Result, torch.Tensor, torch.Tensor, torch.Tensor, float]] = {}
    for fi in stencil:
        Yf, Uf, If = fr_data[fi]
        _, _, b4, bc = bar_data[fi]
        va_c, vb_c, tr_c = _resolve_frame_cell_motion_and_trust(fi, motion_in, grid.HC, grid.WC, dev)
        wa_raw, wb_raw = motion_in.walls.get(fi, (None, None))
        has_nx = motion_in.raw_pairs.get(fi) is not None
        has_pv = motion_in.raw_pairs.get(fi - 1) is not None
        va_has_fin = bool((torch.isfinite(va_c[0]) & torch.isfinite(va_c[1])).any())
        vb_has_fin = bool((torch.isfinite(vb_c[0]) & torch.isfinite(vb_c[1])).any())

        wa_in = wa_raw.to(dev).float() if wa_raw is not None else (
            None if has_nx else (-wb_raw.to(dev).float() if wb_raw is not None else None)
        )
        wb_in = wb_raw.to(dev).float() if wb_raw is not None else None

        # Note: MotionInOutput.raw_pairs[k][2] holds photometric SAD in 10-bit code units (not a half-px
        # vector error bound e_c), so pass e_c=None to use the derived half-px floor MOTION_LINK_BASE * scale;
        # matcher uncertainty enters Step 1 through trust_cell (field_seen + matcher_trust).
        if (not va_has_fin) and vb_has_fin:
            s1 = step1_thing_vs_scene(vb_c, wb_in, None, tr_c, threshold_scale=scale, bar_cell=bc)
            wb_eff = s1.v_cam
            wa_eff = wa_in if wa_in is not None else (-wb_eff)
            s2 = step2_connected_things(vb_c, s1.is_thing, threshold_scale=scale, top_k=top_k_pieces)
        else:
            s1 = step1_thing_vs_scene(va_c, wa_in, None, tr_c, threshold_scale=scale, bar_cell=bc)
            wa_eff = s1.v_cam
            if wb_in is not None:
                wb_eff = wb_in
            elif has_pv and vb_has_fin:
                wb_eff = _regional_median_2d(vb_c, k=NO_CAM_MEDIAN_K)
            else:
                wb_eff = -wa_eff
            s2 = step2_connected_things(va_c, s1.is_thing, threshold_scale=scale, top_k=top_k_pieces)
        s3 = step3_thing_motion(va_c, vb_c, s2.thing_id, tr_c, grid, threshold_scale=scale)

        fn = fr_data.get(fi + 1)
        fp = fr_data.get(fi - 1)
        sc_val = estimate_noise_scale(
            If,
            None if fn is None else fn[2],
            None if fp is None else fp[2],
            va_c,
            vb_c,
            grid,
        )
        s4 = step4_outline_refinement(
            Y4=Yf,
            UV_half=Uf,
            J4=None if fn is None else fn[0],
            J_uv=None if fn is None else fn[1],
            K4=None if fp is None else fp[0],
            K_uv=None if fp is None else fp[1],
            thing_id=s2.thing_id,
            is_unsure=s1.is_unsure,
            ma_cell=s3.ma_cell,
            mb_cell=s3.mb_cell,
            wa_cell=wa_eff,
            wb_cell=wb_eff,
            sc=sc_val,
            threshold_scale=scale,
            bar4=b4,
            bar4_next=None if (fi + 1) not in bar_data else bar_data[fi + 1][2],
            bar4_prev=None if (fi - 1) not in bar_data else bar_data[fi - 1][2],
            tile_pool_cap_frac=tile_pool_cap_frac,
            max_active_tiles=max_active_tiles,
        )
        stage14[fi] = (s1, s2, s3, s4, wa_eff, wb_eff, tr_c, sc_val)

    # Step 5 across all stencil frames using colour-blind refined neighbour outlines
    frames_out: Dict[int, ThingsLiteFrameOutput] = {}
    cuts_all: Dict[int, FrameCutState] = {}
    motions_pair: Dict[int, FrameThingMotion] = {}
    diag_frames: Dict[str, Any] = {}

    for fi in stencil:
        s1, s2, s3, s4, wa_eff, wb_eff, tr_c, sc_val = stage14[fi]
        Yf, _, If = fr_data[fi]
        bh, bp, b4, _ = bar_data[fi]
        wa_h = Fn.interpolate(wa_eff[None], size=(H, W), mode="bilinear", align_corners=False)[0]
        wb_h = Fn.interpolate(wb_eff[None], size=(H, W), mode="bilinear", align_corners=False)[0]

        lbl_n = stage14[fi + 1][3].label4 if (fi + 1) in stage14 else None
        lbl_p = stage14[fi - 1][3].label4 if (fi - 1) in stage14 else None
        T_mat = _half_owner_from_label4(s4.label4, bh)
        ma_ref, mb_ref = _refine_thing_motion_by_owner(
            s3.ma, s3.mb, T_mat, s2.thing_id, s3.ext_id, s3.ma_cell, s3.mb_cell, grid
        )
        s5 = step5_front_behind_order(
            label4=s4.label4,
            label4_next=lbl_n,
            label4_prev=lbl_p,
            ma_half=ma_ref,
            mb_half=mb_ref,
            wa_half=wa_h,
            wb_half=wb_h,
            active_tile_mask=s4.active_tile_mask,
            bar4=b4,
            bar4_next=None if (fi + 1) not in bar_data else bar_data[fi + 1][2],
            bar4_prev=None if (fi - 1) not in bar_data else bar_data[fi - 1][2],
            thing_id_cell=s2.thing_id,
            ma_cell=s3.ma_cell,
            mb_cell=s3.mb_cell,
            ext_id_cell=s3.ext_id,
        )
        fo = _assemble_frame_output(
            frame_idx=fi,
            Y4=Yf,
            I_half=If,
            s1=s1,
            s2=s2,
            s3=s3,
            s4=s4,
            s5=s5,
            wa_cell=wa_eff,
            wb_cell=wb_eff,
            trust_cell=tr_c,
            bar_half=bh,
            barp=bp,
            sc=sc_val,
            threshold_scale=scale,
            grid=grid,
            T_mat_override=T_mat,
            ma_half_override=ma_ref,
            mb_half_override=mb_ref,
        )
        frames_out[fi] = fo
        cuts_all[fi] = fo.cut_state
        diag_frames[f"frame_{fi}"] = fo.diagnostics
        if fi in (k, k + 1):
            motions_pair[fi] = fo.thing_motion

    cuts_final = {fi: cuts_all[fi] for fi in (k, k + 1) if fi in cuts_all}
    # Expose per-frame 4K doubt masks cleanly (NEVER dump unwarped `k | k+1` 4K masks into
    # Station 7's unwarped hook_diagnostics collectors — Station 7 warps `cut_state.hook_unsure`
    # and `owner_map.q` cleanly via `(fr == n_src)` and `idx` onto shown-frame coordinates!).
    unk4_by_frame = {fi: frames_out[fi].unknown for fi in cuts_final}
    undec4_by_frame = {fi: frames_out[fi].undecided_order for fi in cuts_final}

    summary_diag: Dict[str, Any] = {
        "card_form": CARD_FORM,
        "card_ms_est": CARD_MS_EST,
        "card_ms_basis": CARD_MS_BASIS,
        "threshold_scale": scale,
        "tile_pool_cap_frac": float(tile_pool_cap_frac),
        "active_tile_count": sum(frames_out[fi].step4.active_tile_count for fi in cuts_final),
        "tile_overflow_count": sum(frames_out[fi].step4.tile_overflow_count for fi in cuts_final),
        "unknown_pct": round(frames_out[k].step4.unknown_pct, 4),
        "undecided_order_pct": round(frames_out[k].step5.undecided_order_pct, 4),
        "largest_pieces": [p.__dict__ for p in frames_out[k].step2.largest_pieces],
        "frames": diag_frames,
    }

    hook_diag = {
        "things_lite": {
            **summary_diag,
            "unknown_by_frame": unk4_by_frame,
            "undecided_order_by_frame": undec4_by_frame,
        }
    }

    things_out = ThingsOrderOutput(
        cuts_final=cuts_final,
        cuts_round0=dict(cuts_all),
        water_mask_half=None,
        water_mode="off",
        water_stats={},
        hook_diagnostics=hook_diag,
    )
    thing_motion_out = ThingMotionOutput(
        motions=motions_pair,
        diagnostics={
            "card_form": CARD_FORM,
            "card_ms_est": CARD_MS_EST,
            "threshold_scale": scale,
            "frames": {
                f"frame_{fi}": {"thrown_pct": round(motions_pair[fi].thrown_pct, 4), "n_stiff_models": 0}
                for fi in motions_pair
            },
        },
        hook_diagnostics={},
    )
    return ThingsLiteStationsOutput(
        things_out=things_out,
        thing_motion_out=thing_motion_out,
        frames=frames_out,
        card_form=CARD_FORM,
        card_ms_est=CARD_MS_EST,
        diagnostics=summary_diag,
    )
