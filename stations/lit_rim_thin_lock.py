"""lit_rim_thin_lock.py: GPU-friendly pure-PyTorch implementations for Literature Items 4-7 & Entry #5.

Implements five self-contained, resolution-agnostic, clip-agnostic algorithmic switches:
  - Item 4 (`bend_field`, Station 4): Per-object colour-blind TGV^2 bending field on 8-px cells
    using fixed-iteration (K=24) Chambolle-Pock primal-dual updates with masked finite-difference
    adjoints and zero colour weights.
  - Item 5 (`thin_guard`, Station 3): Full-res Steger curvilinear ridge detector (sigma in {0.8, 1.4}
    covering 2-4 px lines) with exact analytical 2x2 Hessian eigen-decomposition, sub-pixel Taylor
    zero-crossing center test, unbiased width inversion, chi^2(3) Bonferroni grain floor gating,
    60-deg X-crossing suppression, and oriented 3x17 tangent-strip motion guess (guide & guard ONLY;
    never creates a separate owner layer).
  - Item 6 (`patch_lock`, Station 6): Midpoint-anchored (t=0.5) symmetric pair-locked patch
    visibility decided ONCE per film pair (A, B) with at most 1 transition across all shown moments
    s in (0, 1), zero A+B blending, exact 0.0-ULP .8 == .2 mirror symmetry, and untouched s=0 / s=1.
  - Item 7 (`rim_ramp`, Station 6): Analytic soft-rim half-width w = max(0.5*tau*|dv.n| + w_psf,
    w_opt_front) combining normal-projected relative motion blur, optional calibrated shutter tau
    candidate (compatible with fast_objects streak-length estimator), and front-object optical blur
    width, with direct non-doubling comparison against the L12 baseline rim width.
  - Entry #5 (`rounds`, Station 3): Fixed-round orchestration helper (`1`, `2`, `doubt_only`)
    preserving original measured evidence and enforcing 0.0-ULP preservation on confident cells.

Literature & Reconstruction Provenance:
  - TGV^2 objective & primal-dual formulation: canonical Bredies, Kunisch & Pock (SIAM J. Imaging
    Sci. 2010), Chambolle & Pock (JMIV 2011), and Ranftl et al. (ECCV 2014). Masked edge-valid
    boundary adjoints, per-owner masked harmonic PCG warm-start, and 3x3 median strain init are
    our clean GPU-friendly reconstruction.
  - Curvilinear ridge detection & unbiased width inversion: canonical Steger (IEEE TPAMI 1998)
    scale criterion (sigma >= w / sqrt(3)), Taylor center test, and exact tanh(s0*w/sigma^2) = w/s0
    bar-profile inversion; exact chi^2(3) grain noise bound and 60-deg crossing cutoff (1/3) are
    derived from isotropic Gaussian derivative covariances.
  - Midpoint-anchored symmetric pair lock: motivated by Herbst et al. (2009) / Baker et al. (2011)
    and extended with our strict non-blended 4-class lock and skew-symmetric midpoint velocity for
    exact 0.0-ULP mirror symmetry.
  - Motion-blur alpha ramp: canonical Dai & Wu (2008) / Lin et al. (2011) ramp physics, extended
    with front optical blur width (Entry #32 #4) and online streak shutter calibration matching
    VP-V fast_objects (`FastObjectTrajectory.cpp:779-851`).

Zero clip names, zero place IDs, zero hardcoded resolutions, and zero global CUDA state belong here.
"""
from __future__ import annotations

import copy
import dataclasses
import inspect
import math
import time
from dataclasses import dataclass, field
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple, Union

import torch
import torch.nn.functional as Fn

try:
    from ops import OwnerData as _OpsOwnerData
except ImportError:  # pragma: no cover
    _OpsOwnerData = None  # type: ignore[assignment]

# ==============================================================================
# Card Metadata & Switch Registry Specs (Entry #23 compliant)
# ==============================================================================
VALID_CARD_FORMS: Tuple[str, ...] = (
    "cells",
    "half size",
    "outline tiles",
    "needs all pixels",
    "not possible",
)


@dataclass(frozen=True)
class SwitchCardSpec:
    """Graphics-card form and honest 4K cost estimate for a literature switch."""

    name: str
    station: int
    card_form: str
    card_ms_est: float
    card_ms_basis: str
    default: Any
    off_value: Any
    reason: str


RULE_SPECS: Dict[str, SwitchCardSpec] = {
    "bend_field": SwitchCardSpec(
        name="bend_field",
        station=4,
        card_form="cells",
        card_ms_est=1.15,
        card_ms_basis=(
            "8-px cell grid (1/64 full-res pixels, ~130k cells at 4K) on RTX 3050 Ti (192 GB/s): "
            "per-owner masked harmonic PCG warm-start on tau==0 holes (early-exits at ||r||_2 <= "
            "1e-5*||b||_2, bounded by 2*(H+W); ~0.0 ms with no holes, ~0.30 ms typical on wipeout "
            "holes) + 3x3 masked median strain init + K=24 fixed Chambolle-Pock primal-dual passes "
            "over 16 channels (2-ch u + 4-ch E + 4-ch p + 6-ch q; ~4.2 MB FP16 / ~8.4 MB FP32 "
            "working set, ~155 MB FP16 traffic -> ~0.85 ms; ~1.15 ms typical per film frame, "
            "~0.46 ms/sh amortized at 24->60 Hz). Colour-blind; tau=0 on fold/unknown cells."
        ),
        default=False,
        off_value=False,
        reason=(
            "Item 4: Per-object colour-blind TGV^2 bending field on 8-px cells (K=24 primal-dual "
            "steps) reproducing smooth affine bending without TV staircasing while preserving sharp "
            "fold discontinuities via L1 gradient-strain coupling."
        ),
    ),
    "thin_guard": SwitchCardSpec(
        name="thin_guard",
        station=3,
        card_form="needs all pixels",
        card_ms_est=1.35,
        card_ms_basis=(
            "Full-res luma scan (~8.3 MP at 4K) on RTX 3050 Ti (192 GB/s): 2-scale separable "
            "Gaussian derivatives (sigma in {0.8, 1.4}, radii 3 & 5) + analytical 2x2 Hessian eigen "
            "+ Taylor center test + X-crossing guard (~240 MB fused tiled traffic -> ~1.35 ms per "
            "film frame; ~0.54 ms/sh amortized at 24->60 Hz). Optional active_mask gating to sparse "
            "high-gradient outline tiles drops cost to ~0.45 ms/frame when pre-screened."
        ),
        default=False,
        off_value=False,
        reason=(
            "Item 5: Full-res Steger ridge detector for 2-4 px thin lines (whips, ropes, bars) with "
            "grain noise floor gating, X-crossing suppression, and oriented 3x17 tangent-strip motion "
            "guess; strictly guide & guard, never a layer of its own."
        ),
    ),
    "patch_lock": SwitchCardSpec(
        name="patch_lock",
        station=6,
        card_form="cells",
        card_ms_est=0.80,
        card_ms_basis=(
            "8-px cell grid (~130k cells at 4K) on RTX 3050 Ti (192 GB/s): once per film pair, "
            "2x fg forward bilinear splat + 1-ring halo dilation + masked 3-step 2x2 Newton pullback "
            "and 2x bg 3-step Newton midpoint inversion + symmetric 4-class lock (~0.40 ms/pair); "
            "per intermediate shown moment s in (0, 1), 1x fg forward splat + masked 3-step Newton "
            "pullback + 1x bg 3-step Newton pullback + single-frame lookup (~0.20 ms/shown moment; "
            "s=0/1 passthrough <0.01 ms). Combined ~0.80 ms/pair (~0.36 ms/sh amortized at 24->60 Hz)."
        ),
        default=False,
        off_value=False,
        reason=(
            "Item 6: Midpoint-anchored (t=0.5) symmetric pair-locked patch visibility decided once per "
            "film pair (A, B), enforcing <=1 transition at s=0.5, zero A+B blending, exact 0.0-ULP "
            ".8 == .2 mirror symmetry, and untouched s=0 / s=1."
        ),
    ),
    "rim_ramp": SwitchCardSpec(
        name="rim_ramp",
        station=6,
        card_form="outline tiles",
        card_ms_est=0.22,
        card_ms_basis=(
            "Sparse active outline tiles (~5-10% of full-res 4K pixels) once per film frame on "
            "RTX 3050 Ti (192 GB/s): 2-pass bounded separable Euclidean signed distance + normal-"
            "projected motion-blur & front optical-blur half-width + analytic alpha ramp (~0.22 ms "
            "per film frame; ~0.09 ms/sh amortized at 24->60 Hz). Replaces L12 box width without doubling."
        ),
        default=False,
        off_value=False,
        reason=(
            "Item 7: Analytic soft-rim half-width w = max(0.5*tau*|dv.n| + w_psf, w_opt_front) "
            "combining relative motion blur along outline normal with optional front optical blur and "
            "calibrated shutter tau, compared directly against L12 without doubling."
        ),
    ),
    "rounds": SwitchCardSpec(
        name="rounds",
        station=3,
        card_form="cells",
        card_ms_est=0.55,
        card_ms_basis=(
            "8-px cell grid sparse second pass in 'doubt_only' mode (~15-25% unsure/contradicting/"
            "outline cells -> ~0.55 ms per film frame on RTX 3050 Ti); '1' adds 0.0 ms; '2' runs full "
            "Stations 3-4 second pass (~1.0x base St.3-4 cost). Always capped at 2 rounds."
        ),
        default="1",
        off_value="1",
        reason=(
            "Entry #5: Two-round map+repair orchestration ('1', '2', 'doubt_only') always anchored on "
            "original measured vectors as evidence, leaving non-doubt cells 0.0-ULP identical to round 1."
        ),
    ),
}

# Validate card metadata eagerly at import time (fail loud, never silent).
for _rname, _rspec in RULE_SPECS.items():
    assert _rspec.card_form in VALID_CARD_FORMS, f"Invalid card_form for {_rname}: {_rspec.card_form!r}"
    assert math.isfinite(_rspec.card_ms_est) and _rspec.card_ms_est >= 0.0
    assert _rspec.card_ms_basis.strip()


# ==============================================================================
# Item 4: `bend_field` — Per-Object Colour-Blind TGV^2 Bending Field (8-px cells)
# ==============================================================================
# Exact spectral norm bound for discrete 2D TGV^2 operator K(u, E) = (grad(u) - E, sym_grad(E)):
#   ||K||^2 <= (17 + sqrt(33)) / 2 = 11.37228 < 12.
# Choosing equal primal/dual step sizes tau_p = sigma_d = 1 / sqrt(12) guarantees
# tau_p * sigma_d * ||K||^2 = ||K||^2 / 12 < 1 (unconditional Chambolle-Pock convergence).
TGV2_DEFAULT_ITERS: int = 24
TGV2_STEP_SIZE: float = 1.0 / math.sqrt(12.0)
# Canonical Bredies (2010) / Ranftl (2014) dimensionless scale ratio alpha0 / alpha1 = 2.0
# (discontinuities narrower than ~2 cells cut via L1; bends >= 3 cells ride smoothly in affine E).
TGV2_DEFAULT_ALPHA1: float = 0.5
TGV2_ALPHA0_TO_ALPHA1_RATIO: float = 2.0
TGV2_DEFAULT_ALPHA0: float = TGV2_DEFAULT_ALPHA1 * TGV2_ALPHA0_TO_ALPHA1_RATIO
_SQRT2: float = math.sqrt(2.0)
_INV_SQRT2: float = 1.0 / math.sqrt(2.0)
_EPS_NUM: float = 1e-12


@dataclass
class BendFieldResult:
    """Output of colour-blind TGV^2 per-object bending field solve."""

    u: torch.Tensor                  # (2, H, W) solved smooth bending velocity
    strain: torch.Tensor             # (2, 2, H, W) affine velocity-gradient tensor E[comp, axis, y, x]
    active_owner_mask: torch.Tensor  # (H, W) bool cells inside any owner
    tau_effective: torch.Tensor      # (H, W) float32 effective data weight (0 on fold/unknown/outside)
    n_iters: int
    alpha1: float
    alpha0: float
    card_form: str = RULE_SPECS["bend_field"].card_form
    card_ms_est: float = RULE_SPECS["bend_field"].card_ms_est
    card_ms_basis: str = RULE_SPECS["bend_field"].card_ms_basis
    diagnostics: Dict[str, Any] = field(default_factory=dict)


def _tgv_masked_grad(
    u: torch.Tensor,
    ex_valid: torch.Tensor,
    ey_valid: torch.Tensor,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Masked forward difference grad_Omega(u): (C, H, W) -> (gx, gy) each (C, H, W)."""
    gx = torch.zeros_like(u)
    gy = torch.zeros_like(u)
    gx[..., :, :-1] = (u[..., :, 1:] - u[..., :, :-1]) * ex_valid[:, :-1]
    gy[..., :-1, :] = (u[..., 1:, :] - u[..., :-1, :]) * ey_valid[:-1, :]
    return gx, gy


def _tgv_masked_grad_adj(
    px: torch.Tensor,
    py: torch.Tensor,
    ex_valid: torch.Tensor,
    ey_valid: torch.Tensor,
) -> torch.Tensor:
    """Exact discrete adjoint (grad_Omega)^*(p) satisfying <grad_Omega(u), p> == <u, grad^*(p)>."""
    px_m = px * ex_valid
    py_m = py * ey_valid
    out = -(px_m + py_m)
    out[..., :, 1:] = out[..., :, 1:] + px_m[..., :, :-1]
    out[..., 1:, :] = out[..., 1:, :] + py_m[..., :-1, :]
    return out


def _tgv_masked_sym_grad(
    wx: torch.Tensor,
    wy: torch.Tensor,
    ex2: torch.Tensor,
    ey2: torch.Tensor,
    exy_y: torch.Tensor,
    exy_x: torch.Tensor,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Masked Frobenius-scaled symmetrized gradient (eps_xx, eps_yy, sqrt(2)*eps_xy)."""
    eps_xx = torch.zeros_like(wx)
    eps_yy = torch.zeros_like(wy)
    dwx_dy = torch.zeros_like(wx)
    dwy_dx = torch.zeros_like(wy)
    eps_xx[..., :, :-1] = (wx[..., :, 1:] - wx[..., :, :-1]) * ex2[:, :-1]
    eps_yy[..., :-1, :] = (wy[..., 1:, :] - wy[..., :-1, :]) * ey2[:-1, :]
    dwx_dy[..., :-1, :] = (wx[..., 1:, :] - wx[..., :-1, :]) * exy_y[:-1, :]
    dwy_dx[..., :, :-1] = (wy[..., :, 1:] - wy[..., :, :-1]) * exy_x[:, :-1]
    # Frobenius scaling: sqrt(2) * 0.5 * (dwx_dy + dwy_dx) = (1 / sqrt(2)) * (dwx_dy + dwy_dx)
    eps_xy_s = _INV_SQRT2 * (dwx_dy + dwy_dx)
    return eps_xx, eps_yy, eps_xy_s


def _tgv_masked_sym_grad_adj(
    qxx: torch.Tensor,
    qyy: torch.Tensor,
    qxy_s: torch.Tensor,
    ex2: torch.Tensor,
    ey2: torch.Tensor,
    exy_y: torch.Tensor,
    exy_x: torch.Tensor,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Exact discrete adjoint (eps_Omega)^*(q) satisfying <eps_Omega(w), q> == <w, eps^*(q)>."""
    qxx_m = qxx * ex2
    qyy_m = qyy * ey2
    qxy_y = (_INV_SQRT2 * qxy_s) * exy_y
    qxy_x = (_INV_SQRT2 * qxy_s) * exy_x

    adj_x = -(qxx_m + qxy_y)
    adj_x[..., :, 1:] = adj_x[..., :, 1:] + qxx_m[..., :, :-1]
    adj_x[..., 1:, :] = adj_x[..., 1:, :] + qxy_y[..., :-1, :]

    adj_y = -(qyy_m + qxy_x)
    adj_y[..., 1:, :] = adj_y[..., 1:, :] + qyy_m[..., :-1, :]
    adj_y[..., :, 1:] = adj_y[..., :, 1:] + qxy_x[..., :, :-1]
    return adj_x, adj_y


def _masked_median_3x3(
    val: torch.Tensor,
    valid: torch.Tensor,
    owner_id: torch.Tensor,
) -> torch.Tensor:
    """Component-wise 3x3 median strictly over valid same-owner samples (zero cross-owner bleed)."""
    C, H, W = val.shape
    val_p = Fn.pad(val[None], (1, 1, 1, 1), mode="replicate")[0]
    mask_p = Fn.pad(valid[None, None].float(), (1, 1, 1, 1), mode="constant", value=0.0)[0, 0] > 0.5
    owner_p = Fn.pad(owner_id[None, None], (1, 1, 1, 1), mode="constant", value=0)[0, 0]
    patches = val_p.unfold(1, 3, 1).unfold(2, 3, 1).reshape(C, H, W, 9)
    m_patches = mask_p.unfold(0, 3, 1).unfold(1, 3, 1).reshape(H, W, 9)
    o_patches = owner_p.unfold(0, 3, 1).unfold(1, 3, 1).reshape(H, W, 9)
    center_owner = owner_id[:, :, None]
    same_owner_valid = m_patches & (center_owner > 0) & (o_patches == center_owner)
    same_owner_exp = same_owner_valid.unsqueeze(0).expand(C, H, W, 9)
    # Replace invalid or cross-owner slots with NaN and take nanmedian; fallback to 0 where empty.
    masked_vals = torch.where(same_owner_exp, patches, torch.full_like(patches, float("nan")))
    med = torch.nanmedian(masked_vals, dim=-1).values
    return torch.nan_to_num(med, nan=0.0)


def _masked_owner_inpaint(
    u_raw: torch.Tensor,
    owner_id: torch.Tensor,
    tau_pos: torch.Tensor,
    ex_valid: Optional[torch.Tensor] = None,
    ey_valid: Optional[torch.Tensor] = None,
    n_sweeps: Optional[int] = None,
) -> torch.Tensor:
    """Solve masked per-owner harmonic warm-start (L_Omega u = 0) on tau==0 cells.

    Uses matrix-free Jacobi-preconditioned Conjugate Gradient (PCG) with per-(channel, owner)
    inner products so:
      1) Large wipeout holes (e.g., 24x24 cells, interior or boundary-touching) converge cleanly
         for constant and affine bending fields (since discrete harmonic functions reproduce
         affine fields exactly on Dirichlet collars);
      2) Masked edges `(ex_valid, ey_valid)` strictly decouple distinct owners AND `fold_mask`
         creases with 0.0-ULP zero cross-owner or cross-fold leakage.
    """
    H, W = int(owner_id.shape[0]), int(owner_id.shape[1])
    dev = owner_id.device
    u_known = torch.where(tau_pos[None], u_raw, torch.zeros_like(u_raw))
    hole = (owner_id > 0) & (~tau_pos)
    if not bool(hole.any().item()):
        return u_known

    if ex_valid is None:
        ex_m = torch.zeros((H, W), dtype=torch.bool, device=dev)
        if W > 1:
            ex_m[:, :-1] = (owner_id[:, :-1] > 0) & (owner_id[:, :-1] == owner_id[:, 1:])
    else:
        ex_m = ex_valid
    if ey_valid is None:
        ey_m = torch.zeros((H, W), dtype=torch.bool, device=dev)
        if H > 1:
            ey_m[:-1, :] = (owner_id[:-1, :] > 0) & (owner_id[:-1, :] == owner_id[1:, :])
    else:
        ey_m = ey_valid

    ex_f = ex_m.float()
    ey_f = ey_m.float()
    deg = torch.zeros((H, W), dtype=torch.float32, device=dev)
    if W > 1:
        deg[:, :-1] = deg[:, :-1] + ex_f[:, :-1]
        deg[:, 1:] = deg[:, 1:] + ex_f[:, :-1]
    if H > 1:
        deg[:-1, :] = deg[:-1, :] + ey_f[:-1, :]
        deg[1:, :] = deg[1:, :] + ey_f[:-1, :]

    active_h = hole & (deg > 0.0)
    if not bool(active_h.any().item()):
        return u_known

    # Assemble Dirichlet boundary RHS b(i) = sum_{j~i, j in tau_pos} u_known(j) strictly inside active_h.
    b = torch.zeros_like(u_known)
    if W > 1:
        ex_w = ex_f[:, :-1][None]
        b[:, :, :-1] = b[:, :, :-1] + ex_w * u_known[:, :, 1:]
        b[:, :, 1:] = b[:, :, 1:] + ex_w * u_known[:, :, :-1]
    if H > 1:
        ey_w = ey_f[:-1, :][None]
        b[:, :-1, :] = b[:, :-1, :] + ey_w * u_known[:, 1:, :]
        b[:, 1:, :] = b[:, 1:, :] + ey_w * u_known[:, :-1, :]
    b = torch.where(active_h[None], b, torch.zeros_like(b))

    hy, hx = torch.nonzero(active_h, as_tuple=True)
    uniq_owners, inv_idx = torch.unique(owner_id[hy, hx], sorted=True, return_inverse=True)
    n_own = int(uniq_owners.numel())
    inv_exp = inv_idx.unsqueeze(0).expand(2, -1)

    def _owner_dot(f1: torch.Tensor, f2: torch.Tensor) -> torch.Tensor:
        prod = (f1[:, hy, hx] * f2[:, hy, hx]).to(dtype=torch.float64)
        out_d = torch.zeros((2, n_own), dtype=torch.float64, device=dev)
        out_d.scatter_add_(1, inv_exp, prod)
        return out_d

    def _expand_own(vals: torch.Tensor) -> torch.Tensor:
        out_m = torch.zeros((2, H, W), dtype=torch.float32, device=dev)
        out_m[:, hy, hx] = vals[:, inv_idx].to(dtype=torch.float32)
        return out_m

    def _apply_lap(x_field: torch.Tensor) -> torch.Tensor:
        out_l = deg[None] * x_field
        if W > 1:
            ex_w = ex_f[:, :-1][None]
            out_l[:, :, :-1] = out_l[:, :, :-1] - ex_w * x_field[:, :, 1:]
            out_l[:, :, 1:] = out_l[:, :, 1:] - ex_w * x_field[:, :, :-1]
        if H > 1:
            ey_w = ey_f[:-1, :][None]
            out_l[:, :-1, :] = out_l[:, :-1, :] - ey_w * x_field[:, 1:, :]
            out_l[:, 1:, :] = out_l[:, 1:, :] - ey_w * x_field[:, :-1, :]
        return torch.where(active_h[None], out_l, torch.zeros_like(out_l))

    # Bound PCG iterations strictly by the 2D grid Manhattan diameter 2*(H + W)
    # (PCG stops early as soon as ||r||_2 <= 1e-5 * ||b||_2).
    max_iters = int(n_sweeps) if n_sweeps is not None else 2 * (H + W)
    inv_deg = torch.where(active_h, 1.0 / deg.clamp(min=1.0), torch.zeros_like(deg))

    x_h = torch.zeros_like(b)
    r = b.clone()
    z = inv_deg[None] * r
    p = z.clone()
    rz = _owner_dot(r, z)
    b_norm_sq = _owner_dot(b, b)
    # Relative float32 residual tolerance (||r||_2 <= 1e-5 * ||b||_2)
    tol_sq = (1e-10 * b_norm_sq).clamp(min=1e-20)

    if bool((rz > 1e-24).any().item()):
        for _ in range(max_iters):
            Ap = _apply_lap(p)
            pAp = _owner_dot(p, Ap)
            valid_step = (pAp > 1e-24) & (rz > 1e-24)
            alpha = torch.where(valid_step, rz / pAp.clamp(min=1e-24), torch.zeros_like(rz))
            alpha_m = _expand_own(alpha)
            x_h = x_h + alpha_m * p
            r = r - alpha_m * Ap
            r_norm_sq = _owner_dot(r, r)
            if bool((r_norm_sq <= tol_sq).all().item()):
                break
            z = inv_deg[None] * r
            rz_new = _owner_dot(r, z)
            beta = torch.where(valid_step, rz_new / rz.clamp(min=1e-24), torch.zeros_like(rz))
            p = z + _expand_own(beta) * p
            rz = rz_new

    return torch.where(tau_pos[None], u_raw, x_h)


def solve_bend_field_tgv2(
    u_raw: torch.Tensor,
    owner_mask: torch.Tensor,
    tau: Optional[torch.Tensor] = None,
    *,
    fold_mask: Optional[torch.Tensor] = None,
    unknown_mask: Optional[torch.Tensor] = None,
    alpha1: float = TGV2_DEFAULT_ALPHA1,
    alpha0: Optional[float] = None,
    n_iters: int = TGV2_DEFAULT_ITERS,
    enable_strain: bool = True,
) -> BendFieldResult:
    """Item 4 (`bend_field`): Colour-blind per-object TGV^2 bending field on 8-px cells.

    Minimizes strictly inside each owner (zero cross-owner stencil edges, zero colour weights):
        0.5 * sum(tau * ||u - u_raw||_2^2)
      + alpha1 * sum(||grad_Omega(u) - E||_F)
      + alpha0 * sum(||sym_grad_Omega(E)||_F)

    Args:
        u_raw: (2, H, W) float32 measured cell motion.
        owner_mask: (H, W) bool mask (single owner) OR int tensor (0 = outside, >0 = owner IDs).
        tau: Optional (H, W) float32 >= 0 fidelity weight. Defaults to 1.0 inside owners, 0 outside.
        fold_mask: Optional (H, W) bool fold cells forced to tau = 0.
        unknown_mask: Optional (H, W) bool unknown/blur-wipeout cells forced to tau = 0.
        alpha1: First-order L1 weight (default 0.5).
        alpha0: Second-order L1 weight (default 2.0 * alpha1 per Bredies 2010).
        n_iters: Bounded fixed Chambolle-Pock iterations (default 24).
        enable_strain: True for full TGV^2; False locks E == 0 (first-order TV ablation/control).

    Returns:
        BendFieldResult with solved velocity `u` (2, H, W), affine strain `strain` (2, 2, H, W),
        effective tau map, and honest diagnostics.
    """
    if u_raw.ndim != 3 or u_raw.shape[0] != 2:
        raise ValueError(f"u_raw must have shape (2, H, W), got {tuple(u_raw.shape)}")
    H, W = int(u_raw.shape[1]), int(u_raw.shape[2])
    if owner_mask.shape != (H, W):
        raise ValueError(f"owner_mask shape {tuple(owner_mask.shape)} != {(H, W)}")
    if n_iters < 0:
        raise ValueError(f"n_iters must be >= 0, got {n_iters}")
    if not math.isfinite(alpha1) or alpha1 <= 0.0:
        raise ValueError(f"alpha1 must be finite > 0, got {alpha1}")

    alpha0_eff = float(alpha1 * TGV2_ALPHA0_TO_ALPHA1_RATIO) if alpha0 is None else float(alpha0)
    if not math.isfinite(alpha0_eff) or alpha0_eff <= 0.0:
        raise ValueError(f"alpha0 must be finite > 0, got {alpha0_eff}")

    dev = u_raw.device
    u_in = u_raw.to(dtype=torch.float32)
    finite_in = torch.isfinite(u_in[0]) & torch.isfinite(u_in[1])
    u_clean = torch.where(finite_in[None], u_in, torch.zeros_like(u_in))

    owner_id = owner_mask.to(device=dev).long()
    active_owner = owner_id > 0
    n_nonfinite_u_raw = int((active_owner & (~finite_in)).sum().item())

    n_nonfinite_tau = 0
    if tau is None:
        tau_eff = active_owner.float()
    else:
        if tau.shape != (H, W):
            raise ValueError(f"tau shape {tuple(tau.shape)} != {(H, W)}")
        tau_f = tau.to(device=dev, dtype=torch.float32)
        finite_tau = torch.isfinite(tau_f)
        n_nonfinite_tau = int((active_owner & (~finite_tau)).sum().item())
        tau_eff = torch.where(finite_tau, tau_f, torch.zeros_like(tau_f)).clamp(min=0.0)
        tau_eff = torch.where(active_owner, tau_eff, torch.zeros_like(tau_eff))

    tau_eff = torch.where(finite_in, tau_eff, torch.zeros_like(tau_eff))
    n_fold_zeroed = 0
    fm = torch.zeros((H, W), dtype=torch.bool, device=dev)
    if fold_mask is not None:
        if fold_mask.shape != (H, W):
            raise ValueError(f"fold_mask shape {tuple(fold_mask.shape)} != {(H, W)}")
        fm = fold_mask.to(device=dev).bool()
        n_fold_zeroed = int((fm & (tau_eff > 0)).sum().item())
        tau_eff = torch.where(fm, torch.zeros_like(tau_eff), tau_eff)
    n_unk_zeroed = 0
    if unknown_mask is not None:
        if unknown_mask.shape != (H, W):
            raise ValueError(f"unknown_mask shape {tuple(unknown_mask.shape)} != {(H, W)}")
        um = unknown_mask.to(device=dev).bool()
        n_unk_zeroed = int((um & (tau_eff > 0)).sum().item())
        tau_eff = torch.where(um, torch.zeros_like(tau_eff), tau_eff)

    # Strictly same-owner interior finite-difference edge masks, cut across fold_mask creases
    # so neither 1st-order grad(u) nor 2nd-order sym_grad(E) smears across a fold discontinuity.
    ex_valid = torch.zeros((H, W), dtype=torch.bool, device=dev)
    ey_valid = torch.zeros((H, W), dtype=torch.bool, device=dev)
    if W > 1:
        ex_valid[:, :-1] = (
            (owner_id[:, :-1] > 0)
            & (owner_id[:, :-1] == owner_id[:, 1:])
            & (~fm[:, :-1])
            & (~fm[:, 1:])
        )
    if H > 1:
        ey_valid[:-1, :] = (
            (owner_id[:-1, :] > 0)
            & (owner_id[:-1, :] == owner_id[1:, :])
            & (~fm[:-1, :])
            & (~fm[1:, :])
        )

    # Second-order valid edge masks for symmetrized gradient of E (zero boundary/fold distortion).
    ex2 = torch.zeros((H, W), dtype=torch.bool, device=dev)
    ey2 = torch.zeros((H, W), dtype=torch.bool, device=dev)
    exy_y = torch.zeros((H, W), dtype=torch.bool, device=dev)
    exy_x = torch.zeros((H, W), dtype=torch.bool, device=dev)
    if W > 2:
        ex2[:, :-1] = ex_valid[:, :-1] & ex_valid[:, 1:]
    if H > 2:
        ey2[:-1, :] = ey_valid[:-1, :] & ey_valid[1:, :]
    if H > 1 and W > 1:
        exy_y[:-1, :] = ex_valid[:-1, :] & ex_valid[1:, :] & ey_valid[:-1, :]
        exy_x[:, :-1] = ey_valid[:, :-1] & ey_valid[:, 1:] & ex_valid[:, :-1]

    ex_f = ex_valid.float()
    ey_f = ey_valid.float()
    ex2_f = ex2.float()
    ey2_f = ey2.float()
    exy_y_f = exy_y.float()
    exy_x_f = exy_x.float()

    # Warm-start tau==0 interior cells via per-owner masked harmonic PCG; keep outside untouched.
    tau_pos = tau_eff > 0.0
    u_init = _masked_owner_inpaint(u_clean, owner_id, tau_pos, ex_valid=ex_valid, ey_valid=ey_valid)
    u = torch.where(active_owner[None], u_init, u_clean)
    u_bar = u.clone()

    if enable_strain:
        gx0, gy0 = _tgv_masked_grad(u, ex_f, ey_f)
        wx = _masked_median_3x3(gx0, ex_valid, owner_id) * ex_f
        wy = _masked_median_3x3(gy0, ey_valid, owner_id) * ey_f
    else:
        wx = torch.zeros_like(u)
        wy = torch.zeros_like(u)
    wx_bar = wx.clone()
    wy_bar = wy.clone()

    # Dual variables: p = (px, py) for (grad u - E), q = (qxx, qyy, qxy_s) for sym_grad(E).
    px = torch.zeros_like(u)
    py = torch.zeros_like(u)
    qxx = torch.zeros_like(u)
    qyy = torch.zeros_like(u)
    qxy_s = torch.zeros_like(u)

    step_p = TGV2_STEP_SIZE
    step_d = TGV2_STEP_SIZE
    # Exact overflow-proof convex-combination prox weights for 0.5 * tau * ||u - u_raw||_2^2:
    #   w_prev = 1 / (1 + step_p * tau), w_data = (step_p * tau) / (1 + step_p * tau) in [0, 1].
    # Clamping step_p * tau at 1e18 avoids float32 overflow on huge finite tau while keeping exact hard lock.
    s_tau = (step_p * tau_eff).clamp(min=0.0, max=1e18)
    w_prev = 1.0 / (1.0 + s_tau)
    w_data = s_tau * w_prev

    for _ in range(n_iters):
        # 1. Dual ascent on p (isotropic L1 on ||grad(u) - E||_F across both components)
        gx, gy = _tgv_masked_grad(u_bar, ex_f, ey_f)
        px = (px + step_d * (gx - wx_bar)) * ex_f
        py = (py + step_d * (gy - wy_bar)) * ey_f
        p_norm = torch.sqrt((px * px + py * py).sum(dim=0, keepdim=True) + _EPS_NUM)
        p_scale = torch.clamp(p_norm / alpha1, min=1.0)
        px = px / p_scale
        py = py / p_scale

        # 2. Dual ascent on q (isotropic Frobenius L1 on ||sym_grad(E)||_F)
        if enable_strain:
            eps_xx, eps_yy, eps_xy_s = _tgv_masked_sym_grad(
                wx_bar, wy_bar, ex2_f, ey2_f, exy_y_f, exy_x_f
            )
            qxx = (qxx + step_d * eps_xx) * ex2_f
            qyy = (qyy + step_d * eps_yy) * ey2_f
            qxy_s = (qxy_s + step_d * eps_xy_s) * ((exy_y | exy_x).float())
            q_norm = torch.sqrt(
                (qxx * qxx + qyy * qyy + qxy_s * qxy_s).sum(dim=0, keepdim=True) + _EPS_NUM
            )
            q_scale = torch.clamp(q_norm / alpha0_eff, min=1.0)
            qxx = qxx / q_scale
            qyy = qyy / q_scale
            qxy_s = qxy_s / q_scale

        # 3. Primal descent on u (exact overflow-proof quadratic prox for 0.5 * tau * ||u - u_raw||_2^2)
        u_prev = u
        adj_p = _tgv_masked_grad_adj(px, py, ex_f, ey_f)
        u_next = w_prev[None] * (u - step_p * adj_p) + w_data[None] * u_clean
        u = torch.where(active_owner[None], u_next, u_clean)
        u_bar = 2.0 * u - u_prev

        # 4. Primal descent on affine strain E = (wx, wy)
        if enable_strain:
            wx_prev, wy_prev = wx, wy
            adj_qx, adj_qy = _tgv_masked_sym_grad_adj(
                qxx, qyy, qxy_s, ex2_f, ey2_f, exy_y_f, exy_x_f
            )
            wx = (wx + step_p * (px - adj_qx)) * ex_f
            wy = (wy + step_p * (py - adj_qy)) * ey_f
            wx_bar = 2.0 * wx - wx_prev
            wy_bar = 2.0 * wy - wy_prev

    strain = torch.stack([wx, wy], dim=1)  # (2, 2, H, W)
    n_active = int(active_owner.sum().item())
    n_zero_tau = int((active_owner & (~tau_pos)).sum().item())
    return BendFieldResult(
        u=u,
        strain=strain,
        active_owner_mask=active_owner,
        tau_effective=tau_eff,
        n_iters=int(n_iters),
        alpha1=float(alpha1),
        alpha0=float(alpha0_eff),
        diagnostics={
            "colour_blind": True,
            "enable_strain": bool(enable_strain),
            "n_active_cells": n_active,
            "n_zero_tau_cells": n_zero_tau,
            "n_fold_zeroed": n_fold_zeroed,
            "n_unknown_zeroed": n_unk_zeroed,
            "n_nonfinite_tau": n_nonfinite_tau,
            "n_nonfinite_u_raw": n_nonfinite_u_raw,
            "step_size": step_p,
        },
    )


# ==============================================================================
# Item 5: `thin_guard` — Full-Res Steger Ridge Detector (2-4 px lines, guard only)
# ==============================================================================
# Steger (1998) scale criterion sigma >= w / sqrt(3) for line width 2w in [2, 4] px:
#   sigma = 0.8 -> 2w <= 2.77 px; sigma = 1.4 -> 2w <= 4.85 px.
STEGER_DEFAULT_SIGMAS: Tuple[float, ...] = (0.8, 1.4)
# Exact 60-degree X-crossing eigenvalue ratio: (1 - cos 60 deg) / (1 + cos 60 deg) = 1/3.
STEGER_X_CROSSING_RATIO: float = 1.0 / 3.0
STEGER_WIDTH_STEPS: int = 8  # Half-pixel steps up to 4.0 px radius (covers up to 8 px wide lines).
STEGER_WIDTH_STEP_PX: float = 0.5
# Per-frame family-wise false-alarm budget (1%) under Bonferroni union bound over H * W pixels.
STEGER_FWER_ALPHA: float = 0.01


def _chi2_3_survival(z: float) -> float:
    """Exact closed-form survival function P(chi^2_3 > z^2) for z >= 0."""
    return math.erfc(z / math.sqrt(2.0)) + math.sqrt(2.0 / math.pi) * z * math.exp(-0.5 * z * z)


def _solve_chi2_3_bonferroni_z(n_px: int, alpha: float = STEGER_FWER_ALPHA) -> float:
    """Solve P(chi^2_3 > z^2) = alpha / n_px via bisection (exact to < 1e-12; returns upper bracket)."""
    target = float(alpha) / float(max(int(n_px), 1))
    lo = 0.0
    hi = max(8.0, math.sqrt(2.0 * math.log(max(float(n_px) / float(alpha), 1.0)) + 2.0) + 4.0)
    while _chi2_3_survival(hi) > target:
        hi *= 2.0
    for _ in range(60):
        mid = 0.5 * (lo + hi)
        if _chi2_3_survival(mid) > target:
            lo = mid
        else:
            hi = mid
    return hi


@dataclass
class ThinGuardResult:
    """Output of full-res Steger thin-line guide & guard (NEVER creates a separate layer)."""

    thin_guard_mask: torch.Tensor    # (H4, W4) bool accepted 2-4 px ridge centerlines (X-crossings excluded)
    x_crossing_mask: torch.Tensor    # (H4, W4) bool explicitly marked & suppressed X-crossing junctions
    tangent: torch.Tensor            # (2, H4, W4) float32 unit tangent vector (tx, ty) along ridge
    normal: torch.Tensor             # (2, H4, W4) float32 unit normal vector (nx, ny) across ridge
    width_px: torch.Tensor           # (H4, W4) float32 unbiased estimated full ridge width in px
    response: torch.Tensor           # (H4, W4) float32 scale-normalized response sigma^2 * |lambda1|
    scale_sigma: torch.Tensor        # (H4, W4) float32 winning Steger scale sigma at each pixel
    subpx_offset: torch.Tensor       # (2, H4, W4) float32 Taylor sub-pixel center offset (px, py)
    creates_layer: bool = False      # Explicit contract invariant: guide & guard ONLY!
    card_form: str = RULE_SPECS["thin_guard"].card_form
    card_ms_est: float = RULE_SPECS["thin_guard"].card_ms_est
    card_ms_basis: str = RULE_SPECS["thin_guard"].card_ms_basis
    diagnostics: Dict[str, Any] = field(default_factory=dict)


@dataclass
class ThinGuardMotionGuess:
    """Candidate tangent-strip motion guess on thin_guard pixels (guide ONLY, no layer)."""

    candidate_flow: torch.Tensor     # (2, H4, W4) float32 best-scoring candidate flow on thin_guard pixels
    best_candidate_idx: torch.Tensor # (H4, W4) int64 winning candidate index (-1 outside thin_guard_mask)
    best_sad: torch.Tensor           # (H4, W4) float32 lowest oriented-strip SAD
    second_sad: torch.Tensor         # (H4, W4) float32 runner-up oriented-strip SAD
    valid_mask: torch.Tensor         # (H4, W4) bool thin_guard pixels inside both frame bounds
    creates_layer: bool = False


def _gaussian_deriv_kernels_1d(
    sigma: float,
    device: torch.device,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, float, float]:
    """Build exact 1D Gaussian (g0, g1, g2) kernels at scale sigma and white-noise std factors."""
    r = max(2, int(math.ceil(3.0 * sigma)))
    x = torch.arange(-r, r + 1, dtype=torch.float32, device=device)
    s2 = float(sigma * sigma)
    g0 = torch.exp(-0.5 * (x * x) / s2)
    g0 = g0 / g0.sum()
    # Fn.conv2d performs cross-correlation sum_k f(x+k) * kernel(k), so the exact
    # derivative kernel is +(x / sigma^2) * g0(x) (verified: sum k*(k/s^2)*g0 = +1).
    g1 = (x / s2) * g0
    g2 = ((x * x - s2) / (s2 * s2)) * g0
    # Subtract tiny discrete truncation DC bias so g2 has exact zero response on flat fields.
    g2 = g2 - g2.mean()
    # Exact white-noise std multipliers:
    #   Var(I_sigma) = sigma_grain^2 * (sum(g0^2))^2 -> k0_norm = sum(g0^2)
    #   Var(r_xx)    = sigma_grain^2 * sum(g2^2) * sum(g0^2) -> k2_norm
    k0_norm = float((g0 * g0).sum().item())
    k2_norm = float(torch.sqrt((g2 * g2).sum() * (g0 * g0).sum()).item())
    return g0, g1, g2, k2_norm, k0_norm


def _sep_conv2d(img: torch.Tensor, kx: torch.Tensor, ky: torch.Tensor) -> torch.Tensor:
    """Separable 2D convolution on (H, W) tensor with replicate boundary padding."""
    rx = int(kx.numel() // 2)
    ry = int(ky.numel() // 2)
    z = Fn.pad(img[None, None], (rx, rx, ry, ry), mode="replicate")
    z = Fn.conv2d(z, kx[None, None, None, :])
    z = Fn.conv2d(z, ky[None, None, :, None])
    return z[0, 0]


def _invert_steger_bar_width(s0_over_sigma: torch.Tensor) -> torch.Tensor:
    """Exact Newton inversion of Steger bar-profile zero-crossing equation tanh(a*b) = b/a.

    Given a = s0 / sigma (distance from ridge center to directional 2nd-derivative zero-crossing
    normalized by sigma), returns b = w / sigma (unbiased half-width normalized by sigma).
    For a <= 1 (impulse limit), returns 0.
    """
    a = s0_over_sigma.clamp(min=0.0)
    valid = a > 1.0 + 1e-4
    a_safe = torch.where(valid, a, torch.full_like(a, 1.5))
    # Initial guess from exact asymptotics: b -> sqrt(a^2 - 1) smoothly interpolates 0 to a.
    b = torch.sqrt((a_safe * a_safe - 1.0).clamp(min=1e-6))
    for _ in range(6):
        ab = (a_safe * b).clamp(max=15.0)
        th = torch.tanh(ab)
        sech2 = 1.0 - th * th
        f_val = a_safe * th - b
        df_val = a_safe * a_safe * sech2 - 1.0
        # Guard against near-zero derivative only at extreme a ~ 1.
        df_safe = torch.where(df_val.abs() > 1e-6, df_val, torch.full_like(df_val, -1e-6))
        b = torch.minimum((b - f_val / df_safe).clamp(min=0.0), a_safe)
    return torch.where(valid, b, torch.zeros_like(b))


def _estimate_unbiased_width_at_scale(
    rxx: torch.Tensor,
    rxy: torch.Tensor,
    ryy: torch.Tensor,
    nx: torch.Tensor,
    ny: torch.Tensor,
    px: torch.Tensor,
    py: torch.Tensor,
    lam1: torch.Tensor,
    sigma: float,
) -> torch.Tensor:
    """Estimate unbiased full ridge width (2w) by finding directional 2nd-derivative zero-crossings."""
    H, W = rxx.shape
    dev = rxx.device
    yy, xx = torch.meshgrid(
        torch.arange(H, dtype=torch.float32, device=dev),
        torch.arange(W, dtype=torch.float32, device=dev),
        indexing="ij",
    )
    cx = xx + px
    cy = yy + py
    # Compute directional 2nd derivative field h_nn(y, x) along local normal (nx, ny)
    # sampled along both +n and -n rays from the sub-pixel center (cx, cy).
    H_stack = torch.stack([rxx, rxy, ryy], dim=0)[None]  # (1, 3, H, W)
    nn_xx = nx * nx
    nn_xy2 = 2.0 * nx * ny
    nn_yy = ny * ny
    sign_center = torch.sign(lam1)

    # Ray extent covers strictly past Steger's max valid half-width sqrt(3)*sigma so wide
    # shaded cylinders/bars never wrap or under-report below the width gate.
    n_steps = max(
        STEGER_WIDTH_STEPS,
        int(math.ceil(2.0 * math.sqrt(3.0) * float(sigma) / STEGER_WIDTH_STEP_PX)) + 2,
    )

    def _find_side_crossing(sign_dir: float) -> torch.Tensor:
        prev_s = torch.zeros((H, W), dtype=torch.float32, device=dev)
        prev_val = lam1 * sign_center  # strictly >= 0 at center
        found = torch.zeros((H, W), dtype=torch.bool, device=dev)
        s_cross = torch.full((H, W), float(n_steps) * STEGER_WIDTH_STEP_PX, dtype=torch.float32, device=dev)
        for step in range(1, n_steps + 1):
            s_cur = float(step) * STEGER_WIDTH_STEP_PX
            sx = cx + (sign_dir * s_cur) * nx
            sy = cy + (sign_dir * s_cur) * ny
            gx = (sx + 0.5) * (2.0 / float(W)) - 1.0
            gy = (sy + 0.5) * (2.0 / float(H)) - 1.0
            grid_s = torch.stack([gx, gy], dim=-1)[None]
            samp = Fn.grid_sample(H_stack, grid_s, mode="bilinear", padding_mode="border", align_corners=False)[0]
            h_cur = (samp[0] * nn_xx + samp[1] * nn_xy2 + samp[2] * nn_yy) * sign_center
            just_crossed = (~found) & (h_cur <= 0.0)
            denom = (prev_val - h_cur).clamp(min=_EPS_NUM)
            frac = (prev_val / denom).clamp(0.0, 1.0)
            s_interp = prev_s + frac * STEGER_WIDTH_STEP_PX
            s_cross = torch.where(just_crossed, s_interp, s_cross)
            found = found | just_crossed
            prev_s = torch.full_like(prev_s, s_cur)
            prev_val = h_cur
        return s_cross

    s_plus = _find_side_crossing(+1.0)
    s_minus = _find_side_crossing(-1.0)
    w_plus = _invert_steger_bar_width(s_plus / float(sigma)) * float(sigma)
    w_minus = _invert_steger_bar_width(s_minus / float(sigma)) * float(sigma)
    return w_plus + w_minus


def run_thin_guard(
    luma_full: torch.Tensor,
    sigma_grain: float = 0.0,
    *,
    sigmas: Sequence[float] = STEGER_DEFAULT_SIGMAS,
    x_crossing_ratio: float = STEGER_X_CROSSING_RATIO,
    min_contrast: float = 0.0,
    suppress_x_crossings: bool = True,
    active_mask: Optional[torch.Tensor] = None,
) -> ThinGuardResult:
    """Item 5 (`thin_guard`): Full-res Steger ridge detector for 2-4 px lines (guide & guard ONLY).

    Args:
        luma_full: (H4, W4) float32 full-resolution luma plane.
        sigma_grain: Noise standard deviation of film grain in the same units as luma_full.
            Gated via exact isotropic Gaussian 2nd-derivative chi^2(3) Bonferroni floor.
        sigmas: Steger derivative scales (default (0.8, 1.4) covering 2-4 px lines).
        x_crossing_ratio: |lambda2| / |lambda1| junction cutoff (default 1/3 for >=60 deg crossings).
        min_contrast: Optional minimum absolute scale-normalized ridge response floor.
        suppress_x_crossings: True suppresses X-crossings from thin_guard_mask (False for negative control).
        active_mask: Optional (H4, W4) bool mask restricting outputs (e.g. outline tiles).

    Returns:
        ThinGuardResult (strictly guide & guard metadata; creates_layer is always False).
    """
    if luma_full.ndim != 2:
        raise ValueError(f"luma_full must be 2D (H4, W4), got {tuple(luma_full.shape)}")
    if len(sigmas) == 0:
        raise ValueError("sigmas must contain at least one positive scale")
    if sigma_grain < 0.0 or not math.isfinite(sigma_grain):
        raise ValueError(f"sigma_grain must be finite >= 0, got {sigma_grain}")
    if not math.isfinite(x_crossing_ratio) or x_crossing_ratio <= 0.0 or x_crossing_ratio > 1.0:
        raise ValueError(f"x_crossing_ratio must be finite in (0, 1], got {x_crossing_ratio}")
    if not math.isfinite(min_contrast) or min_contrast < 0.0:
        raise ValueError(f"min_contrast must be finite >= 0, got {min_contrast}")

    H, W = int(luma_full.shape[0]), int(luma_full.shape[1])
    if active_mask is not None and active_mask.shape != (H, W):
        raise ValueError(f"active_mask shape {tuple(active_mask.shape)} != {(H, W)}")
    dev = luma_full.device
    Y_raw = luma_full.to(dtype=torch.float32)
    finite_luma = torch.isfinite(Y_raw)
    n_nonfinite_luma = int((~finite_luma).sum().item())
    Y = torch.where(finite_luma, Y_raw, torch.zeros_like(Y_raw))

    # Exact chi^2(3) Bonferroni threshold z_thr for per-frame false-alarm probability <= STEGER_FWER_ALPHA (0.01):
    # Under white Gaussian grain, |lambda1| <= sigma_lambda * sqrt(chi^2_3) with exact covariance ratio 1/3.
    # Solved via 60-step bisection on P(chi^2_3 > z^2) = erfc(z/sqrt(2)) + sqrt(2/pi)*z*exp(-z^2/2) = alpha / n_px.
    n_px = max(H * W, 1)
    z_bonf = _solve_chi2_3_bonferroni_z(n_px, alpha=STEGER_FWER_ALPHA)

    # Evaluate all Steger scales, then select winning scale per pixel by Lindeberg gamma=2
    # scale-normalized strength (sigma^2 * |lambda1|) so wider bars (3-4 px) cleanly choose
    # sigma=1.4 instead of letting sigma=0.8 trigger sub-scale shoulder ripples.
    yy_g, xx_g = torch.meshgrid(
        torch.arange(H, dtype=torch.float32, device=dev),
        torch.arange(W, dtype=torch.float32, device=dev),
        indexing="ij",
    )
    interior = torch.zeros((H, W), dtype=torch.bool, device=dev)
    if H > 2 and W > 2:
        interior[1:-1, 1:-1] = True

    best_score = torch.full((H, W), -1.0, dtype=torch.float32, device=dev)
    best_mask = torch.zeros((H, W), dtype=torch.bool, device=dev)
    best_xcross = torch.zeros((H, W), dtype=torch.bool, device=dev)
    best_tx = torch.zeros((H, W), dtype=torch.float32, device=dev)
    best_ty = torch.zeros((H, W), dtype=torch.float32, device=dev)
    best_nx = torch.zeros((H, W), dtype=torch.float32, device=dev)
    best_ny = torch.zeros((H, W), dtype=torch.float32, device=dev)
    best_px = torch.zeros((H, W), dtype=torch.float32, device=dev)
    best_py = torch.zeros((H, W), dtype=torch.float32, device=dev)
    best_width = torch.zeros((H, W), dtype=torch.float32, device=dev)
    best_sigma = torch.zeros((H, W), dtype=torch.float32, device=dev)

    # Exact Steger (1998) maximum thin-line full width supported by the scale bank:
    # sigma >= w / sqrt(3)  <=>  full width 2*w <= 2 * sqrt(3) * max(sigmas) (~4.85 px for default 1.4).
    # Rejects wide shaded cylinders/bars (e.g. 8-12 px) while keeping true 2-4 px whips/ropes/bars.
    max_sigma_bank = max(float(s) for s in sigmas)
    if not math.isfinite(max_sigma_bank) or max_sigma_bank <= 0.0:
        raise ValueError(f"All sigmas must be finite > 0, got {sigmas}")
    max_thin_width_px = 2.0 * math.sqrt(3.0) * max_sigma_bank

    scale_floors: Dict[str, float] = {}
    for sig_val in sigmas:
        sig = float(sig_val)
        if not math.isfinite(sig) or sig <= 0.0:
            raise ValueError(f"All sigmas must be finite > 0, got {sig}")
        g0, g1, g2, k2_norm, k0_norm = _gaussian_deriv_kernels_1d(sig, dev)
        if n_nonfinite_luma > 0:
            r_k = int(g0.numel() // 2)
            bad_support = Fn.max_pool2d((~finite_luma).float()[None, None], 2 * r_k + 1, 1, r_k)[0, 0] > 0.5
        else:
            bad_support = torch.zeros((H, W), dtype=torch.bool, device=dev)

        I_sig = _sep_conv2d(Y, g0, g0)
        rx = _sep_conv2d(Y, g1, g0)
        ry = _sep_conv2d(Y, g0, g1)
        rxx = _sep_conv2d(Y, g2, g0)
        ryy = _sep_conv2d(Y, g0, g2)
        rxy = _sep_conv2d(Y, g1, g1)

        # Analytical 2x2 symmetric Hessian eigendecomposition
        tr = rxx + ryy
        half_diff = 0.5 * (rxx - ryy)
        disc = torch.sqrt(half_diff * half_diff + rxy * rxy + _EPS_NUM * _EPS_NUM)
        e_plus = 0.5 * tr + disc
        e_minus = 0.5 * tr - disc

        pick_plus = e_plus.abs() >= e_minus.abs()
        lam1 = torch.where(pick_plus, e_plus, e_minus)
        lam2 = torch.where(pick_plus, e_minus, e_plus)

        # Numerically stable principal normal eigenvector from larger-norm column of (H - lam2 * I)
        c1x = rxx - lam2
        c1y = rxy
        c2x = rxy
        c2y = ryy - lam2
        n1_sq = c1x * c1x + c1y * c1y
        n2_sq = c2x * c2x + c2y * c2y
        use_c1 = n1_sq >= n2_sq
        vx = torch.where(use_c1, c1x, c2x)
        vy = torch.where(use_c1, c1y, c2y)
        v_norm = torch.sqrt((vx * vx + vy * vy).clamp(min=_EPS_NUM))
        nx = vx / v_norm
        ny = vy / v_norm
        # Canonicalize normal orientation (nx > 0, or nx == 0 and ny >= 0)
        flip_n = (nx < 0.0) | ((nx == 0.0) & (ny < 0.0))
        nx = torch.where(flip_n, -nx, nx)
        ny = torch.where(flip_n, -ny, ny)
        tx = -ny
        ty = nx

        # Steger sub-pixel center test along principal normal n, guarded by exact directional
        # derivative zero-crossing between (x - n), x, and (x + n):
        #   1) Eliminates monotonic step-edge tail ghosts where r' never changes sign;
        #   2) Prevents half-integer centered even-width (2 px / 4 px) bars from dropping out
        #      when 2nd-order Taylor -r'/r'' slightly overshoots 0.5 at |d| = 0.5.
        g_n = rx * nx + ry * ny
        grad_stack = torch.stack([rx, ry], dim=0)[None]  # (1, 2, H, W)
        gx_p = ((xx_g + nx) + 0.5) * (2.0 / float(W)) - 1.0
        gy_p = ((yy_g + ny) + 0.5) * (2.0 / float(H)) - 1.0
        gx_m = ((xx_g - nx) + 0.5) * (2.0 / float(W)) - 1.0
        gy_m = ((yy_g - ny) + 0.5) * (2.0 / float(H)) - 1.0
        gp = Fn.grid_sample(grad_stack, torch.stack([gx_p, gy_p], dim=-1)[None], mode="bilinear", padding_mode="border", align_corners=False)[0]
        gm = Fn.grid_sample(grad_stack, torch.stack([gx_m, gy_m], dim=-1)[None], mode="bilinear", padding_mode="border", align_corners=False)[0]
        gn_plus = gp[0] * nx + gp[1] * ny
        gn_minus = gm[0] * nx + gm[1] * ny

        # Direction toward the ridge center from x: -sign(g_n * lam1) along n
        # Straddling zero-crossing on [0, +n] or [-n, 0] with curvature matching sign(lam1)
        cross_plus = (g_n * gn_plus <= 0.0) & ((gn_plus - g_n) * lam1 > 0.0)
        cross_minus = (g_n * gn_minus <= 0.0) & ((g_n - gn_minus) * lam1 > 0.0)
        true_extremum = cross_plus | cross_minus

        t_plus = g_n.abs() / (g_n.abs() + gn_plus.abs()).clamp(min=_EPS_NUM)
        t_minus = -g_n.abs() / (g_n.abs() + gn_minus.abs()).clamp(min=_EPS_NUM)
        # If both intervals cross (g_n == 0 exact center), t_sec = 0.0; else pick smaller |t|
        t_sec = torch.where(
            cross_plus & cross_minus,
            torch.where(t_plus.abs() <= t_minus.abs(), t_plus, t_minus),
            torch.where(cross_plus, t_plus, torch.where(cross_minus, t_minus, torch.full_like(g_n, 2.0))),
        )
        lam1_safe = torch.where(lam1.abs() > _EPS_NUM, lam1, torch.full_like(lam1, _EPS_NUM))
        t_taylor = -g_n / lam1_safe
        taylor_in_cell = ((t_taylor * nx).abs() <= 0.5) & ((t_taylor * ny).abs() <= 0.5)
        # Use exact Steger Taylor offset when inside pixel cell; use exact secant crossing near |d|=0.5
        t0 = torch.where(taylor_in_cell, t_taylor, t_sec)
        px = t0 * nx
        py = t0 * ny
        # Exact Steger Eq. 20 square pixel-cell containment [-0.5, 0.5]^2 (valid for all angles incl. 45 deg)
        in_pixel_cell = (
            (px.abs() <= 0.5 + 1e-4)
            & (py.abs() <= 0.5 + 1e-4)
            & ((t_sec * nx).abs() <= 0.5 + 1e-4)
            & ((t_sec * ny).abs() <= 0.5 + 1e-4)
        )

        # Two-sided ridge prominence guard against step-edge outer shoulders:
        # A genuine bright (lam1 < 0) or dark (lam1 > 0) ridge drops on BOTH sides (+2*sig*n and -2*sig*n),
        # whereas a bright bar's concave-up outer shoulder only rises on the bar side and is flat on the other!
        # Exact noise std of I_sig(c) - I_sig(c +/- 2*sig*n) under white grain:
        #   sigma_grain * k0_norm * sqrt(2 * (1 - exp(-1))).
        side_step = 2.0 * sig
        I4 = I_sig[None, None]
        cx_s = xx_g + px
        cy_s = yy_g + py
        g_c = torch.stack([(cx_s + 0.5) * (2.0 / float(W)) - 1.0, (cy_s + 0.5) * (2.0 / float(H)) - 1.0], dim=-1)[None]
        g_sp = torch.stack(
            [(cx_s + side_step * nx + 0.5) * (2.0 / float(W)) - 1.0, (cy_s + side_step * ny + 0.5) * (2.0 / float(H)) - 1.0],
            dim=-1,
        )[None]
        g_sm = torch.stack(
            [(cx_s - side_step * nx + 0.5) * (2.0 / float(W)) - 1.0, (cy_s - side_step * ny + 0.5) * (2.0 / float(H)) - 1.0],
            dim=-1,
        )[None]
        ic = Fn.grid_sample(I4, g_c, mode="bilinear", padding_mode="border", align_corners=False)[0, 0]
        ip = Fn.grid_sample(I4, g_sp, mode="bilinear", padding_mode="border", align_corners=False)[0, 0]
        im = Fn.grid_sample(I4, g_sm, mode="bilinear", padding_mode="border", align_corners=False)[0, 0]
        sign_bright = -torch.sign(lam1)
        prominence = torch.minimum(sign_bright * (ic - ip), sign_bright * (ic - im))
        prom_floor = 3.0 * float(sigma_grain) * k0_norm * math.sqrt(2.0 * (1.0 - math.exp(-1.0)))
        two_sided_ridge = prominence > max(prom_floor, _EPS_NUM)

        # Grain noise floor gate (exact linear filter variance + chi^2(3) Bonferroni bound)
        lam_abs = lam1.abs()
        lam_floor = float(sigma_grain) * k2_norm * z_bonf
        scale_floors[f"sigma_{sig:.2f}"] = lam_floor
        # Scale-normalized ridge strength (Lindeberg gamma=2 -> sigma^2 * |lambda1|)
        norm_resp = (sig * sig) * lam_abs
        above_floor = (lam_abs > max(lam_floor, _EPS_NUM)) & (norm_resp > float(min_contrast))

        # Unbiased width estimation at this scale + exact Steger cross-sectional width gate
        w_est = _estimate_unbiased_width_at_scale(rxx, rxy, ryy, nx, ny, px, py, lam1, sig)
        width_ok = torch.isfinite(w_est) & (w_est <= max_thin_width_px)

        # X-crossing ratio check: |lambda2| / |lambda1| >= 1/3 flags junctions (>= 60 deg) pointwise.
        eig_ratio = lam2.abs() / lam_abs.clamp(min=_EPS_NUM)
        clean_px = interior & (~bad_support) & torch.isfinite(norm_resp)
        is_xcross = above_floor & (eig_ratio >= float(x_crossing_ratio)) & clean_px
        is_ridge = (
            in_pixel_cell
            & true_extremum
            & two_sided_ridge
            & above_floor
            & ((width_ok & (~is_xcross)) if suppress_x_crossings else (width_ok | is_xcross))
            & clean_px
        )

        # Scale selection strictly by Lindeberg scale-normalized response (sigma^2 * |lam1|),
        # rejecting non-finite or non-finite-contaminated footprints so +Inf never overwrites best_score.
        norm_resp_safe = torch.where(clean_px, norm_resp, torch.full_like(norm_resp, -1.0))
        better = clean_px & (norm_resp_safe > best_score)
        best_score = torch.where(better, norm_resp_safe, best_score)
        best_mask = torch.where(better, is_ridge, best_mask)
        best_xcross = best_xcross | is_xcross
        best_tx = torch.where(better, tx, best_tx)
        best_ty = torch.where(better, ty, best_ty)
        best_nx = torch.where(better, nx, best_nx)
        best_ny = torch.where(better, ny, best_ny)
        best_px = torch.where(better, px, best_px)
        best_py = torch.where(better, py, best_py)
        best_width = torch.where(better, w_est, best_width)
        best_sigma = torch.where(better, torch.full_like(best_sigma, sig), best_sigma)

    # Suppress ridge pixels where ANY scale saw a pointwise X-crossing junction, plus opaque
    # acute crossing diamonds where two distinct ridge orientations meet (double-angle resultant
    # R < cos(45 deg) = 1/sqrt(2)) adjacent to an X-crossing saddle vertex (zero effect on isolated
    # bars over textured backgrounds where ridge tangents stay coherent R ~ 1.0!).
    if suppress_x_crossings:
        best_mask = best_mask & (~best_xcross)
        r_j = max(2, int(math.ceil(max(float(s) for s in sigmas))) + 1)
        k_j = 2 * r_j + 1
        near_xcross = (
            Fn.max_pool2d(best_xcross.float()[None, None], k_j, 1, r_j)[0, 0] > 0.5
        )
        m_f = best_mask.float()
        # Double-angle orientation vector d = (cos 2*theta, sin 2*theta) = (tx^2 - ty^2, 2*tx*ty)
        d_cos = (best_tx * best_tx - best_ty * best_ty) * m_f
        d_sin = (2.0 * best_tx * best_ty) * m_f
        sum_cnt = Fn.avg_pool2d(m_f[None, None], k_j, 1, r_j)[0, 0] * float(k_j * k_j)
        sum_cos = Fn.avg_pool2d(d_cos[None, None], k_j, 1, r_j)[0, 0] * float(k_j * k_j)
        sum_sin = Fn.avg_pool2d(d_sin[None, None], k_j, 1, r_j)[0, 0] * float(k_j * k_j)
        resultant = torch.sqrt(sum_cos * sum_cos + sum_sin * sum_sin) / sum_cnt.clamp(min=1.0)
        # Require >= 3 ridge pixels in window AND incoherent crossing tangents (R < 1/sqrt(2))
        # AND an adjacent Hessian X-crossing saddle vertex.
        opaque_diamond = best_mask & near_xcross & (sum_cnt >= 3.0) & (resultant < _INV_SQRT2)
        best_xcross = best_xcross | opaque_diamond
        best_mask = best_mask & (~opaque_diamond)

    if active_mask is not None:
        am = active_mask.to(device=dev).bool()
        best_mask = best_mask & am
        best_xcross = best_xcross & am

    best_score = torch.where(torch.isfinite(best_score), best_score.clamp(min=0.0), torch.zeros_like(best_score))
    best_width = torch.where(best_mask & torch.isfinite(best_width), best_width, torch.zeros_like(best_width))
    return ThinGuardResult(
        thin_guard_mask=best_mask,
        x_crossing_mask=best_xcross,
        tangent=torch.stack([best_tx, best_ty], dim=0),
        normal=torch.stack([best_nx, best_ny], dim=0),
        width_px=best_width,
        response=best_score,
        scale_sigma=torch.where(best_mask, best_sigma, torch.zeros_like(best_sigma)),
        subpx_offset=torch.stack([best_px, best_py], dim=0),
        creates_layer=False,
        diagnostics={
            "n_ridge_px": int(best_mask.sum().item()),
            "n_xcross_px": int(best_xcross.sum().item()),
            "n_nonfinite_luma_px": n_nonfinite_luma,
            "sigma_grain": float(sigma_grain),
            "z_bonferroni_chi2_3": z_bonf,
            "scale_lambda_floors": scale_floors,
            "x_crossing_ratio_thr": float(x_crossing_ratio),
            "suppress_x_crossings": bool(suppress_x_crossings),
            "max_thin_width_px": float(max_thin_width_px),
        },
    )


def thin_guard_tangent_strip_guess(
    luma_a: torch.Tensor,
    luma_b: torch.Tensor,
    ridge: ThinGuardResult,
    candidate_flows: Sequence[torch.Tensor],
    *,
    strip_half_len: int = 8,
    strip_half_width: int = 1,
) -> ThinGuardMotionGuess:
    """Evaluate oriented (2*w+1) x (2*L+1) tangent-strip SAD on candidate flows for thin_guard pixels.

    Default (strip_half_width=1, strip_half_len=8) evaluates a 3x17 strip aligned to (n, t) so
    thin 2-4 px bars/whips select their own motion candidate without being overwhelmed by background,
    strictly as a motion guess without creating any separate layer.
    """
    if len(candidate_flows) == 0:
        raise ValueError("candidate_flows must contain at least one (2, H4, W4) tensor")
    if luma_a.ndim != 2 or luma_b.ndim != 2 or luma_a.shape != luma_b.shape:
        raise ValueError(f"luma_a {tuple(luma_a.shape)} and luma_b {tuple(luma_b.shape)} must be matching 2D tensors")
    if strip_half_len < 0 or strip_half_width < 0:
        raise ValueError(f"strip_half_len/strip_half_width must be >= 0, got ({strip_half_len}, {strip_half_width})")
    H, W = int(luma_a.shape[0]), int(luma_a.shape[1])
    if ridge.thin_guard_mask.shape != (H, W):
        raise ValueError(f"ridge.thin_guard_mask shape {tuple(ridge.thin_guard_mask.shape)} != {(H, W)}")
    for ci, flow_c in enumerate(candidate_flows):
        if flow_c.shape != (2, H, W):
            raise ValueError(f"candidate_flows[{ci}] shape {tuple(flow_c.shape)} != (2, {H}, {W})")

    dev = luma_a.device
    Ya_raw = luma_a.to(dtype=torch.float32)
    Yb_raw = luma_b.to(dtype=torch.float32)
    fin_a = torch.isfinite(Ya_raw)
    fin_b = torch.isfinite(Yb_raw)
    Ya = torch.where(fin_a, Ya_raw, torch.zeros_like(Ya_raw))[None, None]
    Yb = torch.where(fin_b, Yb_raw, torch.zeros_like(Yb_raw))[None, None]
    # Track exact non-finite texel contamination under bilinear sampling (min over 2x2 texels via float < 1-1e-4)
    Fa_img = fin_a.float()[None, None]
    Fb_img = fin_b.float()[None, None]

    mask = ridge.thin_guard_mask.to(device=dev).bool()
    n_cand = len(candidate_flows)
    out_flow = torch.zeros((2, H, W), dtype=torch.float32, device=dev)
    out_idx = torch.full((H, W), -1, dtype=torch.int64, device=dev)
    out_best = torch.full((H, W), float("inf"), dtype=torch.float32, device=dev)
    out_second = torch.full((H, W), float("inf"), dtype=torch.float32, device=dev)
    out_valid = torch.zeros((H, W), dtype=torch.bool, device=dev)

    ys, xs = torch.nonzero(mask, as_tuple=True)
    if ys.numel() == 0:
        return ThinGuardMotionGuess(
            candidate_flow=out_flow,
            best_candidate_idx=out_idx,
            best_sad=out_best,
            second_sad=out_second,
            valid_mask=out_valid,
            creates_layer=False,
        )

    tx = ridge.tangent[0, ys, xs]
    ty = ridge.tangent[1, ys, xs]
    nx = ridge.normal[0, ys, xs]
    ny = ridge.normal[1, ys, xs]
    px0 = xs.float() + ridge.subpx_offset[0, ys, xs]
    py0 = ys.float() + ridge.subpx_offset[1, ys, xs]

    # Oriented strip local offsets: u along tangent [-L..L], v along normal [-w..w]
    u_vals = torch.arange(-strip_half_len, strip_half_len + 1, dtype=torch.float32, device=dev)
    v_vals = torch.arange(-strip_half_width, strip_half_width + 1, dtype=torch.float32, device=dev)
    vv, uu = torch.meshgrid(v_vals, u_vals, indexing="ij")
    uu_f = uu.reshape(1, -1)  # (1, S)
    vv_f = vv.reshape(1, -1)  # (1, S)

    ax = px0[:, None] + uu_f * tx[:, None] + vv_f * nx[:, None]  # (N, S)
    ay = py0[:, None] + uu_f * ty[:, None] + vv_f * ny[:, None]  # (N, S)

    def _sample_pts(
        img4d: torch.Tensor,
        fin4d: torch.Tensor,
        x_pts: torch.Tensor,
        y_pts: torch.Tensor,
    ) -> Tuple[torch.Tensor, torch.Tensor]:
        ins = (
            torch.isfinite(x_pts)
            & torch.isfinite(y_pts)
            & (x_pts >= 0.0)
            & (x_pts <= float(W - 1))
            & (y_pts >= 0.0)
            & (y_pts <= float(H - 1))
        )
        xs_s = torch.where(ins, x_pts, torch.zeros_like(x_pts))
        ys_s = torch.where(ins, y_pts, torch.zeros_like(y_pts))
        gx = (xs_s + 0.5) * (2.0 / float(W)) - 1.0
        gy = (ys_s + 0.5) * (2.0 / float(H)) - 1.0
        grid = torch.stack([gx, gy], dim=-1)[None]  # (1, N, S, 2)
        vals = Fn.grid_sample(img4d, grid, mode="bilinear", padding_mode="border", align_corners=False)[0, 0]
        f_ok = Fn.grid_sample(fin4d, grid, mode="bilinear", padding_mode="border", align_corners=False)[0, 0] > (1.0 - 1e-4)
        return vals, ins & f_ok & torch.isfinite(vals)

    val_a, ins_a = _sample_pts(Ya, Fa_img, ax, ay)
    sads = torch.full((n_cand, ys.numel()), float("inf"), dtype=torch.float32, device=dev)
    any_valid = torch.zeros(ys.numel(), dtype=torch.bool, device=dev)

    cands_at = []
    for ci, flow_c in enumerate(candidate_flows):
        fc = flow_c.to(device=dev, dtype=torch.float32)
        vx_raw = fc[0, ys, xs]
        vy_raw = fc[1, ys, xs]
        fin_v = torch.isfinite(vx_raw) & torch.isfinite(vy_raw)
        vx = torch.where(fin_v, vx_raw, torch.zeros_like(vx_raw))
        vy = torch.where(fin_v, vy_raw, torch.zeros_like(vy_raw))
        cands_at.append(torch.stack([vx, vy], dim=0))
        val_b, ins_b = _sample_pts(Yb, Fb_img, ax + vx[:, None], ay + vy[:, None])
        ok = ins_a & ins_b & fin_v[:, None]
        n_ok = ok.float().sum(dim=1)
        valid_c = fin_v & (n_ok >= max(1.0, 0.5 * float(uu_f.numel())))
        diff = torch.where(ok, (val_a - val_b).abs(), torch.zeros_like(val_a))
        sad_c = diff.sum(dim=1) / n_ok.clamp(min=1.0)
        valid_c = valid_c & torch.isfinite(sad_c)
        sads[ci] = torch.where(valid_c, sad_c, torch.full_like(sad_c, float("inf")))
        any_valid = any_valid | valid_c

    sorted_sads, sorted_idx = torch.sort(sads, dim=0)
    best_i = sorted_idx[0]
    best_s = sorted_sads[0]
    second_s = sorted_sads[1] if n_cand > 1 else torch.full_like(best_s, float("inf"))

    cand_stack = torch.stack(cands_at, dim=0)  # (C, 2, N)
    ar = torch.arange(ys.numel(), device=dev)
    win_v = cand_stack[best_i, :, ar]  # (N, 2)

    out_flow[0, ys, xs] = torch.where(any_valid, win_v[:, 0], torch.zeros_like(win_v[:, 0]))
    out_flow[1, ys, xs] = torch.where(any_valid, win_v[:, 1], torch.zeros_like(win_v[:, 1]))
    out_idx[ys, xs] = torch.where(any_valid, best_i, torch.full_like(best_i, -1))
    out_best[ys, xs] = best_s
    out_second[ys, xs] = second_s
    out_valid[ys, xs] = any_valid

    return ThinGuardMotionGuess(
        candidate_flow=out_flow,
        best_candidate_idx=out_idx,
        best_sad=out_best,
        second_sad=out_second,
        valid_mask=out_valid,
        creates_layer=False,
    )


# ==============================================================================
# Item 6: `patch_lock` — Midpoint-Anchored t=0.5 Symmetric Pair-Locked Visibility
# ==============================================================================
PATCH_CLASS_BOTH: int = 0     # Visible in both A and B: A for s<=0.5, B for s>0.5 (1 flip at 0.5)
PATCH_CLASS_A_ONLY: int = 1   # Visible only in A (leading occlusion / exit): A for all s in (0, 1) (0 flips)
PATCH_CLASS_B_ONLY: int = 2   # Visible only in B (trailing wake / entry): B for all s in (0, 1) (0 flips)
PATCH_CLASS_NEITHER: int = 3  # Doubly occluded / unseen in both: explicitly marked, closest single frame

# Exact 2x2 Newton determinant guard (1/4 = elementary contraction bound) and fixed iterations.
_MIDPOINT_NEWTON_ITERS: int = 3
_NEWTON_DET_MIN: float = 0.25
# Forward-backward consistency tolerance matching ops.field_seen contract (1.0 + 0.06 * ||v||).
_FB_TOL_BASE: float = 1.0
_FB_TOL_REL: float = 0.06


@dataclass
class PatchLockPair:
    """Midpoint-anchored (t=0.5) pair-locked visibility decided ONCE per film pair (A, B)."""

    H: int
    W: int
    cls_fg: torch.Tensor         # (H, W) uint8 in {0=BOTH, 1=A_ONLY, 2=B_ONLY, 3=NEITHER}
    cls_bg: torch.Tensor         # (H, W) uint8 in {0=BOTH, 1=A_ONLY, 2=B_ONLY, 3=NEITHER}
    v_fg_mid: torch.Tensor       # (2, H, W) float32 skew-symmetric midpoint fg velocity (A -> B)
    v_bg_mid: torch.Tensor       # (2, H, W) float32 skew-symmetric midpoint bg velocity (A -> B)
    fg_mid_mask: torch.Tensor    # (H, W) bool midpoint cells occupied by foreground
    card_form: str = RULE_SPECS["patch_lock"].card_form
    card_ms_est: float = RULE_SPECS["patch_lock"].card_ms_est
    card_ms_basis: str = RULE_SPECS["patch_lock"].card_ms_basis
    diagnostics: Dict[str, Any] = field(default_factory=dict)


@dataclass
class PatchLockMoment:
    """Per-shown-moment resolution from a locked PatchLockPair (100% single-frame, zero A+B blend)."""

    s: float
    frame_choice: torch.Tensor    # (H, W) int64 strictly in {0 (A), 1 (B)} — ZERO blending!
    src_coords: torch.Tensor      # (2, H, W) float32 continuous source coords (x, y) in chosen film frame
    layer_class: torch.Tensor     # (H, W) uint8 winning patch class {0,1,2,3}
    fg_shown: torch.Tensor        # (H, W) bool foreground active at shown moment s
    neither_mask: torch.Tensor    # (H, W) bool explicitly surfaced doubly-occluded / unseen patches
    passthrough: bool             # True at exact s == 0.0 or s == 1.0 (film frame untouched!)
    zero_blend: bool = True


def _bil_cells(M: torch.Tensor, x: torch.Tensor, y: torch.Tensor, mode: str = "bilinear") -> torch.Tensor:
    """Bilinear (or nearest) sampling on (C, H, W) cell grid with align_corners=False centers."""
    H, W = int(M.shape[-2]), int(M.shape[-1])
    gx = x * (2.0 / float(W)) - 1.0
    gy = y * (2.0 / float(H)) - 1.0
    return Fn.grid_sample(
        M[None],
        torch.stack([gx, gy], dim=-1)[None],
        mode=mode,
        padding_mode="border",
        align_corners=False,
    )[0]


def _cell_centers(H: int, W: int, device: torch.device) -> Tuple[torch.Tensor, torch.Tensor]:
    y, x = torch.meshgrid(
        torch.arange(H, dtype=torch.float32, device=device) + 0.5,
        torch.arange(W, dtype=torch.float32, device=device) + 0.5,
        indexing="ij",
    )
    return x, y


def _bil_cells_masked(
    M: torch.Tensor,
    valid_mask: torch.Tensor,
    x: torch.Tensor,
    y: torch.Tensor,
) -> torch.Tensor:
    """Normalized masked bilinear sampling on (C, H, W) preventing zero-bleed and NaN leakage outside valid_mask."""
    m_bool = valid_mask.to(device=M.device).bool()
    vf = m_bool.to(dtype=M.dtype)[None]
    M_masked = torch.where(m_bool[None], M, torch.zeros_like(M))
    num = _bil_cells(M_masked, x, y, mode="bilinear")
    den = _bil_cells(vf, x, y, mode="bilinear")
    return torch.where(den > 1e-6, num / den.clamp(min=1e-6), torch.zeros_like(num))


def _masked_velocity_jacobian(v_s: torch.Tensor, src_mask: torch.Tensor) -> torch.Tensor:
    """Masked interior finite-difference Jacobian (4, H, W) computed strictly within src_mask."""
    H, W = int(v_s.shape[1]), int(v_s.shape[2])
    dev = v_s.device
    m = src_mask
    dvx_dx = torch.zeros((H, W), dtype=torch.float32, device=dev)
    dvy_dx = torch.zeros((H, W), dtype=torch.float32, device=dev)
    dvx_dy = torch.zeros((H, W), dtype=torch.float32, device=dev)
    dvy_dy = torch.zeros((H, W), dtype=torch.float32, device=dev)
    if W > 1:
        ex = m[:, :-1] & m[:, 1:]
        dx0 = torch.where(ex, v_s[0, :, 1:] - v_s[0, :, :-1], torch.zeros_like(dvx_dx[:, :-1]))
        dy0 = torch.where(ex, v_s[1, :, 1:] - v_s[1, :, :-1], torch.zeros_like(dvy_dx[:, :-1]))
        ex_f = ex.float()
        cnt_x = torch.zeros((H, W), dtype=torch.float32, device=dev)
        dvx_dx[:, :-1] = dvx_dx[:, :-1] + dx0
        dvx_dx[:, 1:] = dvx_dx[:, 1:] + dx0
        dvy_dx[:, :-1] = dvy_dx[:, :-1] + dy0
        dvy_dx[:, 1:] = dvy_dx[:, 1:] + dy0
        cnt_x[:, :-1] = cnt_x[:, :-1] + ex_f
        cnt_x[:, 1:] = cnt_x[:, 1:] + ex_f
        dvx_dx = torch.where(cnt_x > 0.0, dvx_dx / cnt_x.clamp(min=1.0), torch.zeros_like(dvx_dx))
        dvy_dx = torch.where(cnt_x > 0.0, dvy_dx / cnt_x.clamp(min=1.0), torch.zeros_like(dvy_dx))
    if H > 1:
        ey = m[:-1, :] & m[1:, :]
        dx1 = torch.where(ey, v_s[0, 1:, :] - v_s[0, :-1, :], torch.zeros_like(dvx_dy[:-1, :]))
        dy1 = torch.where(ey, v_s[1, 1:, :] - v_s[1, :-1, :], torch.zeros_like(dvy_dy[:-1, :]))
        ey_f = ey.float()
        cnt_y = torch.zeros((H, W), dtype=torch.float32, device=dev)
        dvx_dy[:-1, :] = dvx_dy[:-1, :] + dx1
        dvx_dy[1:, :] = dvx_dy[1:, :] + dx1
        dvy_dy[:-1, :] = dvy_dy[:-1, :] + dy1
        dvy_dy[1:, :] = dvy_dy[1:, :] + dy1
        cnt_y[:-1, :] = cnt_y[:-1, :] + ey_f
        cnt_y[1:, :] = cnt_y[1:, :] + ey_f
        dvx_dy = torch.where(cnt_y > 0.0, dvx_dy / cnt_y.clamp(min=1.0), torch.zeros_like(dvx_dy))
        dvy_dy = torch.where(cnt_y > 0.0, dvy_dy / cnt_y.clamp(min=1.0), torch.zeros_like(dvy_dy))
    return torch.stack([dvx_dx, dvx_dy, dvy_dx, dvy_dy], dim=0)


def _advect_fg_newton(
    v: torch.Tensor,
    src_mask: torch.Tensor,
    dt: float,
    n_iters: int = _MIDPOINT_NEWTON_ITERS,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Forward-splat-seeded masked 2x2 Newton pullback for bounded foreground layers.

    Solves p + dt * v(p) = x_target for p in src_mask even when |dt * v| >> object width
    (zero trapping inside the t=0.5 silhouette, exact 0.0-ULP symmetry under (dt, v) -> (-dt, -v)).
    """
    H, W = int(v.shape[1]), int(v.shape[2])
    dev = v.device
    x_tgt, y_tgt = _cell_centers(H, W, dev)
    v_fin = torch.isfinite(v[0]) & torch.isfinite(v[1])
    src_ok = src_mask & v_fin
    if dt == 0.0 or not bool(src_ok.any().item()):
        return x_tgt, y_tgt, src_ok

    v_s = torch.where(src_ok[None], v, torch.zeros_like(v))
    dt_f = float(dt)

    # Step 1: Forward bilinear splat of foreground velocity from src_ok to target time t + dt.
    sy_idx, sx_idx = torch.nonzero(src_ok, as_tuple=True)
    vx_src = v_s[0, sy_idx, sx_idx]
    vy_src = v_s[1, sy_idx, sx_idx]
    ux = sx_idx.float() + dt_f * vx_src
    uy = sy_idx.float() + dt_f * vy_src

    ix0 = torch.floor(ux).long()
    iy0 = torch.floor(uy).long()
    fx = ux - ix0.float()
    fy = uy - iy0.float()

    w_acc = torch.zeros(H * W, dtype=torch.float32, device=dev)
    vx_acc = torch.zeros(H * W, dtype=torch.float32, device=dev)
    vy_acc = torch.zeros(H * W, dtype=torch.float32, device=dev)

    for dy_o, wy_o in ((0, 1.0 - fy), (1, fy)):
        iy = iy0 + dy_o
        in_y = (iy >= 0) & (iy < H)
        for dx_o, wx_o in ((0, 1.0 - fx), (1, fx)):
            ix = ix0 + dx_o
            in_b = in_y & (ix >= 0) & (ix < W)
            if bool(in_b.any().item()):
                wt = wx_o[in_b] * wy_o[in_b]
                flat = iy[in_b] * W + ix[in_b]
                w_acc.scatter_add_(0, flat, wt)
                vx_acc.scatter_add_(0, flat, wt * vx_src[in_b])
                vy_acc.scatter_add_(0, flat, wt * vy_src[in_b])

    w_grid = w_acc.view(H, W)
    vx_grid = vx_acc.view(H, W)
    vy_grid = vy_acc.view(H, W)
    has_splat = w_grid > _EPS_NUM

    # 1-ring halo seed dilation covers stretching (det > 1) without expanding silhouette
    # (final acceptance strictly verifies the converged pullback lands inside src_ok).
    w_pad = Fn.pad(w_grid[None, None], (1, 1, 1, 1), mode="constant", value=0.0)
    vx_pad = Fn.pad(vx_grid[None, None], (1, 1, 1, 1), mode="constant", value=0.0)
    vy_pad = Fn.pad(vy_grid[None, None], (1, 1, 1, 1), mode="constant", value=0.0)
    w_dil = Fn.avg_pool2d(w_pad, 3, 1)[0, 0] * 9.0
    vx_dil = Fn.avg_pool2d(vx_pad, 3, 1)[0, 0] * 9.0
    vy_dil = Fn.avg_pool2d(vy_pad, 3, 1)[0, 0] * 9.0
    has_seed = has_splat | (w_dil > _EPS_NUM)

    w_use = torch.where(has_splat, w_grid, w_dil)
    vx_use = torch.where(has_splat, vx_grid, vx_dil)
    vy_use = torch.where(has_splat, vy_grid, vy_dil)
    v_seed_x = torch.where(has_seed, vx_use / w_use.clamp(min=_EPS_NUM), torch.zeros_like(w_grid))
    v_seed_y = torch.where(has_seed, vy_use / w_use.clamp(min=_EPS_NUM), torch.zeros_like(w_grid))

    # Step 2: Seed pre-image from forward-advected velocity, then polish with masked 2x2 Newton.
    px = torch.where(has_seed, x_tgt - dt_f * v_seed_x, x_tgt)
    py = torch.where(has_seed, y_tgt - dt_f * v_seed_y, y_tgt)

    jac_field = _masked_velocity_jacobian(v_s, src_ok)
    src_f = src_ok.float()[None]
    for _ in range(n_iters):
        den = _bil_cells(src_f, px, py, mode="bilinear")[0]
        in_supp = has_seed & (den > 1e-6)
        vs = _bil_cells_masked(v_s, src_ok, px, py)
        rx = px + dt_f * vs[0] - x_tgt
        ry = py + dt_f * vs[1] - y_tgt
        js = _bil_cells_masked(jac_field, src_ok, px, py)
        j00 = 1.0 + dt_f * js[0]
        j01 = dt_f * js[1]
        j10 = dt_f * js[2]
        j11 = 1.0 + dt_f * js[3]
        det = j00 * j11 - j01 * j10
        well_cond = torch.isfinite(det) & (det.abs() >= _NEWTON_DET_MIN)
        det_safe = torch.where(well_cond, det, torch.ones_like(det))
        dx_newt = (j11 * rx - j01 * ry) / det_safe
        dy_newt = (-j10 * rx + j00 * ry) / det_safe
        px_fp = 0.5 * (px + (x_tgt - dt_f * vs[0]))
        py_fp = 0.5 * (py + (y_tgt - dt_f * vs[1]))
        px_next = torch.where(well_cond, px - dx_newt, px_fp)
        py_next = torch.where(well_cond, py - dy_newt, py_fp)
        # Only update pixels whose current pre-image sits on valid src_ok support; once a halo
        # cell's pre-image lands outside src_ok, never bounce it back to x_tgt via zero velocity.
        upd_ok = in_supp & torch.isfinite(px_next) & torch.isfinite(py_next)
        px = torch.where(upd_ok, px_next, px)
        py = torch.where(upd_ok, py_next, py)

    # Physical forward-consistency verification: a converged pre-image p in src_ok must map back
    # to x_tgt within 1 cell (prevents bounced/diverged halo guesses from claiming fg support).
    den_chk = _bil_cells(src_f, px, py, mode="bilinear")[0]
    v_chk = _bil_cells_masked(v_s, src_ok, px, py)
    resid = torch.hypot(px + dt_f * v_chk[0] - x_tgt, py + dt_f * v_chk[1] - y_tgt)
    valid_support = (
        has_seed
        & torch.isfinite(px)
        & torch.isfinite(py)
        & (den_chk > 1e-6)
        & torch.isfinite(resid)
        & (resid <= 1.0)
    )
    return px, py, valid_support


def _invert_motion_newton(
    v: torch.Tensor,
    dt: float,
    n_iters: int = _MIDPOINT_NEWTON_ITERS,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Invert p + dt * v(p) = x_target via bounded 2x2 Newton steps (exact symmetry on (dt, v) -> (-dt, -v)).

    Returns ``(px, py, valid_support)`` where ``valid_support`` is True iff the converged pre-image
    ``(px, py)`` is finite, samples strictly finite velocity support (zero NaN/Inf bilinear
    contamination), satisfies forward-consistency residual ``<= 1.0`` cell, and preserves local
    orientation (``det(I + dt * J_v) > 0``). Invalid cells fall back to ``(x_tgt, y_tgt)``.
    """
    H, W = int(v.shape[1]), int(v.shape[2])
    dev = v.device
    x_tgt, y_tgt = _cell_centers(H, W, dev)
    v_fin = torch.isfinite(v[0]) & torch.isfinite(v[1])
    if dt == 0.0:
        return x_tgt, y_tgt, v_fin

    # Sanitize non-finite velocities to 0.0 and mask them out of Jacobian/bilinear sampling so
    # localized NaN/Inf patches never contaminate neighboring valid velocities or gradients.
    v_s = torch.where(v_fin[None], v, torch.zeros_like(v))
    bad_f = (~v_fin).float()[None]
    jac_field = _masked_velocity_jacobian(v_s, v_fin)
    dt_f = float(dt)

    px = x_tgt.clone()
    py = y_tgt.clone()
    for _ in range(n_iters):
        # Require strictly clean 2x2 bilinear neighborhood (zero weight on any non-finite cell).
        clean_supp = _bil_cells(bad_f, px, py, mode="bilinear")[0] == 0.0
        vs = _bil_cells_masked(v_s, v_fin, px, py)
        rx = px + dt_f * vs[0] - x_tgt
        ry = py + dt_f * vs[1] - y_tgt
        js = _bil_cells_masked(jac_field, v_fin, px, py)
        j00 = 1.0 + dt_f * js[0]
        j01 = dt_f * js[1]
        j10 = dt_f * js[2]
        j11 = 1.0 + dt_f * js[3]
        det = j00 * j11 - j01 * j10
        well_cond = torch.isfinite(det) & (det.abs() >= _NEWTON_DET_MIN)
        det_safe = torch.where(well_cond, det, torch.ones_like(det))
        dx_newt = (j11 * rx - j01 * ry) / det_safe
        dy_newt = (-j10 * rx + j00 * ry) / det_safe
        # Damped fixed-point fallback near folds where |det(I + dt*grad v)| < _NEWTON_DET_MIN
        px_fp = 0.5 * (px + (x_tgt - dt_f * vs[0]))
        py_fp = 0.5 * (py + (y_tgt - dt_f * vs[1]))
        px_next = torch.where(well_cond, px - dx_newt, px_fp)
        py_next = torch.where(well_cond, py - dy_newt, py_fp)
        upd_ok = clean_supp & torch.isfinite(px_next) & torch.isfinite(py_next)
        px = torch.where(upd_ok, px_next, px)
        py = torch.where(upd_ok, py_next, py)

    # Final convergence (1-cell forward consistency matching _advect_fg_newton), finite-support,
    # and diffeomorphism orientation-preservation (det(I + dt * J_v) > 0) checks.
    finite_px = torch.isfinite(px) & torch.isfinite(py)
    clean_chk = _bil_cells(bad_f, px, py, mode="bilinear")[0] == 0.0
    v_chk = _bil_cells_masked(v_s, v_fin, px, py)
    v_chk_fin = torch.isfinite(v_chk[0]) & torch.isfinite(v_chk[1])
    resid = torch.hypot(px + dt_f * v_chk[0] - x_tgt, py + dt_f * v_chk[1] - y_tgt)
    js_chk = _bil_cells_masked(jac_field, v_fin, px, py)
    det_chk = (1.0 + dt_f * js_chk[0]) * (1.0 + dt_f * js_chk[3]) - (dt_f * js_chk[1]) * (dt_f * js_chk[2])
    orient_ok = torch.isfinite(det_chk) & (det_chk > 0.0)
    valid_support = finite_px & clean_chk & v_chk_fin & torch.isfinite(resid) & (resid <= 1.0) & orient_ok
    px_out = torch.where(valid_support, px, x_tgt)
    py_out = torch.where(valid_support, py, y_tgt)
    return px_out, py_out, valid_support


def build_patch_lock_pair(
    v_fg_ab: torch.Tensor,
    v_fg_ba: torch.Tensor,
    v_bg_ab: torch.Tensor,
    v_bg_ba: torch.Tensor,
    fg_mask_a: torch.Tensor,
    fg_mask_b: torch.Tensor,
    *,
    valid_a: Optional[torch.Tensor] = None,
    valid_b: Optional[torch.Tensor] = None,
    use_fb_check: bool = True,
) -> PatchLockPair:
    """Item 6 (`patch_lock`): Decide pair-locked 4-class visibility ONCE at midpoint t=0.5.

    Exact Mirror Symmetry Guarantee:
        Swapping (A <-> B) — i.e. (v_fg_ab <-> v_fg_ba), (v_bg_ab <-> v_bg_ba),
        (fg_mask_a <-> fg_mask_b), (valid_a <-> valid_b) — swaps A_ONLY <-> B_ONLY,
        preserves BOTH & NEITHER identically, and negates (v_fg_mid, v_bg_mid) bit-for-bit!
    """
    if v_fg_ab.ndim != 3 or v_fg_ab.shape[0] != 2:
        raise ValueError(f"v_fg_ab must have shape (2, H, W), got {tuple(v_fg_ab.shape)}")
    H, W = int(v_fg_ab.shape[1]), int(v_fg_ab.shape[2])
    for nm_v, t_v in (("v_fg_ba", v_fg_ba), ("v_bg_ab", v_bg_ab), ("v_bg_ba", v_bg_ba)):
        if t_v.shape != (2, H, W):
            raise ValueError(f"{nm_v} shape {tuple(t_v.shape)} != (2, {H}, {W})")
    for nm_m, t_m in (("fg_mask_a", fg_mask_a), ("fg_mask_b", fg_mask_b)):
        if t_m.shape != (H, W):
            raise ValueError(f"{nm_m} shape {tuple(t_m.shape)} != {(H, W)}")
    if valid_a is not None and valid_a.shape != (H, W):
        raise ValueError(f"valid_a shape {tuple(valid_a.shape)} != {(H, W)}")
    if valid_b is not None and valid_b.shape != (H, W):
        raise ValueError(f"valid_b shape {tuple(valid_b.shape)} != {(H, W)}")
    dev = v_fg_ab.device

    vfa_raw = v_fg_ab.to(device=dev, dtype=torch.float32)
    vfb_raw = v_fg_ba.to(device=dev, dtype=torch.float32)
    vba_raw = v_bg_ab.to(device=dev, dtype=torch.float32)
    vbb_raw = v_bg_ba.to(device=dev, dtype=torch.float32)
    fin_fa = torch.isfinite(vfa_raw[0]) & torch.isfinite(vfa_raw[1])
    fin_fb = torch.isfinite(vfb_raw[0]) & torch.isfinite(vfb_raw[1])
    fin_ba = torch.isfinite(vba_raw[0]) & torch.isfinite(vba_raw[1])
    fin_bb = torch.isfinite(vbb_raw[0]) & torch.isfinite(vbb_raw[1])
    vfa = torch.where(fin_fa[None], vfa_raw, torch.zeros_like(vfa_raw))
    vfb = torch.where(fin_fb[None], vfb_raw, torch.zeros_like(vfb_raw))
    vba = torch.where(fin_ba[None], vba_raw, torch.zeros_like(vba_raw))
    vbb = torch.where(fin_bb[None], vbb_raw, torch.zeros_like(vbb_raw))

    fga = fg_mask_a.to(device=dev).bool()
    fgb = fg_mask_b.to(device=dev).bool()
    vala = torch.ones((H, W), dtype=torch.bool, device=dev) if valid_a is None else valid_a.to(device=dev).bool()
    valb = torch.ones((H, W), dtype=torch.bool, device=dev) if valid_b is None else valid_b.to(device=dev).bool()

    def _in_bounds(x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
        return (x >= 0.0) & (x < float(W)) & (y >= 0.0) & (y < float(H))

    def _sample_bool(m: torch.Tensor, x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
        return _bil_cells(m.float()[None], x, y, mode="nearest")[0] > 0.5

    # 1. Foreground midpoint advection + masked Newton pullback at t = 0.5 (exact symmetric pair!)
    # Forward-splat seeding finds fast movers even when |0.5 * v| >> mover width and v_fg is
    # owner-masked (0 outside fg_mask_a / fg_mask_b).
    src_fg_a = fga & vala & fin_fa
    src_fg_b = fgb & valb & fin_fb
    pfa_x, pfa_y, sup_fg_a = _advect_fg_newton(vfa, src_fg_a, 0.5)
    pfb_x, pfb_y, sup_fg_b = _advect_fg_newton(vfb, src_fg_b, 0.5)
    vfa_at = _bil_cells_masked(vfa, src_fg_a, pfa_x, pfa_y)
    vfb_at = _bil_cells_masked(vfb, src_fg_b, pfb_x, pfb_y)

    ok_fg_a = (
        sup_fg_a
        & _in_bounds(pfa_x, pfa_y)
        & _sample_bool(src_fg_a, pfa_x, pfa_y)
    )
    ok_fg_b = (
        sup_fg_b
        & _in_bounds(pfb_x, pfb_y)
        & _sample_bool(src_fg_b, pfb_x, pfb_y)
    )
    if use_fb_check:
        # Check whether pfa lands consistently on fg in B and pfb lands consistently on fg in A
        # only when gating BOTH vs one-sided visibility (keeping A_ONLY / B_ONLY intact).
        pfa_to_b_x, pfa_to_b_y = pfa_x + vfa_at[0], pfa_y + vfa_at[1]
        pfb_to_a_x, pfb_to_a_y = pfb_x + vfb_at[0], pfb_y + vfb_at[1]
        fb_err_ab = (vfa_at + _bil_cells_masked(vfb, src_fg_b, pfa_to_b_x, pfa_to_b_y)).norm(dim=0)
        fb_err_ba = (vfb_at + _bil_cells_masked(vfa, src_fg_a, pfb_to_a_x, pfb_to_a_y)).norm(dim=0)
        tol_ab = _FB_TOL_BASE + _FB_TOL_REL * vfa_at.norm(dim=0)
        tol_ba = _FB_TOL_BASE + _FB_TOL_REL * vfb_at.norm(dim=0)
        # Gate BOTH by symmetric forward-backward consistency so conflicting crossing tracks demote
        # to PATCH_CLASS_NEITHER instead of collapsing midpoint velocity to zero (keeping A_ONLY / B_ONLY intact).
        fg_agree = (fb_err_ab <= tol_ab) & (fb_err_ba <= tol_ba)
        n_fg_disagree = int((ok_fg_a & ok_fg_b & (~fg_agree)).sum().item())
        fg_both = ok_fg_a & ok_fg_b & fg_agree
        fg_only_a = ok_fg_a & (~ok_fg_b)
        fg_only_b = (~ok_fg_a) & ok_fg_b
    else:
        n_fg_disagree = 0
        fg_both = ok_fg_a & ok_fg_b
        fg_only_a = ok_fg_a & (~ok_fg_b)
        fg_only_b = (~ok_fg_a) & ok_fg_b

    cls_fg = torch.full((H, W), PATCH_CLASS_NEITHER, dtype=torch.uint8, device=dev)
    cls_fg = torch.where(fg_only_a, torch.full_like(cls_fg, PATCH_CLASS_A_ONLY), cls_fg)
    cls_fg = torch.where(fg_only_b, torch.full_like(cls_fg, PATCH_CLASS_B_ONLY), cls_fg)
    cls_fg = torch.where(fg_both, torch.full_like(cls_fg, PATCH_CLASS_BOTH), cls_fg)

    # Exact skew-symmetric midpoint fg velocity: swapping (vfa <-> vfb) negates v_fg_mid 0.0 ULP!
    # Zero strictly on PATCH_CLASS_NEITHER so non-visible / non-finite cells never carry stray flow.
    v_fg_sym = 0.5 * (vfa_at - vfb_at)
    v_fg_mid = torch.where(
        fg_both[None],
        v_fg_sym,
        torch.where(
            fg_only_a[None],
            vfa_at,
            torch.where(fg_only_b[None], -vfb_at, torch.zeros_like(v_fg_sym)),
        ),
    )

    # 2. Background midpoint inversion at t = 0.5 (exact symmetric pair!)
    # Pass raw flow so _invert_motion_newton masks out true NaN/Inf cells instead of pre-zeroed 0.0.
    pba_x, pba_y, sup_bg_a = _invert_motion_newton(vba_raw, 0.5)
    pbb_x, pbb_y, sup_bg_b = _invert_motion_newton(vbb_raw, 0.5)
    vba_at = torch.where(
        sup_bg_a[None],
        _bil_cells_masked(vba, fin_ba, pba_x, pba_y),
        torch.zeros_like(vba),
    )
    vbb_at = torch.where(
        sup_bg_b[None],
        _bil_cells_masked(vbb, fin_bb, pbb_x, pbb_y),
        torch.zeros_like(vbb),
    )

    # Background at midpoint x_m is visible in A iff Newton converged cleanly on finite support,
    # pba is in-bounds, valid, finite, AND NOT covered by fg_A (symmetrically for B).
    ok_bg_a = (
        sup_bg_a
        & _in_bounds(pba_x, pba_y)
        & (~_sample_bool(fga, pba_x, pba_y))
        & _sample_bool(vala, pba_x, pba_y)
        & _sample_bool(fin_ba, pba_x, pba_y)
    )
    ok_bg_b = (
        sup_bg_b
        & _in_bounds(pbb_x, pbb_y)
        & (~_sample_bool(fgb, pbb_x, pbb_y))
        & _sample_bool(valb, pbb_x, pbb_y)
        & _sample_bool(fin_bb, pbb_x, pbb_y)
    )

    bg_both = ok_bg_a & ok_bg_b
    bg_only_a = ok_bg_a & (~ok_bg_b)
    bg_only_b = (~ok_bg_a) & ok_bg_b

    cls_bg = torch.full((H, W), PATCH_CLASS_NEITHER, dtype=torch.uint8, device=dev)
    cls_bg = torch.where(bg_only_a, torch.full_like(cls_bg, PATCH_CLASS_A_ONLY), cls_bg)
    cls_bg = torch.where(bg_only_b, torch.full_like(cls_bg, PATCH_CLASS_B_ONLY), cls_bg)
    cls_bg = torch.where(bg_both, torch.full_like(cls_bg, PATCH_CLASS_BOTH), cls_bg)

    v_bg_sym = 0.5 * (vba_at - vbb_at)
    v_bg_mid = torch.where(
        bg_both[None],
        v_bg_sym,
        torch.where(
            bg_only_a[None],
            vba_at,
            torch.where(bg_only_b[None], -vbb_at, torch.zeros_like(v_bg_sym)),
        ),
    )

    fg_mid_mask = cls_fg != PATCH_CLASS_NEITHER
    return PatchLockPair(
        H=H,
        W=W,
        cls_fg=cls_fg,
        cls_bg=cls_bg,
        v_fg_mid=v_fg_mid,
        v_bg_mid=v_bg_mid,
        fg_mid_mask=fg_mid_mask,
        diagnostics={
            "fg_both_cells": int((cls_fg == PATCH_CLASS_BOTH).sum().item()),
            "fg_a_only_cells": int((cls_fg == PATCH_CLASS_A_ONLY).sum().item()),
            "fg_b_only_cells": int((cls_fg == PATCH_CLASS_B_ONLY).sum().item()),
            "bg_both_cells": int((cls_bg == PATCH_CLASS_BOTH).sum().item()),
            "bg_a_only_cells": int((cls_bg == PATCH_CLASS_A_ONLY).sum().item()),
            "bg_b_only_cells": int((cls_bg == PATCH_CLASS_B_ONLY).sum().item()),
            "bg_neither_cells": int((cls_bg == PATCH_CLASS_NEITHER).sum().item()),
            "fg_fb_disagree_cells": n_fg_disagree,
            "bg_newton_invalid_a_cells": int((~sup_bg_a).sum().item()),
            "bg_newton_invalid_b_cells": int((~sup_bg_b).sum().item()),
            "n_nonfinite_v_fg_a": int((~fin_fa).sum().item()),
            "n_nonfinite_v_fg_b": int((~fin_fb).sum().item()),
            "n_nonfinite_v_bg_a": int((~fin_ba).sum().item()),
            "n_nonfinite_v_bg_b": int((~fin_bb).sum().item()),
        },
    )


def resolve_patch_lock_at_s(pair: PatchLockPair, s: float) -> PatchLockMoment:
    """Resolve locked source frame (0=A, 1=B) and fetch coords at shown moment s in [0, 1].

    Guarantees:
      - s == 0.0: exact untouched frame A (passthrough=True).
      - s == 1.0: exact untouched frame B (passthrough=True).
      - s in (0, 1): strictly one source frame per patch (zero A+B blending), at most 1 flip
        at s=0.5, and bit-exact (0.0 ULP) mirror symmetry under (A <-> B, s <-> 1 - s) for s != 0.5.
    """
    s_f = float(s)
    if s_f < 0.0 or s_f > 1.0 or not math.isfinite(s_f):
        raise ValueError(f"s must be finite in [0, 1], got {s}")

    H, W = pair.H, pair.W
    dev = pair.cls_fg.device
    x_id, y_id = _cell_centers(H, W, dev)

    # Exact film frames untouched bit-for-bit
    if s_f == 0.0:
        return PatchLockMoment(
            s=0.0,
            frame_choice=torch.zeros((H, W), dtype=torch.int64, device=dev),
            src_coords=torch.stack([x_id, y_id], dim=0),
            layer_class=torch.full((H, W), PATCH_CLASS_A_ONLY, dtype=torch.uint8, device=dev),
            fg_shown=pair.fg_mid_mask.clone(),
            neither_mask=torch.zeros((H, W), dtype=torch.bool, device=dev),
            passthrough=True,
            zero_blend=True,
        )
    if s_f == 1.0:
        return PatchLockMoment(
            s=1.0,
            frame_choice=torch.ones((H, W), dtype=torch.int64, device=dev),
            src_coords=torch.stack([x_id, y_id], dim=0),
            layer_class=torch.full((H, W), PATCH_CLASS_B_ONLY, dtype=torch.uint8, device=dev),
            fg_shown=pair.fg_mid_mask.clone(),
            neither_mask=torch.zeros((H, W), dtype=torch.bool, device=dev),
            passthrough=True,
            zero_blend=True,
        )

    # Exact skew-symmetric offset dt from midpoint t=0.5:
    # In IEEE-754 float64, (0.2 - 0.5) = -0.30000000000000004 and (0.8 - 0.5) = +0.30000000000000004
    # are exact sign-bit negations, and casting to float32 preserves exact negation (-0.3000000119 vs
    # +0.3000000119) so dt * v_mid is 0.0-ULP bit-identical under (A <-> B, s <-> 1 - s)!
    dt = float(s_f - 0.5)

    # Map shown coordinates x_s back to midpoint t=0.5 for both fg and bg layers.
    # Foreground uses forward-splat-seeded masked Newton so fast movers shifting > width
    # advect accurately to x_0 + s * v_fg instead of trapping inside the t=0.5 silhouette.
    # Under (A <-> B, s <-> 1-s): dt -> -dt and v_mid -> -v_mid, so dt * v_mid is 0.0-ULP invariant!
    xm_fg, ym_fg, sup_fg = _advect_fg_newton(pair.v_fg_mid, pair.fg_mid_mask, dt)
    xm_bg, ym_bg, sup_bg = _invert_motion_newton(pair.v_bg_mid, dt)

    ins_fg = sup_fg & (xm_fg >= 0.0) & (xm_fg < float(W)) & (ym_fg >= 0.0) & (ym_fg < float(H))
    cls_fg_s = _bil_cells(pair.cls_fg.float()[None], xm_fg, ym_fg, mode="nearest")[0].to(torch.uint8)
    cls_bg_s = torch.where(
        sup_bg,
        _bil_cells(pair.cls_bg.float()[None], xm_bg, ym_bg, mode="nearest")[0].to(torch.uint8),
        torch.full((H, W), PATCH_CLASS_NEITHER, dtype=torch.uint8, device=dev),
    )

    fg_shown = ins_fg & (cls_fg_s != PATCH_CLASS_NEITHER)
    layer_cls = torch.where(fg_shown, cls_fg_s, cls_bg_s)

    # Binary pair-locked source frame selection (ZERO A+B blending!)
    default_frame = 0 if s_f <= 0.5 else 1
    fr_default = torch.full((H, W), default_frame, dtype=torch.int64, device=dev)
    frame_choice = torch.where(
        layer_cls == PATCH_CLASS_A_ONLY,
        torch.zeros_like(fr_default),
        torch.where(layer_cls == PATCH_CLASS_B_ONLY, torch.ones_like(fr_default), fr_default),
    )

    # Fetch coordinates in the chosen film frame:
    # A (0): x_m - 0.5 * v_mid(x_m); B (1): x_m + 0.5 * v_mid(x_m).
    # Masked bilinear sampling on pair.v_fg_mid prevents zero-velocity bleed at mover boundaries.
    # Under (A <-> B, s <-> 1-s), frame_choice flips 0 <-> 1 and v_mid -> -v_mid,
    # so src_coords is 0.0-ULP bit-for-bit identical!
    v_fg_at = _bil_cells_masked(pair.v_fg_mid, pair.fg_mid_mask, xm_fg, ym_fg)
    v_bg_at = torch.where(
        sup_bg[None],
        _bil_cells(pair.v_bg_mid, xm_bg, ym_bg),
        torch.zeros_like(pair.v_bg_mid),
    )
    xm = torch.where(fg_shown, xm_fg, xm_bg)
    ym = torch.where(fg_shown, ym_fg, ym_bg)
    vm_x = torch.where(fg_shown, v_fg_at[0], v_bg_at[0])
    vm_y = torch.where(fg_shown, v_fg_at[1], v_bg_at[1])

    sign_b = torch.where(frame_choice == 1, torch.full_like(xm, 0.5), torch.full_like(xm, -0.5))
    src_x = xm + sign_b * vm_x
    src_y = ym + sign_b * vm_y
    neither_mask = layer_cls == PATCH_CLASS_NEITHER

    return PatchLockMoment(
        s=s_f,
        frame_choice=frame_choice,
        src_coords=torch.stack([src_x, src_y], dim=0),
        layer_class=layer_cls,
        fg_shown=fg_shown,
        neither_mask=neither_mask,
        passthrough=False,
        zero_blend=True,
    )


def fetch_patch_lock_single_frame(
    frame_a: torch.Tensor,
    frame_b: torch.Tensor,
    moment: PatchLockMoment,
) -> torch.Tensor:
    """Fetch 100% single-frame pixels from frame_a or frame_b according to PatchLockMoment (zero A+B blend)."""
    if frame_a.shape != frame_b.shape:
        raise ValueError(f"frame_a {tuple(frame_a.shape)} != frame_b {tuple(frame_b.shape)}")
    if moment.passthrough:
        return frame_a.clone() if moment.s == 0.0 else frame_b.clone()

    squeeze_ch = frame_a.ndim == 2
    fa = frame_a[None] if squeeze_ch else frame_a
    fb = frame_b[None] if squeeze_ch else frame_b
    H_img, W_img = int(fa.shape[-2]), int(fa.shape[-1])
    H_c, W_c = int(moment.frame_choice.shape[-2]), int(moment.frame_choice.shape[-1])

    if (H_img, W_img) == (H_c, W_c):
        fr_img = moment.frame_choice
        sx, sy = moment.src_coords[0], moment.src_coords[1]
    else:
        scale_y = float(H_img) / float(H_c)
        scale_x = float(W_img) / float(W_c)
        fr_img = Fn.interpolate(
            moment.frame_choice[None, None].float(), size=(H_img, W_img), mode="nearest"
        )[0, 0].long()
        sx = Fn.interpolate(
            moment.src_coords[0:1][None], size=(H_img, W_img), mode="bilinear", align_corners=False
        )[0, 0] * scale_x
        sy = Fn.interpolate(
            moment.src_coords[1:2][None], size=(H_img, W_img), mode="bilinear", align_corners=False
        )[0, 0] * scale_y

    samp_a = _bil_cells(fa.float(), sx, sy)
    samp_b = _bil_cells(fb.float(), sx, sy)
    # Strictly binary per-patch frame select (0 or 1) — NEVER blends A and B!
    out = torch.where((fr_img == 0)[None], samp_a, samp_b)
    return out[0] if squeeze_ch else out


def measure_patch_lock_flips(
    pair: PatchLockPair,
    moments: Sequence[float] = (0.2, 0.4, 0.5, 0.6, 0.8),
) -> Dict[str, Any]:
    """Measure source-frame flip counts across a sequence of shown moments (e.g. 0.2..0.8)."""
    if len(moments) < 2:
        raise ValueError("moments must contain at least 2 timestamps")
    resolved = [resolve_patch_lock_at_s(pair, float(s_m)) for s_m in moments]
    choices = torch.stack([r.frame_choice for r in resolved], dim=0)  # (T, H, W)
    # Verify strictly binary {0, 1} source choice (zero blending)
    strictly_binary = bool(((choices == 0) | (choices == 1)).all().item())
    step_flips = (choices[1:] != choices[:-1]).to(torch.int64)  # (T-1, H, W)
    flips_per_cell = step_flips.sum(dim=0)

    # Also compute exact Lagrangian flips per midpoint material patch (strictly <= 1 by class lock)
    s_t = torch.tensor([float(m) for m in moments], device=pair.cls_fg.device)
    lag_bg_flips = torch.where(
        (pair.cls_bg == PATCH_CLASS_A_ONLY) | (pair.cls_bg == PATCH_CLASS_B_ONLY),
        torch.zeros_like(flips_per_cell),
        torch.full_like(
            flips_per_cell,
            int(((s_t[1:] > 0.5) != (s_t[:-1] > 0.5)).sum().item()),
        ),
    )
    lag_fg_flips = torch.where(
        (pair.cls_fg == PATCH_CLASS_A_ONLY) | (pair.cls_fg == PATCH_CLASS_B_ONLY),
        torch.zeros_like(flips_per_cell),
        torch.full_like(
            flips_per_cell,
            int(((s_t[1:] > 0.5) != (s_t[:-1] > 0.5)).sum().item()),
        ),
    )

    return {
        "moments": tuple(float(m) for m in moments),
        "strictly_binary_source": strictly_binary,
        "flips_per_cell": flips_per_cell,
        "max_flips_eulerian": int(flips_per_cell.max().item()),
        "max_flips_lagrangian_bg": int(lag_bg_flips.max().item()),
        "max_flips_lagrangian_fg": int(lag_fg_flips.max().item()),
        "multi_flip_cells": int((flips_per_cell > 1).sum().item()),
        "flip_pct_by_step": [100.0 * float(step_flips[i].float().mean().item()) for i in range(len(moments) - 1)],
    }


# ==============================================================================
# Item 7: `rim_ramp` — Analytic Motion-Blur + Front-Optical-Blur Soft Rim Width
# ==============================================================================
# Exact physical & contract constants:
#   - Default shutter duty tau = 0.5 (180-deg cinema shutter = ops.PLAIN_D0["shut"]).
#   - Static optical PSF half-width w_psf = 0.75 full-res px (half of 1.5-px Nyquist/L12 floor).
#   - Maximum rim half-width w_max = 16.0 full-res px (matches station6_drawing.py L12 cap).
#   - Outline normal smoothing scale sigma_n = 2.0 full-res px (= 1 half-res cell, the Nyquist
#     anti-aliasing scale of the 2x full-res binary silhouette): cuts 1-px binary staircase
#     protrusion normal tilt 1/(sqrt(2*pi*e)*sigma^2) by 4x (<4 deg) while keeping straight edges exact.
RIM_DEFAULT_SHUTTER_TAU: float = 0.5
RIM_DEFAULT_W_PSF_PX: float = 0.75
RIM_MAX_HALF_WIDTH_PX: float = 16.0
RIM_L12_STATIC_FLOOR_PX: float = 1.5
RIM_TILE_SIZE_PX: int = 16
RIM_NORMAL_SIGMA_PX: float = 2.0


@dataclass
class ShutterCalibrationResult:
    """Calibrated shutter duty fraction tau in [0, 1] with explicit provenance (Rule 4)."""

    tau: float
    source: str                      # "fast_objects_streaks" | "rim_gradient" | "default_180deg"
    n_samples: int
    used_default_fallback: bool


@dataclass
class RimRampResult:
    """Output of Item 7 (`rim_ramp`): analytic rim width, soft alpha ramp, and L12 comparison."""

    effective_width: torch.Tensor     # (H4, W4) float32 final non-doubled rim half-width (full-res px)
    motion_width: torch.Tensor        # (H4, W4) float32 0.5 * tau * |dv . n| + w_psf
    optical_width: torch.Tensor       # (H4, W4) float32 front-object optical blur half-width
    l12_baseline_width: torch.Tensor  # (H4, W4) float32 exact L12 baseline half-width for comparison
    signed_dist: torch.Tensor         # (H4, W4) float32 Euclidean signed distance d_n (+ inside fg)
    normal: torch.Tensor              # (2, H4, W4) float32 unit outline normal pointing into fg
    alpha_ramp: torch.Tensor          # (H4, W4) float32 smooth analytic ramp clamp(0.5 + d_n/(2*w), 0, 1)
    alpha_l12_box: Optional[torch.Tensor]  # (H4, W4) float32 L12 discrete {2,4,8,16} box-blur G (when compared)
    outline_tile_mask: torch.Tensor   # (H4, W4) bool active outline-tile working band
    outline_tile_share_pct: float
    width_mode: str                   # "replace" | "envelope" | "compare_l12"
    tau_used: float
    tau_source: str
    card_form: str = RULE_SPECS["rim_ramp"].card_form
    card_ms_est: float = RULE_SPECS["rim_ramp"].card_ms_est
    card_ms_basis: str = RULE_SPECS["rim_ramp"].card_ms_basis
    diagnostics: Dict[str, Any] = field(default_factory=dict)


def calibrate_shutter_tau(
    *,
    fast_objects_streaks: Optional[Sequence[Tuple[float, float]]] = None,
    rim_alpha_grad_along_v: Optional[torch.Tensor] = None,
    rim_delta_v_norm: Optional[torch.Tensor] = None,
    default_tau: float = RIM_DEFAULT_SHUTTER_TAU,
) -> ShutterCalibrationResult:
    """Calibrate shutter duty fraction tau in [0, 1] from fast_objects streaks or high-SNR rims.

    Matches `FastObjectTrajectory.cpp:779-851` when `fast_objects_streaks` is supplied as
    `(streak_len_px, speed_px_per_frame)` samples: `tau = median(clamp(L_est / speed, 0, 1))`.
    Falls back visibly to `default_tau` (0.5 = 180-deg cinema shutter) when no valid samples exist.
    """
    if not math.isfinite(default_tau) or default_tau < 0.0 or default_tau > 1.0:
        raise ValueError(f"default_tau must be finite in [0, 1], got {default_tau}")
    if fast_objects_streaks is not None:
        vals: List[float] = []
        for streak_len, speed_px in fast_objects_streaks:
            L = float(streak_len)
            spd = float(speed_px)
            if math.isfinite(L) and math.isfinite(spd) and L > 1e-3 and spd > 1e-3:
                vals.append(min(max(L / spd, 0.0), 1.0))
        if vals:
            vals.sort()
            m = len(vals)
            med = vals[m // 2] if (m & 1) == 1 else 0.5 * (vals[m // 2 - 1] + vals[m // 2])
            if med > 1e-3:
                return ShutterCalibrationResult(
                    tau=float(med),
                    source="fast_objects_streaks",
                    n_samples=m,
                    used_default_fallback=False,
                )

    if rim_alpha_grad_along_v is not None and rim_delta_v_norm is not None:
        if rim_alpha_grad_along_v.shape != rim_delta_v_norm.shape:
            raise ValueError(
                f"rim_alpha_grad_along_v shape {tuple(rim_alpha_grad_along_v.shape)} != "
                f"rim_delta_v_norm shape {tuple(rim_delta_v_norm.shape)}"
            )
        g = rim_alpha_grad_along_v.float().abs()
        dv = rim_delta_v_norm.float().abs()
        # Sweep 5.3: |grad(alpha) . v_hat|^{-1} / ||dv|| = L_eff / ||dv|| = tau
        valid = torch.isfinite(g) & torch.isfinite(dv) & (g > 1e-3) & (dv >= 1.0)
        if bool(valid.any()):
            raw_tau = (1.0 / (g[valid] * dv[valid])).clamp(0.0, 1.0)
            med_t = float(torch.median(raw_tau).item())
            if med_t > 1e-3:
                return ShutterCalibrationResult(
                    tau=med_t,
                    source="rim_gradient",
                    n_samples=int(valid.sum().item()),
                    used_default_fallback=False,
                )

    return ShutterCalibrationResult(
        tau=float(min(max(default_tau, 0.0), 1.0)),
        source="default_180deg",
        n_samples=0,
        used_default_fallback=True,
    )


def _bounded_euclidean_nearest(
    seed_mask: torch.Tensor,
    max_radius: int,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Exact 2D Euclidean distance transform + nearest-seed coordinates capped at `max_radius`.

    Pure PyTorch 2-pass separable exact Euclidean Voronoi / feature transform (zero SciPy/OpenCV).
    Returns `(dist, near_y, near_x, has_seed)`.
    """
    H, W = int(seed_mask.shape[0]), int(seed_mask.shape[1])
    dev = seed_mask.device
    inf_val = float((max_radius + 2) * (max_radius + 2) * 2)
    yy, xx = torch.meshgrid(
        torch.arange(H, dtype=torch.int64, device=dev),
        torch.arange(W, dtype=torch.int64, device=dev),
        indexing="ij",
    )
    d2 = torch.where(
        seed_mask,
        torch.zeros((H, W), dtype=torch.float32, device=dev),
        torch.full((H, W), inf_val, dtype=torch.float32, device=dev),
    )

    # Pass 1: horizontal 1D squared distance transform + nearest source x
    d2_pad_x = Fn.pad(d2[None, None], (max_radius, max_radius, 0, 0), mode="constant", value=inf_val)[0, 0]
    best_x = d2.clone()
    near_x1 = xx.clone()
    for dx in range(-max_radius, max_radius + 1):
        if dx == 0:
            continue
        cand = d2_pad_x[:, max_radius + dx : max_radius + dx + W] + float(dx * dx)
        better = cand < best_x
        best_x = torch.where(better, cand, best_x)
        near_x1 = torch.where(better, (xx + dx).clamp(0, max(W - 1, 0)), near_x1)

    # Pass 2: vertical 1D squared distance transform + nearest source (y, x)
    bx_pad_y = Fn.pad(best_x[None, None], (0, 0, max_radius, max_radius), mode="constant", value=inf_val)[0, 0]
    if H > 0:
        nx_pad_y = torch.cat(
            [near_x1[:1, :].expand(max_radius, W), near_x1, near_x1[-1:, :].expand(max_radius, W)],
            dim=0,
        )
    else:
        nx_pad_y = near_x1
    best_xy = best_x.clone()
    near_y = yy.clone()
    near_x = near_x1.clone()
    for dy in range(-max_radius, max_radius + 1):
        if dy == 0:
            continue
        cand = bx_pad_y[max_radius + dy : max_radius + dy + H, :] + float(dy * dy)
        better = cand < best_xy
        best_xy = torch.where(better, cand, best_xy)
        near_y = torch.where(better, (yy + dy).clamp(0, max(H - 1, 0)), near_y)
        near_x = torch.where(better, nx_pad_y[max_radius + dy : max_radius + dy + H, :], near_x)

    has_seed = best_xy < inf_val
    dist = torch.sqrt(best_xy.clamp(min=0.0)).clamp(max=float(max_radius + 1))
    return dist, near_y, near_x, has_seed


def _bounded_euclidean_dist(seed_mask: torch.Tensor, max_radius: int) -> torch.Tensor:
    """Exact 2D Euclidean distance transform to True pixels in `seed_mask`, capped at `max_radius`."""
    dist, _, _, _ = _bounded_euclidean_nearest(seed_mask, max_radius)
    return dist


def compute_l12_baseline_rim_width(
    v_front_full: torch.Tensor,
    shutter_tau: float = RIM_DEFAULT_SHUTTER_TAU,
) -> torch.Tensor:
    """Exact L12 rim half-width formula from station6_drawing.py:199 for direct comparison.

    In station6_drawing.py: `h = clamp(1.5 + ||m_half|| * shut, max=16.0)`,
    where `m_half = 0.5 * v_front_full` (half-res px/frame) and `shut = 0.5`.
    """
    vf = v_front_full.to(dtype=torch.float32)
    fin = torch.isfinite(vf[0]) & torch.isfinite(vf[1])
    vf_c = torch.where(fin[None], vf, torch.zeros_like(vf))
    m_half_norm = 0.5 * vf_c.norm(dim=0)
    return (RIM_L12_STATIC_FLOOR_PX + m_half_norm * float(shutter_tau)).clamp(max=RIM_MAX_HALF_WIDTH_PX)


def _compute_l12_discrete_box_alpha(fg_mask: torch.Tensor, h_l12: torch.Tensor) -> torch.Tensor:
    """Reproduce station6_drawing.py:200-207 discrete {2,4,8,16} box-blur soft share G."""
    g4 = fg_mask.float()
    G = torch.zeros_like(g4)
    for r_b, lo_, hi_ in ((2, 0.0, 3.0), (4, 3.0, 6.0), (8, 6.0, 12.0), (16, 12.0, 99.0)):
        box = Fn.avg_pool2d(Fn.pad(g4[None, None], (r_b,) * 4, mode="replicate"), 2 * r_b + 1, 1)[0, 0]
        G = torch.where((h_l12 >= lo_) & (h_l12 < hi_), box, G)
    return G


def compute_rim_ramp(
    fg_mask: torch.Tensor,
    v_front_full: torch.Tensor,
    v_back_full: torch.Tensor,
    *,
    tau: Optional[float] = None,
    fast_objects_streaks: Optional[Sequence[Tuple[float, float]]] = None,
    w_psf: float = RIM_DEFAULT_W_PSF_PX,
    w_opt_front: Optional[Union[float, torch.Tensor]] = None,
    w_max: float = RIM_MAX_HALF_WIDTH_PX,
    width_mode: str = "replace",
    l12_width_override: Optional[torch.Tensor] = None,
    empirical_alpha: Optional[torch.Tensor] = None,
    high_snr_mask: Optional[torch.Tensor] = None,
) -> RimRampResult:
    """Item 7 (`rim_ramp`): Analytic soft rim width from |dv . n| + optional front optical blur.

    Formula:
        w = clamp(max(0.5 * tau * |Delta_v . n| + w_psf, w_opt_front), w_psf, w_max)
        alpha_ramp = clamp(0.5 + d_n / (2 * w), 0, 1)

    Non-doubling guarantee vs L12:
        - `width_mode == "replace"` (default): uses `w` directly in place of L12's rim width.
        - `width_mode == "envelope"`: uses `max(w, w_l12)` (strictly non-additive, never doubles).
        - `width_mode == "compare_l12"`: returns `w` as `effective_width` and also computes L12's
          discrete box-blur `alpha_l12_box` and direct ratio/margin diagnostics.
    """
    if fg_mask.ndim != 2:
        raise ValueError(f"fg_mask must be 2D (H4, W4), got {tuple(fg_mask.shape)}")
    H, W = int(fg_mask.shape[0]), int(fg_mask.shape[1])
    if v_front_full.shape != (2, H, W) or v_back_full.shape != (2, H, W):
        raise ValueError(f"v_front_full and v_back_full must have shape (2, {H}, {W})")
    if width_mode not in ("replace", "envelope", "compare_l12"):
        raise ValueError(f"Invalid width_mode {width_mode!r}; expected 'replace', 'envelope', or 'compare_l12'")
    if not math.isfinite(w_psf) or not math.isfinite(w_max) or w_psf <= 0.0 or w_max < w_psf:
        raise ValueError(f"Require finite 0 < w_psf <= w_max, got w_psf={w_psf}, w_max={w_max}")
    if l12_width_override is not None and l12_width_override.shape != (H, W):
        raise ValueError(f"l12_width_override shape {tuple(l12_width_override.shape)} != {(H, W)}")
    if empirical_alpha is not None and empirical_alpha.shape != (H, W):
        raise ValueError(f"empirical_alpha shape {tuple(empirical_alpha.shape)} != {(H, W)}")
    if high_snr_mask is not None and high_snr_mask.shape != (H, W):
        raise ValueError(f"high_snr_mask shape {tuple(high_snr_mask.shape)} != {(H, W)}")

    dev = fg_mask.device
    fg = fg_mask.to(device=dev).bool()
    vf_raw = v_front_full.to(device=dev, dtype=torch.float32)
    vb_raw = v_back_full.to(device=dev, dtype=torch.float32)
    fin_vf = torch.isfinite(vf_raw[0]) & torch.isfinite(vf_raw[1])
    fin_vb = torch.isfinite(vb_raw[0]) & torch.isfinite(vb_raw[1])
    n_nonfinite_motion_px = int((~(fin_vf & fin_vb)).sum().item())
    vf = torch.where(fin_vf[None], vf_raw, torch.zeros_like(vf_raw))
    vb = torch.where(fin_vb[None], vb_raw, torch.zeros_like(vb_raw))

    # Calibrate or validate shutter duty fraction tau
    if tau is not None:
        tau_f = float(tau)
        if not math.isfinite(tau_f) or tau_f < 0.0 or tau_f > 1.0:
            raise ValueError(f"tau must be finite in [0, 1], got {tau}")
        tau_source = "explicit"
    else:
        cal = calibrate_shutter_tau(fast_objects_streaks=fast_objects_streaks)
        tau_f = cal.tau
        tau_source = cal.source

    # Outline tile mask (16x16 tiles containing any fg/bg boundary, dilated by ceil(w_max / 16) tiles
    # so large w_max > 16 px never truncates the soft rim ramp prematurely).
    fg_f = fg.float()
    dil1 = Fn.max_pool2d(fg_f[None, None], 3, 1, 1)[0, 0] > 0.5
    ero1 = -Fn.max_pool2d(-fg_f[None, None], 3, 1, 1)[0, 0] > 0.5
    boundary = dil1 ^ ero1
    rad_i = int(math.ceil(w_max))
    # Coarse tile activation mask (16x16 tiles around outline)
    tile_pad_h = (RIM_TILE_SIZE_PX - (H % RIM_TILE_SIZE_PX)) % RIM_TILE_SIZE_PX
    tile_pad_w = (RIM_TILE_SIZE_PX - (W % RIM_TILE_SIZE_PX)) % RIM_TILE_SIZE_PX
    bnd_pad = Fn.pad(boundary.float()[None, None], (0, tile_pad_w, 0, tile_pad_h), mode="constant", value=0.0)
    tile_any = Fn.max_pool2d(bnd_pad, RIM_TILE_SIZE_PX, RIM_TILE_SIZE_PX) > 0.5
    tile_rad = max(1, int(math.ceil(float(w_max) / float(RIM_TILE_SIZE_PX))))
    tile_any = Fn.max_pool2d(tile_any.float(), 2 * tile_rad + 1, 1, tile_rad) > 0.5
    outline_tile_mask = (
        tile_any.repeat_interleave(RIM_TILE_SIZE_PX, dim=-2)
        .repeat_interleave(RIM_TILE_SIZE_PX, dim=-1)[0, 0, :H, :W]
    )
    outline_tile_share_pct = 100.0 * float(outline_tile_mask.float().mean().item())

    # Exact 2D Euclidean signed distance d_n (positive inside fg, negative outside, +/-0.5 across boundary)
    # AND exact nearest-seed coordinates for symmetric propagation of owner-masked foreground/background fields.
    # Pad EDT radius by the exact Gaussian derivative kernel half-width so Eikonal normal grad(d_n)
    # stays exact unit length across the entire [-w_max, +w_max] rim band (never hitting EDT saturation).
    g0, g1, _, _, _ = _gaussian_deriv_kernels_1d(RIM_NORMAL_SIGMA_PX, dev)
    normal_kernel_rad = int(g0.numel() // 2)
    edt_rad = rad_i + normal_kernel_rad
    d_in_raw, bg_ny, bg_nx, has_bg_seed = _bounded_euclidean_nearest(~fg, edt_rad)
    d_out_raw, fg_ny, fg_nx, has_fg_seed = _bounded_euclidean_nearest(fg, edt_rad)
    d_in = d_in_raw - 0.5
    d_out = d_out_raw - 0.5
    signed_dist = torch.where(fg, d_in.clamp(min=0.0), -d_out.clamp(min=0.0))

    # Smooth unit outline normal n = grad(d_n) / ||grad(d_n)|| pointing strictly into foreground
    gx = _sep_conv2d(signed_dist, g1, g0)
    gy = _sep_conv2d(signed_dist, g0, g1)
    gnorm = torch.sqrt(gx * gx + gy * gy + _EPS_NUM)
    nx = gx / gnorm
    ny = gy / gnorm

    # Propagate owner-masked front velocity & optical blur cleanly across the outer rim (~fg) from the
    # exact nearest valid foreground pixel (and back velocity across the inner rim from nearest background)
    # so inner (d_n > 0) and outer (d_n < 0) soft transitions stay physically symmetric on 1D & 2D edges.
    has_fg_any = bool(fg.any().item())
    has_bg_any = bool((~fg).any().item())
    if has_fg_any and has_bg_any:
        if n_nonfinite_motion_px == 0:
            fg_ny_v, fg_nx_v, has_fg_v = fg_ny, fg_nx, has_fg_seed
            bg_ny_v, bg_nx_v, has_bg_v = bg_ny, bg_nx, has_bg_seed
        else:
            _, fg_ny_v, fg_nx_v, has_fg_v = _bounded_euclidean_nearest(fg & fin_vf, edt_rad)
            _, bg_ny_v, bg_nx_v, has_bg_v = _bounded_euclidean_nearest((~fg) & fin_vb, edt_rad)
        vf_ext = torch.where((fg | (~has_fg_v))[None], vf, vf[:, fg_ny_v, fg_nx_v])
        vb_ext = torch.where(((~fg) | (~has_bg_v))[None], vb, vb[:, bg_ny_v, bg_nx_v])
    else:
        vf_ext = vf
        vb_ext = vb

    # Normal-projected relative motion speed |Delta_v . n| (invariant to camera tracking & tangential motion!)
    dv = vf_ext - vb_ext
    dv_dot_n = (dv[0] * nx + dv[1] * ny).abs()

    motion_w = (0.5 * tau_f * dv_dot_n + float(w_psf)).clamp(min=float(w_psf), max=float(w_max))

    n_nonfinite_w_opt = 0
    if w_opt_front is None:
        opt_w = torch.zeros((H, W), dtype=torch.float32, device=dev)
    elif torch.is_tensor(w_opt_front):
        if w_opt_front.shape != (H, W):
            raise ValueError(f"w_opt_front shape {tuple(w_opt_front.shape)} != {(H, W)}")
        opt_raw = w_opt_front.to(device=dev, dtype=torch.float32)
        fin_opt = torch.isfinite(opt_raw)
        n_nonfinite_w_opt = int((~fin_opt).sum().item())
        opt_w = torch.where(fin_opt, opt_raw, torch.zeros_like(opt_raw)).clamp(min=0.0, max=float(w_max))
        if has_fg_any and has_bg_any:
            if n_nonfinite_w_opt == 0:
                fg_ny_o, fg_nx_o, has_fg_o = fg_ny, fg_nx, has_fg_seed
            else:
                _, fg_ny_o, fg_nx_o, has_fg_o = _bounded_euclidean_nearest(fg & fin_opt, edt_rad)
            opt_w = torch.where(fg | (~has_fg_o), opt_w, opt_w[fg_ny_o, fg_nx_o])
    else:
        opt_scalar = float(w_opt_front)
        if not math.isfinite(opt_scalar):
            raise ValueError(f"Scalar w_opt_front must be finite, got {w_opt_front}")
        opt_w = torch.full((H, W), max(0.0, min(opt_scalar, float(w_max))), dtype=torch.float32, device=dev)

    w_analytic = torch.maximum(motion_w, opt_w).clamp(min=float(w_psf), max=float(w_max))

    # Exact L12 baseline width for direct comparison & non-doubling enforcement
    n_nonfinite_l12_override = 0
    if l12_width_override is not None:
        l12_raw = l12_width_override.to(device=dev, dtype=torch.float32)
        fin_l12 = torch.isfinite(l12_raw)
        n_nonfinite_l12_override = int((~fin_l12).sum().item())
        w_l12 = torch.where(fin_l12, l12_raw, torch.full_like(l12_raw, float(w_psf))).clamp(
            min=float(w_psf), max=float(w_max)
        )
    else:
        w_l12 = compute_l12_baseline_rim_width(vf, shutter_tau=RIM_DEFAULT_SHUTTER_TAU)

    if width_mode == "envelope":
        w_eff = torch.maximum(w_analytic, w_l12)
    else:
        # Both "replace" and "compare_l12" use w_analytic directly (NEVER adds/stacks w_l12!)
        w_eff = w_analytic

    # Smooth analytic ramp: alpha_ramp = clamp(0.5 + d_n / (2 * w), 0, 1)
    alpha_ramp = (0.5 + signed_dist / (2.0 * w_eff.clamp(min=_EPS_NUM))).clamp(0.0, 1.0)
    # Outside active outline tiles, preserve exact binary interior/exterior
    alpha_ramp = torch.where(outline_tile_mask, alpha_ramp, fg_f)

    # Optional low-SNR handoff guard (Sweep 5.3: NEVER override high-SNR fine hair/edges!)
    if empirical_alpha is not None and high_snr_mask is not None:
        emp_raw = empirical_alpha.to(device=dev, dtype=torch.float32)
        emp_fin = torch.isfinite(emp_raw)
        emp = torch.where(emp_fin, emp_raw, alpha_ramp).clamp(0.0, 1.0)
        hi_snr = high_snr_mask.to(device=dev).bool() & emp_fin
        alpha_ramp = torch.where(hi_snr & outline_tile_mask, emp, alpha_ramp)

    alpha_l12_box = _compute_l12_discrete_box_alpha(fg, w_l12) if width_mode == "compare_l12" else None

    # Explicit non-doubling comparison diagnostics on boundary pixels
    bnd_any = bool(boundary.any().item())
    if bnd_any:
        mean_w_eff = float(w_eff[boundary].mean().item())
        mean_w_l12 = float(w_l12[boundary].mean().item())
        mean_stacked = float((w_analytic[boundary] + w_l12[boundary]).mean().item())
        max_non_doubling_violation = float((w_eff[boundary] - torch.maximum(w_analytic[boundary], w_l12[boundary])).clamp(min=0.0).max().item())
    else:
        mean_w_eff = 0.0
        mean_w_l12 = 0.0
        mean_stacked = 0.0
        max_non_doubling_violation = 0.0

    return RimRampResult(
        effective_width=w_eff,
        motion_width=motion_w,
        optical_width=opt_w,
        l12_baseline_width=w_l12,
        signed_dist=signed_dist,
        normal=torch.stack([nx, ny], dim=0),
        alpha_ramp=alpha_ramp,
        alpha_l12_box=alpha_l12_box,
        outline_tile_mask=outline_tile_mask,
        outline_tile_share_pct=outline_tile_share_pct,
        width_mode=width_mode,
        tau_used=tau_f,
        tau_source=tau_source,
        diagnostics={
            "mean_effective_width_at_outline": mean_w_eff,
            "mean_l12_width_at_outline": mean_w_l12,
            "mean_naive_stacked_width": mean_stacked,
            "max_non_doubling_violation": max_non_doubling_violation,
            "width_ratio_vs_l12": (mean_w_eff / mean_w_l12) if mean_w_l12 > _EPS_NUM else 1.0,
            "n_nonfinite_motion_px": n_nonfinite_motion_px,
            "n_nonfinite_w_opt_px": n_nonfinite_w_opt,
            "n_nonfinite_l12_override_px": n_nonfinite_l12_override,
            "tile_dilation_rad": tile_rad,
            "w_psf": float(w_psf),
            "w_max": float(w_max),
        },
    )


# ==============================================================================
# Entry #5: `rounds` (`1`, `2`, or `doubt_only`)
# ==============================================================================
VALID_ROUNDS_MODES: Tuple[str, ...] = ("1", "2", "doubt_only")


@dataclass
class RoundsResult:
    """Output of Entry #5 (`rounds`) orchestration helper."""

    output: Any
    rounds_mode: str                         # Canonical: "1" | "2" | "doubt_only"
    round2_invoked: bool
    doubt_share_pct: float                   # 0.0 for "1", 100.0 for "2", exact mask % for "doubt_only"
    active_doubt_mask: Optional[torch.Tensor]
    elapsed_r1_ms: float
    elapsed_r2_ms: float
    card_form: str = RULE_SPECS["rounds"].card_form
    card_ms_est: float = RULE_SPECS["rounds"].card_ms_est
    card_ms_basis: str = RULE_SPECS["rounds"].card_ms_basis
    diagnostics: Dict[str, Any] = field(default_factory=dict)


def normalize_rounds_mode(rounds_mode: Union[int, str]) -> str:
    """Normalize and validate Entry #5 rounds switch (strictly capped at 2 rounds)."""
    if isinstance(rounds_mode, bool):
        raise ValueError(f"rounds_mode must be 1, 2, or 'doubt_only', not bool {rounds_mode!r}")
    if isinstance(rounds_mode, int):
        if rounds_mode in (1, 2):
            return str(rounds_mode)
        raise ValueError(f"rounds_mode must stop at 2 rounds (1, 2, or 'doubt_only'), got {rounds_mode!r}")
    s = str(rounds_mode).strip().lower()
    if s in ("1", "2"):
        return s
    if s in ("doubt", "doubt_only"):
        return "doubt_only"
    raise ValueError(f"Invalid rounds_mode {rounds_mode!r}; valid modes are '1', '2', 'doubt_only'")


def build_doubt_mask(
    unsure_mask: Optional[torch.Tensor] = None,
    contradiction_mask: Optional[torch.Tensor] = None,
    outline_mask: Optional[torch.Tensor] = None,
) -> torch.Tensor:
    """Union of cells still unsure, contradicting, or at outlines (Claude Added 10:00)."""
    masks = [m.bool() for m in (unsure_mask, contradiction_mask, outline_mask) if m is not None]
    if not masks:
        raise ValueError("build_doubt_mask requires at least one non-None boolean mask")
    out = masks[0].clone()
    for m in masks[1:]:
        if m.shape != out.shape:
            raise ValueError(f"Doubt mask shapes do not match: {tuple(m.shape)} vs {tuple(out.shape)}")
        out = out | m
    return out


_IMMUTABLE_MERGE_SCALARS = (type(None), bool, int, float, str, bytes)


def _is_ops_owner_data(obj: Any) -> bool:
    """Return True iff `obj` is an instance of the real `ops.OwnerData` plain class."""
    return _OpsOwnerData is not None and isinstance(obj, _OpsOwnerData)


def _align_mask_to_tensor(mask_2d: torch.Tensor, target: torch.Tensor) -> torch.Tensor:
    """Broadcast/upscale/coarsen 2D boolean mask (Hm, Wm) to match target spatial shape (..., Ht, Wt)."""
    if mask_2d.ndim != 2:
        raise ValueError(f"doubt_mask must be 2D (H, W), got {tuple(mask_2d.shape)}")
    Hm, Wm = int(mask_2d.shape[0]), int(mask_2d.shape[1])
    if Hm <= 0 or Wm <= 0:
        raise ValueError(f"doubt_mask must be non-empty 2D (H>0, W>0), got {(Hm, Wm)}")
    if target.ndim < 2:
        raise ValueError(f"Cannot mask-merge 1D/scalar tensor of shape {tuple(target.shape)}")
    Ht, Wt = int(target.shape[-2]), int(target.shape[-1])
    if Ht <= 0 or Wt <= 0:
        raise ValueError(f"Cannot mask-merge empty spatial tensor of shape {tuple(target.shape)}")
    m = mask_2d.to(device=target.device).bool()
    if (Ht, Wt) == (Hm, Wm):
        m_sp = m
    elif Ht >= Hm and Wt >= Wm and Ht % Hm == 0 and Wt % Wm == 0:
        m_sp = m.repeat_interleave(Ht // Hm, dim=0).repeat_interleave(Wt // Wm, dim=1)
    elif Hm >= Ht and Wm >= Wt and Hm % Ht == 0 and Wm % Wt == 0 and (Hm // Ht) == (Wm // Wt):
        sy = Hm // Ht
        sx = Wm // Wt
        m_sp = m.reshape(Ht, sy, Wt, sx).any(dim=(1, 3))
    else:
        raise ValueError(
            f"Incompatible tensor spatial shape {(Ht, Wt)} for doubt_mask shape {(Hm, Wm)}"
        )
    while m_sp.ndim < target.ndim:
        m_sp = m_sp.unsqueeze(0)
    return m_sp


_NON_SPATIAL_CONTRACT_FIELDS = frozenset({"pairwise_order", "ej", "ek", "s", "q", "stiff_models"})
_COMPONENT_LABEL_FIELDS = frozenset({"D", "thing_map", "owner_id"})
_OWNER_LABEL_FIELD_ORDER: Tuple[str, ...] = ("D", "thing_map", "owner_id")


def _is_spatial_compatible(tensor: torch.Tensor, mask_2d: torch.Tensor) -> bool:
    """Return True iff `tensor` has spatial trailing dims matching `mask_2d` (1x, upsample, or isotropic coarse cell)."""
    if tensor.ndim < 2 or mask_2d.ndim != 2:
        return False
    Hm, Wm = int(mask_2d.shape[0]), int(mask_2d.shape[1])
    if Hm <= 0 or Wm <= 0:
        return False
    Ht, Wt = int(tensor.shape[-2]), int(tensor.shape[-1])
    if Ht <= 0 or Wt <= 0:
        return False
    if (Ht, Wt) == (Hm, Wm):
        return True
    if Ht >= Hm and Wt >= Wm and (Ht % Hm == 0) and (Wt % Wm == 0):
        return True
    if Hm >= Ht and Wm >= Wt and (Hm % Ht == 0) and (Wm % Wt == 0) and (Hm // Ht) == (Wm // Wt):
        return True
    return False


def _is_component_label_map_pair(t1: torch.Tensor, t2: torch.Tensor, mask_2d: torch.Tensor) -> bool:
    """Return True iff `(t1, t2)` is a spatial 2D non-negative integer component/thing label map pair."""
    if t1.ndim != 2 or t2.ndim != 2 or t1.shape != t2.shape:
        return False
    if t1.is_floating_point() or t1.dtype == torch.bool:
        return False
    if t2.is_floating_point() or t2.dtype == torch.bool:
        return False
    if not _is_spatial_compatible(t1, mask_2d):
        return False
    if t1.numel() == 0:
        return True
    return bool((t1 >= 0).all().item()) and bool((t2 >= 0).all().item())


def _validate_square_pairwise_order(v1: torch.Tensor, v2: torch.Tensor) -> None:
    """Fail closed unless both `pairwise_order` tensors are square 2D `(K, K)` matrices."""
    if not (v1.ndim == 2 and v1.shape[0] == v1.shape[1] and v2.ndim == 2 and v2.shape[0] == v2.shape[1]):
        raise ValueError(
            f"pairwise_order must be square 2D (K, K) tensors, got "
            f"{tuple(v1.shape)} and {tuple(v2.shape)}"
        )


def _merge_label_map_by_doubt_mask(
    d_r1: torch.Tensor,
    d_r2: torch.Tensor,
    mask_2d: torch.Tensor,
) -> Tuple[torch.Tensor, Dict[int, int]]:
    """Merge integer component/thing label maps (0=bg, >0=thing ID) across `mask_2d`.

    Prevents silent ID collisions when Round 2 permutes component IDs relative to `~doubt_mask`:
      - `~doubt_mask` stays 0.0-ULP bit-for-bit identical to Round 1 (`d_r1`).
      - Straddling Round 2 components overlapping a positive Round 1 component in `~doubt_mask`
        (or bordering one across the doubt boundary when Round 2 is sparse) reconcile to that
        Round 1 component's ID.
      - Newly discovered Round 2 components strictly inside `doubt_mask` never collide with any
        existing non-doubt Round 1 ID (colliding IDs are remapped cleanly above `max(r1_non_doubt)`).
    """
    m = _align_mask_to_tensor(mask_2d, d_r1)
    d2 = d_r2.to(device=d_r1.device, dtype=d_r1.dtype)
    r1_outside = d_r1[~m]
    r1_pos_outside = r1_outside[r1_outside > 0]
    used_r1_ids = set(int(x) for x in r1_pos_outside.unique().tolist())
    next_new_id = (max(used_r1_ids) + 1) if used_r1_ids else 1

    r2_in_doubt = d2[m]
    r2_pos_ids = sorted(int(x) for x in r2_in_doubt[r2_in_doubt > 0].unique().tolist())
    r2_has_outside_labels = bool((d2[~m] > 0).any().item())

    id_map: Dict[int, int] = {0: 0}
    claimed_r1_targets: set = set()
    assigned_ids: set = set()

    # Pass 1: reconcile straddling R2 components overlapping ~doubt_mask R1 components.
    straddle_candidates: List[Tuple[int, int, int]] = []
    unresolved: List[int] = []
    for rid in r2_pos_ids:
        r2_is_rid = d2 == rid
        overlap_mask = r2_is_rid & (~m) & (d_r1 > 0)
        if bool(overlap_mask.any().item()):
            vals, cnts = torch.unique(d_r1[overlap_mask], return_counts=True)
            best_idx = int(torch.argmax(cnts).item())
            straddle_candidates.append((int(cnts[best_idx].item()), rid, int(vals[best_idx].item())))
        elif not r2_has_outside_labels:
            in_d = (r2_is_rid & m).float()[None, None]
            nbr = (
                (Fn.pad(in_d[:, :, :, :-1], (1, 0, 0, 0)) > 0.5)
                | (Fn.pad(in_d[:, :, :, 1:], (0, 1, 0, 0)) > 0.5)
                | (Fn.pad(in_d[:, :, :-1, :], (0, 0, 1, 0)) > 0.5)
                | (Fn.pad(in_d[:, :, 1:, :], (0, 0, 0, 1)) > 0.5)
            )[0, 0]
            adj_mask = nbr & (~m) & (d_r1 > 0)
            if bool(adj_mask.any().item()):
                vals, cnts = torch.unique(d_r1[adj_mask], return_counts=True)
                best_idx = int(torch.argmax(cnts).item())
                straddle_candidates.append((int(cnts[best_idx].item()), rid, int(vals[best_idx].item())))
            else:
                unresolved.append(rid)
        else:
            unresolved.append(rid)

    for _cnt, rid, target_r1 in sorted(straddle_candidates, key=lambda t: (-t[0], t[1])):
        if target_r1 not in claimed_r1_targets:
            id_map[rid] = target_r1
            claimed_r1_targets.add(target_r1)
            assigned_ids.add(target_r1)
        else:
            unresolved.append(rid)

    # Pass 2: assign strictly non-colliding IDs to newly discovered doubt-region components.
    for rid in sorted(unresolved):
        if rid in used_r1_ids or rid in assigned_ids:
            while next_new_id in used_r1_ids or next_new_id in assigned_ids:
                next_new_id += 1
            id_map[rid] = next_new_id
            assigned_ids.add(next_new_id)
            next_new_id += 1
        else:
            id_map[rid] = rid
            assigned_ids.add(rid)
            next_new_id = max(next_new_id, rid + 1)

    d2_remapped = torch.zeros_like(d2)
    for rid, dst_id in id_map.items():
        if rid != 0:
            d2_remapped = torch.where(d2 == rid, torch.full_like(d2_remapped, dst_id), d2_remapped)
    merged = torch.where(m, d2_remapped, d_r1)
    return merged, id_map


def _merge_owner_map_object(
    r1_obj: Any,
    r2_obj: Any,
    mask_2d: torch.Tensor,
    label_field: str = "D",
) -> Any:
    """Merge an OwnerData/RepairedFrameMotion-like dataclass or `ops.OwnerData` with 2D int component labels."""
    r1_lbl = getattr(r1_obj, label_field)
    r2_lbl = getattr(r2_obj, label_field)
    merged_d, id_map = _merge_label_map_by_doubt_mask(r1_lbl, r2_lbl, mask_2d)
    m_lbl = _align_mask_to_tensor(mask_2d, r1_lbl)
    r1_outside = r1_lbl[~m_lbl]
    kept_r1_ids = {0} | {int(x) for x in r1_outside[r1_outside > 0].unique().tolist()}
    new_dst_ids = {dst for dst in id_map.values() if dst not in kept_r1_ids}

    r1_n_raw = getattr(r1_obj, "n", None)
    r1_n = int(r1_n_raw) if isinstance(r1_n_raw, int) and not isinstance(r1_n_raw, bool) else 0
    max_d_id = int(merged_d.max().item()) if merged_d.numel() > 0 else 0
    merged_n = max(r1_n, max_d_id + 1)

    is_dc = dataclasses.is_dataclass(r1_obj) and not isinstance(r1_obj, type)
    if is_dc:
        merged_obj = copy.copy(r1_obj)
        field_names = [fld.name for fld in dataclasses.fields(r1_obj)]
    else:
        merged_obj = type(r1_obj).__new__(type(r1_obj))
        field_names = list(r1_obj.__dict__.keys())
        for extra_k, extra_v in r2_obj.__dict__.items():
            if extra_k not in r1_obj.__dict__:
                if isinstance(extra_v, _IMMUTABLE_MERGE_SCALARS):
                    setattr(merged_obj, extra_k, extra_v)
                else:
                    raise ValueError(
                        f"Round 2 {type(r2_obj).__name__} introduced unexpected non-scalar attribute "
                        f"{extra_k!r} ({type(extra_v).__name__}) absent from Round 1"
                    )

    for fname in field_names:
        v1 = getattr(r1_obj, fname)
        if not is_dc and fname not in r2_obj.__dict__:
            setattr(merged_obj, fname, _clone_tree(v1))
            continue
        v2 = getattr(r2_obj, fname)
        if fname == label_field:
            m_v: Any = merged_d
        elif (
            fname == "n"
            and isinstance(v1, int)
            and not isinstance(v1, bool)
            and isinstance(v2, int)
            and not isinstance(v2, bool)
        ):
            m_v = merged_n
        elif fname == "pairwise_order" and torch.is_tensor(v1) and torch.is_tensor(v2):
            _validate_square_pairwise_order(v1, v2)
            k1 = int(v1.shape[0])
            k2 = int(v2.shape[0])
            k_out = max(k1, merged_n)
            po = torch.zeros((k_out, k_out), dtype=v1.dtype, device=v1.device)
            po[:k1, :k1] = v1
            for dst_new in new_dst_ids:
                if 0 <= dst_new < k_out:
                    po[dst_new, :] = 0
                    po[:, dst_new] = 0
            v2_cast = v2.to(device=v1.device, dtype=v1.dtype)
            for src_i, dst_i in id_map.items():
                if 0 <= src_i < k2 and 0 <= dst_i < k_out:
                    for src_j, dst_j in id_map.items():
                        if 0 <= src_j < k2 and 0 <= dst_j < k_out:
                            if (dst_i not in kept_r1_ids) or (dst_j not in kept_r1_ids):
                                po[dst_i, dst_j] = v2_cast[src_i, src_j]
            m_v = po
        elif fname in ("s", "q") and torch.is_tensor(v1) and torch.is_tensor(v2) and v1.ndim == 1 and v2.ndim == 1:
            k1 = int(v1.shape[0])
            k2 = int(v2.shape[0])
            k_out = max(k1, merged_n)
            vec = torch.zeros((k_out,), dtype=v1.dtype, device=v1.device)
            vec[:k1] = v1
            for dst_new in new_dst_ids:
                if 0 <= dst_new < k_out:
                    vec[dst_new] = 0
            v2_cast = v2.to(device=v1.device, dtype=v1.dtype)
            for src_i, dst_i in id_map.items():
                if 0 <= src_i < k2 and 0 <= dst_i < k_out and (dst_i not in kept_r1_ids):
                    vec[dst_i] = v2_cast[src_i]
            m_v = vec
        elif fname in ("ej", "ek") and torch.is_tensor(v1) and torch.is_tensor(v2) and v1.ndim == 1 and v2.ndim == 1:
            m_v = v1.clone()
        else:
            m_v = _merge_named_field(fname, v1, v2, mask_2d)
        object.__setattr__(merged_obj, fname, m_v)
    return merged_obj


def _merge_owner_layer_value(
    v1: Any,
    v2: Any,
    mask_2d: torch.Tensor,
    r1_n: Optional[int],
    r2_n: Optional[int],
) -> Any:
    """Merge a spatial or layer-indexed tensor/tuple field inside real `ops.OwnerData`."""
    if torch.is_tensor(v1) and torch.is_tensor(v2) and v1.shape != v2.shape:
        if r1_n is not None and r2_n is not None and r1_n > 0 and r2_n > 0:
            n_out = max(r1_n, r2_n)
            # 4D pairwise layer-order tensor: (n, n, HC, WC) (e.g. real ops.OwnerData.D, net, al)
            if (
                v1.ndim == 4
                and v2.ndim == 4
                and v1.shape[0] == r1_n
                and v1.shape[1] == r1_n
                and v2.shape[0] == r2_n
                and v2.shape[1] == r2_n
                and v1.shape[2:] == v2.shape[2:]
                and _is_spatial_compatible(v1, mask_2d)
            ):
                m_b = _align_mask_to_tensor(mask_2d, v1)
                out1 = torch.zeros((n_out, n_out, *v1.shape[2:]), dtype=v1.dtype, device=v1.device)
                out1[:r1_n, :r1_n] = v1
                out2 = torch.zeros((n_out, n_out, *v1.shape[2:]), dtype=v1.dtype, device=v1.device)
                out2[:r2_n, :r2_n] = v2.to(device=v1.device, dtype=v1.dtype)
                return torch.where(m_b, out2, out1)
            # Leading layer-indexed spatial tensor: (n, ..., Ht, Wt) (e.g. a, b, w, on, dj, dk, c, c0)
            if (
                v1.ndim >= 3
                and v2.ndim == v1.ndim
                and v1.shape[0] == r1_n
                and v2.shape[0] == r2_n
                and v1.shape[1:] == v2.shape[1:]
                and _is_spatial_compatible(v1, mask_2d)
            ):
                m_b = _align_mask_to_tensor(mask_2d, v1)
                out1 = torch.zeros((n_out, *v1.shape[1:]), dtype=v1.dtype, device=v1.device)
                out1[:r1_n] = v1
                out2 = torch.zeros((n_out, *v1.shape[1:]), dtype=v1.dtype, device=v1.device)
                out2[:r2_n] = v2.to(device=v1.device, dtype=v1.dtype)
                return torch.where(m_b, out2, out1)
    if isinstance(v1, tuple) and isinstance(v2, tuple) and len(v1) == len(v2) and not hasattr(v1, "_fields"):
        return tuple(_merge_owner_layer_value(a, b, mask_2d, r1_n, r2_n) for a, b in zip(v1, v2))
    return _merge_by_doubt_mask(v1, v2, mask_2d)


def _merge_ops_owner_data(r1_od: Any, r2_od: Any, mask_2d: torch.Tensor) -> Any:
    """Merge real `ops.OwnerData` plain-class instances strictly preserving ~doubt_mask at 0.0 ULP."""
    for lf in _OWNER_LABEL_FIELD_ORDER:
        if (
            lf in r1_od.__dict__
            and lf in r2_od.__dict__
            and torch.is_tensor(r1_od.__dict__[lf])
            and torch.is_tensor(r2_od.__dict__[lf])
            and _is_component_label_map_pair(r1_od.__dict__[lf], r2_od.__dict__[lf], mask_2d)
        ):
            return _merge_owner_map_object(r1_od, r2_od, mask_2d, label_field=lf)

    r1_n_raw = r1_od.__dict__.get("n")
    r2_n_raw = r2_od.__dict__.get("n")
    r1_n = int(r1_n_raw) if isinstance(r1_n_raw, int) and not isinstance(r1_n_raw, bool) and r1_n_raw > 0 else None
    r2_n = int(r2_n_raw) if isinstance(r2_n_raw, int) and not isinstance(r2_n_raw, bool) and r2_n_raw > 0 else None

    merged_od = type(r1_od).__new__(type(r1_od))
    for k, v1 in r1_od.__dict__.items():
        if k not in r2_od.__dict__:
            setattr(merged_od, k, _clone_tree(v1))
            continue
        v2 = r2_od.__dict__[k]
        if (
            k == "n"
            and isinstance(v1, int)
            and not isinstance(v1, bool)
            and isinstance(v2, int)
            and not isinstance(v2, bool)
        ):
            m_v: Any = max(v1, v2)
        elif k in _NON_SPATIAL_CONTRACT_FIELDS and torch.is_tensor(v1) and torch.is_tensor(v2) and not _is_spatial_compatible(v1, mask_2d):
            if k == "pairwise_order":
                _validate_square_pairwise_order(v1, v2)
            m_v = v1.clone()
        elif torch.is_tensor(v1) and torch.is_tensor(v2) and v1.shape != v2.shape:
            m_v = _merge_owner_layer_value(v1, v2, mask_2d, r1_n, r2_n)
        elif isinstance(v1, tuple) and isinstance(v2, tuple) and len(v1) == len(v2) and not hasattr(v1, "_fields"):
            m_v = _merge_owner_layer_value(v1, v2, mask_2d, r1_n, r2_n)
        else:
            m_v = _merge_named_field(k, v1, v2, mask_2d)
        setattr(merged_od, k, m_v)

    for k, v2 in r2_od.__dict__.items():
        if k not in r1_od.__dict__:
            if isinstance(v2, _IMMUTABLE_MERGE_SCALARS):
                setattr(merged_od, k, v2)
            else:
                raise ValueError(
                    f"Round 2 {type(r2_od).__name__} introduced unexpected non-scalar attribute "
                    f"{k!r} ({type(v2).__name__}) absent from Round 1 "
                    f"(cannot guarantee 0.0-ULP preservation on ~doubt_mask)"
                )
    return merged_od


def _merge_named_field(fname: str, v1: Any, v2: Any, mask_2d: torch.Tensor) -> Any:
    """Merge a named contract field/key across `mask_2d` with explicit label & non-spatial dispatch."""
    if fname == "pairwise_order" and torch.is_tensor(v1) and torch.is_tensor(v2):
        _validate_square_pairwise_order(v1, v2)
        return v1.clone()
    if (
        fname in _COMPONENT_LABEL_FIELDS
        and torch.is_tensor(v1)
        and torch.is_tensor(v2)
        and _is_component_label_map_pair(v1, v2, mask_2d)
    ):
        merged_lbl, _ = _merge_label_map_by_doubt_mask(v1, v2, mask_2d)
        return merged_lbl
    if (
        fname in _NON_SPATIAL_CONTRACT_FIELDS
        and torch.is_tensor(v1)
        and torch.is_tensor(v2)
        and not _is_spatial_compatible(v1, mask_2d)
    ):
        return v1.clone()
    return _merge_by_doubt_mask(v1, v2, mask_2d)


def _is_nonspatial_list_item(item: Any, mask_2d: torch.Tensor) -> bool:
    """Return True iff `item` is non-spatial metadata (e.g. 1D stiff model vector or scalar)."""
    if isinstance(item, _IMMUTABLE_MERGE_SCALARS):
        return True
    if torch.is_tensor(item):
        return not _is_spatial_compatible(item, mask_2d)
    return False


def _merge_by_doubt_mask(r1_val: Any, r2_val: Any, mask_2d: torch.Tensor) -> Any:
    """Strictly preserve round-1 values (0.0 ULP) everywhere outside `mask_2d`.

    Recurses through tensors, dicts, tuples, lists, and `@dataclass` instances (such as real
    `contracts.py` `FrameCutState`, `FrameThingMotion`, `ThingsOrderOutput`, `ThingMotionOutput`,
    `BackgroundOutput`, `DrawingOutput`, `FinalOutput`, `FrameFetchResult`, and `OwnerData`),
    handles variable-length non-spatial lists (`stiff_models`) and non-spatial square `(K, K)`
    graph tensors (`pairwise_order`), reconciles permuted integer component IDs strictly on
    explicit component-label fields (`D`, `thing_map`, `owner_id`) without remapping enum/frame/
    address integer tensors, and fails closed on unknown mutable objects or incompatible shapes.
    """
    if torch.is_tensor(r1_val) and torch.is_tensor(r2_val):
        if r1_val.ndim < 2 and r2_val.ndim < 2:
            return r1_val.clone()
        if r1_val.shape != r2_val.shape:
            raise ValueError(
                f"Round 2 tensor shape {tuple(r2_val.shape)} != Round 1 shape {tuple(r1_val.shape)}"
            )
        m_b = _align_mask_to_tensor(mask_2d, r1_val)
        return torch.where(m_b, r2_val.to(device=r1_val.device, dtype=r1_val.dtype), r1_val)
    if isinstance(r1_val, dict) and isinstance(r2_val, dict):
        merged: Dict[Any, Any] = {}
        for k, v1 in r1_val.items():
            if k in r2_val:
                if isinstance(k, str):
                    merged[k] = _merge_named_field(k, v1, r2_val[k], mask_2d)
                else:
                    merged[k] = _merge_by_doubt_mask(v1, r2_val[k], mask_2d)
            else:
                merged[k] = _clone_tree(v1)
        for k, v2 in r2_val.items():
            if k not in merged:
                if isinstance(v2, _IMMUTABLE_MERGE_SCALARS):
                    merged[k] = v2
                else:
                    raise ValueError(
                        f"Round 2 dict introduced unexpected non-scalar key {k!r} ({type(v2).__name__}) "
                        f"absent from Round 1 (cannot guarantee 0.0-ULP preservation on ~doubt_mask)"
                    )
        return merged
    if isinstance(r1_val, tuple) and isinstance(r2_val, tuple):
        if len(r1_val) != len(r2_val):
            raise ValueError(f"Round 2 tuple length {len(r2_val)} != Round 1 length {len(r1_val)}")
        if hasattr(r1_val, "_fields"):
            if type(r1_val) is not type(r2_val):
                raise TypeError(
                    f"Cannot doubt-mask merge mismatched namedtuple types: "
                    f"{type(r1_val).__name__} vs {type(r2_val).__name__}"
                )
            items_t = tuple(
                _merge_named_field(fname, a, b, mask_2d)
                for fname, a, b in zip(r1_val._fields, r1_val, r2_val)
            )
            return type(r1_val)(*items_t)
        return tuple(_merge_by_doubt_mask(a, b, mask_2d) for a, b in zip(r1_val, r2_val))
    if isinstance(r1_val, list) and isinstance(r2_val, list):
        if len(r1_val) == len(r2_val):
            return [_merge_by_doubt_mask(a, b, mask_2d) for a, b in zip(r1_val, r2_val)]
        # Variable-length non-spatial lists (e.g. FrameThingMotion.stiff_models when R1 vs R2 find
        # different numbers of objects): preserve R1 entries intact for ~doubt_mask and append R2 extras.
        if all(_is_nonspatial_list_item(x, mask_2d) for x in r1_val) and all(
            _is_nonspatial_list_item(x, mask_2d) for x in r2_val
        ):
            out_list = [_clone_tree(x) for x in r1_val]
            if len(r2_val) > len(r1_val):
                out_list.extend(_clone_tree(x) for x in r2_val[len(r1_val) :])
            return out_list
        raise ValueError(f"Round 2 list length {len(r2_val)} != Round 1 length {len(r1_val)}")
    if dataclasses.is_dataclass(r1_val) and not isinstance(r1_val, type):
        if type(r1_val) is not type(r2_val):
            raise TypeError(
                f"Cannot doubt-mask merge mismatched dataclass types: "
                f"{type(r1_val).__name__} vs {type(r2_val).__name__}"
            )
        field_names = {fld.name for fld in dataclasses.fields(r1_val)}
        for lf in _OWNER_LABEL_FIELD_ORDER:
            if (
                lf in field_names
                and torch.is_tensor(getattr(r1_val, lf))
                and torch.is_tensor(getattr(r2_val, lf))
                and _is_component_label_map_pair(getattr(r1_val, lf), getattr(r2_val, lf), mask_2d)
            ):
                return _merge_owner_map_object(r1_val, r2_val, mask_2d, label_field=lf)
        merged_dc = copy.copy(r1_val)
        for fld in dataclasses.fields(r1_val):
            v1 = getattr(r1_val, fld.name)
            v2 = getattr(r2_val, fld.name)
            m_v = _merge_named_field(fld.name, v1, v2, mask_2d)
            object.__setattr__(merged_dc, fld.name, m_v)
        return merged_dc
    if _is_ops_owner_data(r1_val):
        if type(r1_val) is not type(r2_val):
            raise TypeError(
                f"Cannot doubt-mask merge mismatched OwnerData types: "
                f"{type(r1_val).__name__} vs {type(r2_val).__name__}"
            )
        return _merge_ops_owner_data(r1_val, r2_val, mask_2d)
    if isinstance(r1_val, _IMMUTABLE_MERGE_SCALARS) and isinstance(r2_val, _IMMUTABLE_MERGE_SCALARS):
        return r2_val
    raise TypeError(
        f"Unsupported object type for doubt_only mask merge (fail-closed to protect ~doubt_mask): "
        f"{type(r1_val).__name__} / {type(r2_val).__name__}"
    )


def _clone_tree(obj: Any, _memo: Optional[Dict[int, Any]] = None) -> Any:
    """Structural clone of tensors/containers/@dataclass/`ops.OwnerData`; fails closed on unknown mutables."""
    if torch.is_tensor(obj):
        return obj.clone()
    if isinstance(obj, _IMMUTABLE_MERGE_SCALARS):
        return obj
    memo = {} if _memo is None else _memo
    oid = id(obj)
    if oid in memo:
        return memo[oid]
    if isinstance(obj, dict):
        out_d: Dict[Any, Any] = {}
        memo[oid] = out_d
        for k, v in obj.items():
            out_d[k] = _clone_tree(v, _memo=memo)
        return out_d
    if isinstance(obj, tuple):
        items_c = tuple(_clone_tree(v, _memo=memo) for v in obj)
        out_t = type(obj)(*items_c) if hasattr(obj, "_fields") else items_c
        memo[oid] = out_t
        return out_t
    if isinstance(obj, list):
        out_l: List[Any] = []
        memo[oid] = out_l
        for v in obj:
            out_l.append(_clone_tree(v, _memo=memo))
        return out_l
    if dataclasses.is_dataclass(obj) and not isinstance(obj, type):
        cloned = copy.copy(obj)
        memo[oid] = cloned
        for fld in dataclasses.fields(obj):
            object.__setattr__(cloned, fld.name, _clone_tree(getattr(obj, fld.name), _memo=memo))
        return cloned
    if _is_ops_owner_data(obj):
        cloned_od = type(obj).__new__(type(obj))
        memo[oid] = cloned_od
        for attr_name, attr_val in obj.__dict__.items():
            setattr(cloned_od, attr_name, _clone_tree(attr_val, _memo=memo))
        return cloned_od
    raise TypeError(
        f"Unsupported object type for round isolation clone (fail-closed to protect caller state): "
        f"{type(obj).__name__}"
    )


def _bind_round2_call(
    round2_fn: Callable[..., Any],
    r1_arg: Any,
    active_mask: Optional[torch.Tensor],
    original_evidence: Any,
) -> Tuple[Tuple[Any, ...], Dict[str, Any]]:
    """Bind `(r1_arg, active_mask, original_evidence)` to `round2_fn`, failing closed if it drops evidence."""
    sig = inspect.signature(round2_fn)
    try:
        bound = sig.bind(r1_arg, active_mask, original_evidence)
        return bound.args, bound.kwargs
    except TypeError:
        pass
    try:
        bound = sig.bind(r1_arg, active_mask, original_evidence=original_evidence)
        return bound.args, bound.kwargs
    except TypeError as exc:
        raise ValueError(
            "round2_fn must accept original_evidence as a 3rd positional argument or keyword "
            "argument 'original_evidence' (refusing to silently drop original_evidence)"
        ) from exc


def _invoke_round2(
    round2_fn: Callable[..., Any],
    r1_arg: Any,
    active_mask: Optional[torch.Tensor],
    original_evidence: Any,
) -> Any:
    """Invoke round2_fn strictly delivering original_evidence (never silently dropping it)."""
    args, kwargs = _bind_round2_call(round2_fn, r1_arg, active_mask, original_evidence)
    return round2_fn(*args, **kwargs)


def run_with_rounds(
    round1_fn: Callable[[], Any],
    round2_fn: Callable[..., Any],
    doubt_mask: Optional[Union[torch.Tensor, Callable[[Any], torch.Tensor]]],
    rounds_mode: Union[int, str],
    *,
    original_evidence: Optional[Any] = None,
) -> RoundsResult:
    """Entry #5 (`rounds`): Execute 1 round, 2 full rounds, or 2nd round strictly on `doubt_mask`.

    Invariants:
      - `rounds_mode == "1"`: runs `round1_fn` ONLY; `round2_fn` is NEVER invoked.
      - `rounds_mode == "2"`: requires non-None `original_evidence` and a `round2_fn` signature
        capable of receiving it; runs `round1_fn`, then `round2_fn` across the full frame (100%),
        always passing `original_evidence` unmodified so round 1 stays a guess and cannot confirm itself.
      - `rounds_mode == "doubt_only"`: requires non-None `original_evidence`, a valid `round2_fn`
        signature, and a 2D `doubt_mask`; skips `round2_fn` if empty, otherwise runs `round2_fn` on
        a cloned copy of round 1 and merges so EVERY non-doubt cell (`~doubt_mask`) is guaranteed
        0.0-ULP bit-for-bit identical to round 1.
    """
    mode = normalize_rounds_mode(rounds_mode)

    if mode in ("2", "doubt_only"):
        if original_evidence is None:
            raise ValueError(
                f"rounds_mode={mode!r} requires non-None original_evidence "
                "(round 1 is only a guess and must never confirm itself without original measured vectors)"
            )
        _bind_round2_call(round2_fn, None, None, original_evidence)

    t0 = time.perf_counter()
    r1_out = round1_fn()
    t1 = time.perf_counter()
    elapsed_r1_ms = (t1 - t0) * 1000.0

    if mode == "1":
        return RoundsResult(
            output=r1_out,
            rounds_mode="1",
            round2_invoked=False,
            doubt_share_pct=0.0,
            active_doubt_mask=None,
            elapsed_r1_ms=elapsed_r1_ms,
            elapsed_r2_ms=0.0,
            diagnostics={"round2_skipped_reason": "rounds_mode_1"},
        )

    if mode == "2":
        full_mask: Optional[torch.Tensor] = None
        if doubt_mask is not None:
            dm = doubt_mask(r1_out) if callable(doubt_mask) else doubt_mask
            if torch.is_tensor(dm):
                full_mask = torch.ones_like(dm, dtype=torch.bool)
        r1_copy = _clone_tree(r1_out)
        ev_copy = _clone_tree(original_evidence)
        t2 = time.perf_counter()
        r2_out = _invoke_round2(round2_fn, r1_copy, full_mask, ev_copy)
        t3 = time.perf_counter()
        return RoundsResult(
            output=r2_out,
            rounds_mode="2",
            round2_invoked=True,
            doubt_share_pct=100.0,
            active_doubt_mask=full_mask,
            elapsed_r1_ms=elapsed_r1_ms,
            elapsed_r2_ms=(t3 - t2) * 1000.0,
            diagnostics={"original_evidence_supplied": True},
        )

    # mode == "doubt_only"
    if doubt_mask is None:
        raise ValueError("rounds_mode='doubt_only' requires a non-None doubt_mask tensor or callable")
    mask = (doubt_mask(r1_out) if callable(doubt_mask) else doubt_mask).bool()
    if mask.ndim != 2:
        raise ValueError(f"doubt_mask must be 2D (H, W), got {tuple(mask.shape)}")

    doubt_share_pct = 100.0 * float(mask.float().mean().item()) if mask.numel() > 0 else 0.0
    if not bool(mask.any().item()):
        return RoundsResult(
            output=r1_out,
            rounds_mode="doubt_only",
            round2_invoked=False,
            doubt_share_pct=0.0,
            active_doubt_mask=mask,
            elapsed_r1_ms=elapsed_r1_ms,
            elapsed_r2_ms=0.0,
            diagnostics={"round2_skipped_reason": "empty_doubt_mask"},
        )

    # Clone round-1 output and original_evidence before passing to round2_fn so even in-place edits
    # inside round2_fn can NEVER corrupt confident (~mask) cells in r1_out or caller's evidence!
    r1_safe_input = _clone_tree(r1_out)
    ev_safe = _clone_tree(original_evidence)
    t2 = time.perf_counter()
    r2_raw = _invoke_round2(round2_fn, r1_safe_input, mask, ev_safe)
    merged = _merge_by_doubt_mask(r1_out, r2_raw, mask)
    t3 = time.perf_counter()

    return RoundsResult(
        output=merged,
        rounds_mode="doubt_only",
        round2_invoked=True,
        doubt_share_pct=doubt_share_pct,
        active_doubt_mask=mask,
        elapsed_r1_ms=elapsed_r1_ms,
        elapsed_r2_ms=(t3 - t2) * 1000.0,
        diagnostics={
            "n_doubt_cells": int(mask.sum().item()),
            "n_total_cells": int(mask.numel()),
            "original_evidence_supplied": True,
        },
    )
