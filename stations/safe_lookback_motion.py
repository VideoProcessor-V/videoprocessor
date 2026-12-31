"""safe_lookback_motion.py: Discontinuity-aware thing motion and safeguarded lookback.

Implements two self-contained, device- and resolution-agnostic building blocks:
  1. Per-thing / motion-compatible foreground motion cleaning with single-winner
     stiff-model assignment, per-model masked residual smoothing, thin-feature
     preservation, 2-px ramp and 2D-checkerboard replacement, optional owner-ID
     label isolation, and Jump Flooding Algorithm (JFA+1) approximate Euclidean
     Voronoi nearest-source extrapolation (zero cross-thing blending blur; the
     extra step-1 pass removes most residual corner-tie errors).
  2. Contractive / residual-monotone safeguarded backward lookback combining
     scale-normalized exact 2x2 damped Newton steps, safeguarded Marquardt
     Levenberg-Marquardt steps, relaxed fixed-point updates, 1D secant bracket
     refinement, Armijo step-halving, and a phantom ghost-root guard — without
     an unrelaxed final fixed-point evaluation.

All thresholds are derived from the upstream fixed-point contraction law and
upstream contract constants in `ops.py`.

Wiring & Integration Plan (OFF-by-default for 0.0 ULP parity when wired):
  - Station 4 (`station4_thing_motion.py`):
      * Proposed switch: `opt4_safe_thing_motion: bool = False` (register in
        `settings.json` under station 4 and include in Station 4 cache key).
      * Entry point: `apply_clean_thing_motion_from_cut(..., return_frame_motion=True)`
        producing a `contracts.FrameThingMotion` (`ma`, `mb`, `stiff_models`,
        `thrown_pct`, `repaired_applied`, `unconfirmed_mask`).
      * `va`-master mirroring behavior: forward stiff models (`M_models`) are
        fit from `vac` cell averages, and each winning forward model's cell
        ownership `kc` drives an independent backward IRLS fit (`Mb`) initialized
        at `-c` on `vbc` (with `LinAlgError` fallback preserving the prior `cb`
        and incrementing `stiff_b_irls_fallback_count`). When `M_models` is empty,
        `Mb` is empty and both directions use the model-free discontinuity cleaner.
  - Station 6 (`station6_drawing.py`):
      * Proposed switch: `opt6_safe_lookback: bool = False` (register in
        `settings.json` under station 6 and include in Station 6 cache key).
      * Entry points: `safe_back_lookback`, `safe_back_half`, `safe_back_coords`,
        and `safe_paste_b_lookback` (accepting `precomputed_xy` to avoid duplicate
        lookback solves).
      * Hot-path calls should pass `compute_diagnostics=False` to skip all
        global `.sum()`, `.max()`, and `torch.quantile` diagnostic reductions.
        (Note: eager PyTorch still retains lightweight internal control checks
        such as `cross_seam.any()` and per-label iteration; a fused GPU shader
        eliminates those branch syncs.)
"""
from __future__ import annotations

import math
from typing import Any, Dict, List, Optional, Sequence, Tuple

import torch
import torch.nn.functional as Fn

import ops

# ==============================================================================
# Derived Constants (Rule 1: zero un-derived magic numbers)
# ==============================================================================
# Exact upstream fixed-point relaxation weights from `ops.back`:
#   p_{k+1} = BACK_RELAX_KEEP * p_k + BACK_RELAX_ALPHA * (Xh - t * v(p_k))
BACK_RELAX_KEEP: float = 0.3
BACK_RELAX_ALPHA: float = 0.7

# Nyquist half-cell in half-resolution coordinates (equals 1 full-res luma pixel).
UNCONVERGED_RES_PX: float = 0.5

# Upstream `ops.stiff_models` default tolerance (tol = 2.0) and inlier gate floor (2 * tol).
STIFF_DEFAULT_TOL: float = 2.0
STIFF_INLIER_FACTOR: float = 2.0
STIFF_INLIER_GATE: float = STIFF_INLIER_FACTOR * STIFF_DEFAULT_TOL

# Upstream wide residual smoothing scale and confidence shrinkage constants
# matching `station4_thing_motion.py` residual composition.
WIDE_SMOOTH_SIGMA: float = 14.0
WIDE_SUPPORT_SHRINK: float = 0.05
FINE_SUPPORT_SHRINK: float = 0.1
OUTLIER_WIDE_SCALE: float = 2.0
_WIDE_TINY_TR: float = 0.05

# Strictly numerical singularity / zero-division / damping floors.
MIN_DET_NEWTON: float = 1e-6
_MARQUARDT_FLOOR: float = 1e-6
EPS_DENOM: float = 1e-12
EPS_WEIGHT: float = 1e-6

# Cardinal 4-neighborhood and opposite collinear neighbor pairs for thin-feature
# preservation, 2-px ramp detection, and 2D checkerboard rejection.
_N4: Tuple[Tuple[int, int], ...] = ((-1, 0), (1, 0), (0, -1), (0, 1))
_DIAGONAL_N: Tuple[Tuple[int, int], ...] = ((-1, -1), (-1, 1), (1, -1), (1, 1))
_CARDINAL_PAIRS: Tuple[Tuple[Tuple[int, int], Tuple[int, int]], ...] = (
    ((0, -1), (0, 1)),
    ((-1, 0), (1, 0)),
)
_DIAGONAL_PAIRS: Tuple[Tuple[Tuple[int, int], Tuple[int, int]], ...] = (
    ((-1, -1), (1, 1)),
    ((-1, 1), (1, -1)),
)
_OPPOSITE_PAIRS: Tuple[Tuple[Tuple[int, int], Tuple[int, int]], ...] = _CARDINAL_PAIRS + _DIAGONAL_PAIRS

# Honestly derived RTX 3050 Ti mobile 4K UHD bandwidth estimates.
# Nominal peak GDDR6 = 192 GB/s; sustained effective factor = 0.7 -> 134.4 GB/s.
_RTX3050TI_PEAK_BW_GB_S: float = 192.0
_RTX3050TI_EFF_FACTOR: float = 0.7
_RTX3050TI_EFF_BW_GB_S: float = _RTX3050TI_PEAK_BW_GB_S * _RTX3050TI_EFF_FACTOR
_UHD_HALF_MPX: float = 2.0736
_UHD_FULL_MPX: float = 8.2944
# Part 1: ~12 JFA+1 passes (~24 B/px R+W) + residual blur/extrap (~40 B/px) = ~328 B/px.
_PART1_BYTES_PER_PX: float = 12.0 * 24.0 + 40.0
# Part 2: ~5 iters * ~14 bilinear evals/state ops (~512 B/px un-fused global mem).
_PART2_BYTES_PER_PX: float = 512.0

# Valid `settings.VALID_CARD_FORMS` strings.
CARD_FORM_HALF_SIZE: str = "half size"
CARD_FORM_ALL_PIXELS: str = "needs all pixels"
CARD_MS_EST_HALF_SIZE: float = round((_UHD_HALF_MPX * _PART1_BYTES_PER_PX) / _RTX3050TI_EFF_BW_GB_S, 2)
CARD_MS_EST_ALL_PIXELS: float = round((_UHD_FULL_MPX * _PART2_BYTES_PER_PX) / _RTX3050TI_EFF_BW_GB_S, 2)
CARD_MS_BASIS_HALF_SIZE: str = (
    f"RTX 3050 Ti 4K UHD half-res ({_UHD_HALF_MPX:.4f} Mpx) * {_PART1_BYTES_PER_PX:.0f} B/px "
    f"(12 JFA+1 passes at 24 B/px + 40 B/px blur/extrap) / {_RTX3050TI_EFF_BW_GB_S:.1f} GB/s "
    f"({int(_RTX3050TI_EFF_FACTOR * 100)}% of {_RTX3050TI_PEAK_BW_GB_S:.0f} GB/s GDDR6) "
    f"= {CARD_MS_EST_HALF_SIZE:.2f} ms fused-shader target; eager PyTorch adds ~25-40 ms launch overhead."
)
CARD_MS_BASIS_ALL_PIXELS: str = (
    f"RTX 3050 Ti 4K UHD full-res ({_UHD_FULL_MPX:.4f} Mpx) * {_PART2_BYTES_PER_PX:.0f} B/px "
    f"(5 iters, Jacobian + Newton/LM/FP/secant/Armijo un-fused global mem) / "
    f"{_RTX3050TI_EFF_BW_GB_S:.1f} GB/s = {CARD_MS_EST_ALL_PIXELS:.2f} ms worst-case; "
    f"fused early-exit register shader target ~6-10 ms. Embarrassingly parallel per "
    f"full-res pixel with zero global reduction on the hot path (compute_diagnostics=False)."
)

# Upstream IRLS radii for fitting backward stiff models from forward winners.
_BACK_STIFF_IRLS_RADII: Tuple[float, ...] = (8.0, 4.0, 3.0)
_BACK_STIFF_MIN_WEIGHT: float = 10.0

# Upstream outlier refinement rounds and near-blur scale.
_OUTLIER_ROUNDS: int = 2
_OUTLIER_NEAR_SIGMA: float = 3.0
_PHOTO_ERR_MARGIN: float = 1.5
_PHOTO_ERR_GOOD: float = 1.0
_PHOTO_TR_MIN: float = 1.0
_STIFF_CELL_MIN_WEIGHT: float = 0.7
_STIFF_INNER_TR_MIN: float = 0.7
_STIFF_GOOD_TR_MIN: float = 0.5
_STIFF_INNER_ERR_MAX: float = 1.5
_STIFF_OUTLIER_ERR_MAX: float = 2.0


# ==============================================================================
# Helpers: Contraction Law, Jacobian, Spectral Radius, Cliff Metrics, JFA
# ==============================================================================
def _validate_velocity_field(v: torch.Tensor, name: str = "v") -> Tuple[int, int]:
    """Validate that `v` is a `(2, H, W)` tensor and return `(H, W)`."""
    if v.ndim != 3 or v.shape[0] != 2:
        raise ValueError(f"{name} must have shape (2, H, W), got {tuple(v.shape)}")
    return int(v.shape[1]), int(v.shape[2])


def contraction_bounds(t: float) -> Tuple[float, float]:
    """Return real-eigenvalue contraction interval `(low, high)` for `ops.back` at step `t`.

    From `p_{k+1} = keep * p_k + alpha * (Xh - t * v(p_k))` with `keep = 0.3`,
    `alpha = 0.7`, the Jacobian eigenvalue is `mu = keep - alpha * t * lambda`.
    Strict contraction `|mu| < 1` in the complex plane is the open disk
    `|0.3 - 0.7 * t * lambda| < 1`:
      - Real axis (`t > 0`): `lambda in (-1/t, 13/(7*t))`.
      - Real axis (`t < 0`): `lambda in (13/(7*t), -1/t)` (preserving `low < high`).
      - Pure imaginary axis (`lambda = i * omega`): `|t * omega| < sqrt(91) / 7`.
      - `t == 0`: `(-inf, +inf)`.
      - `t` is NaN: `(nan, nan)`.
    """
    t_f = float(t)
    if math.isnan(t_f):
        return (float("nan"), float("nan"))
    if t_f == 0.0:
        return (float("-inf"), float("inf"))
    if math.isinf(t_f):
        return (0.0, 0.0)
    a = -(1.0 - BACK_RELAX_KEEP) / (BACK_RELAX_ALPHA * t_f)
    b = (1.0 + BACK_RELAX_KEEP) / (BACK_RELAX_ALPHA * t_f)
    return (a, b) if t_f > 0.0 else (b, a)


def motion_tolerance(v: torch.Tensor) -> torch.Tensor:
    """Return per-pixel velocity compatibility tolerance from `ops.OWNER_P0`."""
    if v.ndim <= 2:
        return ops.OWNER_P0["lb"] + ops.OWNER_P0["lr"] * v.norm(dim=0)
    return ops.owner_lim(v, ops.OWNER_P0)


def field_jacobian(
    m: torch.Tensor,
    x: Optional[torch.Tensor] = None,
    y: Optional[torch.Tensor] = None,
    step: float = 0.5,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Central-difference Jacobian `(dvx/dx, dvx/dy, dvy/dx, dvy/dy)` via `ops.bil`.

    Uses inward one-sided differences `(bil(x + 2*step) - bil(x)) / (2*step)` or
    `(bil(x) - bil(x - 2*step)) / (2*step)` within `step` of image borders when
    `2*step` stays inside `[0.5, dim - 0.5]`, so linear fields keep exact slope
    at border pixels. Default `step = 0.5` spans exactly 1 grid cell.
    """
    step_f = float(step)
    if (not math.isfinite(step_f)) or step_f <= 0.0:
        raise ValueError(f"step must be finite and positive, got {step!r}")
    H, W = _validate_velocity_field(m, "m")
    dev = m.device
    work_dtype = torch.float64 if m.dtype == torch.float64 else torch.float32
    mf = m.to(device=dev, dtype=work_dtype)
    if x is None or y is None:
        yy, xx = torch.meshgrid(
            torch.arange(H, device=dev, dtype=work_dtype) + 0.5,
            torch.arange(W, device=dev, dtype=work_dtype) + 0.5,
            indexing="ij",
        )
        if x is None:
            x = xx
        if y is None:
            y = yy
    if x.shape != y.shape:
        raise ValueError(f"x shape {tuple(x.shape)} does not match y shape {tuple(y.shape)}")
    xf = x.to(device=dev, dtype=work_dtype)
    yf = y.to(device=dev, dtype=work_dtype)

    two_s = 2.0 * step_f
    use_fwd_x = (xf < 0.5 + step_f) & ((xf + two_s) <= (W - 0.5))
    use_bwd_x = (~use_fwd_x) & (xf > W - 0.5 - step_f) & ((xf - two_s) >= 0.5)
    xp = torch.where(use_fwd_x, xf + two_s, torch.where(use_bwd_x, xf, xf + step_f))
    xm = torch.where(use_fwd_x, xf, torch.where(use_bwd_x, xf - two_s, xf - step_f))

    use_fwd_y = (yf < 0.5 + step_f) & ((yf + two_s) <= (H - 0.5))
    use_bwd_y = (~use_fwd_y) & (yf > H - 0.5 - step_f) & ((yf - two_s) >= 0.5)
    yp = torch.where(use_fwd_y, yf + two_s, torch.where(use_bwd_y, yf, yf + step_f))
    ym = torch.where(use_fwd_y, yf, torch.where(use_bwd_y, yf - two_s, yf - step_f))

    vx_p = ops.bil(mf, xp, yf)
    vx_m = ops.bil(mf, xm, yf)
    vy_p = ops.bil(mf, xf, yp)
    vy_m = ops.bil(mf, xf, ym)
    inv_2s = 1.0 / two_s
    jx_x = (vx_p[0] - vx_m[0]) * inv_2s
    jx_y = (vy_p[0] - vy_m[0]) * inv_2s
    jy_x = (vx_p[1] - vx_m[1]) * inv_2s
    jy_y = (vy_p[1] - vy_m[1]) * inv_2s
    return (jx_x, jx_y, jy_x, jy_y)


def spectral_radius_back(
    jx_x: torch.Tensor,
    jx_y: torch.Tensor,
    jy_x: torch.Tensor,
    jy_y: torch.Tensor,
    t: float,
) -> torch.Tensor:
    """Exact closed-form 2x2 spectral radius `rho(keep*I - alpha*t*J_v)`."""
    t_f = float(t)
    any_nan = (
        torch.isnan(jx_x)
        | torch.isnan(jx_y)
        | torch.isnan(jy_x)
        | torch.isnan(jy_y)
    )
    all_j_fin = (
        torch.isfinite(jx_x)
        & torch.isfinite(jx_y)
        & torch.isfinite(jy_x)
        & torch.isfinite(jy_y)
    )
    if math.isnan(t_f):
        return torch.full_like(jx_x, float("nan"))
    if t_f == 0.0:
        # IEEE 0.0 * inf and 0.0 * nan are both NaN.
        return torch.where(
            all_j_fin,
            torch.full_like(jx_x, BACK_RELAX_KEEP),
            torch.full_like(jx_x, float("nan")),
        )
    if math.isinf(t_f):
        return torch.where(
            any_nan,
            torch.full_like(jx_x, float("nan")),
            torch.full_like(jx_x, float("inf")),
        )

    a = BACK_RELAX_KEEP - BACK_RELAX_ALPHA * t_f * jx_x
    b = -BACK_RELAX_ALPHA * t_f * jx_y
    c = -BACK_RELAX_ALPHA * t_f * jy_x
    d = BACK_RELAX_KEEP - BACK_RELAX_ALPHA * t_f * jy_y
    tr_half = 0.5 * (a + d)
    diff_half = 0.5 * (a - d)
    disc = diff_half * diff_half + b * c
    real_rho = tr_half.abs() + torch.sqrt(disc.clamp(min=0.0))
    complex_rho = torch.sqrt((tr_half * tr_half + (-disc).clamp(min=0.0)).clamp(min=0.0))
    rho = torch.where(disc >= 0.0, real_rho, complex_rho)
    finite = all_j_fin & torch.isfinite(rho)
    fallback = torch.where(
        any_nan,
        torch.full_like(rho, float("nan")),
        torch.full_like(rho, float("inf")),
    )
    return torch.where(finite, rho, fallback)


def measure_motion_cliffs(
    m: torch.Tensor,
    mask: Optional[torch.Tensor] = None,
    t_ref: float = 0.5,
) -> Dict[str, Any]:
    """Summarize non-contractive, orientation-flipping, and Nyquist cliff metrics.

    Combines the central-difference spectral-radius / Jacobian-determinant test
    with a signed directional cardinal (`N4`) 1-px step check
    (`spectral_radius_back >= 1` or `det_step <= 0`) so 1-px spikes and 2D
    checkerboards blind to central differences are reported honestly without
    false positives on contractive linear fields.
    Preserves `nan` separately from `inf` when tainted pixels are present.
    """
    H, W = _validate_velocity_field(m, "m")
    dev = m.device
    t_f = float(t_ref)
    work_dtype = torch.float64 if m.dtype == torch.float64 else torch.float32
    mf = m.to(device=dev, dtype=work_dtype)

    if mask is None:
        sel = torch.ones((H, W), device=dev, dtype=torch.bool)
    else:
        if mask.shape != (H, W):
            raise ValueError(f"mask shape {tuple(mask.shape)} does not match spatial shape ({H}, {W})")
        sel = mask.to(device=dev, dtype=torch.bool)

    total_pixels = int(sel.sum().item())
    if total_pixels == 0:
        return {
            "cliff_pixels": 0,
            "max_jacobian": 0.0,
            "p99_jacobian": 0.0,
            "total_pixels": 0,
        }

    in_nan = torch.isnan(mf[0]) | torch.isnan(mf[1])
    in_inf = torch.isinf(mf[0]) | torch.isinf(mf[1])
    jx_x, jx_y, jy_x, jy_y = field_jacobian(mf, step=0.5)
    rho = spectral_radius_back(jx_x, jx_y, jy_x, jy_y, t_f)
    det = (1.0 + t_f * jx_x) * (1.0 + t_f * jy_y) - (t_f * jx_y) * (t_f * jy_x)
    frob_jac = torch.sqrt((jx_x * jx_x + jx_y * jx_y + jy_x * jy_x + jy_y * jy_y).clamp(min=0.0))

    # Direct cardinal (N4) signed-step check catches Nyquist spikes, checkerboards,
    # and sharp border jumps without flagging contractive positive steps (e.g.
    # 0 -> +3.0 at t=0.5 lies inside (-2.0, 26/7)).
    zeros_hw = torch.zeros((H, W), device=dev, dtype=work_dtype)
    max_n4 = zeros_hw.clone()
    if math.isnan(t_f):
        n4_cliff = torch.ones((H, W), device=dev, dtype=torch.bool)
    else:
        n4_cliff = torch.zeros((H, W), device=dev, dtype=torch.bool)
    for dy, dx in _N4:
        in_b = _shifted_in_bounds(H, W, dy, dx, dev)
        v_nb = ops.shift(mf, dy, dx)
        dv = v_nb - mf
        d_nb = torch.where(in_b, torch.hypot(dv[0], dv[1]), zeros_hw)
        max_n4 = torch.maximum(max_n4, d_nb)
        if not math.isnan(t_f) and t_f != 0.0:
            if dx != 0:
                s_v = dv[0] * float(dx), dv[1] * float(dx)
                sjxx, sjxy, sjyx, sjyy = s_v[0], zeros_hw, s_v[1], zeros_hw
            else:
                s_v = dv[0] * float(dy), dv[1] * float(dy)
                sjxx, sjxy, sjyx, sjyy = zeros_hw, s_v[0], zeros_hw, s_v[1]
            rho_step = spectral_radius_back(sjxx, sjxy, sjyx, sjyy, t_f)
            det_step = (1.0 + t_f * sjxx) * (1.0 + t_f * sjyy) - (t_f * sjxy) * (t_f * sjyx)
            n4_cliff = n4_cliff | (
                in_b
                & (
                    (rho_step >= 1.0)
                    | (det_step <= 0.0)
                    | (~torch.isfinite(rho_step))
                    | (~torch.isfinite(det_step))
                )
            )

    frob = torch.maximum(frob_jac, max_n4)

    cliff = sel & (
        (rho >= 1.0)
        | (det <= 0.0)
        | n4_cliff
        | (~torch.isfinite(rho))
        | (~torch.isfinite(det))
        | (~torch.isfinite(max_n4))
    )
    cliff_pixels = int(cliff.sum().item())
    fvals = frob[sel]
    if torch.isfinite(fvals).all():
        max_jac = float(fvals.max().item())
        p99_jac = float(torch.quantile(fvals.float(), 0.99).item())
    elif bool(in_nan[sel].any().item()):
        max_jac = float("nan")
        p99_jac = float("nan") if bool(in_nan[sel].all().item()) else float(torch.quantile(fvals.float(), 0.99).item())
    elif bool(in_inf[sel].any().item()):
        # Input has Inf and no NaN: inf-inf in finite differences yields nan, restore Inf.
        fvals_inf = torch.where(torch.isfinite(fvals), fvals, torch.full_like(fvals, float("inf")))
        max_jac = float(fvals_inf.max().item())
        s_inf = torch.sort(fvals_inf.float()).values
        q_idx = 0.99 * (s_inf.numel() - 1)
        i0 = int(math.floor(q_idx))
        i1 = min(i0 + 1, s_inf.numel() - 1)
        v0 = float(s_inf[i0].item())
        v1 = float(s_inf[i1].item())
        if v0 == v1:
            p99_jac = v0
        elif math.isinf(v0) or math.isinf(v1):
            p99_jac = float("inf")
        else:
            p99_jac = v0 + (q_idx - i0) * (v1 - v0)
    else:
        max_jac = float(fvals.max().item())
        p99_jac = float(torch.quantile(fvals.float(), 0.99).item())
    return {
        "cliff_pixels": cliff_pixels,
        "max_jacobian": max_jac,
        "p99_jacobian": p99_jac,
        "total_pixels": total_pixels,
    }


def jfa_nearest_source_extrapolate(
    mm: torch.Tensor,
    valid_mask: torch.Tensor,
) -> torch.Tensor:
    """Vectorized JFA+1 approximate Euclidean Voronoi propagation (CPU & CUDA).

    Propagates exact values from `valid_mask` pixels into all invalid pixels
    without averaging or blending across distinct sources. The extra step-1 pass
    (JFA+1) removes most residual corner-tie errors while keeping O(log max(H, W))
    depth. Supports `(C, H, W)` (and 2D `(H, W)`) tensors of any dtype.
    """
    squeeze_back = False
    if mm.ndim == 2:
        mm_work = mm[None]
        squeeze_back = True
    elif mm.ndim == 3:
        mm_work = mm
    else:
        raise ValueError(f"Expected 2D or 3D tensor, got shape {tuple(mm.shape)}")

    _, H, W = mm_work.shape
    dev = mm_work.device
    vmask = valid_mask.to(device=dev, dtype=torch.bool)
    if vmask.shape != (H, W):
        raise ValueError(f"valid_mask shape {tuple(vmask.shape)} does not match spatial shape ({H}, {W})")

    if not vmask.any() or vmask.all() or max(H, W) <= 1:
        out = mm_work.clone()
        return out[0] if squeeze_back else out

    use_i64 = (H * H + W * W) >= (1 << 30)
    idx_dtype = torch.int64 if use_i64 else torch.int32
    inf_d2 = H * H + W * W + 1

    yy, xx = torch.meshgrid(
        torch.arange(H, device=dev, dtype=idx_dtype),
        torch.arange(W, device=dev, dtype=idx_dtype),
        indexing="ij",
    )
    neg_one = torch.full((H, W), -1, device=dev, dtype=idx_dtype)
    seed_y = torch.where(vmask, yy, neg_one)
    seed_x = torch.where(vmask, xx, neg_one)
    best_d2 = torch.where(
        vmask,
        torch.zeros((H, W), device=dev, dtype=idx_dtype),
        torch.full((H, W), inf_d2, device=dev, dtype=idx_dtype),
    )

    max_dim = max(H, W)
    step = 1 << ((max_dim - 1).bit_length() - 1)
    steps: List[int] = []
    while step >= 1:
        steps.append(step)
        step //= 2
    # Extra step-1 pass (JFA+1) removes most residual corner-tie errors.
    steps.append(1)

    for s in steps:
        prev_sy = seed_y.clone()
        prev_sx = seed_x.clone()
        offsets = (
            (-s, -s), (-s, 0), (-s, s),
            (0, -s),           (0, s),
            (s, -s),  (s, 0),  (s, s),
        )
        for dy, dx in offsets:
            sy0 = max(0, dy)
            sy1 = H + min(0, dy)
            sx0 = max(0, dx)
            sx1 = W + min(0, dx)
            ty0 = max(0, -dy)
            ty1 = H + min(0, -dy)
            tx0 = max(0, -dx)
            tx1 = W + min(0, -dx)
            if ty0 >= ty1 or tx0 >= tx1:
                continue
            csy = prev_sy[sy0:sy1, sx0:sx1]
            csx = prev_sx[sy0:sy1, sx0:sx1]
            dy_s = yy[ty0:ty1, tx0:tx1] - csy
            dx_s = xx[ty0:ty1, tx0:tx1] - csx
            d2 = dy_s * dy_s + dx_s * dx_s
            cur_d2 = best_d2[ty0:ty1, tx0:tx1]
            better = (csy >= 0) & (d2 < cur_d2)
            best_d2[ty0:ty1, tx0:tx1] = torch.where(better, d2, cur_d2)
            seed_y[ty0:ty1, tx0:tx1] = torch.where(better, csy, seed_y[ty0:ty1, tx0:tx1])
            seed_x[ty0:ty1, tx0:tx1] = torch.where(better, csx, seed_x[ty0:ty1, tx0:tx1])

    out = mm_work[:, seed_y.long(), seed_x.long()]
    return out[0] if squeeze_back else out


def _extract_owner_labels(owner_map: Any, H: int, W: int, dev: torch.device) -> Optional[torch.Tensor]:
    """Extract an integer `(H, W)` per-pixel owner label tensor if supplied."""
    if owner_map is None:
        return None
    cand: Any = None
    if torch.is_tensor(owner_map):
        cand = owner_map
    elif isinstance(owner_map, dict):
        for key in ("thing_labels", "owner_labels", "labels", "lab"):
            if key in owner_map and torch.is_tensor(owner_map[key]):
                cand = owner_map[key]
                break
    else:
        for attr in ("thing_labels", "owner_labels", "labels", "lab"):
            val = getattr(owner_map, attr, None)
            if torch.is_tensor(val):
                cand = val
                break
    if cand is None or cand.shape != (H, W):
        return None
    if cand.is_floating_point() or cand.is_complex():
        return None
    return cand.to(device=dev, dtype=torch.long)


def _jfa_per_label(
    mm: torch.Tensor,
    valid_mask: torch.Tensor,
    labels: Optional[torch.Tensor],
    *,
    fallback_global: bool = False,
) -> torch.Tensor:
    """Run JFA+1 independently within each owner label ID to prevent cross-object bleed."""
    if labels is None:
        return jfa_nearest_source_extrapolate(mm, valid_mask)
    if not valid_mask.any():
        return mm.clone()
    out = mm.clone()
    assigned = valid_mask.clone()
    uniq = torch.unique(labels[valid_mask])
    expand_mask = mm.ndim == 3
    for lid in uniq.tolist():
        lbl_mask = labels == lid
        sub_valid = valid_mask & lbl_mask
        if sub_valid.any():
            filled = jfa_nearest_source_extrapolate(mm, sub_valid)
            out = torch.where(lbl_mask[None] if expand_mask else lbl_mask, filled, out)
            assigned = assigned | lbl_mask
    if fallback_global and (~assigned).any():
        glob = jfa_nearest_source_extrapolate(mm, valid_mask)
        out = torch.where(assigned[None] if expand_mask else assigned, out, glob)
    return out


def _shifted_in_bounds(H: int, W: int, dy: int, dx: int, dev: torch.device) -> torch.Tensor:
    """Boolean mask of target coordinates whose source `(y+dy, x+dx)` is inside bounds."""
    ys = torch.arange(H, device=dev) + dy
    xs = torch.arange(W, device=dev) + dx
    ok_y = (ys >= 0) & (ys < H)
    ok_x = (xs >= 0) & (xs < W)
    return ok_y[:, None] & ok_x[None, :]


def _shift_label_match(labels: torch.Tensor, dy: int, dx: int) -> torch.Tensor:
    """Return bool mask where in-bounds `labels[y+dy, x+dx] == labels[y, x]` (exact int)."""
    H, W = labels.shape
    if dy == 0 and dx == 0:
        return torch.ones((H, W), device=labels.device, dtype=torch.bool)
    out = torch.zeros((H, W), device=labels.device, dtype=torch.bool)
    sy0 = max(0, dy)
    sy1 = H + min(0, dy)
    sx0 = max(0, dx)
    sx1 = W + min(0, dx)
    ty0 = max(0, -dy)
    ty1 = H + min(0, -dy)
    tx0 = max(0, -dx)
    tx1 = W + min(0, -dx)
    if ty0 < ty1 and tx0 < tx1:
        out[ty0:ty1, tx0:tx1] = labels[sy0:sy1, sx0:sx1] == labels[ty0:ty1, tx0:tx1]
    return out


def _neighbor_coherence_masks(
    v_work: torch.Tensor,
    fg_fin: torch.Tensor,
    labels: Optional[torch.Tensor] = None,
    t_ref: float = 0.5,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Classify thin coherent features, 2-px ramps, and isolated/checkerboard outliers.

    Returns `(is_isolated_outlier, has_thin_pair, is_ramp_2px)`.
    """
    _, H, W = v_work.shape
    dev = v_work.device
    t_f = float(t_ref)
    if math.isfinite(t_f) and abs(t_f) > 0.0:
        lam_lo, lam_hi = contraction_bounds(t_f)
        lam_hi_abs = max(abs(lam_lo), abs(lam_hi))
    else:
        lam_hi_abs = float("inf")
    fg_fin_f = fg_fin.to(torch.float32)[None]
    n_fg_nb = torch.zeros((H, W), device=dev, dtype=torch.int32)
    n_coh_nb = torch.zeros((H, W), device=dev, dtype=torch.int32)
    n_fg_n4 = torch.zeros((H, W), device=dev, dtype=torch.int32)
    n_coh_n4 = torch.zeros((H, W), device=dev, dtype=torch.int32)
    n_coh_diag = torch.zeros((H, W), device=dev, dtype=torch.int32)

    nb_v: Dict[Tuple[int, int], torch.Tensor] = {}
    nb_valid: Dict[Tuple[int, int], torch.Tensor] = {}
    nb_like: Dict[Tuple[int, int], torch.Tensor] = {}
    n4_set = set(_N4)

    for dy, dx in ops.N8:
        v_nb = ops.shift(v_work, dy, dx)
        fg_nb = ops.shift(fg_fin_f, dy, dx)[0] > 0.5
        in_b = _shifted_in_bounds(H, W, dy, dx, dev)
        valid_nb = fg_nb & in_b
        if labels is not None:
            valid_nb = valid_nb & _shift_label_match(labels, dy, dx)
        like_self = ops.like(v_work, v_nb)
        coh_nb = valid_nb & like_self
        n_fg_nb += valid_nb.to(torch.int32)
        n_coh_nb += coh_nb.to(torch.int32)
        if (dy, dx) in n4_set:
            n_fg_n4 += valid_nb.to(torch.int32)
            n_coh_n4 += coh_nb.to(torch.int32)
        else:
            n_coh_diag += coh_nb.to(torch.int32)
        nb_v[(dy, dx)] = v_nb
        nb_valid[(dy, dx)] = valid_nb
        nb_like[(dy, dx)] = like_self

    def _fetch_nb(dy: int, dx: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        v_s = ops.shift(v_work, dy, dx)
        fg_s = ops.shift(fg_fin_f, dy, dx)[0] > 0.5
        valid_s = fg_s & _shifted_in_bounds(H, W, dy, dx, dev)
        if labels is not None:
            valid_s = valid_s & _shift_label_match(labels, dy, dx)
        return v_s, valid_s, ops.like(v_work, v_s)

    nb2_cache: Dict[Tuple[int, int], Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
    for dy, dx in ops.N8:
        d2 = (2 * dy, 2 * dx)
        nb2_cache[d2] = _fetch_nb(d2[0], d2[1])

    has_thin_card = torch.zeros((H, W), device=dev, dtype=torch.bool)
    has_thin_diag = torch.zeros((H, W), device=dev, dtype=torch.bool)
    is_ramp_2px = torch.zeros((H, W), device=dev, dtype=torch.bool)
    is_bipole_bg = torch.zeros((H, W), device=dev, dtype=torch.bool)
    # Require BOTH cardinal axes to be collinear-midpoint & contractive so a
    # 1D vertical/horizontal alternating stripe or glitch column never qualifies.
    is_smooth_contractive_grad = torch.ones((H, W), device=dev, dtype=torch.bool)

    def _pair_step_noncontractive(
        v_a: torch.Tensor,
        v_b: torch.Tensor,
        d_vec: Tuple[int, int],
    ) -> torch.Tensor:
        if not math.isfinite(t_f) or t_f == 0.0:
            return torch.zeros((H, W), device=dev, dtype=torch.bool)
        dy_d, dx_d = d_vec
        dist = math.hypot(float(dy_d), float(dx_d))
        ux = float(dx_d) / dist
        uy = float(dy_d) / dist
        dvx = (v_b[0] - v_a[0]) / dist
        dvy = (v_b[1] - v_a[1]) / dist
        # Rank-1 directional Jacobian J = dv (x) u has non-zero eigenvalue lam = dv . u.
        lam = dvx * ux + dvy * uy
        mu = BACK_RELAX_KEEP - BACK_RELAX_ALPHA * t_f * lam
        det_d = 1.0 + t_f * lam
        mag_d = torch.hypot(dvx, dvy)
        return (
            (~torch.isfinite(mu))
            | (~torch.isfinite(det_d))
            | (mu.abs() >= 1.0)
            | (det_d <= 0.0)
            | (mag_d >= lam_hi_abs)
        )

    for idx_pair, (d1, d2) in enumerate(_CARDINAL_PAIRS):
        o1, o2 = _CARDINAL_PAIRS[1 - idx_pair]
        both_valid = nb_valid[d1] & nb_valid[d2]
        v1_2, val1_2, l1_2 = nb2_cache[(2 * d1[0], 2 * d1[1])]
        v2_2, val2_2, l2_2 = nb2_cache[(2 * d2[0], 2 * d2[1])]
        vo1_2, valo1_2, _ = nb2_cache[(2 * o1[0], 2 * o1[1])]
        vo2_2, valo2_2, _ = nb2_cache[(2 * o2[0], 2 * o2[1])]
        orth1_both = nb_valid[o1] & nb_valid[o2]
        orth1_agree = (~orth1_both) | ops.like(nb_v[o1], nb_v[o2])
        # Require ±2 orthogonal context to match ±1 background so 1D alternating
        # (+V, -V) Nyquist stripes cannot masquerade as 1-px thin wires.
        orth2_bg1 = (~(valo1_2 & nb_valid[o1])) | ops.like(vo1_2, nb_v[o1])
        orth2_bg2 = (~(valo2_2 & nb_valid[o2])) | ops.like(vo2_2, nb_v[o2])
        has_thin_card |= both_valid & nb_like[d1] & nb_like[d2] & orth1_agree & orth2_bg1 & orth2_bg2
        ramp_d = both_valid & (~nb_like[d1]) & (~nb_like[d2]) & (~ops.like(nb_v[d1], nb_v[d2]))
        step_bad = _pair_step_noncontractive(nb_v[d1], v_work, d2) | _pair_step_noncontractive(v_work, nb_v[d2], d2)
        self_matches_d2 = val1_2 & val2_2 & l1_2 & l2_2
        is_ramp_2px |= ramp_d & step_bad & (~self_matches_d2)
        is_bipole_bg |= ramp_d & self_matches_d2
        is_smooth_contractive_grad &= both_valid & (~step_bad) & ops.like(0.5 * (nb_v[d1] + nb_v[d2]), v_work)

    for idx_pair, (d1, d2) in enumerate(_DIAGONAL_PAIRS):
        o1, o2 = _DIAGONAL_PAIRS[1 - idx_pair]
        both_valid = nb_valid[d1] & nb_valid[d2]
        v1_2, val1_2, l1_2 = nb2_cache[(2 * d1[0], 2 * d1[1])]
        v2_2, val2_2, l2_2 = nb2_cache[(2 * d2[0], 2 * d2[1])]
        vo1_2, valo1_2, _ = nb2_cache[(2 * o1[0], 2 * o1[1])]
        vo2_2, valo2_2, _ = nb2_cache[(2 * o2[0], 2 * o2[1])]
        orth1_both = nb_valid[o1] & nb_valid[o2]
        orth1_agree = (~orth1_both) | ops.like(nb_v[o1], nb_v[o2])
        orth2_bg1 = (~(valo1_2 & nb_valid[o1])) | ops.like(vo1_2, nb_v[o1])
        orth2_bg2 = (~(valo2_2 & nb_valid[o2])) | ops.like(vo2_2, nb_v[o2])
        has_thin_diag |= both_valid & nb_like[d1] & nb_like[d2] & orth1_agree & orth2_bg1 & orth2_bg2
        ramp_d = both_valid & (~nb_like[d1]) & (~nb_like[d2]) & (~ops.like(nb_v[d1], nb_v[d2]))
        step_bad = _pair_step_noncontractive(nb_v[d1], v_work, d2) | _pair_step_noncontractive(v_work, nb_v[d2], d2)
        self_matches_d2 = val1_2 & val2_2 & l1_2 & l2_2
        is_ramp_2px |= ramp_d & step_bad & (~self_matches_d2)
        is_bipole_bg |= ramp_d & self_matches_d2

    # 2D checkerboard: >= 2 valid cardinal neighbors with 0 matching cardinal
    # neighbors, while >= 3 of 4 diagonals match self (distinguishes checkerboard
    # from a 1-px diagonal wire, which matches only 2 diagonals).
    is_checkerboard = (n_fg_n4 >= 2) & (n_coh_n4 == 0) & (n_coh_diag >= 3)
    has_thin_pair = has_thin_card | (has_thin_diag & (~is_checkerboard))

    # Majority support across in-bounds foreground 8-neighbors: catches spikes
    # and wide ramps while preserving smooth regions, contractive linear gradients,
    # crisp seams, mask corners, tiny fg (n < 2), bipole background centers, and
    # true 1-px thin features.
    min_coh = (n_fg_nb + 1) // 2
    is_isolated_outlier = (
        is_checkerboard
        | is_ramp_2px
        | ((n_fg_nb >= 2) & (n_coh_nb < min_coh) & (~has_thin_pair) & (~is_bipole_bg) & (~is_smooth_contractive_grad))
    )
    return is_isolated_outlier, has_thin_pair, is_ramp_2px


def _motion_compatible_smooth(
    v_work: torch.Tensor,
    w_use: torch.Tensor,
    fine_sig: float,
    labels: Optional[torch.Tensor] = None,
) -> torch.Tensor:
    """Velocity-compatibility-gated Gaussian residual smoothing via `ops.like`.

    Accumulates residuals `(v_q - v_p)` over a circular disk of radius
    `int(2.5 * fine_sig)` so constant motion is preserved with zero rounding
    drift, and strictly blocks averaging across velocity jumps exceeding
    `ops.like` (or across distinct owner labels when `labels` is supplied).
    """
    _, H, W = v_work.shape
    dev = v_work.device
    work_dtype = v_work.dtype
    if fine_sig <= 0.0:
        return v_work.clone()

    r = int(2.5 * fine_sig)
    if r <= 0:
        return v_work.clone()

    r2_max = r * r
    inv_2sig2 = 1.0 / (2.0 * fine_sig * fine_sig)
    num = torch.zeros_like(v_work)
    # Self-tap (dy=0, dx=0): residual is identically zero, weight is 1.0 * w_use.
    den = w_use.clone()

    for dy in range(-r, r + 1):
        dy2 = dy * dy
        for dx in range(-r, r + 1):
            if dy == 0 and dx == 0:
                continue
            d2 = dy2 + dx * dx
            if d2 > r2_max:
                continue
            sp = math.exp(-d2 * inv_2sig2)
            sy0 = max(0, dy)
            sy1 = H + min(0, dy)
            sx0 = max(0, dx)
            sx1 = W + min(0, dx)
            ty0 = max(0, -dy)
            ty1 = H + min(0, -dy)
            tx0 = max(0, -dx)
            tx1 = W + min(0, -dx)
            if ty0 >= ty1 or tx0 >= tx1:
                continue
            v_p = v_work[:, ty0:ty1, tx0:tx1]
            v_q = v_work[:, sy0:sy1, sx0:sx1]
            w_q = w_use[sy0:sy1, sx0:sx1]
            gate = ops.like(v_p, v_q)
            if labels is not None:
                gate = gate & (labels[ty0:ty1, tx0:tx1] == labels[sy0:sy1, sx0:sx1])
            wq_eff = (sp * w_q) * gate.to(work_dtype)
            num[:, ty0:ty1, tx0:tx1] += (v_q - v_p) * wq_eff[None]
            den[ty0:ty1, tx0:tx1] += wq_eff

    return torch.where(
        (den > 0.0)[None],
        v_work + num / den.clamp(min=EPS_DENOM)[None],
        v_work,
    )


# ==============================================================================
# Part 1 — Discontinuity-Aware / Per-Thing Foreground Motion
# ==============================================================================
def clean_single_thing_motion(
    v: torch.Tensor,
    fg: torch.Tensor,
    stiff_models: Optional[Sequence[torch.Tensor]] = None,
    weight: Optional[torch.Tensor] = None,
    *,
    o: Optional[Dict[str, Any]] = None,
    t_ref: float = 0.5,
    is_already_smoothed: bool = False,
    owner_map: Optional[Any] = None,
    compute_diagnostics: bool = True,
) -> Tuple[torch.Tensor, Dict[str, Any]]:
    """Clean one foreground motion field without blending across incompatible things.

    Parameters
    ----------
    is_already_smoothed:
        When `True` in the model-free branch, skips re-blurring already-coherent,
        untouched foreground pixels so smooth curved gradients and crisp edges
        incur zero additional Gaussian drift; replaced ramps, spikes, checkerboards,
        and zero-weight holes are still filled and locally smoothed.
    owner_map:
        Optional tensor or mapping/object carrying integer `(H, W)` thing owner
        labels (`thing_labels`, `owner_labels`, `labels`, or `lab`). When valid
        labels are supplied, smoothing, stiff-winner propagation, and foreground
        extrapolation are strictly isolated per owner label ID.
    compute_diagnostics:
        When `False`, skips all global reductions, `torch.quantile`, and cliff
        summaries for zero hot-path host syncs.
    """
    H, W = _validate_velocity_field(v, "v")
    if fg.shape != (H, W):
        raise ValueError(f"fg shape {tuple(fg.shape)} does not match spatial shape ({H}, {W})")
    if weight is not None and weight.shape != (H, W):
        raise ValueError(f"weight shape {tuple(weight.shape)} does not match spatial shape ({H}, {W})")

    orig_dtype = v.dtype
    dev = v.device
    work_dtype = torch.float64 if orig_dtype == torch.float64 else torch.float32
    opts = dict(ops.PLAIN_D0) if o is None else {**ops.PLAIN_D0, **o}
    fine_sig = float(opts.get("fine", ops.PLAIN_D0["fine"]))
    if (not math.isfinite(fine_sig)) or fine_sig < 0.0:
        raise ValueError(f"fine sigma must be finite and non-negative, got {fine_sig!r}")
    apart_lim = float(opts.get("apart", ops.PLAIN_D0["apart"]))
    t_f = float(t_ref)

    labels = _extract_owner_labels(owner_map, H, W, dev)
    owner_map_provided = owner_map is not None
    owner_map_applied = labels is not None

    vf = v.to(device=dev, dtype=work_dtype)
    fg_b = fg.to(device=dev, dtype=torch.bool)
    zeros_hw = torch.zeros((H, W), device=dev, dtype=work_dtype)
    zeros_v = torch.zeros_like(vf)

    if not fg_b.any():
        diag_empty: Dict[str, Any] = {
            "card_form": CARD_FORM_HALF_SIZE,
            "card_ms_est": CARD_MS_EST_HALF_SIZE,
            "card_ms_basis": CARD_MS_BASIS_HALF_SIZE,
            "diagnostics_computed": compute_diagnostics,
            "t_ref": t_f,
        }
        if compute_diagnostics:
            diag_empty.update(
                {
                    "cliff_pixels_before": 0,
                    "cliff_pixels_after": 0,
                    "max_jacobian_before": 0.0,
                    "max_jacobian_after": 0.0,
                    "p99_jacobian_before": 0.0,
                    "p99_jacobian_after": 0.0,
                    "n_stiff_models": 0,
                    "n_stiff_models_input": 0,
                    "n_stiff_models_dropped": 0,
                    "ramp_pixels_replaced": 0,
                    "stiff_fallback_no_good": False,
                    "input_nonfinite_pixels": 0,
                    "output_nonfinite_replaced": 0,
                    "extrap_fallback_zero": False,
                    "all_incoherent_fallback": False,
                    "owner_map_provided": owner_map_provided,
                    "owner_map_applied": owner_map_applied,
                }
            )
        return v.clone(), diag_empty

    fin_v = torch.isfinite(vf[0]) & torch.isfinite(vf[1])
    vf_safe = torch.where(fin_v[None], vf, zeros_v)
    fg_fin = fg_b & fin_v

    if weight is None:
        w = fg_fin.to(work_dtype)
        tainted_input = fg_b & (~fin_v)
    else:
        wf = weight.to(device=dev, dtype=work_dtype)
        wf_fin = torch.isfinite(wf)
        w_fin = wf_fin & fg_fin
        # Use torch.where so NaN.clamp(min=0) * 0.0 can never poison downstream blur.
        w = torch.where(w_fin, wf.clamp(min=0.0), zeros_hw)
        tainted_input = fg_b & ((~fin_v) | (~wf_fin))

    input_nonfinite_pixels = int(tainted_input.sum().item()) if compute_diagnostics else 0
    before_stats = measure_motion_cliffs(vf, mask=fg_b, t_ref=t_f) if compute_diagnostics else {}

    stiff_list = list(stiff_models) if stiff_models is not None else []
    n_stiff_models_input = len(stiff_list)
    n_stiff_models_dropped = 0
    stiff_fallback_no_good = False
    ramp_pixels_replaced = 0
    all_incoherent_fallback = False
    used_stiff_count = 0
    mm: Optional[torch.Tensor] = None

    if n_stiff_models_input > 0 and fg_fin.any():
        yy, xx = torch.meshgrid(
            torch.arange(H, device=dev, dtype=work_dtype) + 0.5,
            torch.arange(W, device=dev, dtype=work_dtype) + 0.5,
            indexing="ij",
        )
        valid_st_list: List[torch.Tensor] = []
        for c in stiff_list:
            cf = c.to(device=dev, dtype=work_dtype)
            if not bool(torch.isfinite(cf).all().item()):
                n_stiff_models_dropped += 1
                continue
            st_c = ops.stiff_at(cf, xx, yy, H, W)
            if not bool(torch.isfinite(st_c).all().item()):
                n_stiff_models_dropped += 1
                continue
            valid_st_list.append(st_c)

        if len(valid_st_list) == 0:
            stiff_fallback_no_good = True
        else:
            st_stack = torch.stack(valid_st_list, dim=0)
            M_valid = st_stack.shape[0]
            res_all = (vf_safe[None] - st_stack).norm(dim=1)
            res_all = torch.nan_to_num(res_all, nan=float("inf"), posinf=float("inf"), neginf=float("inf"))
            # Speed-aware per-pixel inlier gate matching `ops.owner_lim(st_n, OWNER_P0)`
            # with `STIFF_INLIER_GATE` (4.0) as the low-speed floor.
            gate_all = torch.maximum(
                motion_tolerance(st_stack),
                torch.full((M_valid, H, W), STIFF_INLIER_GATE, device=dev, dtype=work_dtype),
            )
            inlier_all = res_all < gate_all
            inf_mhw = torch.full_like(res_all, float("inf"))
            r_min, k_mod = torch.where(inlier_all, res_all, inf_mhw).min(dim=0)
            good = torch.isfinite(r_min) & fg_fin & (w > 0.0)

            keep_idx = [
                n_idx
                for n_idx in range(M_valid)
                if bool((good & (k_mod == n_idx)).any().item())
            ]
            n_stiff_models_dropped += M_valid - len(keep_idx)
            if len(keep_idx) == 0:
                stiff_fallback_no_good = True
            else:
                used_stiff_count = len(keep_idx)
                if used_stiff_count < M_valid:
                    st_stack = st_stack[keep_idx]
                    res_all = res_all[keep_idx]
                    gate_all = gate_all[keep_idx]
                    inlier_all = res_all < gate_all
                    inf_mhw = torch.full_like(res_all, float("inf"))
                    r_min, k_mod = torch.where(inlier_all, res_all, inf_mhw).min(dim=0)
                    good = torch.isfinite(r_min) & fg_fin & (w > 0.0)

                unassigned_fg = torch.zeros((H, W), device=dev, dtype=torch.bool)
                if labels is not None:
                    k_win = torch.full((H, W), -1, device=dev, dtype=torch.long)
                    for lid in torch.unique(labels[fg_b]).tolist():
                        lbl_mask = labels == lid
                        sub_good = good & lbl_mask
                        if sub_good.any():
                            sub_k = jfa_nearest_source_extrapolate(k_mod[None], sub_good)[0].long()
                            k_win = torch.where(lbl_mask, sub_k, k_win)
                    unassigned_fg = fg_b & (k_win < 0)
                elif used_stiff_count == 1:
                    k_win = torch.zeros((H, W), device=dev, dtype=torch.long)
                else:
                    k_win = jfa_nearest_source_extrapolate(k_mod[None], good)[0].long()

                idx_exp = k_win.clamp(min=0)[None, None].expand(1, 2, H, W)
                st_win = torch.gather(st_stack, 0, idx_exp)[0]
                res_win = torch.zeros_like(vf_safe)
                ones_hw_f32 = torch.ones((H, W), device=dev, dtype=torch.float32)

                if labels is None:
                    for n_idx in range(used_stiff_count):
                        own_n = fg_b & (k_win == n_idx)
                        if not own_n.any():
                            continue
                        st_n = st_stack[n_idx]
                        r_n = vf_safe - st_n
                        lim_n = torch.maximum(
                            motion_tolerance(st_n),
                            torch.full((H, W), OUTLIER_WIDE_SCALE * apart_lim, device=dev, dtype=work_dtype),
                        )
                        compat_n = (res_all[n_idx] <= lim_n).to(work_dtype)
                        w_n = w * (k_win == n_idx).to(work_dtype) * compat_n
                        r_n_f = r_n if r_n.is_floating_point() else r_n.to(work_dtype)
                        w_n_f = w_n if w_n.is_floating_point() else w_n.to(work_dtype)
                        ones_w = ones_hw_f32 if w_n_f.dtype == torch.float32 else torch.ones_like(w_n_f[None])
                        fine_num = ops.blur(r_n_f, w_n_f, fine_sig).to(work_dtype)
                        sup = ops.blur(w_n_f[None], ones_w, fine_sig)[0].to(work_dtype)
                        wide = ops.blur(r_n_f, w_n_f, WIDE_SMOOTH_SIGMA).to(work_dtype)
                        ws = ops.blur(w_n_f[None], ones_w, WIDE_SMOOTH_SIGMA)[0].to(work_dtype)
                        wide = wide * (ws / (ws + WIDE_SUPPORT_SHRINK))
                        res_n = wide + (fine_num - wide) * (sup / (sup + FINE_SUPPORT_SHRINK))
                        res_win = torch.where(own_n[None], res_n, res_win)
                else:
                    for lid in torch.unique(labels[fg_b & (k_win >= 0)]).tolist():
                        lbl_mask = labels == lid
                        for n_idx in range(used_stiff_count):
                            own_ln = fg_b & lbl_mask & (k_win == n_idx)
                            if not own_ln.any():
                                continue
                            st_n = st_stack[n_idx]
                            r_n = vf_safe - st_n
                            lim_n = torch.maximum(
                                motion_tolerance(st_n),
                                torch.full((H, W), OUTLIER_WIDE_SCALE * apart_lim, device=dev, dtype=work_dtype),
                            )
                            compat_n = (res_all[n_idx] <= lim_n).to(work_dtype)
                            w_n = w * own_ln.to(work_dtype) * compat_n
                            r_n_f = r_n if r_n.is_floating_point() else r_n.to(work_dtype)
                            w_n_f = w_n if w_n.is_floating_point() else w_n.to(work_dtype)
                            ones_w = ones_hw_f32 if w_n_f.dtype == torch.float32 else torch.ones_like(w_n_f[None])
                            fine_num = ops.blur(r_n_f, w_n_f, fine_sig).to(work_dtype)
                            sup = ops.blur(w_n_f[None], ones_w, fine_sig)[0].to(work_dtype)
                            wide = ops.blur(r_n_f, w_n_f, WIDE_SMOOTH_SIGMA).to(work_dtype)
                            ws = ops.blur(w_n_f[None], ones_w, WIDE_SMOOTH_SIGMA)[0].to(work_dtype)
                            wide = wide * (ws / (ws + WIDE_SUPPORT_SHRINK))
                            res_n = wide + (fine_num - wide) * (sup / (sup + FINE_SUPPORT_SHRINK))
                            res_win = torch.where(own_ln[None], res_n, res_win)

                mm = st_win + res_win

                # Preserve coherent thin foreground features that weren't in `good`
                # (e.g. eroded out of cell weights) instead of blindly JFA-overwriting.
                if (fg_fin & (~good)).any():
                    _, has_thin_pair, _ = _neighbor_coherence_masks(vf_safe, fg_fin, labels=labels, t_ref=t_f)
                    preserve_thin = fg_fin & (w > 0.0) & (~good) & has_thin_pair & (~ops.like(vf_safe, st_win))
                    if preserve_thin.any():
                        mm = torch.where(preserve_thin[None], vf_safe, mm)

                # Any fg labels with zero good stiff anchors fall back cleanly to
                # label-isolated model-free smoothing, and zero-weight anchorless
                # pixels fall back via JFA from finite positive-weight seeds (never
                # leaking raw zero-weight garbage).
                if unassigned_fg.any():
                    v_un = _motion_compatible_smooth(
                        vf_safe,
                        torch.where(unassigned_fg, w, zeros_hw),
                        fine_sig,
                        labels=labels,
                    )
                    un_zero = unassigned_fg & (w <= 0.0)
                    if un_zero.any():
                        pos_seeds = fg_fin & (w > 0.0)
                        if pos_seeds.any():
                            seed_src = torch.where(unassigned_fg[None], v_un, mm)
                            filled_un = _jfa_per_label(seed_src, pos_seeds, labels, fallback_global=True)
                            v_un = torch.where(un_zero[None], filled_un, v_un)
                        else:
                            v_un = torch.where(un_zero[None], zeros_v, v_un)
                    mm = torch.where(unassigned_fg[None], v_un, mm)

    if mm is None:
        v_work = vf_safe.clone()
        w_use = w
        coh = fg_fin
        if fg_fin.any():
            is_isolated_outlier, _, _ = _neighbor_coherence_masks(v_work, fg_fin, labels=labels, t_ref=t_f)
            if bool((w > 0.0).any().item()):
                coh = fg_fin & (w > 0.0) & (~is_isolated_outlier)
            else:
                coh = fg_fin & (~is_isolated_outlier)
            if coh.any():
                ramp_mask = fg_fin & (~coh)
                if ramp_mask.any():
                    if compute_diagnostics:
                        ramp_pixels_replaced = int(ramp_mask.sum().item())
                    v_work = torch.where(
                        coh[None],
                        v_work,
                        _jfa_per_label(v_work, coh, labels, fallback_global=False),
                    )
                    w_use = torch.where(coh, w, zeros_hw)
            else:
                all_incoherent_fallback = True

        smoothed = _motion_compatible_smooth(v_work, w_use, fine_sig, labels=labels)
        if is_already_smoothed and coh.any():
            mm = torch.where(coh[None], v_work, smoothed)
        else:
            mm = smoothed

    mm_fin = torch.isfinite(mm[0]) & torch.isfinite(mm[1])
    extrap_mask = fg_fin & mm_fin
    extrap_fallback_zero = False
    if extrap_mask.any():
        mm_out = _jfa_per_label(mm, extrap_mask, labels, fallback_global=True)
    else:
        mm_out = zeros_v.clone()
        extrap_fallback_zero = True

    out_fin = torch.isfinite(mm_out[0]) & torch.isfinite(mm_out[1])
    output_nonfinite_replaced = int((~out_fin).sum().item()) if compute_diagnostics else 0
    mm_out = torch.where(out_fin[None], mm_out, zeros_v)
    if orig_dtype == torch.float16:
        fmax = torch.finfo(torch.float16).max
        mm_out = mm_out.clamp(min=-fmax, max=fmax)

    diag: Dict[str, Any] = {
        "card_form": CARD_FORM_HALF_SIZE,
        "card_ms_est": CARD_MS_EST_HALF_SIZE,
        "card_ms_basis": CARD_MS_BASIS_HALF_SIZE,
        "diagnostics_computed": compute_diagnostics,
        "t_ref": t_f,
    }
    if compute_diagnostics:
        after_stats = measure_motion_cliffs(mm_out, mask=fg_b, t_ref=t_f)
        diag.update(
            {
                "cliff_pixels_before": before_stats["cliff_pixels"],
                "cliff_pixels_after": after_stats["cliff_pixels"],
                "max_jacobian_before": before_stats["max_jacobian"],
                "max_jacobian_after": after_stats["max_jacobian"],
                "p99_jacobian_before": before_stats["p99_jacobian"],
                "p99_jacobian_after": after_stats["p99_jacobian"],
                "n_stiff_models": used_stiff_count,
                "n_stiff_models_input": n_stiff_models_input,
                "n_stiff_models_dropped": n_stiff_models_dropped,
                "ramp_pixels_replaced": ramp_pixels_replaced,
                "stiff_fallback_no_good": stiff_fallback_no_good,
                "input_nonfinite_pixels": input_nonfinite_pixels,
                "output_nonfinite_replaced": output_nonfinite_replaced,
                "extrap_fallback_zero": extrap_fallback_zero,
                "all_incoherent_fallback": all_incoherent_fallback,
                "owner_map_provided": owner_map_provided,
                "owner_map_applied": owner_map_applied,
            }
        )
    return mm_out.to(dtype=orig_dtype), diag


def clean_thing_motion_field(
    va: torch.Tensor,
    vb: torch.Tensor,
    fg: torch.Tensor,
    *,
    stiff_models_a: Optional[Sequence[torch.Tensor]] = None,
    stiff_models_b: Optional[Sequence[torch.Tensor]] = None,
    weight_a: Optional[torch.Tensor] = None,
    weight_b: Optional[torch.Tensor] = None,
    o: Optional[Dict[str, Any]] = None,
    t_ref: float = 0.5,
    t_ref_a: Optional[float] = None,
    t_ref_b: Optional[float] = None,
    is_already_smoothed: bool = False,
    owner_map: Optional[Any] = None,
    compute_diagnostics: bool = True,
) -> Tuple[torch.Tensor, torch.Tensor, Dict[str, Any]]:
    """Clean forward (`va`) and backward (`vb`) foreground motion fields.

    Supports separate `t_ref_a` and `t_ref_b` (each defaulting to `t_ref`, up to
    `1.0`). When `owner_map` supplies integer `(H, W)` thing owner labels, both
    smoothing and JFA extrapolation are strictly isolated per owner label ID.
    """
    ta = float(t_ref if t_ref_a is None else t_ref_a)
    tb = float(t_ref if t_ref_b is None else t_ref_b)
    ma_clean, diag_a = clean_single_thing_motion(
        va,
        fg,
        stiff_models=stiff_models_a,
        weight=weight_a,
        o=o,
        t_ref=ta,
        is_already_smoothed=is_already_smoothed,
        owner_map=owner_map,
        compute_diagnostics=compute_diagnostics,
    )
    mb_clean, diag_b = clean_single_thing_motion(
        vb,
        fg,
        stiff_models=stiff_models_b,
        weight=weight_b,
        o=o,
        t_ref=tb,
        is_already_smoothed=is_already_smoothed,
        owner_map=owner_map,
        compute_diagnostics=compute_diagnostics,
    )
    diag: Dict[str, Any] = {
        "card_form": CARD_FORM_HALF_SIZE,
        "card_ms_est": diag_a["card_ms_est"] + diag_b["card_ms_est"],
        "card_ms_basis": CARD_MS_BASIS_HALF_SIZE,
        "diagnostics_computed": compute_diagnostics,
        "t_ref_a": ta,
        "t_ref_b": tb,
        "a": diag_a,
        "b": diag_b,
    }
    if compute_diagnostics:
        diag.update(
            {
                "cliff_pixels_before": diag_a["cliff_pixels_before"] + diag_b["cliff_pixels_before"],
                "cliff_pixels_after": diag_a["cliff_pixels_after"] + diag_b["cliff_pixels_after"],
                "max_jacobian_before": max(diag_a["max_jacobian_before"], diag_b["max_jacobian_before"]),
                "max_jacobian_after": max(diag_a["max_jacobian_after"], diag_b["max_jacobian_after"]),
                "n_stiff_models": diag_a["n_stiff_models"] + diag_b["n_stiff_models"],
                "n_stiff_models_input": diag_a["n_stiff_models_input"] + diag_b["n_stiff_models_input"],
                "n_stiff_models_dropped": diag_a["n_stiff_models_dropped"] + diag_b["n_stiff_models_dropped"],
                "ramp_pixels_replaced": diag_a["ramp_pixels_replaced"] + diag_b["ramp_pixels_replaced"],
                "stiff_fallback_no_good": bool(diag_a["stiff_fallback_no_good"] or diag_b["stiff_fallback_no_good"]),
                "input_nonfinite_pixels": diag_a["input_nonfinite_pixels"] + diag_b["input_nonfinite_pixels"],
                "output_nonfinite_replaced": diag_a["output_nonfinite_replaced"] + diag_b["output_nonfinite_replaced"],
                "extrap_fallback_zero": bool(diag_a["extrap_fallback_zero"] or diag_b["extrap_fallback_zero"]),
                "all_incoherent_fallback": bool(diag_a["all_incoherent_fallback"] or diag_b["all_incoherent_fallback"]),
                "owner_map_provided": bool(diag_a["owner_map_provided"] or diag_b["owner_map_provided"]),
                "owner_map_applied": bool(diag_a["owner_map_applied"] or diag_b["owner_map_applied"]),
            }
        )
    return ma_clean, mb_clean, diag


def _outlier_cleaned_weights(
    v: torch.Tensor,
    fg: torch.Tensor,
    tr: torch.Tensor,
    e: torch.Tensor,
    bg_gate: torch.Tensor,
    stiff_list: Sequence[torch.Tensor],
    I_frame: torch.Tensor,
    J_nb: Optional[torch.Tensor],
    sc: float,
    grid: ops.Grid,
    lim_: float,
    use_outlier: bool,
) -> torch.Tensor:
    """Compute Station-4-compatible foreground pixel weights without stiff blending."""
    H, W = grid.H, grid.W
    u = fg.float() * (tr + _WIDE_TINY_TR) * (e < _STIFF_OUTLIER_ERR_MAX) * bg_gate.float()
    if not use_outlier:
        return u * fg.float()

    st_win: Optional[torch.Tensor] = None
    if len(stiff_list) > 0:
        st_candidates = []
        for c in stiff_list:
            st_c = ops.stiff_at(c, grid.X, grid.Y, H, W)
            if bool(torch.isfinite(st_c).all()):
                st_candidates.append(st_c)
        if st_candidates:
            st_stack = torch.stack(st_candidates, dim=0)
            v_fin = torch.isfinite(v).all(dim=0)
            v_safe = torch.where(v_fin[None], v, torch.zeros_like(v))
            k_win = (v_safe[None] - st_stack).norm(dim=1).argmin(dim=0)
            st_win = torch.gather(st_stack, 0, k_win[None, None].expand(1, 2, H, W))[0]

    for _ in range(_OUTLIER_ROUNDS):
        n1 = ops.blur(v, u + EPS_WEIGHT, _OUTLIER_NEAR_SIGMA)
        if st_win is not None:
            n2 = ops.blur(v, u + EPS_WEIGHT, WIDE_SMOOTH_SIGMA)
            dis = (n1 - n2).norm(dim=0) > OUTLIER_WIDE_SCALE * lim_
            cen = torch.where(
                dis[None],
                torch.where(((n1 - st_win).norm(dim=0) < (n2 - st_win).norm(dim=0))[None], n1, n2),
                n1,
            )
        else:
            cen = n1
        bad = (v - cen).norm(dim=0) > lim_
        if J_nb is not None:
            sc_safe = max(float(sc), EPS_DENOM)
            f_err = lambda m_: Fn.avg_pool2d(
                ((ops.bil(J_nb, grid.X + m_[0], grid.Y + m_[1]) - I_frame).abs() * grid.WT).sum(0)[None, None],
                3,
                1,
                1,
            )[0, 0] / sc_safe
            bad &= ~(
                (f_err(cen) > f_err(v) + _PHOTO_ERR_MARGIN)
                & (f_err(v) < _PHOTO_ERR_GOOD)
                & (tr > _PHOTO_TR_MIN)
            )
        u = u * (~bad).float()
    return u * fg.float()


def apply_clean_thing_motion_from_cut(
    cut_state: Any,
    I_frame: torch.Tensor,
    nb_next: Optional[torch.Tensor],
    nb_prev: Optional[torch.Tensor],
    switches: Dict[str, Any],
    grid: ops.Grid,
    device: torch.device,
    o: Dict[str, Any],
    *,
    t_ref_a: Optional[float] = None,
    t_ref_b: Optional[float] = None,
    owner_map: Optional[Any] = None,
    frame_idx: int = 0,
    return_frame_motion: bool = False,
    compute_diagnostics: bool = True,
) -> Any:
    """Drop-in Station-4-compatible helper using `clean_thing_motion_field`.

    Mirrors `station4_thing_motion.py:_compute_thing_motion_l12` inputs without
    modifying or wiring into Station 4. Uses `va` as the master direction for
    fitting `M_models`, then fits backward stiff models `Mb` independently per
    winning forward model initialized at `-c` on `vbc` (catching `LinAlgError`
    with an explicit fallback counter). When `return_frame_motion=True`, returns
    `(contracts.FrameThingMotion(...), diag)`.
    """
    use_outlier = bool(switches.get("thing_outlier_rule", True))
    use_bg_no_vote = bool(switches.get("bg_no_vote_in_thing", True))
    use_stiff_ref = bool(switches.get("thing_stiff_referee", True))

    H, W, HC, WC = grid.H, grid.W, grid.HC, grid.WC
    d_raw, T_raw, e_raw, tr_raw, va_raw, vb_raw = [q.float().to(device) for q in cut_state.mats]
    fg_raw = cut_state.fg.to(device=device, dtype=torch.bool)
    I_raw = I_frame.float().to(device)
    nb_next_raw = None if nb_next is None else nb_next.float().to(device)
    nb_prev_raw = None if nb_prev is None else nb_prev.float().to(device)

    # Sanitize all inputs at entry and exclude tainted pixels from fg/w_cell_src.
    fin_va = torch.isfinite(va_raw[0]) & torch.isfinite(va_raw[1])
    fin_vb = torch.isfinite(vb_raw[0]) & torch.isfinite(vb_raw[1])
    fin_d = torch.isfinite(d_raw)
    fin_T = torch.isfinite(T_raw)
    fin_e = torch.isfinite(e_raw)
    fin_tr = torch.isfinite(tr_raw)
    fin_I = torch.isfinite(I_raw).all(dim=0) if I_raw.ndim == 3 else torch.isfinite(I_raw)
    fin_nb_next = (
        torch.ones((H, W), device=device, dtype=torch.bool)
        if nb_next_raw is None
        else (torch.isfinite(nb_next_raw).all(dim=0) if nb_next_raw.ndim == 3 else torch.isfinite(nb_next_raw))
    )
    fin_nb_prev = (
        torch.ones((H, W), device=device, dtype=torch.bool)
        if nb_prev_raw is None
        else (torch.isfinite(nb_prev_raw).all(dim=0) if nb_prev_raw.ndim == 3 else torch.isfinite(nb_prev_raw))
    )
    all_fin = fin_va & fin_vb & fin_d & fin_T & fin_e & fin_tr & fin_I & fin_nb_next & fin_nb_prev
    input_nonfinite_count = int((~all_fin).sum().item()) if compute_diagnostics else 0

    d = torch.nan_to_num(d_raw, nan=0.0, posinf=0.0, neginf=0.0)
    T = torch.nan_to_num(T_raw, nan=0.0, posinf=0.0, neginf=0.0)
    e = torch.nan_to_num(e_raw, nan=float(_STIFF_OUTLIER_ERR_MAX), posinf=float(_STIFF_OUTLIER_ERR_MAX), neginf=0.0)
    tr = torch.nan_to_num(tr_raw, nan=0.0, posinf=0.0, neginf=0.0)
    va = torch.nan_to_num(va_raw, nan=0.0, posinf=0.0, neginf=0.0)
    vb = torch.nan_to_num(vb_raw, nan=0.0, posinf=0.0, neginf=0.0)
    I_safe = torch.nan_to_num(I_raw, nan=0.0, posinf=0.0, neginf=0.0)
    nb_next_safe = None if nb_next_raw is None else torch.nan_to_num(nb_next_raw, nan=0.0, posinf=0.0, neginf=0.0)
    nb_prev_safe = None if nb_prev_raw is None else torch.nan_to_num(nb_prev_raw, nan=0.0, posinf=0.0, neginf=0.0)
    sc_safe = max(float(cut_state.sc), EPS_DENOM)

    fg = fg_raw & all_fin
    bg_gate = (d > T) if use_bg_no_vote else torch.ones_like(fg)

    cell = lambda q: Fn.avg_pool2d(q[None], 4)[0]
    inn = -Fn.max_pool2d(-fg.float()[None, None], 9, 1, 4)[0, 0]
    w_cell_src = inn * (tr > _STIFF_INNER_TR_MIN) * (e < _STIFF_INNER_ERR_MAX) * bg_gate.float()
    wc = cell(w_cell_src[None])[0]
    wc = wc * (wc > _STIFF_CELL_MIN_WEIGHT)
    wc_den = cell(w_cell_src[None]).clamp(min=1e-3)
    vac = cell(va * w_cell_src) / wc_den
    vbc = cell(vb * w_cell_src) / wc_den

    M_models: List[torch.Tensor] = ops.stiff_models(vac, wc, H, W) if use_stiff_ref else []
    Mb: List[torch.Tensor] = []
    stiff_b_irls_fallback_count = 0

    if len(M_models) > 0:
        cy, cx = torch.meshgrid(
            torch.arange(HC, device=device, dtype=torch.float32) * 4 + 2.0,
            torch.arange(WC, device=device, dtype=torch.float32) * 4 + 2.0,
            indexing="ij",
        )
        kc = torch.stack(
            [(ops.stiff_at(c, cx, cy, H, W) - vac).norm(dim=0) for c in M_models],
            dim=0,
        ).argmin(dim=0)
        cx_flat = cx.flatten()
        cy_flat = cy.flatten()
        vbc_flat = vbc.reshape(2, -1).T
        for n_idx, c in enumerate(M_models):
            u_c = (wc * (kc == n_idx).float()).flatten()
            q = torch.nonzero(u_c > 0)[:, 0]
            cb = -c
            if q.numel() > 0:
                f_ = vbc_flat[q]
                qx = cx_flat[q]
                qy = cy_flat[q]
                qu = u_c[q]
                for t_rad in _BACK_STIFF_IRLS_RADII:
                    e_ = (ops.stiff_at(cb, qx, qy, H, W).T - f_).norm(dim=1)
                    z_ = qu * (1.0 - (e_ / t_rad) ** 2).clamp(min=0.0)
                    if z_.sum() > _BACK_STIFF_MIN_WEIGHT:
                        try:
                            cb_new = ops.stiff_solve(qx, qy, f_, z_, H, W)
                            if torch.isfinite(cb_new).all():
                                cb = cb_new
                            else:
                                stiff_b_irls_fallback_count += 1
                        except torch.linalg.LinAlgError:
                            stiff_b_irls_fallback_count += 1
            Mb.append(cb)

    opts = {**ops.PLAIN_D0, **o}
    lim_ = float(opts.get("apart", ops.PLAIN_D0["apart"]))
    t_ref = float(opts.get("back", ops.PLAIN_D0["back"]))
    ua = _outlier_cleaned_weights(
        va, fg, tr, e, bg_gate, M_models, I_safe, nb_next_safe, sc_safe, grid, lim_, use_outlier,
    )
    ub = _outlier_cleaned_weights(
        vb, fg, tr, e, bg_gate, Mb, I_safe, nb_prev_safe, sc_safe, grid, lim_, use_outlier,
    )
    # Align stiff `good` anchor gate with `tr > _STIFF_GOOD_TR_MIN` (0.5) & `bg_gate`.
    good_tr_gate = (tr > _STIFF_GOOD_TR_MIN).float()
    ua_w = ua * good_tr_gate
    ub_w = ub * good_tr_gate

    if compute_diagnostics:
        fg_sum = float(fg.float().sum().clamp(min=1.0).item())
        thrown_pct_a = 100.0 * float(((ua <= 0.0) & fg).float().sum().item()) / fg_sum
        thrown_pct_b = 100.0 * float(((ub <= 0.0) & fg).float().sum().item()) / fg_sum
        thrown_pct = thrown_pct_b
    else:
        thrown_pct_a = 0.0
        thrown_pct_b = 0.0
        thrown_pct = 0.0

    ma_clean, mb_clean, diag = clean_thing_motion_field(
        va,
        vb,
        fg,
        stiff_models_a=M_models,
        stiff_models_b=Mb,
        weight_a=ua_w,
        weight_b=ub_w,
        o=opts,
        t_ref=t_ref,
        t_ref_a=t_ref_a,
        t_ref_b=t_ref_b,
        is_already_smoothed=False,
        owner_map=owner_map,
        compute_diagnostics=compute_diagnostics,
    )
    if compute_diagnostics:
        diag["thrown_pct"] = thrown_pct
        diag["thrown_pct_a"] = thrown_pct_a
        diag["thrown_pct_b"] = thrown_pct_b
        diag["input_nonfinite_count"] = input_nonfinite_count
        diag["stiff_b_irls_fallback_count"] = stiff_b_irls_fallback_count

    if return_frame_motion:
        import contracts

        repaired = bool(
            compute_diagnostics
            and (diag.get("ramp_pixels_replaced", 0) > 0 or diag.get("stiff_fallback_no_good", False))
        )
        ftm = contracts.FrameThingMotion(
            frame_idx=int(frame_idx),
            ma=ma_clean,
            mb=mb_clean,
            stiff_models=M_models,
            thrown_pct=thrown_pct,
            repaired_applied=repaired,
            unconfirmed_mask=None,
        )
        return ftm, diag
    return ma_clean, mb_clean, M_models, thrown_pct, diag


# ==============================================================================
# Part 2 — Contractive / Residual-Monotone Safeguarded Lookback
# ==============================================================================
def safe_back_lookback(
    m: torch.Tensor,
    t: float,
    grid: ops.Grid,
    n: int = 5,
    *,
    max_backtracks: int = 4,
    return_masks: bool = False,
    xyh_x: Optional[torch.Tensor] = None,
    xyh_y: Optional[torch.Tensor] = None,
    compute_diagnostics: bool = True,
) -> Tuple[torch.Tensor, torch.Tensor, Dict[str, Any]]:
    """Solve `p + t * m(p) = Xh` with monotone residual control and damped Newton.

    Parameters
    ----------
    max_backtracks:
        Maximum Armijo step-halving rounds per iteration along both the LM and
        relaxed fixed-point directions (`0` disables halving).
    xyh_x, xyh_y:
        Optional custom query coordinate tensors of identical shape. When both
        are omitted, evaluates on the full-res `(2H, 2W)` grid `(grid.Xh, grid.Yh)`
        and validates `m.shape == (2, grid.H, grid.W)`.
    compute_diagnostics:
        When `False`, skips all global `.sum()`, `.max()`, and `torch.quantile`
        diagnostic reductions (eager PyTorch still retains lightweight internal
        branch checks such as `cross_seam.any()`, which a fused GPU shader
        eliminates).

    Guarantees:
      - Pixelwise residual `||Xh - t*m(p_k) - p_k||_2` never increases across steps.
      - Never performs an unrelaxed final `Xh - t * m(p_n)` evaluation.
      - Exact zero-error convergence on constant fields (`0.0` ULP).
      - Scale-invariant pure Newton + safeguarded Marquardt LM steps with a
        derived geometric trust radius `max(grid.H, grid.W)`.
      - Phantom ghost-root guard: rejects steps crossing an `ops.like`-incompatible
        seam off a contractive plateau onto an orientation-reversing fold
        (`det <= 0` or non-finite); monotone `rho >= 1` ramps still flag
        `discont_seen` while converging to their unique root.
      - Fails closed (NaN output) solely on non-finite trajectories without
        poisoning valid neighbors.
    """
    _validate_velocity_field(m, "m")
    if (xyh_x is None) != (xyh_y is None):
        raise ValueError("xyh_x and xyh_y must both be provided or both omitted")

    dev = m.device
    work_dtype = torch.float64 if m.dtype == torch.float64 else torch.float32
    if xyh_x is None and xyh_y is None:
        if tuple(m.shape[-2:]) != (grid.H, grid.W):
            raise ValueError(
                f"m spatial shape {tuple(m.shape[-2:])} does not match grid ({grid.H}, {grid.W})"
            )
        Xh = grid.Xh.to(device=dev, dtype=work_dtype)
        Yh = grid.Yh.to(device=dev, dtype=work_dtype)
    else:
        assert xyh_x is not None and xyh_y is not None
        if xyh_x.shape != xyh_y.shape:
            raise ValueError(
                f"xyh_x shape {tuple(xyh_x.shape)} does not match xyh_y shape {tuple(xyh_y.shape)}"
            )
        Xh = xyh_x.to(device=dev, dtype=work_dtype)
        Yh = xyh_y.to(device=dev, dtype=work_dtype)

    t_val = float(t)
    if not math.isfinite(t_val):
        xo = torch.full_like(Xh, float("nan"))
        yo = torch.full_like(Yh, float("nan"))
        diag_nf: Dict[str, Any] = {
            "card_form": CARD_FORM_ALL_PIXELS,
            "card_ms_est": CARD_MS_EST_ALL_PIXELS,
            "card_ms_basis": CARD_MS_BASIS_ALL_PIXELS,
            "diagnostics_computed": compute_diagnostics,
        }
        if compute_diagnostics:
            diag_nf.update(
                {
                    "damped_pct": 0.0,
                    "unconverged_pct": 100.0,
                    "max_fp_res_px": float("nan") if math.isnan(t_val) else float("inf"),
                    "p99_fp_res_px": float("nan") if math.isnan(t_val) else float("inf"),
                    "newton_pct": 0.0,
                    "exact_newton_pct": 0.0,
                    "lm_pct": 0.0,
                    "discont_pct": 0.0,
                    "nonfinite_pct": 100.0,
                    "iter_nonfinite_pct": 0.0,
                }
            )
        if return_masks:
            diag_nf["damped_mask"] = torch.zeros_like(Xh, dtype=torch.bool)
            diag_nf["unconverged_mask"] = torch.ones_like(Xh, dtype=torch.bool)
            diag_nf["discont_mask"] = torch.zeros_like(Xh, dtype=torch.bool)
        return xo, yo, diag_nf

    if t_val == 0.0:
        xo = Xh.clone()
        yo = Yh.clone()
        diag_zero: Dict[str, Any] = {
            "card_form": CARD_FORM_ALL_PIXELS,
            "card_ms_est": CARD_MS_EST_ALL_PIXELS,
            "card_ms_basis": CARD_MS_BASIS_ALL_PIXELS,
            "diagnostics_computed": compute_diagnostics,
        }
        if compute_diagnostics:
            diag_zero.update(
                {
                    "damped_pct": 0.0,
                    "unconverged_pct": 0.0,
                    "max_fp_res_px": 0.0,
                    "p99_fp_res_px": 0.0,
                    "newton_pct": 0.0,
                    "exact_newton_pct": 0.0,
                    "lm_pct": 0.0,
                    "discont_pct": 0.0,
                    "nonfinite_pct": 0.0,
                    "iter_nonfinite_pct": 0.0,
                }
            )
        if return_masks:
            diag_zero["damped_mask"] = torch.zeros_like(Xh, dtype=torch.bool)
            diag_zero["unconverged_mask"] = torch.zeros_like(Xh, dtype=torch.bool)
            diag_zero["discont_mask"] = torch.zeros_like(Xh, dtype=torch.bool)
        return xo, yo, diag_zero

    mf = m.to(device=dev, dtype=work_dtype)
    max_step = max(float(max(grid.H, grid.W)), 1.0)
    zeros_hw = torch.zeros_like(Xh)
    ones_hw = torch.ones_like(Xh)
    inf_hw = torch.full_like(Xh, float("inf"))

    bx = Xh.clone()
    by = Yh.clone()
    bv = ops.bil(mf, bx, by)
    zeros_v = torch.zeros_like(bv)
    init_fin = torch.isfinite(bv[0]) & torch.isfinite(bv[1])
    tainted = ~init_fin
    rx_raw = Xh - t_val * bv[0] - bx
    ry_raw = Yh - t_val * bv[1] - by
    init_r_fin = init_fin & torch.isfinite(rx_raw) & torch.isfinite(ry_raw)
    tainted = tainted | (~init_r_fin)
    rx = torch.where(init_r_fin, torch.nan_to_num(rx_raw, 0.0), zeros_hw)
    ry = torch.where(init_r_fin, torch.nan_to_num(ry_raw, 0.0), zeros_hw)
    br = torch.where(init_r_fin, torch.hypot(rx, ry), inf_hw)
    bv_safe = torch.where(init_r_fin[None], torch.nan_to_num(bv, 0.0), zeros_v)

    damped_mask = torch.zeros_like(Xh, dtype=torch.bool)
    exact_newton_used = torch.zeros_like(Xh, dtype=torch.bool)
    lm_used = torch.zeros_like(Xh, dtype=torch.bool)
    discont_seen = torch.zeros_like(Xh, dtype=torch.bool)
    iter_nonfinite_seen = torch.zeros_like(Xh, dtype=torch.bool)
    n_bt = max(0, int(max_backtracks))

    def _clamp_step(dx: torch.Tensor, dy: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
        step_len = torch.hypot(dx, dy)
        scale = torch.where(step_len > max_step, max_step / step_len.clamp(min=EPS_DENOM), ones_hw)
        return dx * scale, dy * scale

    def _eval_cand(
        px: torch.Tensor,
        py: torch.Tensor,
        active: torch.Tensor,
        base_contractive: torch.Tensor,
    ) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
        p_fin = torch.isfinite(px) & torch.isfinite(py)
        px_s = torch.where(p_fin, torch.nan_to_num(px, 0.0), Xh)
        py_s = torch.where(p_fin, torch.nan_to_num(py, 0.0), Yh)
        vc = ops.bil(mf, px_s, py_s)
        rcx_raw = Xh - t_val * vc[0] - px_s
        rcy_raw = Yh - t_val * vc[1] - py_s
        c_fin = (
            p_fin
            & torch.isfinite(vc[0])
            & torch.isfinite(vc[1])
            & torch.isfinite(rcx_raw)
            & torch.isfinite(rcy_raw)
        )
        vc_s = torch.where(c_fin[None], torch.nan_to_num(vc, 0.0), zeros_v)
        rcx = torch.where(c_fin, torch.nan_to_num(rcx_raw, 0.0), zeros_hw)
        rcy = torch.where(c_fin, torch.nan_to_num(rcy_raw, 0.0), zeros_hw)
        rc = torch.where(c_fin, torch.hypot(rcx, rcy), inf_hw)
        tol_min = torch.minimum(motion_tolerance(vc_s), motion_tolerance(bv_safe))
        jump_v = torch.hypot(vc_s[0] - bv_safe[0], vc_s[1] - bv_safe[1])
        is_disc = active & c_fin & (~tainted) & (jump_v > tol_min)
        # Phantom ghost-root guard: multi-valued folds only exist when `det_c <= 0.0`
        # (orientation-reversing fold). Reject jumps OFF a contractive plateau
        # across an `ops.like`-incompatible seam onto a reversing fold while
        # still flagging `discont_seen` whenever `rho_c >= 1.0`.
        cross_seam = active & base_contractive & c_fin & (~tainted) & (~ops.like(vc_s, bv_safe))
        is_ghost = torch.zeros_like(cross_seam)
        if cross_seam.any():
            cjx_x, cjx_y, cjy_x, cjy_y = field_jacobian(mf, px_s, py_s, step=0.5)
            rho_c = spectral_radius_back(cjx_x, cjx_y, cjy_x, cjy_y, t_val)
            det_c = (1.0 + t_val * cjx_x) * (1.0 + t_val * cjy_y) - (t_val * cjx_y) * (t_val * cjy_x)
            is_disc = is_disc | (cross_seam & ((~torch.isfinite(rho_c)) | (rho_c >= 1.0)))
            is_ghost = cross_seam & ((~torch.isfinite(det_c)) | (det_c <= 0.0))
        return vc_s, rcx, rcy, rc, c_fin, is_disc, is_ghost

    for _ in range(max(0, int(n))):
        need_work = (~tainted) & (br > 0.0)
        safe_bx = torch.where(tainted, Xh, bx)
        safe_by = torch.where(tainted, Yh, by)

        jx_x, jx_y, jy_x, jy_y = field_jacobian(mf, safe_bx, safe_by, step=0.5)
        rho = spectral_radius_back(jx_x, jx_y, jy_x, jy_y, t_val)
        a00 = 1.0 + t_val * jx_x
        a01 = t_val * jx_y
        a10 = t_val * jy_x
        a11 = 1.0 + t_val * jy_y
        det_raw = a00 * a11 - a01 * a10
        j_fin = torch.isfinite(rho) & torch.isfinite(det_raw)
        is_non_contractive = (~j_fin) | (rho >= 1.0) | (det_raw <= 0.0)
        base_contractive = j_fin & (rho < 1.0) & (det_raw > 0.0)
        damped_mask = damped_mask | (need_work & is_non_contractive)

        # Scale-normalize A and r by s_A = max(|a00|, |a01|, |a10|, |a11|) so
        # Newton pivot tests and LM normal equations are overflow/underflow-safe.
        s_A = torch.maximum(torch.maximum(a00.abs(), a01.abs()), torch.maximum(a10.abs(), a11.abs()))
        s_ok = torch.isfinite(s_A) & (s_A > 0.0)
        s_safe = torch.where(s_ok, s_A, ones_hw)
        a00_s = a00 / s_safe
        a01_s = a01 / s_safe
        a10_s = a10 / s_safe
        a11_s = a11 / s_safe
        rx_s = rx / s_safe
        ry_s = ry / s_safe
        det_s = a00_s * a11_s - a01_s * a10_s

        cand_x = bx
        cand_y = by
        cand_v = bv_safe
        cand_rx = rx
        cand_ry = ry
        cand_r = br
        used_exact_n_this = torch.zeros_like(tainted)
        used_lm_this = torch.zeros_like(tainted)
        used_damp_this = torch.zeros_like(tainted)

        # Candidate A1: scale-normalized exact 2x2 Newton step with trust radius.
        newton_ok = need_work & j_fin & s_ok & torch.isfinite(det_s) & (det_s.abs() > MIN_DET_NEWTON)
        det_s_safe = torch.where(
            det_s >= 0.0,
            det_s.clamp(min=MIN_DET_NEWTON),
            det_s.clamp(max=-MIN_DET_NEWTON),
        )
        inv_det_s = torch.where(newton_ok, 1.0 / det_s_safe, zeros_hw)
        dpx_n_raw = (a11_s * rx_s - a01_s * ry_s) * inv_det_s
        dpy_n_raw = (-a10_s * rx_s + a00_s * ry_s) * inv_det_s
        dpx_n, dpy_n = _clamp_step(
            torch.where(newton_ok, torch.nan_to_num(dpx_n_raw, 0.0), zeros_hw),
            torch.where(newton_ok, torch.nan_to_num(dpy_n_raw, 0.0), zeros_hw),
        )
        pnx_raw = bx + dpx_n
        pny_raw = by + dpy_n
        pn_fin = newton_ok & torch.isfinite(dpx_n_raw) & torch.isfinite(dpy_n_raw) & torch.isfinite(pnx_raw) & torch.isfinite(pny_raw)
        pnx = torch.where(pn_fin, torch.nan_to_num(pnx_raw, 0.0), bx)
        pny = torch.where(pn_fin, torch.nan_to_num(pny_raw, 0.0), by)
        vn, rnx, rny, rn, cn_fin, disc_n, ghost_n = _eval_cand(pnx, pny, pn_fin, base_contractive)
        discont_seen = discont_seen | disc_n | ghost_n
        iter_nonfinite_seen = iter_nonfinite_seen | (pn_fin & (~cn_fin))
        take_n = pn_fin & cn_fin & (~ghost_n) & (rn < cand_r)
        cand_x = torch.where(take_n, pnx, cand_x)
        cand_y = torch.where(take_n, pny, cand_y)
        cand_v = torch.where(take_n[None], vn, cand_v)
        cand_rx = torch.where(take_n, rnx, cand_rx)
        cand_ry = torch.where(take_n, rny, cand_ry)
        cand_r = torch.where(take_n, rn, cand_r)
        used_exact_n_this = take_n

        # Candidate A2: safeguarded Marquardt diagonal-damped 2x2 LM step on
        # the scale-normalized normal equations (avoids isotropic over-damping
        # on anisotropic Jacobians).
        gx = a00_s * rx_s + a10_s * ry_s
        gy = a01_s * rx_s + a11_s * ry_s
        h00 = a00_s * a00_s + a10_s * a10_s
        h01 = a00_s * a01_s + a10_s * a11_s
        h11 = a01_s * a01_s + a11_s * a11_s
        tr_h = h00 + h11
        m00 = h00 + torch.maximum(h00, _MARQUARDT_FLOOR * tr_h)
        m11 = h11 + torch.maximum(h11, _MARQUARDT_FLOOR * tr_h)
        det_lm = m00 * m11 - h01 * h01
        lm_ok = (
            need_work
            & j_fin
            & s_ok
            & torch.isfinite(tr_h)
            & (tr_h > 0.0)
            & torch.isfinite(det_lm)
            & (det_lm > EPS_DENOM)
        )
        inv_det_lm = torch.where(lm_ok, 1.0 / det_lm.clamp(min=EPS_DENOM), zeros_hw)
        dpx_lm_raw = (m11 * gx - h01 * gy) * inv_det_lm
        dpy_lm_raw = (-h01 * gx + m00 * gy) * inv_det_lm
        lm_step_fin = lm_ok & torch.isfinite(dpx_lm_raw) & torch.isfinite(dpy_lm_raw)
        dpx_lm, dpy_lm = _clamp_step(
            torch.where(lm_step_fin, torch.nan_to_num(dpx_lm_raw, 0.0), zeros_hw),
            torch.where(lm_step_fin, torch.nan_to_num(dpy_lm_raw, 0.0), zeros_hw),
        )
        plmx = bx + dpx_lm
        plmy = by + dpy_lm
        vlm, rlmx, rlmy, rlm, clm_fin, disc_lm, ghost_lm = _eval_cand(plmx, plmy, lm_step_fin, base_contractive)
        discont_seen = discont_seen | disc_lm | ghost_lm
        iter_nonfinite_seen = iter_nonfinite_seen | (lm_step_fin & (~clm_fin))
        take_lm = lm_step_fin & clm_fin & (~ghost_lm) & (rlm < cand_r)
        cand_x = torch.where(take_lm, plmx, cand_x)
        cand_y = torch.where(take_lm, plmy, cand_y)
        cand_v = torch.where(take_lm[None], vlm, cand_v)
        cand_rx = torch.where(take_lm, rlmx, cand_rx)
        cand_ry = torch.where(take_lm, rlmy, cand_ry)
        cand_r = torch.where(take_lm, rlm, cand_r)
        used_damp_this = used_damp_this | take_lm
        used_lm_this = used_lm_this | take_lm
        used_exact_n_this = used_exact_n_this & (~take_lm)

        # Candidate B: relaxed fixed-point step (exact upstream alpha = 0.7).
        pfx = bx + BACK_RELAX_ALPHA * rx
        pfy = by + BACK_RELAX_ALPHA * ry
        vf, rfx, rfy, rf, cf_fin, disc_f, ghost_f = _eval_cand(pfx, pfy, need_work, base_contractive)
        discont_seen = discont_seen | disc_f | ghost_f
        iter_nonfinite_seen = iter_nonfinite_seen | (need_work & (~cf_fin))
        take_f = need_work & cf_fin & (~ghost_f) & (rf < cand_r)
        cand_x = torch.where(take_f, pfx, cand_x)
        cand_y = torch.where(take_f, pfy, cand_y)
        cand_v = torch.where(take_f[None], vf, cand_v)
        cand_rx = torch.where(take_f, rfx, cand_rx)
        cand_ry = torch.where(take_f, rfy, cand_ry)
        cand_r = torch.where(take_f, rf, cand_r)
        used_exact_n_this = used_exact_n_this & (~take_f)
        used_lm_this = used_lm_this & (~take_f)

        # Candidate C: 1D secant bracket refinement on sign reversal across a cliff
        # (checked along both the relaxed fixed-point step and the LM step).
        dot_rb_rf = rx * rfx + ry * rfy
        sec_ok = need_work & cf_fin & (dot_rb_rf < 0.0)
        drx = rx - rfx
        dry = ry - rfy
        denom_sec = (drx * drx + dry * dry).clamp(min=EPS_DENOM)
        alpha_sec = ((rx * drx + ry * dry) / denom_sec).clamp(0.0, 1.0)
        psx = bx + alpha_sec * (pfx - bx)
        psy = by + alpha_sec * (pfy - by)
        vs, rsx, rsy, rs, cs_fin, disc_s, ghost_s = _eval_cand(psx, psy, sec_ok, base_contractive)
        discont_seen = discont_seen | disc_s | ghost_s
        iter_nonfinite_seen = iter_nonfinite_seen | (sec_ok & (~cs_fin))
        take_s = sec_ok & cs_fin & (~ghost_s) & (rs < cand_r)
        cand_x = torch.where(take_s, psx, cand_x)
        cand_y = torch.where(take_s, psy, cand_y)
        cand_v = torch.where(take_s[None], vs, cand_v)
        cand_rx = torch.where(take_s, rsx, cand_rx)
        cand_ry = torch.where(take_s, rsy, cand_ry)
        cand_r = torch.where(take_s, rs, cand_r)
        used_damp_this = used_damp_this | take_s
        used_exact_n_this = used_exact_n_this & (~take_s)
        used_lm_this = used_lm_this & (~take_s)

        dot_rb_rlm = rx * rlmx + ry * rlmy
        sec_lm_ok = lm_step_fin & clm_fin & (dot_rb_rlm < 0.0)
        drlmx = rx - rlmx
        drlmy = ry - rlmy
        denom_sec_lm = (drlmx * drlmx + drlmy * drlmy).clamp(min=EPS_DENOM)
        alpha_sec_lm = ((rx * drlmx + ry * drlmy) / denom_sec_lm).clamp(0.0, 1.0)
        pslmx = bx + alpha_sec_lm * dpx_lm
        pslmy = by + alpha_sec_lm * dpy_lm
        vslm, rslmx, rslmy, rslm, cslm_fin, disc_slm, ghost_slm = _eval_cand(pslmx, pslmy, sec_lm_ok, base_contractive)
        discont_seen = discont_seen | disc_slm | ghost_slm
        iter_nonfinite_seen = iter_nonfinite_seen | (sec_lm_ok & (~cslm_fin))
        take_slm = sec_lm_ok & cslm_fin & (~ghost_slm) & (rslm < cand_r)
        cand_x = torch.where(take_slm, pslmx, cand_x)
        cand_y = torch.where(take_slm, pslmy, cand_y)
        cand_v = torch.where(take_slm[None], vslm, cand_v)
        cand_rx = torch.where(take_slm, rslmx, cand_rx)
        cand_ry = torch.where(take_slm, rslmy, cand_ry)
        cand_r = torch.where(take_slm, rslm, cand_r)
        used_damp_this = used_damp_this | take_slm
        used_lm_this = used_lm_this | take_slm
        used_exact_n_this = used_exact_n_this & (~take_slm)

        # Candidate D: Armijo step-halving along both LM and fixed-point directions.
        alpha_fp = BACK_RELAX_ALPHA
        alpha_lm = 1.0
        for _j in range(n_bt):
            alpha_fp *= 0.5
            alpha_lm *= 0.5
            phlx = bx + alpha_lm * dpx_lm
            phly = by + alpha_lm * dpy_lm
            vhl, rhlx, rhly, rhl, chl_fin, disc_hl, ghost_hl = _eval_cand(phlx, phly, lm_step_fin, base_contractive)
            discont_seen = discont_seen | disc_hl | ghost_hl
            iter_nonfinite_seen = iter_nonfinite_seen | (lm_step_fin & (~chl_fin))
            take_hl = lm_step_fin & chl_fin & (~ghost_hl) & (rhl < cand_r)
            cand_x = torch.where(take_hl, phlx, cand_x)
            cand_y = torch.where(take_hl, phly, cand_y)
            cand_v = torch.where(take_hl[None], vhl, cand_v)
            cand_rx = torch.where(take_hl, rhlx, cand_rx)
            cand_ry = torch.where(take_hl, rhly, cand_ry)
            cand_r = torch.where(take_hl, rhl, cand_r)
            used_damp_this = used_damp_this | take_hl
            used_lm_this = used_lm_this | take_hl
            used_exact_n_this = used_exact_n_this & (~take_hl)

            phx = bx + alpha_fp * rx
            phy = by + alpha_fp * ry
            vh, rhx, rhy, rh, ch_fin, disc_h, ghost_h = _eval_cand(phx, phy, need_work, base_contractive)
            discont_seen = discont_seen | disc_h | ghost_h
            iter_nonfinite_seen = iter_nonfinite_seen | (need_work & (~ch_fin))
            take_h = need_work & ch_fin & (~ghost_h) & (rh < cand_r)
            cand_x = torch.where(take_h, phx, cand_x)
            cand_y = torch.where(take_h, phy, cand_y)
            cand_v = torch.where(take_h[None], vh, cand_v)
            cand_rx = torch.where(take_h, rhx, cand_rx)
            cand_ry = torch.where(take_h, rhy, cand_ry)
            cand_r = torch.where(take_h, rh, cand_r)
            used_damp_this = used_damp_this | take_h
            used_exact_n_this = used_exact_n_this & (~take_h)
            used_lm_this = used_lm_this & (~take_h)

        stalled = need_work & (br > UNCONVERGED_RES_PX) & (cand_r >= br)
        damped_mask = damped_mask | used_damp_this | stalled
        exact_newton_used = exact_newton_used | used_exact_n_this
        lm_used = lm_used | used_lm_this

        bx = cand_x
        by = cand_y
        bv_safe = cand_v
        rx = cand_rx
        ry = cand_ry
        br = cand_r

    unconverged_mask = tainted | (br > UNCONVERGED_RES_PX)
    xo = torch.where(tainted, torch.full_like(bx, float("nan")), bx)
    yo = torch.where(tainted, torch.full_like(by, float("nan")), by)

    diag: Dict[str, Any] = {
        "card_form": CARD_FORM_ALL_PIXELS,
        "card_ms_est": CARD_MS_EST_ALL_PIXELS,
        "card_ms_basis": CARD_MS_BASIS_ALL_PIXELS,
        "diagnostics_computed": compute_diagnostics,
    }
    if compute_diagnostics:
        total = max(1, int(Xh.numel()))
        newton_used = exact_newton_used | lm_used
        damped_pct = 100.0 * float(damped_mask.float().sum().item()) / total
        unconverged_pct = 100.0 * float(unconverged_mask.float().sum().item()) / total
        exact_newton_pct = 100.0 * float(exact_newton_used.float().sum().item()) / total
        lm_pct = 100.0 * float(lm_used.float().sum().item()) / total
        newton_pct = 100.0 * float(newton_used.float().sum().item()) / total
        discont_pct = 100.0 * float(discont_seen.float().sum().item()) / total
        nonfinite_pct = 100.0 * float(tainted.float().sum().item()) / total
        iter_nonfinite_pct = 100.0 * float(iter_nonfinite_seen.float().sum().item()) / total

        fin_r = br[~tainted]
        if fin_r.numel() > 0:
            max_fp_res_px = float(fin_r.max().item())
            p99_fp_res_px = float(torch.quantile(fin_r.float(), 0.99).item())
        else:
            max_fp_res_px = float("inf")
            p99_fp_res_px = float("inf")

        diag.update(
            {
                "damped_pct": damped_pct,
                "unconverged_pct": unconverged_pct,
                "max_fp_res_px": max_fp_res_px,
                "p99_fp_res_px": p99_fp_res_px,
                "newton_pct": newton_pct,
                "exact_newton_pct": exact_newton_pct,
                "lm_pct": lm_pct,
                "discont_pct": discont_pct,
                "nonfinite_pct": nonfinite_pct,
                "iter_nonfinite_pct": iter_nonfinite_pct,
            }
        )
    if return_masks:
        diag["damped_mask"] = damped_mask
        diag["unconverged_mask"] = unconverged_mask
        diag["discont_mask"] = discont_seen
    return xo, yo, diag


def safe_back_half(
    m: torch.Tensor,
    t: float,
    grid: ops.Grid,
    n: int = 5,
    *,
    max_backtracks: int = 4,
    return_masks: bool = False,
    compute_diagnostics: bool = True,
) -> Tuple[torch.Tensor, torch.Tensor, Dict[str, Any]]:
    """Run `safe_back_lookback` at half-resolution pixel centers `(grid.X, grid.Y)`."""
    return safe_back_lookback(
        m,
        t,
        grid,
        n=n,
        max_backtracks=max_backtracks,
        return_masks=return_masks,
        xyh_x=grid.X,
        xyh_y=grid.Y,
        compute_diagnostics=compute_diagnostics,
    )


def safe_back_coords(
    m: torch.Tensor,
    t: float,
    grid: ops.Grid,
    n: int = 5,
    *,
    max_backtracks: int = 4,
    xyh_x: Optional[torch.Tensor] = None,
    xyh_y: Optional[torch.Tensor] = None,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Drop-in coordinate-only wrapper returning `(xo, yo)` with zero host syncs."""
    xo, yo, _ = safe_back_lookback(
        m,
        t,
        grid,
        n=n,
        max_backtracks=max_backtracks,
        return_masks=False,
        xyh_x=xyh_x,
        xyh_y=xyh_y,
        compute_diagnostics=False,
    )
    return xo, yo


def safe_paste_b_lookback(
    mb: torch.Tensor,
    t_b: float,
    fg4_P: torch.Tensor,
    grid: ops.Grid,
    n: int = 5,
    *,
    max_backtracks: int = 4,
    precomputed_xy: Optional[Tuple[torch.Tensor, torch.Tensor]] = None,
    compute_diagnostics: bool = True,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, Dict[str, Any]]:
    """Run (or reuse) `safe_back_lookback` for paste-B visibility queries.

    Fails CLOSED on any non-finite coordinate or velocity (`out_q=True`,
    `hid_q=False`), clamps integer indices into `[0, 2*W-1]` / `[0, 2*H-1]`
    before casting to `long`, and always emits `paste_b_nonfinite_pct` when
    `compute_diagnostics=True`.
    """
    _validate_velocity_field(mb, "mb")
    H, W = grid.H, grid.W
    if tuple(mb.shape[-2:]) != (H, W):
        raise ValueError(
            f"mb spatial shape {tuple(mb.shape[-2:])} does not match grid ({H}, {W})"
        )
    if tuple(fg4_P.shape) != (2 * H, 2 * W):
        raise ValueError(
            f"fg4_P shape {tuple(fg4_P.shape)} does not match full-res grid ({2 * H}, {2 * W})"
        )
    if precomputed_xy is not None:
        xo, yo = precomputed_xy
        if tuple(xo.shape) != (2 * H, 2 * W) or tuple(yo.shape) != (2 * H, 2 * W):
            raise ValueError(
                f"precomputed_xy shapes {tuple(xo.shape)}, {tuple(yo.shape)} "
                f"do not match full-res grid ({2 * H}, {2 * W})"
            )
        diag: Dict[str, Any] = {
            "card_form": CARD_FORM_ALL_PIXELS,
            "card_ms_est": CARD_MS_EST_ALL_PIXELS,
            "card_ms_basis": CARD_MS_BASIS_ALL_PIXELS,
            "diagnostics_computed": compute_diagnostics,
            "reused_precomputed_xy": True,
        }
    else:
        xo, yo, diag = safe_back_lookback(
            mb,
            t_b,
            grid,
            n=n,
            max_backtracks=max_backtracks,
            compute_diagnostics=compute_diagnostics,
        )
        diag["reused_precomputed_xy"] = False

    work_dtype = torch.float64 if (xo.dtype == torch.float64 or mb.dtype == torch.float64) else torch.float32
    dev = xo.device
    xo_w = xo.to(device=dev, dtype=work_dtype)
    yo_w = yo.to(device=dev, dtype=work_dtype)
    nonfin = (~torch.isfinite(xo_w)) | (~torch.isfinite(yo_w))
    xo_s = torch.where(nonfin, grid.Xh.to(device=dev, dtype=work_dtype), xo_w)
    yo_s = torch.where(nonfin, grid.Yh.to(device=dev, dtype=work_dtype), yo_w)
    v_q = ops.bil(mb.to(device=dev, dtype=work_dtype), xo_s, yo_s)
    xa = xo_s + v_q[0]
    ya = yo_s + v_q[1]
    v_nonfin = (~torch.isfinite(v_q[0])) | (~torch.isfinite(v_q[1]))
    a_nonfin = (~torch.isfinite(xa)) | (~torch.isfinite(ya))
    bad = nonfin | v_nonfin | a_nonfin
    xa_s = torch.where(bad, torch.zeros_like(xa), xa)
    ya_s = torch.where(bad, torch.zeros_like(ya), ya)
    ix_s = (2.0 * xa_s).clamp(min=0.0, max=float(max(0, 2 * W - 1))).long()
    iy_s = (2.0 * ya_s).clamp(min=0.0, max=float(max(0, 2 * H - 1))).long()
    # Fail CLOSED on bad coordinates/velocities: out_q=True, hid_q=False.
    # Enforce disjoint masks so border-touching occluders never report both.
    out_q = bad | ((xa_s < 1) | (xa_s > W - 1) | (ya_s < 1) | (ya_s > H - 1))
    hid_q = (~out_q) & (ops.rd4(fg4_P.long(), ix_s, iy_s) > 0)
    xo_out = torch.where(bad, torch.full_like(xo, float("nan")), xo)
    yo_out = torch.where(bad, torch.full_like(yo, float("nan")), yo)
    if compute_diagnostics:
        diag["paste_b_nonfinite_pct"] = 100.0 * float(bad.float().sum().item()) / max(1, int(bad.numel()))
    return xo_out, yo_out, out_q, hid_q, diag
