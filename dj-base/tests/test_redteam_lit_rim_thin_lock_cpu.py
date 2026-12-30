"""Independent Adversarial Red-Team CPU Tests for stations.lit_rim_thin_lock.

Covers Literature Items 4-7 & Entry #5 strictly against the public API contract
and upstream specs, with pure-CPU deterministic execution, zero GPU/CUDA usage,
and mandatory same-input negative controls (Rule 3).

Authoring rule: written strictly blind without reading or importing production
code during test authoring.
"""

from __future__ import annotations

import os

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"

import inspect
import math
import sys
import unittest
from typing import Sequence, Tuple

BASE_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if BASE_DIR not in sys.path:
    sys.path.insert(0, BASE_DIR)

import torch
import torch.nn.functional as F

from stations.lit_rim_thin_lock import (
    PATCH_CLASS_A_ONLY,
    PATCH_CLASS_B_ONLY,
    PATCH_CLASS_BOTH,
    PATCH_CLASS_NEITHER,
    RIM_DEFAULT_SHUTTER_TAU,
    RIM_DEFAULT_W_PSF_PX,
    RIM_MAX_HALF_WIDTH_PX,
    RULE_SPECS,
    STEGER_DEFAULT_SIGMAS,
    STEGER_X_CROSSING_RATIO,
    TGV2_ALPHA0_TO_ALPHA1_RATIO,
    TGV2_DEFAULT_ALPHA0,
    TGV2_DEFAULT_ALPHA1,
    TGV2_DEFAULT_ITERS,
    VALID_CARD_FORMS,
    VALID_ROUNDS_MODES,
    SwitchCardSpec,
    build_doubt_mask,
    build_patch_lock_pair,
    calibrate_shutter_tau,
    compute_l12_baseline_rim_width,
    compute_rim_ramp,
    fetch_patch_lock_single_frame,
    measure_patch_lock_flips,
    normalize_rounds_mode,
    resolve_patch_lock_at_s,
    run_thin_guard,
    run_with_rounds,
    solve_bend_field_tgv2,
    thin_guard_tangent_strip_guess,
)


def _cpu() -> torch.device:
    return torch.device("cpu")


def _make_bar_image(
    size: int,
    angle_deg: float,
    width_px: float,
    bg: float,
    fg: float,
    center: Tuple[float, float] | None = None,
) -> torch.Tensor:
    """Render an anti-aliased straight bar of exact width_px at angle_deg."""
    h = w = size
    cx = (w - 1) * 0.5 if center is None else center[0]
    cy = (h - 1) * 0.5 if center is None else center[1]
    ys, xs = torch.meshgrid(
        torch.arange(h, dtype=torch.float32),
        torch.arange(w, dtype=torch.float32),
        indexing="ij",
    )
    theta = math.radians(angle_deg)
    nx = -math.sin(theta)
    ny = math.cos(theta)
    dist = torch.abs((xs - cx) * nx + (ys - cy) * ny)
    # 1-px smooth box coverage ramp so sub-pixel bars have exact integral width.
    cov = torch.clamp(0.5 * width_px + 0.5 - dist, 0.0, 1.0)
    return bg + (fg - bg) * cov


def _make_affine_field(
    h: int,
    w: int,
    tx: float,
    ty: float,
    jxx: float,
    jxy: float,
    jyx: float,
    jyy: float,
) -> torch.Tensor:
    """Build exact (2, H, W) affine motion field centered at image midpoint."""
    ys, xs = torch.meshgrid(
        torch.arange(h, dtype=torch.float32) - (h - 1) * 0.5,
        torch.arange(w, dtype=torch.float32) - (w - 1) * 0.5,
        indexing="ij",
    )
    ux = tx + jxx * xs + jxy * ys
    uy = ty + jyx * xs + jyy * ys
    return torch.stack((ux, uy), dim=0)


def _second_diff_roughness(u: torch.Tensor, mask: torch.Tensor) -> float:
    """Mean abs discrete Laplacian/second-diff inside interior masked cells."""
    dxx = u[:, 1:-1, 2:] - 2.0 * u[:, 1:-1, 1:-1] + u[:, 1:-1, :-2]
    dyy = u[:, 2:, 1:-1] - 2.0 * u[:, 1:-1, 1:-1] + u[:, :-2, 1:-1]
    interior = (
        mask[1:-1, 1:-1]
        & mask[1:-1, 2:]
        & mask[1:-1, :-2]
        & mask[2:, 1:-1]
        & mask[:-2, 1:-1]
    )
    if not interior.any():
        return 0.0
    mag = torch.sqrt(dxx.pow(2).sum(dim=0) + dyy.pow(2).sum(dim=0))
    return float(mag[interior].mean().item())


def _sample_bilinear_gray(img: torch.Tensor, xs: torch.Tensor, ys: torch.Tensor) -> torch.Tensor:
    """Deterministic CPU bilinear sampler for synthetic frame generation."""
    h, w = img.shape
    gx = 2.0 * xs / max(w - 1, 1) - 1.0
    gy = 2.0 * ys / max(h - 1, 1) - 1.0
    grid = torch.stack((gx, gy), dim=-1).unsqueeze(0)
    out = F.grid_sample(
        img.unsqueeze(0).unsqueeze(0),
        grid,
        mode="bilinear",
        padding_mode="border",
        align_corners=True,
    )
    return out.squeeze(0).squeeze(0)


def _isotropic_square_sad(
    luma_a: torch.Tensor,
    luma_b: torch.Tensor,
    candidate_flows: Sequence[torch.Tensor],
    half_size: int,
) -> torch.Tensor:
    """Naive isotropic square-patch SAD baseline for thin_guard negative control."""
    h, w = luma_a.shape
    ys, xs = torch.meshgrid(
        torch.arange(h, dtype=torch.float32),
        torch.arange(w, dtype=torch.float32),
        indexing="ij",
    )
    k = 2 * half_size + 1
    sads = []
    for flow in candidate_flows:
        warped_b = _sample_bilinear_gray(luma_b, xs + flow[0], ys + flow[1])
        diff = torch.abs(luma_a - warped_b).unsqueeze(0).unsqueeze(0)
        sad = F.avg_pool2d(diff, kernel_size=k, stride=1, padding=half_size)
        sads.append(sad.squeeze(0).squeeze(0))
    return torch.argmin(torch.stack(sads, dim=0), dim=0)


def _count_choice_flips(choices: Sequence[torch.Tensor]) -> torch.Tensor:
    """Count per-pixel transitions across an ordered sequence of binary choices."""
    flips = torch.zeros_like(choices[0], dtype=torch.int64)
    for prev, curr in zip(choices[:-1], choices[1:]):
        flips = flips + (prev != curr).to(torch.int64)
    return flips


def _tangent_vectors_orthogonal(t1: torch.Tensor, t2: torch.Tensor, tol: float = 0.25) -> bool:
    return abs(float((t1 * t2).sum().item())) <= tol


def _unit_vec_median(vec_field: torch.Tensor, mask: torch.Tensor) -> torch.Tensor:
    """Sign-invariant median orientation via double-angle averaging on unit vectors."""
    if vec_field.ndim == 3 and vec_field.shape[0] == 2:
        vx = vec_field[0][mask]
        vy = vec_field[1][mask]
    else:
        vx = vec_field[mask, 0]
        vy = vec_field[mask, 1]
    theta = torch.atan2(vy, vx)
    c2 = torch.cos(2.0 * theta).mean()
    s2 = torch.sin(2.0 * theta).mean()
    ang = 0.5 * math.atan2(float(s2.item()), float(c2.item()))
    return torch.tensor([math.cos(ang), math.sin(ang)], dtype=torch.float32)


def _extract_subpx_mag(subpx_offset: torch.Tensor, mask: torch.Tensor) -> torch.Tensor:
    if subpx_offset.ndim == 3 and subpx_offset.shape[0] == 2:
        return torch.hypot(subpx_offset[0][mask], subpx_offset[1][mask])
    if subpx_offset.ndim == 3 and subpx_offset.shape[-1] == 2:
        return torch.hypot(subpx_offset[mask, 0], subpx_offset[mask, 1])
    return torch.abs(subpx_offset[mask])


class TestRuleSpecsAndConstants(unittest.TestCase):
    """Entry #23 metadata & contract constants verification."""

    def test_rule_specs_complete_and_valid(self) -> None:
        expected = {
            "bend_field": (4, False, False),
            "thin_guard": (3, False, False),
            "patch_lock": (6, False, False),
            "rim_ramp": (6, False, False),
            "rounds": (3, "1", "1"),
        }
        self.assertEqual(set(RULE_SPECS.keys()), set(expected.keys()))
        for name, (station, default, off_value) in expected.items():
            spec = RULE_SPECS[name]
            self.assertIsInstance(spec, SwitchCardSpec)
            self.assertEqual(spec.name, name)
            self.assertEqual(spec.station, station)
            self.assertIn(spec.card_form, VALID_CARD_FORMS)
            self.assertTrue(math.isfinite(spec.card_ms_est))
            self.assertGreaterEqual(spec.card_ms_est, 0.0)
            self.assertTrue(isinstance(spec.card_ms_basis, str) and len(spec.card_ms_basis) > 0)
            self.assertTrue(isinstance(spec.reason, str) and len(spec.reason) > 0)
            self.assertEqual(spec.default, default)
            self.assertEqual(spec.off_value, off_value)

    def test_contract_constants_consistent(self) -> None:
        self.assertAlmostEqual(
            TGV2_DEFAULT_ALPHA0,
            TGV2_DEFAULT_ALPHA1 * TGV2_ALPHA0_TO_ALPHA1_RATIO,
            places=12,
        )
        self.assertEqual(TGV2_DEFAULT_ITERS, 24)
        self.assertEqual(
            len({PATCH_CLASS_BOTH, PATCH_CLASS_A_ONLY, PATCH_CLASS_B_ONLY, PATCH_CLASS_NEITHER}),
            4,
        )
        self.assertEqual(VALID_ROUNDS_MODES, ("1", "2", "doubt_only"))
        self.assertAlmostEqual(STEGER_X_CROSSING_RATIO, 1.0 / 3.0, places=6)
        self.assertEqual(STEGER_DEFAULT_SIGMAS, (0.8, 1.4))


class TestBendFieldTGV2(unittest.TestCase):
    """Item 4 (bend_field): colour-blind per-object TGV^2 bending field."""

    def test_colour_blind_signature(self) -> None:
        sig = inspect.signature(solve_bend_field_tgv2)
        banned_tokens = ("color", "colour", "rgb", "luma", "img", "image", "frame")
        for param_name in sig.parameters:
            low = param_name.lower()
            for tok in banned_tokens:
                self.assertNotIn(tok, low, f"Unexpected colour-related parameter: {param_name}")

    def test_affine_bending_recovery_beats_tv1_negative_control(self) -> None:
        torch.manual_seed(401)
        h, w = 20, 20
        u_true = _make_affine_field(h, w, tx=1.2, ty=-0.7, jxx=0.35, jxy=-0.18, jyx=0.22, jyy=0.28)
        noise = 0.25 * torch.randn_like(u_true)
        u_raw = u_true + noise
        owner = torch.ones((h, w), dtype=torch.bool, device=_cpu())

        # Default invocation sanity + metadata.
        res_def = solve_bend_field_tgv2(u_raw, owner)
        self.assertEqual(res_def.n_iters, TGV2_DEFAULT_ITERS)
        self.assertAlmostEqual(res_def.alpha1, TGV2_DEFAULT_ALPHA1, places=6)
        self.assertAlmostEqual(res_def.alpha0, TGV2_DEFAULT_ALPHA0, places=6)
        self.assertEqual(res_def.card_form, RULE_SPECS["bend_field"].card_form)
        self.assertEqual(res_def.card_ms_est, RULE_SPECS["bend_field"].card_ms_est)
        self.assertEqual(res_def.card_ms_basis, RULE_SPECS["bend_field"].card_ms_basis)
        self.assertTrue(torch.isfinite(res_def.u).all())
        self.assertTrue(torch.isfinite(res_def.strain).all())

        raw_rmse = float(torch.sqrt((u_raw - u_true).pow(2).mean()).item())
        def_rmse = float(torch.sqrt((res_def.u - u_true).pow(2).mean()).item())
        self.assertLess(def_rmse, raw_rmse, "Default TGV^2 must denoise noisy affine field")

        # Strong regularization comparison: TGV^2 (enable_strain=True) vs TV^1 negative control.
        tau = torch.full((h, w), 0.5, dtype=torch.float32)
        u_raw_before = u_raw.clone()
        res_tgv = solve_bend_field_tgv2(
            u_raw, owner, tau=tau, alpha1=1.0, alpha0=2.0, n_iters=64, enable_strain=True
        )
        res_tv1 = solve_bend_field_tgv2(
            u_raw, owner, tau=tau, alpha1=1.0, alpha0=2.0, n_iters=64, enable_strain=False
        )
        self.assertTrue(torch.equal(u_raw, u_raw_before), "solve_bend_field_tgv2 mutated u_raw")
        self.assertEqual(float(res_tv1.strain.abs().max().item()), 0.0)
        self.assertGreater(float(res_tgv.strain.abs().mean().item()), 0.1)

        tgv_rmse = float(torch.sqrt((res_tgv.u - u_true).pow(2).mean()).item())
        tv1_rmse = float(torch.sqrt((res_tv1.u - u_true).pow(2).mean()).item())
        self.assertLess(
            tgv_rmse,
            tv1_rmse,
            f"TGV^2 RMSE ({tgv_rmse:.4f}) must beat TV^1 ({tv1_rmse:.4f}) on noisy affine bend",
        )

        # Boundary corners suffer severe flattening under TV^1 but stay accurate under TGV^2.
        border = torch.zeros_like(owner)
        border[0, :] = True
        border[-1, :] = True
        border[:, 0] = True
        border[:, -1] = True
        tgv_border_err = float((res_tgv.u[:, border] - u_true[:, border]).pow(2).mean().sqrt().item())
        tv1_border_err = float((res_tv1.u[:, border] - u_true[:, border]).pow(2).mean().sqrt().item())
        self.assertLess(
            tgv_border_err,
            tv1_border_err * 0.7,
            f"TV^1 border flattening expected: TGV^2={tgv_border_err:.4f} vs TV^1={tv1_border_err:.4f}",
        )

        # Negative control check on pure noiseless linear ramp: TV^1 still distorts/staircases.
        res_tgv_clean = solve_bend_field_tgv2(
            u_true, owner, tau=tau, alpha1=1.0, alpha0=2.0, n_iters=64, enable_strain=True
        )
        res_tv1_clean = solve_bend_field_tgv2(
            u_true, owner, tau=tau, alpha1=1.0, alpha0=2.0, n_iters=64, enable_strain=False
        )
        tgv_clean_err = float((res_tgv_clean.u - u_true).pow(2).mean().sqrt().item())
        tv1_clean_err = float((res_tv1_clean.u - u_true).pow(2).mean().sqrt().item())
        self.assertLess(tgv_clean_err, 0.2, f"Noiseless affine invariance broken: err={tgv_clean_err:.4f}")
        self.assertGreater(
            tv1_clean_err,
            tgv_clean_err * 2.0,
            f"TV^1 negative control should strongly distort clean affine ramp: tv1={tv1_clean_err:.4f}, tgv={tgv_clean_err:.4f}",
        )

        # Interior staircasing (second-diff roughness) on noisy affine ramp.
        tgv_rough = _second_diff_roughness(res_tgv.u, owner)
        tv1_rough = _second_diff_roughness(res_tv1.u, owner)
        self.assertLess(
            tgv_rough,
            tv1_rough,
            f"TGV^2 should avoid TV^1 staircasing: tgv_d2={tgv_rough:.4f} vs tv1_d2={tv1_rough:.4f}",
        )

    def test_fold_mask_sets_tau_zero_and_preserves_crease(self) -> None:
        h, w = 16, 20
        u_raw = torch.zeros((2, h, w), dtype=torch.float32)
        u_raw[0, :, :10] = 4.0
        u_raw[0, :, 10:] = -4.0
        owner = torch.ones((h, w), dtype=torch.bool)
        fold_mask = torch.zeros((h, w), dtype=torch.bool)
        fold_mask[:, 9:11] = True

        # Poison fold cells with huge outlier values.
        u_poisoned = u_raw.clone()
        u_poisoned[0, fold_mask] = 250.0
        u_poisoned[1, fold_mask] = -250.0

        res_fold = solve_bend_field_tgv2(
            u_poisoned, owner, fold_mask=fold_mask, alpha1=0.5, n_iters=32
        )
        # Negative control: without fold_mask, tau=1 accepts the poisoned fold value.
        res_no_fold = solve_bend_field_tgv2(
            u_poisoned, owner, fold_mask=None, alpha1=0.5, n_iters=32
        )

        self.assertEqual(float(res_fold.tau_effective[fold_mask].abs().max().item()), 0.0)
        self.assertTrue(torch.isfinite(res_fold.u).all())

        # Anchors on both sides of the crease stay sharply separated.
        left_mean = float(res_fold.u[0, :, :7].mean().item())
        right_mean = float(res_fold.u[0, :, 13:].mean().item())
        self.assertGreater(left_mean, 3.5)
        self.assertLess(right_mean, -3.5)
        self.assertLess(float(res_fold.u[0, fold_mask].abs().max().item()), 10.0)

        # Negative control must be heavily corrupted by the spike.
        self.assertGreater(
            float(res_no_fold.u[0, fold_mask].abs().max().item()),
            100.0,
            "Negative control without fold_mask should be corrupted by spike",
        )

        # Non-finite values inside fold_mask must not poison finite owner cells.
        u_nan_fold = u_raw.clone()
        u_nan_fold[:, fold_mask] = float("nan")
        res_nan_fold = solve_bend_field_tgv2(u_nan_fold, owner, fold_mask=fold_mask, n_iters=24)
        self.assertTrue(torch.isfinite(res_nan_fold.u).all())
        self.assertTrue(torch.isfinite(res_nan_fold.strain).all())

    def test_unknown_mask_refills_smoothly_and_blocks_nonfinite_poison(self) -> None:
        h, w = 20, 20
        u_true = _make_affine_field(h, w, tx=0.5, ty=-0.3, jxx=0.25, jxy=0.05, jyx=-0.04, jyy=0.20)
        owner = torch.ones((h, w), dtype=torch.bool)
        unknown = torch.zeros((h, w), dtype=torch.bool)
        unknown[8:12, 8:12] = True

        # Garbage inside unknown hole.
        u_garb = u_true.clone()
        u_garb[0, unknown] = 60.0
        u_garb[1, unknown] = -60.0

        res_refill = solve_bend_field_tgv2(
            u_garb, owner, unknown_mask=unknown, alpha1=0.5, n_iters=48, enable_strain=True
        )
        # Negative control: ignore unknown_mask so garbage enters fidelity.
        res_unmasked = solve_bend_field_tgv2(
            u_garb, owner, unknown_mask=None, alpha1=0.5, n_iters=48, enable_strain=True
        )

        self.assertEqual(float(res_refill.tau_effective[unknown].abs().max().item()), 0.0)
        refill_err = float((res_refill.u[:, unknown] - u_true[:, unknown]).pow(2).mean().sqrt().item())
        unmasked_err = float((res_unmasked.u[:, unknown] - u_true[:, unknown]).pow(2).mean().sqrt().item())
        self.assertLess(refill_err, 1.0, f"Unknown hole did not refill smoothly: err={refill_err:.4f}")
        self.assertGreater(
            unmasked_err,
            20.0,
            f"Negative control without unknown_mask should fail badly: err={unmasked_err:.4f}",
        )

        # NaN / +Inf / -Inf inside unknown_mask AND outside owner must not poison any owner cell.
        owner_sub = torch.zeros((h, w), dtype=torch.bool)
        owner_sub[2:18, 2:18] = True
        u_nf = u_true.clone()
        u_nf[0, unknown] = float("nan")
        u_nf[1, unknown] = float("inf")
        u_nf[0, 0, :] = float("-inf")
        u_nf[1, :, 0] = float("nan")
        res_nf = solve_bend_field_tgv2(u_nf, owner_sub, unknown_mask=unknown, n_iters=24)
        self.assertTrue(torch.isfinite(res_nf.u[:, owner_sub]).all())
        self.assertTrue(torch.isfinite(res_nf.strain[:, :, owner_sub]).all())
        nf_err = float((res_nf.u[:, unknown] - u_true[:, unknown]).pow(2).mean().sqrt().item())
        self.assertLess(nf_err, 2.0)

    def test_strict_owner_isolation_and_noncontiguous_ids(self) -> None:
        h, w = 16, 20
        # Non-contiguous owner IDs (5 and 17) to catch contiguous-ID assumptions.
        owner_ids = torch.zeros((h, w), dtype=torch.int32)
        owner_ids[2:14, 1:10] = 5
        owner_ids[2:14, 10:19] = 17  # Directly adjacent across x=9|10 boundary!

        u_a = torch.zeros((2, h, w), dtype=torch.float32)
        u_a[0, owner_ids == 5] = 6.0
        u_a[1, owner_ids == 5] = -3.0
        u_a[0, owner_ids == 17] = -6.0
        u_a[1, owner_ids == 17] = 3.0
        u_a[:, owner_ids == 0] = float("nan")

        # Variant B drastically changes Owner 17 and background, keeping Owner 5 identical.
        u_b = u_a.clone()
        u_b[0, owner_ids == 17] = 500.0
        u_b[1, owner_ids == 17] = -500.0
        u_b[:, owner_ids == 0] = 12345.0

        res_a = solve_bend_field_tgv2(u_a, owner_ids, n_iters=24)
        res_b = solve_bend_field_tgv2(u_b, owner_ids, n_iters=24)
        mask5 = owner_ids == 5
        mask17 = owner_ids == 17

        self.assertTrue(torch.equal(res_a.active_owner_mask, owner_ids > 0))
        self.assertEqual(float(res_a.tau_effective[owner_ids == 0].abs().max().item()), 0.0)
        self.assertTrue(torch.isfinite(res_a.u[:, mask5]).all())
        self.assertTrue(torch.isfinite(res_a.u[:, mask17]).all())

        # Zero cross-owner leakage: Owner 5 output must be identical regardless of Owner 17.
        leak = float((res_a.u[:, mask5] - res_b.u[:, mask5]).abs().max().item())
        strain_leak = float((res_a.strain[:, :, mask5] - res_b.strain[:, :, mask5]).abs().max().item())
        self.assertLessEqual(leak, 1e-6, f"Cross-owner velocity leakage detected: {leak}")
        self.assertLessEqual(strain_leak, 1e-6, f"Cross-owner strain leakage detected: {strain_leak}")

        # Negative control: merging both owners into one ID MUST cause boundary leakage.
        merged_ids = (owner_ids > 0).to(torch.int32)
        res_ma = solve_bend_field_tgv2(u_a, merged_ids, n_iters=24)
        res_mb = solve_bend_field_tgv2(u_b, merged_ids, n_iters=24)
        merged_leak = float((res_ma.u[:, mask5] - res_mb.u[:, mask5]).abs().max().item())
        self.assertGreater(
            merged_leak,
            0.25,
            "Negative control with merged owner IDs must leak across x=9|10",
        )

    def test_empty_owner_and_zero_iters(self) -> None:
        u_raw = torch.zeros((2, 8, 8), dtype=torch.float32)
        owner = torch.zeros((8, 8), dtype=torch.bool)
        res = solve_bend_field_tgv2(u_raw, owner, n_iters=0)
        self.assertFalse(res.active_owner_mask.any())
        self.assertTrue(torch.isfinite(res.u).all())
        self.assertTrue(torch.isfinite(res.strain).all())


class TestThinGuard(unittest.TestCase):
    """Item 5 (thin_guard): Steger ridge detector, grain gate, X-crossing, tangent strip."""

    def test_detects_2_3_4_px_lines_both_polarities_and_all_orientations(self) -> None:
        size = 48
        angles = (0.0, 45.0, 90.0, 135.0)
        widths = (2.0, 3.0, 4.0)
        polarities = ((0.15, 0.85, "bright"), (0.85, 0.15, "dark"))

        orientations_45 = {}
        for bg, fg, pol in polarities:
            for angle in angles:
                width_medians = []
                for w_px in widths:
                    img = _make_bar_image(size, angle, w_px, bg, fg)
                    res = run_thin_guard(img, sigma_grain=0.0, min_contrast=0.02)
                    self.assertFalse(res.creates_layer, "thin_guard must NEVER create a layer")
                    self.assertEqual(res.card_form, RULE_SPECS["thin_guard"].card_form)
                    self.assertEqual(res.card_ms_est, RULE_SPECS["thin_guard"].card_ms_est)
                    self.assertEqual(res.card_ms_basis, RULE_SPECS["thin_guard"].card_ms_basis)

                    # Restrict to interior to avoid image-border truncation artifacts.
                    interior = torch.zeros((size, size), dtype=torch.bool)
                    interior[10:-10, 10:-10] = True
                    det = res.thin_guard_mask & interior
                    self.assertGreaterEqual(
                        int(det.sum().item()),
                        12,
                        f"Missed {pol} {w_px}px line at {angle} deg",
                    )

                    # Sub-pixel offset bounded by pixel half-cell test.
                    sub_mag = _extract_subpx_mag(res.subpx_offset, det)
                    self.assertTrue(torch.isfinite(sub_mag).all())
                    self.assertLessEqual(float(sub_mag.max().item()), 0.85)

                    # Unit tangent & normal, mutually orthogonal.
                    t_norm = torch.hypot(res.tangent[0][det], res.tangent[1][det])
                    n_norm = torch.hypot(res.normal[0][det], res.normal[1][det])
                    tn_dot = (res.tangent[0][det] * res.normal[0][det] + res.tangent[1][det] * res.normal[1][det]).abs()
                    self.assertLess(float((t_norm - 1.0).abs().max().item()), 1e-4)
                    self.assertLess(float((n_norm - 1.0).abs().max().item()), 1e-4)
                    self.assertLess(float(tn_dot.max().item()), 1e-4)

                    # Tangent matches true line orientation (within sign flip).
                    t_med = _unit_vec_median(res.tangent, det)
                    exp_t = torch.tensor(
                        [math.cos(math.radians(angle)), math.sin(math.radians(angle))],
                        dtype=torch.float32,
                    )
                    align = abs(float((t_med * exp_t).sum().item()))
                    self.assertGreater(
                        align,
                        0.95,
                        f"Orientation error for {pol} {w_px}px@{angle}deg: align={align:.3f}, t={t_med.tolist()}",
                    )
                    if w_px == 3.0 and pol == "bright" and angle in (45.0, 135.0):
                        orientations_45[angle] = t_med

                    # Width inversion unbiased and finite.
                    w_vals = res.width_px[det]
                    self.assertTrue(torch.isfinite(w_vals).all())
                    w_med = float(w_vals.median().item())
                    self.assertLessEqual(
                        abs(w_med - w_px),
                        1.25,
                        f"Biased width for {pol} true={w_px}px@{angle}deg: got {w_med:.3f}",
                    )
                    width_medians.append(w_med)

                    # Scale selected strictly from configured sigmas.
                    used_sigmas = res.scale_sigma[det]
                    valid_scale = torch.zeros_like(used_sigmas, dtype=torch.bool)
                    for s_val in STEGER_DEFAULT_SIGMAS:
                        valid_scale |= torch.isclose(used_sigmas, torch.tensor(s_val, dtype=used_sigmas.dtype), atol=1e-5)
                    self.assertTrue(valid_scale.all(), "scale_sigma returned value outside sigmas")

                self.assertLess(
                    width_medians[0],
                    width_medians[2],
                    f"Width estimate not monotonic for {pol}@{angle}deg: {width_medians}",
                )

        self.assertTrue(_tangent_vectors_orthogonal(orientations_45[45.0], orientations_45[135.0]))

    def test_grain_noise_floor_rejection_with_negative_control(self) -> None:
        torch.manual_seed(502)
        h, w = 64, 64
        sigma = 0.05
        grain_only = 0.5 + sigma * torch.randn((h, w), dtype=torch.float32)

        res_gated = run_thin_guard(grain_only, sigma_grain=sigma)
        # Mandatory same-input negative control: sigma_grain=0 disables grain floor.
        res_ungated = run_thin_guard(grain_only, sigma_grain=0.0)

        self.assertFalse(res_gated.creates_layer)
        self.assertFalse(res_ungated.creates_layer)

        gated_rate = float(res_gated.thin_guard_mask.float().mean().item())
        ungated_rate = float(res_ungated.thin_guard_mask.float().mean().item())
        self.assertLess(gated_rate, 0.01, f"Grain floor leaked false ridges: rate={gated_rate:.4f}")
        self.assertGreater(
            ungated_rate,
            0.01,
            f"Negative control (sigma_grain=0) should fire heavily on grain: rate={ungated_rate:.4f}",
        )
        self.assertGreater(ungated_rate, 10.0 * gated_rate)

        # True line embedded in the same grain must still be detected.
        bar_noisy = _make_bar_image(h, 0.0, 3.0, 0.2, 0.8) + sigma * torch.randn((h, w))
        res_bar = run_thin_guard(bar_noisy, sigma_grain=sigma)
        interior = torch.zeros((h, w), dtype=torch.bool)
        interior[10:-10, 10:-10] = True
        ys, _ = torch.meshgrid(torch.arange(h), torch.arange(w), indexing="ij")
        near_bar = (ys - (h - 1) * 0.5).abs() <= 2
        self.assertGreaterEqual(int((res_bar.thin_guard_mask & interior & near_bar).sum().item()), 15)
        self.assertLess(float((res_bar.thin_guard_mask & interior & ~near_bar).float().mean().item()), 0.01)

    def test_x_crossing_suppression_with_negative_control(self) -> None:
        size = 64
        # 90-deg '+' crossing (well above 60-deg cutoff) and 60-deg 'X' crossing.
        for deg_b in (90.0, 60.0):
            bar_a = _make_bar_image(size, 0.0, 3.0, 0.0, 0.7)
            bar_b = _make_bar_image(size, deg_b, 3.0, 0.0, 0.7)
            img = 0.15 + torch.maximum(bar_a, bar_b)

            res_sup = run_thin_guard(img, sigma_grain=0.0, min_contrast=0.05, suppress_x_crossings=True)
            # Negative control: suppress_x_crossings=False keeps junction pixels active.
            res_nosup = run_thin_guard(img, sigma_grain=0.0, min_contrast=0.05, suppress_x_crossings=False)

            self.assertFalse(res_sup.creates_layer)
            ys, xs = torch.meshgrid(torch.arange(size, dtype=torch.float32), torch.arange(size, dtype=torch.float32), indexing="ij")
            r = torch.hypot(xs - (size - 1) * 0.5, ys - (size - 1) * 0.5)
            junction = r <= 2.5
            arms = (r >= 10.0) & (r <= 24.0)

            self.assertGreater(
                int((res_sup.x_crossing_mask & junction).sum().item()),
                0,
                f"Expected x_crossing_mask at {deg_b} deg junction",
            )
            sup_junc = int((res_sup.thin_guard_mask & junction).sum().item())
            nosup_junc = int((res_nosup.thin_guard_mask & junction).sum().item())
            self.assertLess(
                sup_junc,
                nosup_junc,
                f"X-crossing suppression did not suppress {deg_b} deg junction: sup={sup_junc}, nosup={nosup_junc}",
            )
            # Straight arms away from the crossing must remain detected.
            self.assertGreaterEqual(int((res_sup.thin_guard_mask & arms).sum().item()), 20)

    def test_active_mask_restricts_outputs(self) -> None:
        size = 48
        img = _make_bar_image(size, 0.0, 3.0, 0.2, 0.8)
        active = torch.zeros((size, size), dtype=torch.bool)
        active[:, : size // 2] = True
        res = run_thin_guard(img, active_mask=active)
        self.assertFalse(res.creates_layer)
        self.assertFalse((res.thin_guard_mask & ~active).any())

    def test_tangent_strip_guess_beats_isotropic_square_sad(self) -> None:
        torch.manual_seed(509)
        size = 64
        # High-contrast periodic + pseudo-random textured background.
        ys, xs = torch.meshgrid(
            torch.arange(size, dtype=torch.float32),
            torch.arange(size, dtype=torch.float32),
            indexing="ij",
        )
        bg_pattern = (
            0.35
            + 0.20 * torch.sin(2.0 * math.pi * xs / 5.0) * torch.cos(2.0 * math.pi * ys / 5.0)
            + 0.12 * torch.sin(2.0 * math.pi * (xs + ys) / 3.0)
        )
        bg_pattern = torch.clamp(bg_pattern, 0.05, 0.65)

        # Thin 2.5-px diagonal (45 deg) bright whip moving perpendicular to its tangent.
        v_bg_xy = (-3.0, 2.0)
        v_whip_xy = (4.0, -4.0)

        def render_frame(shift_bg: Tuple[float, float], shift_whip: Tuple[float, float]) -> torch.Tensor:
            bx = xs - shift_bg[0]
            by = ys - shift_bg[1]
            bg = (
                0.40
                + 0.30 * torch.sin(2.0 * math.pi * bx / 5.0) * torch.cos(2.0 * math.pi * by / 5.0)
                + 0.18 * torch.sin(2.0 * math.pi * (bx + by) / 3.0)
            )
            bg = torch.clamp(bg, 0.05, 0.72)
            cx = (size - 1) * 0.5 + shift_whip[0]
            cy = (size - 1) * 0.5 + shift_whip[1]
            whip_cov = _make_bar_image(size, 45.0, 2.5, 0.0, 1.0, center=(cx, cy))
            return bg * (1.0 - whip_cov) + 0.85 * whip_cov

        luma_a = render_frame((0.0, 0.0), (0.0, 0.0))
        luma_b = render_frame(v_bg_xy, v_whip_xy)
        ridge = run_thin_guard(luma_a, sigma_grain=0.0, min_contrast=0.10)
        self.assertFalse(ridge.creates_layer)

        cand_bg = torch.zeros((2, size, size), dtype=torch.float32)
        cand_bg[0] = v_bg_xy[0]
        cand_bg[1] = v_bg_xy[1]
        cand_whip = torch.zeros((2, size, size), dtype=torch.float32)
        cand_whip[0] = v_whip_xy[0]
        cand_whip[1] = v_whip_xy[1]

        guess = thin_guard_tangent_strip_guess(
            luma_a,
            luma_b,
            ridge,
            [cand_bg, cand_whip],
            strip_half_len=8,
            strip_half_width=1,
        )
        self.assertFalse(guess.creates_layer)

        # Evaluate strictly on interior pixels lying on the true whip centerline.
        dist_whip = torch.abs((xs - (size - 1) * 0.5) * (-math.sqrt(0.5)) + (ys - (size - 1) * 0.5) * math.sqrt(0.5))
        interior = torch.zeros((size, size), dtype=torch.bool)
        interior[16:-16, 16:-16] = True
        eval_mask = ridge.thin_guard_mask & guess.valid_mask & interior & (dist_whip <= 1.2)
        self.assertGreaterEqual(int(eval_mask.sum().item()), 10)

        strip_whip_rate = float((guess.best_candidate_idx[eval_mask] == 1).float().mean().item())
        self.assertGreaterEqual(
            strip_whip_rate,
            0.85,
            f"3x17 tangent strip should select whip motion (idx=1), got {strip_whip_rate:.2%}",
        )
        self.assertTrue((guess.best_sad[eval_mask] <= guess.second_sad[eval_mask] + 1e-6).all())

        # Mandatory same-input negative control: isotropic 17x17 square SAD is overwhelmed by background.
        iso_best = _isotropic_square_sad(luma_a, luma_b, [cand_bg, cand_whip], half_size=8)
        iso_bg_rate = float((iso_best[eval_mask] == 0).float().mean().item())
        self.assertGreaterEqual(
            iso_bg_rate,
            0.85,
            f"Negative control (17x17 isotropic SAD) should choose bg (idx=0), got {iso_bg_rate:.2%}",
        )


class TestPatchLock(unittest.TestCase):
    """Item 6 (patch_lock): midpoint-anchored symmetric zero-blend single-frame lock."""

    def _build_rich_4class_scenario(self) -> Tuple[torch.Tensor, ...]:
        torch.manual_seed(601)
        h, w = 24, 24
        fg_a = torch.zeros((h, w), dtype=torch.bool)
        fg_b = torch.zeros((h, w), dtype=torch.bool)
        fg_a[6:16, 6:14] = True
        fg_b[6:16, 10:18] = True  # Moves +4 px right; creates A_ONLY, BOTH, B_ONLY regions.

        valid_a = torch.ones((h, w), dtype=torch.bool)
        valid_b = torch.ones((h, w), dtype=torch.bool)
        valid_a[0:3, 0:5] = False
        valid_b[0:3, 0:5] = False  # NEITHER region.
        valid_a[20:23, 2:6] = False  # Asymmetric B_ONLY bg.
        valid_b[20:23, 18:22] = False  # Asymmetric A_ONLY bg.

        v_fg_ab = torch.zeros((2, h, w), dtype=torch.float32)
        v_fg_ab[0] = 4.0
        v_fg_ab[1] = -0.5
        v_fg_ba = -v_fg_ab.clone()

        v_bg_ab = torch.zeros((2, h, w), dtype=torch.float32)
        v_bg_ab[0] = -1.0
        v_bg_ab[1] = 0.25
        v_bg_ba = -v_bg_ab.clone()

        frame_a = torch.rand((3, h, w), dtype=torch.float32) * 0.15 + 0.05
        frame_b = torch.rand((3, h, w), dtype=torch.float32) * 0.15 + 0.80
        return v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b, valid_a, valid_b, frame_a, frame_b

    def test_endpoints_s0_s1_exact_0ulp_passthrough(self) -> None:
        v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b, va, vb, frame_a, frame_b = (
            self._build_rich_4class_scenario()
        )
        pair = build_patch_lock_pair(v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b, valid_a=va, valid_b=vb)
        self.assertEqual(pair.card_form, RULE_SPECS["patch_lock"].card_form)
        self.assertEqual(pair.card_ms_est, RULE_SPECS["patch_lock"].card_ms_est)
        self.assertEqual(pair.card_ms_basis, RULE_SPECS["patch_lock"].card_ms_basis)

        m0 = resolve_patch_lock_at_s(pair, 0.0)
        self.assertTrue(m0.passthrough)
        self.assertTrue(m0.zero_blend)
        self.assertTrue((m0.frame_choice == 0).all())
        out0 = fetch_patch_lock_single_frame(frame_a, frame_b, m0)
        self.assertEqual(float((out0 - frame_a).abs().max().item()), 0.0)

        m1 = resolve_patch_lock_at_s(pair, 1.0)
        self.assertTrue(m1.passthrough)
        self.assertTrue(m1.zero_blend)
        self.assertTrue((m1.frame_choice == 1).all())
        out1 = fetch_patch_lock_single_frame(frame_a, frame_b, m1)
        self.assertEqual(float((out1 - frame_b).abs().max().item()), 0.0)

    def test_zero_blend_disjoint_value_bands_and_single_frame_identity(self) -> None:
        v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b, va, vb, frame_a, frame_b = (
            self._build_rich_4class_scenario()
        )
        pair = build_patch_lock_pair(v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b, valid_a=va, valid_b=vb)

        # Constant disjoint frames expose ANY blend > 0.001 instantaneously.
        val_a = 0.12
        val_b = 0.88
        const_a = torch.full_like(frame_a, val_a)
        const_b = torch.full_like(frame_b, val_b)
        zeros = torch.zeros_like(frame_a)

        # Negative control: naive 50/50 blend lands squarely inside the forbidden gap (0.25, 0.75).
        naive_blend = 0.5 * const_a + 0.5 * const_b
        self.assertTrue(((naive_blend > 0.25) & (naive_blend < 0.75)).all())

        for s in (0.1, 0.2, 0.3, 0.4, 0.49, 0.51, 0.6, 0.7, 0.8, 0.9):
            m = resolve_patch_lock_at_s(pair, s)
            self.assertFalse(m.passthrough)
            self.assertTrue(m.zero_blend)
            unique_choices = set(int(x) for x in m.frame_choice.unique().tolist())
            self.assertTrue(unique_choices.issubset({0, 1}), f"Illegal frame_choice values: {unique_choices}")

            out_c = fetch_patch_lock_single_frame(const_a, const_b, m)
            in_gap = (out_c > 0.25) & (out_c < 0.75)
            self.assertFalse(in_gap.any(), f"A+B blend detected at s={s}")

            # Textured frames: every pixel must equal its single-frame fetch with zero contribution from other frame.
            out_tex = fetch_patch_lock_single_frame(frame_a, frame_b, m)
            out_only_a = fetch_patch_lock_single_frame(frame_a, zeros, m)
            out_only_b = fetch_patch_lock_single_frame(zeros, frame_b, m)
            pick_a = m.frame_choice == 0
            pick_b = m.frame_choice == 1
            if pick_a.any():
                diff_a = float((out_tex[:, pick_a] - out_only_a[:, pick_a]).abs().max().item())
                self.assertEqual(diff_a, 0.0, f"Frame B leaked into A-chosen pixel at s={s}")
            if pick_b.any():
                diff_b = float((out_tex[:, pick_b] - out_only_b[:, pick_b]).abs().max().item())
                self.assertEqual(diff_b, 0.0, f"Frame A leaked into B-chosen pixel at s={s}")

    def test_at_most_one_flip_only_at_midpoint(self) -> None:
        v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b, va, vb, _, _ = (
            self._build_rich_4class_scenario()
        )
        pair = build_patch_lock_pair(v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b, valid_a=va, valid_b=vb)

        # Ensure scenario really exercises all 4 visibility classes.
        present = set(int(x) for x in pair.cls_fg.unique().tolist()) | set(
            int(x) for x in pair.cls_bg.unique().tolist()
        )
        for cls_id in (PATCH_CLASS_BOTH, PATCH_CLASS_A_ONLY, PATCH_CLASS_B_ONLY, PATCH_CLASS_NEITHER):
            self.assertIn(cls_id, present, f"Scenario missing class {cls_id}")

        early_s = (0.1, 0.2, 0.3, 0.4, 0.49)
        late_s = (0.51, 0.6, 0.7, 0.8, 0.9)
        all_s = early_s + late_s

        early_res = [resolve_patch_lock_at_s(pair, s) for s in early_s]
        late_res = [resolve_patch_lock_at_s(pair, s) for s in late_s]
        early_choices = [r.frame_choice for r in early_res]
        late_choices = [r.frame_choice for r in late_res]
        all_choices = early_choices + late_choices

        # Zero Lagrangian flips inside s < 0.5 and s > 0.5 for every advected fg patch (moving box)
        # AND exact 1 Lagrangian transition A -> B across s = 0.5 (never vacuous on empty fg_shown):
        fg_early_choices = [r.frame_choice[r.fg_shown] for r in early_res]
        fg_late_choices = [r.frame_choice[r.fg_shown] for r in late_res]
        for s_v, ch_f in zip(early_s, fg_early_choices):
            self.assertGreater(ch_f.numel(), 0, f"Moving fg patch vanished before s=0.5 at s={s_v}")
            self.assertTrue(bool((ch_f == 0).all()), f"Moving fg patch flipped away from A before s=0.5 at s={s_v}")
        for s_v, ch_f in zip(late_s, fg_late_choices):
            self.assertGreater(ch_f.numel(), 0, f"Moving fg patch vanished after s=0.5 at s={s_v}")
            self.assertTrue(bool((ch_f == 1).all()), f"Moving fg patch flipped away from B after s=0.5 at s={s_v}")
        swept_fg = torch.zeros_like(fg_a)
        for r in early_res + late_res:
            swept_fg |= r.fg_shown
        static_bg = ~swept_fg
        self.assertEqual(
            int(_count_choice_flips(early_choices)[static_bg].max().item()),
            0,
            "Static bg flip detected before s=0.5",
        )
        self.assertEqual(
            int(_count_choice_flips(late_choices)[static_bg].max().item()),
            0,
            "Static bg flip detected after s=0.5",
        )

        # Across entire (0, 1) excluding s=0.5:
        #   - Max Eulerian flips MUST be exact 1 (never > 1, and never trivially 0 everywhere);
        #   - Class-consistent PATCH_CLASS_BOTH pixels MUST flip EXACTLY 1 time (strictly at 0.49 -> 0.51);
        #   - Class-consistent PATCH_CLASS_A_ONLY / PATCH_CLASS_B_ONLY pixels MUST flip EXACTLY 0 times!
        all_res = early_res + late_res
        total_flips = _count_choice_flips(all_choices)
        self.assertEqual(
            int(total_flips.max().item()),
            1,
            f"Expected exact max 1 flip across shown moments, got {int(total_flips.max().item())}",
        )

        always_both = torch.ones_like(fg_a)
        always_a_only = torch.ones_like(fg_a)
        always_b_only = torch.ones_like(fg_a)
        for r in all_res:
            always_both &= r.layer_class == PATCH_CLASS_BOTH
            always_a_only &= r.layer_class == PATCH_CLASS_A_ONLY
            always_b_only &= r.layer_class == PATCH_CLASS_B_ONLY
        self.assertGreater(int(always_both.sum().item()), 0, "Expected persistent PATCH_CLASS_BOTH cells")
        self.assertGreater(int(always_a_only.sum().item()), 0, "Expected persistent PATCH_CLASS_A_ONLY cells")
        self.assertGreater(int(always_b_only.sum().item()), 0, "Expected persistent PATCH_CLASS_B_ONLY cells")
        self.assertTrue(
            bool((total_flips[always_both] == 1).all().item()),
            "Persistent PATCH_CLASS_BOTH cells must transition A -> B exactly 1 time across s = 0.5",
        )
        self.assertTrue(
            bool((total_flips[always_a_only] == 0).all().item()),
            "Persistent PATCH_CLASS_A_ONLY cells must have exact 0 flips",
        )
        self.assertTrue(
            bool((total_flips[always_b_only] == 0).all().item()),
            "Persistent PATCH_CLASS_B_ONLY cells must have exact 0 flips",
        )
        for r in all_res:
            self.assertTrue(bool((r.frame_choice[always_a_only] == 0).all().item()))
            self.assertTrue(bool((r.frame_choice[always_b_only] == 1).all().item()))

        # Negative control: alternating sequence definitely triggers >1 flip.
        alt_choices = [torch.full_like(all_choices[0], i % 2) for i in range(len(all_s))]
        self.assertGreater(int(_count_choice_flips(alt_choices).max().item()), 1)

        # Public helper exact contract check (exact 1 flip on BOTH, 0 multi-flip cells).
        stats = measure_patch_lock_flips(pair, all_s)
        self.assertIsInstance(stats, dict)
        self.assertTrue(stats["strictly_binary_source"])
        self.assertEqual(stats["multi_flip_cells"], 0)
        self.assertEqual(stats["max_flips_eulerian"], 1)
        self.assertEqual(stats["max_flips_lagrangian_bg"], 1)
        self.assertEqual(stats["max_flips_lagrangian_fg"], 1)

    def test_exact_0ulp_mirror_symmetry_and_fb_inconsistency(self) -> None:
        v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b, va, vb, frame_a, frame_b = (
            self._build_rich_4class_scenario()
        )
        # Introduce localized FB inconsistency to ensure mirror symmetry holds with use_fb_check=True too.
        v_fg_ab_asym = v_fg_ab.clone()
        v_fg_ba_asym = v_fg_ba.clone()
        v_fg_ab_asym[0, 8:11, 8:11] += 3.0
        v_fg_ba_asym[0, 8:11, 13:16] -= 3.0

        for use_fb in (True, False):
            pair_ab = build_patch_lock_pair(
                v_fg_ab_asym, v_fg_ba_asym, v_bg_ab, v_bg_ba, fg_a, fg_b,
                valid_a=va, valid_b=vb, use_fb_check=use_fb,
            )
            pair_ba = build_patch_lock_pair(
                v_fg_ba_asym, v_fg_ab_asym, v_bg_ba, v_bg_ab, fg_b, fg_a,
                valid_a=vb, valid_b=va, use_fb_check=use_fb,
            )

            # Exact 4-class swap (A_ONLY <-> B_ONLY) and preservation (BOTH, NEITHER).
            for attr in ("cls_fg", "cls_bg"):
                c_ab = getattr(pair_ab, attr)
                c_ba = getattr(pair_ba, attr)
                self.assertTrue(torch.equal(c_ab == PATCH_CLASS_A_ONLY, c_ba == PATCH_CLASS_B_ONLY))
                self.assertTrue(torch.equal(c_ab == PATCH_CLASS_B_ONLY, c_ba == PATCH_CLASS_A_ONLY))
                self.assertTrue(torch.equal(c_ab == PATCH_CLASS_BOTH, c_ba == PATCH_CLASS_BOTH))
                self.assertTrue(torch.equal(c_ab == PATCH_CLASS_NEITHER, c_ba == PATCH_CLASS_NEITHER))

            # Exact 0.0-ULP midpoint velocity negation.
            self.assertEqual(float((pair_ab.v_fg_mid + pair_ba.v_fg_mid).abs().max().item()), 0.0)
            self.assertEqual(float((pair_ab.v_bg_mid + pair_ba.v_bg_mid).abs().max().item()), 0.0)

            # Exact 0.0-ULP pixel-level mirror symmetry for (.2, .8), (.25, .75), (.4, .6).
            for s_low, s_high in ((0.2, 0.8), (0.25, 0.75), (0.4, 0.6)):
                m_ab = resolve_patch_lock_at_s(pair_ab, s_low)
                m_ba = resolve_patch_lock_at_s(pair_ba, s_high)
                self.assertTrue(torch.equal(m_ab.frame_choice, 1 - m_ba.frame_choice))
                self.assertEqual(
                    float((m_ab.src_coords - m_ba.src_coords).abs().max().item()),
                    0.0,
                    f"src_coords mirror mismatch at ({s_low}, {s_high}), use_fb={use_fb}",
                )
                img_ab = fetch_patch_lock_single_frame(frame_a, frame_b, m_ab)
                img_ba = fetch_patch_lock_single_frame(frame_b, frame_a, m_ba)
                self.assertEqual(
                    float((img_ab - img_ba).abs().max().item()),
                    0.0,
                    f"Pixel mirror symmetry broken at ({s_low}, {s_high}), use_fb={use_fb}",
                )

        # Negative control: comparing s=0.2 and s=0.8 WITHOUT swapping (A <-> B) breaks symmetry.
        pair_ab = build_patch_lock_pair(v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b, valid_a=va, valid_b=vb)
        img_02 = fetch_patch_lock_single_frame(frame_a, frame_b, resolve_patch_lock_at_s(pair_ab, 0.2))
        img_08 = fetch_patch_lock_single_frame(frame_a, frame_b, resolve_patch_lock_at_s(pair_ab, 0.8))
        self.assertGreater(float((img_02 - img_08).abs().max().item()), 0.5)

    def test_invalid_s_raises(self) -> None:
        v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b, va, vb, _, _ = (
            self._build_rich_4class_scenario()
        )
        pair = build_patch_lock_pair(v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b, valid_a=va, valid_b=vb)
        for bad_s in (-0.01, 1.01, float("nan"), float("inf")):
            with self.assertRaises(ValueError):
                resolve_patch_lock_at_s(pair, bad_s)


class TestRimRamp(unittest.TestCase):
    """Item 7 (rim_ramp): |dv.n| directional width, opt blur max, L12 non-doubling, tau calibration."""

    def _vertical_edge_mask(self, h: int = 48, w: int = 48) -> torch.Tensor:
        mask = torch.zeros((h, w), dtype=torch.bool)
        mask[:, w // 2 :] = True
        return mask

    def test_directional_normal_projection_vs_l12_negative_control(self) -> None:
        h, w = 48, 48
        fg = self._vertical_edge_mask(h, w)
        v_back = torch.zeros((2, h, w), dtype=torch.float32)
        tau = 0.5
        w_psf = 0.75
        speed = 12.0

        # Rim strip right at the vertical edge (away from top/bottom borders).
        rim = torch.zeros((h, w), dtype=torch.bool)
        rim[8:-8, w // 2 - 1 : w // 2 + 1] = True

        # Parallel motion (vertical, dv . n == 0).
        v_par = torch.zeros((2, h, w), dtype=torch.float32)
        v_par[1] = speed
        res_par = compute_rim_ramp(fg, v_par, v_back, tau=tau, w_psf=w_psf, width_mode="compare_l12")
        self.assertEqual(res_par.card_form, RULE_SPECS["rim_ramp"].card_form)
        self.assertEqual(res_par.card_ms_est, RULE_SPECS["rim_ramp"].card_ms_est)
        self.assertEqual(res_par.card_ms_basis, RULE_SPECS["rim_ramp"].card_ms_basis)

        par_w = float(res_par.effective_width[rim].median().item())
        self.assertAlmostEqual(par_w, w_psf, delta=0.25, msg=f"Parallel edge widened unexpectedly: {par_w}")

        # Negative control: L12 ignores edge normal and over-widens parallel edge.
        l12_par = compute_l12_baseline_rim_width(v_par, shutter_tau=tau)
        l12_par_w = float(l12_par[rim].median().item())
        self.assertGreater(l12_par_w, 3.5, f"L12 negative control expected over-widening, got {l12_par_w}")
        self.assertLess(par_w, l12_par_w * 0.5)

        # Perpendicular motion (horizontal, |dv . n| == speed).
        v_perp = torch.zeros((2, h, w), dtype=torch.float32)
        v_perp[0] = speed
        res_perp = compute_rim_ramp(fg, v_perp, v_back, tau=tau, w_psf=w_psf)
        expected_perp = 0.5 * tau * speed + w_psf
        perp_w = float(res_perp.effective_width[rim].median().item())
        self.assertAlmostEqual(
            perp_w,
            expected_perp,
            delta=0.35,
            msg=f"Perpendicular rim width mismatch: got {perp_w}, expected {expected_perp}",
        )
        self.assertGreater(perp_w, par_w + 2.0)

        # Shared camera pan (relative dv == 0) must stay narrow at w_psf, unlike L12.
        res_rel0 = compute_rim_ramp(fg, v_perp, v_perp.clone(), tau=tau, w_psf=w_psf)
        rel0_w = float(res_rel0.effective_width[rim].median().item())
        self.assertAlmostEqual(rel0_w, w_psf, delta=0.25)
        self.assertGreater(float(compute_l12_baseline_rim_width(v_perp, shutter_tau=tau)[rim].median().item()), 3.5)

        # Alpha ramp sanity: ~0 far outside, ~1 far inside, monotonic across edge.
        self.assertLess(float(res_perp.alpha_ramp[h // 2, 4].item()), 0.01)
        self.assertGreater(float(res_perp.alpha_ramp[h // 2, -4].item()), 0.99)
        row_mid = res_perp.alpha_ramp[h // 2, w // 2 - 6 : w // 2 + 6]
        self.assertTrue((row_mid[1:] >= row_mid[:-1] - 1e-5).all(), "alpha_ramp must be monotonic across straight edge")

    def test_front_optical_blur_uses_max_never_additive_and_clamps_wmax(self) -> None:
        h, w = 48, 48
        fg = self._vertical_edge_mask(h, w)
        v_back = torch.zeros((2, h, w), dtype=torch.float32)
        v_perp = torch.zeros((2, h, w), dtype=torch.float32)
        v_perp[0] = 12.0  # motion_width = 0.5*0.5*12 + 0.75 = 3.75
        rim = torch.zeros((h, w), dtype=torch.bool)
        rim[8:-8, w // 2 - 1 : w // 2 + 1] = True

        res_big_opt = compute_rim_ramp(fg, v_perp, v_back, tau=0.5, w_psf=0.75, w_opt_front=6.0)
        eff_big = float(res_big_opt.effective_width[rim].median().item())
        self.assertAlmostEqual(eff_big, 6.0, delta=0.2)
        # Negative control: must never additively double motion_width + w_opt_front (9.75).
        self.assertLess(eff_big, 3.75 + 6.0 - 2.0)

        res_small_opt = compute_rim_ramp(fg, v_perp, v_back, tau=0.5, w_psf=0.75, w_opt_front=2.0)
        eff_small = float(res_small_opt.effective_width[rim].median().item())
        self.assertAlmostEqual(eff_small, 3.75, delta=0.35)
        self.assertLess(eff_small, 3.75 + 2.0 - 1.0)

        # Spatially varying tensor w_opt_front.
        w_opt_map = torch.full((h, w), 2.0, dtype=torch.float32)
        w_opt_map[: h // 2, :] = 6.5
        res_map = compute_rim_ramp(fg, v_perp, v_back, tau=0.5, w_psf=0.75, w_opt_front=w_opt_map)
        rim_top = torch.zeros_like(rim)
        rim_bot = torch.zeros_like(rim)
        rim_top[8 : h // 2 - 2, w // 2 - 1 : w // 2 + 1] = True
        rim_bot[h // 2 + 2 : -8, w // 2 - 1 : w // 2 + 1] = True
        self.assertAlmostEqual(float(res_map.effective_width[rim_top].median().item()), 6.5, delta=0.2)
        self.assertAlmostEqual(float(res_map.effective_width[rim_bot].median().item()), 3.75, delta=0.35)

        # Clamp strictly to w_max.
        v_fast = torch.zeros((2, h, w), dtype=torch.float32)
        v_fast[0] = 120.0
        res_cap = compute_rim_ramp(fg, v_fast, v_back, tau=0.5, w_psf=0.75, w_opt_front=30.0, w_max=RIM_MAX_HALF_WIDTH_PX)
        self.assertLessEqual(float(res_cap.effective_width.max().item()), RIM_MAX_HALF_WIDTH_PX + 1e-5)

    def test_width_modes_non_doubling_and_compare_l12(self) -> None:
        h, w = 48, 48
        fg = self._vertical_edge_mask(h, w)
        v_back = torch.zeros((2, h, w), dtype=torch.float32)
        v_perp = torch.zeros((2, h, w), dtype=torch.float32)
        v_perp[0] = 12.0
        rim = torch.zeros((h, w), dtype=torch.bool)
        rim[8:-8, w // 2 - 1 : w // 2 + 1] = True
        l12_override = torch.full((h, w), 5.5, dtype=torch.float32)

        res_rep = compute_rim_ramp(fg, v_perp, v_back, tau=0.5, w_psf=0.75, width_mode="replace", l12_width_override=l12_override)
        res_env = compute_rim_ramp(fg, v_perp, v_back, tau=0.5, w_psf=0.75, width_mode="envelope", l12_width_override=l12_override)
        res_cmp = compute_rim_ramp(fg, v_perp, v_back, tau=0.5, w_psf=0.75, width_mode="compare_l12", l12_width_override=l12_override)

        rep_w = float(res_rep.effective_width[rim].median().item())
        env_w = float(res_env.effective_width[rim].median().item())
        cmp_w = float(res_cmp.effective_width[rim].median().item())

        self.assertAlmostEqual(env_w, max(rep_w, 5.5), delta=0.2)
        self.assertLess(env_w, rep_w + 5.5 - 2.0, "envelope mode must NEVER additively double L12")
        self.assertAlmostEqual(cmp_w, rep_w, delta=1e-5)
        self.assertIsNotNone(res_cmp.alpha_l12_box)
        self.assertTrue(torch.isfinite(res_cmp.alpha_l12_box).all())
        self.assertGreaterEqual(float(res_cmp.alpha_l12_box.min().item()), 0.0)
        self.assertLessEqual(float(res_cmp.alpha_l12_box.max().item()), 1.0)
        self.assertGreaterEqual(res_cmp.outline_tile_share_pct, 0.0)
        self.assertLessEqual(res_cmp.outline_tile_share_pct, 100.0)

        with self.assertRaises(ValueError):
            compute_rim_ramp(fg, v_perp, v_back, width_mode="invalid_mode")

    def test_high_snr_empirical_alpha_preserved_with_negative_control(self) -> None:
        h, w = 48, 48
        fg = self._vertical_edge_mask(h, w)
        v_back = torch.zeros((2, h, w), dtype=torch.float32)
        v_perp = torch.zeros((2, h, w), dtype=torch.float32)
        v_perp[0] = 10.0

        # Delicate non-monotonic empirical hair alpha values right on the rim.
        emp = torch.zeros((h, w), dtype=torch.float32)
        high_snr = torch.zeros((h, w), dtype=torch.bool)
        pattern = torch.tensor([0.05, 0.92, 0.14, 0.88, 0.08, 0.95], dtype=torch.float32)
        high_snr[16:22, w // 2 - 2 : w // 2 + 2] = True
        emp[16:22, w // 2 - 2 : w // 2 + 2] = pattern.unsqueeze(1).expand(6, 4)

        res_prot = compute_rim_ramp(fg, v_perp, v_back, empirical_alpha=emp, high_snr_mask=high_snr)
        # Negative control: without high_snr_mask, analytic ramp overwrites hair alpha.
        res_unprot = compute_rim_ramp(fg, v_perp, v_back, empirical_alpha=emp, high_snr_mask=torch.zeros_like(high_snr))

        prot_diff = float((res_prot.alpha_ramp[high_snr] - emp[high_snr]).abs().max().item())
        unprot_diff = float((res_unprot.alpha_ramp[high_snr] - emp[high_snr]).abs().max().item())
        self.assertLessEqual(prot_diff, 1e-6, f"high_snr_mask failed to preserve empirical alpha: diff={prot_diff}")
        self.assertGreater(unprot_diff, 0.25, "Negative control without high_snr_mask should overwrite empirical hair alpha")

    def test_calibrate_shutter_tau_median_filtering_and_fallback(self) -> None:
        # Clamped median test with extreme outlier.
        streaks = [(2.0, 10.0), (4.0, 10.0), (4.0, 10.0), (5.0, 10.0), (1000.0, 1.0)]
        cal = calibrate_shutter_tau(fast_objects_streaks=streaks)
        self.assertFalse(cal.used_default_fallback)
        self.assertEqual(cal.n_samples, 5)
        self.assertAlmostEqual(cal.tau, 0.4, places=5)

        # Invalid / non-finite / zero / negative speed filtering.
        noisy_samples = [
            (0.0, 0.0),
            (5.0, 0.0),
            (float("nan"), 10.0),
            (5.0, float("inf")),
            (-3.0, 10.0),
            (5.0, -10.0),
            (4.0, 8.0),   # 0.5
            (6.0, 12.0),  # 0.5
        ]
        cal_clean = calibrate_shutter_tau(fast_objects_streaks=noisy_samples)
        self.assertFalse(cal_clean.used_default_fallback)
        self.assertEqual(cal_clean.n_samples, 2)
        self.assertAlmostEqual(cal_clean.tau, 0.5, places=5)

        # Visible default fallback when empty or all invalid (Rule 4).
        for bad in ([], [(float("nan"), 1.0), (3.0, 0.0)]):
            cal_fb = calibrate_shutter_tau(fast_objects_streaks=bad, default_tau=0.35)
            self.assertTrue(cal_fb.used_default_fallback)
            self.assertEqual(cal_fb.n_samples, 0)
            self.assertAlmostEqual(cal_fb.tau, 0.35, places=6)
            self.assertTrue(isinstance(cal_fb.source, str) and len(cal_fb.source) > 0)

        # Integration into compute_rim_ramp when tau=None.
        fg = self._vertical_edge_mask(48, 48)
        v_perp = torch.zeros((2, 48, 48), dtype=torch.float32)
        v_perp[0] = 10.0
        v_back = torch.zeros_like(v_perp)
        res_cal = compute_rim_ramp(fg, v_perp, v_back, tau=None, fast_objects_streaks=[(8.0, 10.0)])
        self.assertAlmostEqual(res_cal.tau_used, 0.8, places=5)
        self.assertTrue(isinstance(res_cal.tau_source, str) and len(res_cal.tau_source) > 0)


class TestRoundsOrchestration(unittest.TestCase):
    """Entry #5 (rounds): '1', '2', 'doubt_only' with 0.0-ULP non-doubt preservation."""

    def test_normalize_rounds_mode_valid_and_rejects_invalid(self) -> None:
        self.assertEqual(normalize_rounds_mode("1"), "1")
        self.assertEqual(normalize_rounds_mode(1), "1")
        self.assertEqual(normalize_rounds_mode("2"), "2")
        self.assertEqual(normalize_rounds_mode(2), "2")
        self.assertEqual(normalize_rounds_mode("doubt_only"), "doubt_only")

        for bad in (0, "0", 3, "3", -1, 10, "three", "all", ""):
            with self.assertRaises(ValueError, msg=f"Should reject invalid rounds_mode={bad!r}"):
                normalize_rounds_mode(bad)

    def test_build_doubt_mask_union_and_validation(self) -> None:
        a = torch.tensor([[True, False], [False, False]])
        b = torch.tensor([[False, True], [False, False]])
        c = torch.tensor([[False, False], [True, False]])
        u = build_doubt_mask(unsure_mask=a, contradiction_mask=b, outline_mask=c)
        expected = torch.tensor([[True, True], [True, False]])
        self.assertEqual(u.dtype, torch.bool)
        self.assertTrue(torch.equal(u, expected))

        u_partial = build_doubt_mask(unsure_mask=a, contradiction_mask=None, outline_mask=c)
        self.assertTrue(torch.equal(u_partial, a | c))

        with self.assertRaises(ValueError):
            build_doubt_mask()
        with self.assertRaises(ValueError):
            build_doubt_mask(unsure_mask=a, outline_mask=torch.zeros((3, 3), dtype=torch.bool))

    def test_rounds_mode_1_never_invokes_round2(self) -> None:
        r1 = torch.arange(2 * 6 * 6, dtype=torch.float32).reshape(2, 6, 6)
        r1_snap = r1.clone()
        calls = {"r2": 0}

        def r2_forbidden(*args, **kwargs):
            calls["r2"] += 1
            raise AssertionError("round2_fn must NEVER be invoked in rounds_mode='1'")

        for mode in ("1", 1):
            res = run_with_rounds(
                lambda: r1.clone(),
                r2_forbidden,
                torch.ones((6, 6), dtype=torch.bool),
                mode,
            )
            self.assertFalse(res.round2_invoked)
            self.assertEqual(calls["r2"], 0)
            self.assertEqual(res.rounds_mode, "1")
            self.assertEqual(res.elapsed_r2_ms, 0.0)
            self.assertEqual(res.card_form, RULE_SPECS["rounds"].card_form)
            self.assertEqual(res.card_ms_est, RULE_SPECS["rounds"].card_ms_est)
            self.assertEqual(res.card_ms_basis, RULE_SPECS["rounds"].card_ms_basis)
            self.assertTrue(torch.equal(res.output, r1_snap))

    def test_rounds_mode_2_passes_unmodified_original_evidence(self) -> None:
        torch.manual_seed(5001)
        orig_ev = torch.randn((2, 8, 8), dtype=torch.float32)
        orig_snap = orig_ev.clone()
        r1_guess = torch.full((2, 8, 8), 77.0, dtype=torch.float32)
        seen = {"called": False, "evidence_matched": False}

        def r2_fn(*args, **kwargs):
            seen["called"] = True
            ev = kwargs.get("original_evidence", args[2] if len(args) > 2 else None)
            self.assertIsNotNone(ev, "round2_fn did not receive original_evidence")
            seen["evidence_matched"] = bool(torch.equal(ev, orig_snap))
            return ev * 2.0

        res = run_with_rounds(
            lambda: r1_guess.clone(),
            r2_fn,
            torch.zeros((8, 8), dtype=torch.bool),
            "2",
            original_evidence=orig_ev,
        )
        self.assertTrue(seen["called"])
        self.assertTrue(seen["evidence_matched"], "round2_fn received altered/substituted evidence instead of original_evidence")
        self.assertTrue(res.round2_invoked)
        self.assertEqual(res.rounds_mode, "2")
        self.assertAlmostEqual(res.doubt_share_pct, 100.0, places=4)
        self.assertTrue(torch.equal(res.output, orig_snap * 2.0))
        self.assertTrue(torch.equal(orig_ev, orig_snap))

    def test_rounds_mode_doubt_only_hostile_round2_0ulp_preservation(self) -> None:
        torch.manual_seed(5002)
        r1_orig = torch.randn((2, 10, 10), dtype=torch.float32)
        r1_snap = r1_orig.clone()
        r1_live = r1_orig.clone()
        doubt = torch.zeros((10, 10), dtype=torch.bool)
        doubt[2:5, 3:7] = True  # 12% of cells.
        orig_ev = torch.randn((2, 10, 10), dtype=torch.float32)
        orig_ev_snap = orig_ev.clone()

        raw_hostile_out = {}

        def hostile_r2(*args, **kwargs):
            prev = args[0]
            # Hostile in-place mutation of round1 state across ALL cells.
            prev.fill_(999.0)
            # Hostile output injects NaN into EVERY non-doubt cell.
            out = torch.full_like(prev, float("nan"))
            out[:, doubt] = -7.5
            raw_hostile_out["tensor"] = out.clone()
            ev = kwargs.get("original_evidence", args[2] if len(args) > 2 else None)
            self.assertIsNotNone(ev)
            self.assertTrue(torch.equal(ev, orig_ev_snap))
            return out

        res = run_with_rounds(
            lambda: r1_live,
            hostile_r2,
            lambda _r1: doubt.clone(),  # Also tests callable doubt_mask.
            "doubt_only",
            original_evidence=orig_ev,
        )
        self.assertTrue(res.round2_invoked)
        self.assertEqual(res.rounds_mode, "doubt_only")
        expected_pct = 100.0 * float(doubt.float().mean().item())
        self.assertAlmostEqual(res.doubt_share_pct, expected_pct, places=4)

        # Every non-doubt cell MUST be 0.0-ULP bit-for-bit identical to Round 1.
        self.assertTrue(
            torch.equal(res.output[:, ~doubt], r1_snap[:, ~doubt]),
            "Hostile round2 corrupted non-doubt cells!",
        )
        self.assertTrue(torch.equal(r1_live, r1_snap), "round2 mutated caller's Round 1 tensor in place!")
        # Every doubt cell MUST carry Round 2's update.
        self.assertTrue((res.output[:, doubt] == -7.5).all())

        # Negative control: unmerged hostile output poisons 100% of non-doubt cells with NaN.
        self.assertTrue(torch.isnan(raw_hostile_out["tensor"][:, ~doubt]).all())

    def test_rounds_mode_doubt_only_empty_mask_skips_round2(self) -> None:
        r1 = torch.ones((2, 6, 6), dtype=torch.float32) * 3.25
        empty = torch.zeros((6, 6), dtype=torch.bool)

        def fail_if_called(*args, **kwargs):
            raise AssertionError("round2_fn must be skipped when doubt_mask is empty")

        ev = torch.ones((2, 6, 6), dtype=torch.float32) * 1.5
        res = run_with_rounds(
            lambda: r1.clone(), fail_if_called, empty, "doubt_only", original_evidence=ev
        )
        self.assertFalse(res.round2_invoked)
        self.assertAlmostEqual(res.doubt_share_pct, 0.0, places=6)
        self.assertTrue(torch.equal(res.output, r1))

        # Control: flipping a single cell True MUST invoke round2_fn.
        one_cell = empty.clone()
        one_cell[2, 3] = True
        called = {"yes": False}

        def r2_one(prev, *args, **kwargs):
            called["yes"] = True
            out = prev.clone()
            out[:, one_cell] = 9.0
            return out

        res_one = run_with_rounds(
            lambda: r1.clone(), r2_one, one_cell, "doubt_only", original_evidence=ev
        )
        self.assertTrue(called["yes"])
        self.assertTrue(res_one.round2_invoked)
        self.assertTrue((res_one.output[:, one_cell] == 9.0).all())
        self.assertTrue(torch.equal(res_one.output[:, ~one_cell], r1[:, ~one_cell]))


if __name__ == "__main__":
    unittest.main()
