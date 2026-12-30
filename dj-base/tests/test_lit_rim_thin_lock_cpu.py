"""test_lit_rim_thin_lock_cpu.py: Pure-CPU unit + negative-control tests for Literature Items 4-7 & Entry #5.

Strictly pure CPU (CUDA_VISIBLE_DEVICES=-1, OMP_NUM_THREADS=1, MKL_NUM_THREADS=1; ZERO GPU usage).
Covers:
  1. Card metadata & zero clip-name / place-ID / hardcoded-size AST lint on lit_rim_thin_lock.py.
  2. Item 4 (`bend_field`): exact discrete adjoints, noisy affine bending ramp vs TV staircasing
     negative control, colour-blind sharp internal fold vs L2 blur negative control, tau=0 wipeout
     bridging, and multi-owner 0.0-ULP isolation.
  3. Item 5 (`thin_guard`): 2/3/4 px bright & dark bars at 0/45/90 deg (tangent angle < 5 deg &
     unbiased width), pure film grain -> 0 false ridges (vs un-gated negative control), 90 & 60 deg
     X-crossing suppression (vs un-suppressed negative control), oriented 3x17 tangent-strip motion
     guess (vs square 8x8 block negative control), and creates_layer == False invariant.
  4. Item 6 (`patch_lock`): moving fg + bg + trailing wake + leading occlusion across
     s in {0.2, 0.4, 0.5, 0.6, 0.8} proving <=1 flip per patch & per pixel, 0 A+B blends, exact
     0.0-ULP .8 == .2 & .6 == .4 mirror symmetry, exact s=0/1 passthrough, and negative controls.
  5. Item 7 (`rim_ramp`): monotonic width vs |dv.n|, tangential-motion invariance, front optical blur
     width (blurred shoulder vs sharp cheek), fast_objects shutter tau calibration, and non-doubling
     direct comparison vs L12 baseline width + negative controls.
  6. Entry #5 (`rounds`): "1" never invokes round 2, "2" updates full frame from original evidence,
     "doubt_only" updates strictly doubt_mask & preserves confident pixels 0.0-ULP even under hostile
     in-place/full-frame mutation, plus fail-loud validation.
"""
from __future__ import annotations

import os

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["OMP_NUM_THREADS"] = "1"
os.environ["MKL_NUM_THREADS"] = "1"
os.environ["ME_DEV"] = "cpu"

import ast
from collections import namedtuple
from dataclasses import dataclass
import math
import re
import sys
import unittest
from typing import List, Optional, Tuple

import torch
import torch.nn.functional as Fn

# Hard pure-CPU guard (ZERO CUDA usage permitted)
torch.cuda.is_available = lambda: False
torch.cuda.empty_cache = lambda: None
torch.set_grad_enabled(False)
torch.set_num_threads(1)

DJ_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if DJ_ROOT not in sys.path:
    sys.path.insert(0, DJ_ROOT)

from settings import VALID_CARD_FORMS
from stations.lit_rim_thin_lock import (
    PATCH_CLASS_A_ONLY,
    PATCH_CLASS_B_ONLY,
    PATCH_CLASS_BOTH,
    PATCH_CLASS_NEITHER,
    RIM_DEFAULT_W_PSF_PX,
    RULE_SPECS,
    TGV2_DEFAULT_ITERS,
    _tgv_masked_grad,
    _tgv_masked_grad_adj,
    _tgv_masked_sym_grad,
    _tgv_masked_sym_grad_adj,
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


def _render_antialiased_bar(
    H: int,
    W: int,
    angle_deg: float,
    width_px: float,
    amplitude: float = 120.0,
    base_luma: float = 400.0,
    center: Tuple[float, float] = (0.0, 0.0),
    supersample: int = 5,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Render an exact sub-pixel anti-aliased bar of width `width_px` at tangent `angle_deg`."""
    cy = (H - 1) * 0.5 + center[1]
    cx = (W - 1) * 0.5 + center[0]
    rad = math.radians(angle_deg)
    # Tangent t = (cos, sin), normal n = (-sin, cos)
    nx, ny = -math.sin(rad), math.cos(rad)

    yy, xx = torch.meshgrid(
        torch.arange(H, dtype=torch.float32),
        torch.arange(W, dtype=torch.float32),
        indexing="ij",
    )
    offs = torch.linspace(-0.5 + 0.5 / supersample, 0.5 - 0.5 / supersample, supersample)
    cov = torch.zeros((H, W), dtype=torch.float32)
    half_w = 0.5 * float(width_px)
    for oy in offs:
        for ox in offs:
            dist = ((xx + float(ox) - cx) * nx + (yy + float(oy) - cy) * ny).abs()
            cov = cov + (dist <= half_w).float()
    cov = cov / float(supersample * supersample)
    img = base_luma + amplitude * cov
    center_dist = ((xx - cx) * nx + (yy - cy) * ny).abs()
    return img, center_dist


class TestCardMetadataAndASTLint(unittest.TestCase):
    def _scan_source(self, src: str, filename: str) -> List[str]:
        try:
            from ast_lint_helper import scan_algorithm_source
        except ImportError:
            import importlib.util

            _hp = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ast_lint_helper.py")
            _sp = importlib.util.spec_from_file_location("ast_lint_helper", _hp)
            assert _sp is not None and _sp.loader is not None
            _mod = importlib.util.module_from_spec(_sp)
            _sp.loader.exec_module(_mod)
            scan_algorithm_source = _mod.scan_algorithm_source

        return scan_algorithm_source(src, filename)

    def test_zero_clip_names_places_sizes_in_lit_rim_thin_lock_with_negative_control(self):
        # Negative control: synthetic offending snippet MUST trigger all 4 violation classes
        bad_src = 'import opt6_pieces\nCLIP = "Jockey"\nPLACE = "B21"\nW = 3840\n'
        neg_viols = self._scan_source(bad_src, "<negative_control>")
        self.assertGreaterEqual(len(neg_viols), 4, f"AST lint negative control failed: {neg_viols}")

        target = os.path.join(DJ_ROOT, "stations", "lit_rim_thin_lock.py")
        with open(target, "r", encoding="utf-8") as fh:
            src = fh.read()
        viols = self._scan_source(src, "stations/lit_rim_thin_lock.py")
        self.assertEqual(viols, [], f"AST lint violations in lit_rim_thin_lock.py: {viols}")

        # Verify zero stray .pyc cache file generated for our new module (under -B execution)
        pyc_dir = os.path.join(DJ_ROOT, "stations", "__pycache__")
        if os.path.isdir(pyc_dir):
            stray = [fn for fn in os.listdir(pyc_dir) if fn.startswith("lit_rim_thin_lock")]
            self.assertEqual(stray, [], f"Stray pycache files found: {stray}")

    def test_all_five_switches_declare_valid_card_form_and_honest_costs(self):
        expected = {
            "bend_field": ("cells", 4),
            "thin_guard": (("outline tiles", "needs all pixels"), 3),
            "patch_lock": ("cells", 6),
            "rim_ramp": ("outline tiles", 6),
            "rounds": ("cells", 3),
        }
        self.assertEqual(set(RULE_SPECS.keys()), set(expected.keys()))
        for name, (exp_form, exp_station) in expected.items():
            spec = RULE_SPECS[name]
            self.assertEqual(spec.station, exp_station)
            self.assertIn(spec.card_form, VALID_CARD_FORMS)
            if isinstance(exp_form, tuple):
                self.assertIn(spec.card_form, exp_form)
            else:
                self.assertEqual(spec.card_form, exp_form)
            self.assertTrue(math.isfinite(spec.card_ms_est) and spec.card_ms_est > 0.0)
            self.assertGreater(len(spec.card_ms_basis.strip()), 20)


class TestItem4BendFieldTGV2(unittest.TestCase):
    def test_exact_masked_discrete_adjoints(self):
        """Verify <grad_Omega(u), p> == <u, grad^*(p)> and <eps_Omega(w), q> == <w, eps^*(q)>."""
        g = torch.Generator().manual_seed(11)
        H, W = 16, 20
        owner_id = torch.zeros((H, W), dtype=torch.long)
        owner_id[2:14, 2:10] = 1
        owner_id[3:15, 10:18] = 2

        ex = torch.zeros((H, W), dtype=torch.bool)
        ey = torch.zeros((H, W), dtype=torch.bool)
        ex[:, :-1] = (owner_id[:, :-1] > 0) & (owner_id[:, :-1] == owner_id[:, 1:])
        ey[:-1, :] = (owner_id[:-1, :] > 0) & (owner_id[:-1, :] == owner_id[1:, :])
        ex2 = torch.zeros((H, W), dtype=torch.bool)
        ey2 = torch.zeros((H, W), dtype=torch.bool)
        exy_y = torch.zeros((H, W), dtype=torch.bool)
        exy_x = torch.zeros((H, W), dtype=torch.bool)
        ex2[:, :-1] = ex[:, :-1] & ex[:, 1:]
        ey2[:-1, :] = ey[:-1, :] & ey[1:, :]
        exy_y[:-1, :] = ex[:-1, :] & ex[1:, :] & ey[:-1, :]
        exy_x[:, :-1] = ey[:, :-1] & ey[:, 1:] & ex[:, :-1]

        u = torch.randn((2, H, W), generator=g)
        px = torch.randn((2, H, W), generator=g)
        py = torch.randn((2, H, W), generator=g)
        gx, gy = _tgv_masked_grad(u, ex.float(), ey.float())
        lhs1 = float((gx * px + gy * py).sum().item())
        rhs1 = float((u * _tgv_masked_grad_adj(px, py, ex.float(), ey.float())).sum().item())
        self.assertAlmostEqual(lhs1, rhs1, delta=1e-4 * (abs(lhs1) + 1.0))

        wx = torch.randn((2, H, W), generator=g)
        wy = torch.randn((2, H, W), generator=g)
        qxx = torch.randn((2, H, W), generator=g)
        qyy = torch.randn((2, H, W), generator=g)
        qxy = torch.randn((2, H, W), generator=g)
        exx, eyy, exy_s = _tgv_masked_sym_grad(wx, wy, ex2.float(), ey2.float(), exy_y.float(), exy_x.float())
        lhs2 = float((exx * qxx + eyy * qyy + exy_s * qxy).sum().item())
        ax, ay = _tgv_masked_sym_grad_adj(qxx, qyy, qxy, ex2.float(), ey2.float(), exy_y.float(), exy_x.float())
        rhs2 = float((wx * ax + wy * ay).sum().item())
        self.assertAlmostEqual(lhs2, rhs2, delta=1e-4 * (abs(lhs2) + 1.0))

    def test_linear_bending_ramp_beats_tv_staircasing_negative_control(self):
        """TGV^2 reproduces a noisy linearly bending velocity ramp without TV staircasing."""
        H, W = 32, 44
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        owner = (yy >= 4) & (yy < H - 4) & (xx >= 4) & (xx < W - 4)
        u_true = torch.stack(
            [
                2.0 + 0.45 * (xx - 22.0) - 0.15 * (yy - 16.0),
                -1.0 + 0.20 * (xx - 22.0) + 0.35 * (yy - 16.0),
            ],
            dim=0,
        )
        g = torch.Generator().manual_seed(42)
        noise = torch.randn(u_true.shape, generator=g) * 0.45
        u_raw = torch.where(owner[None], u_true + noise, torch.zeros_like(u_true))

        # TGV^2 (K=24) vs negative control: first-order TV (E == 0) with strong denoising weight
        res_tgv = solve_bend_field_tgv2(u_raw, owner, alpha1=1.2, alpha0=2.4, n_iters=TGV2_DEFAULT_ITERS, enable_strain=True)
        res_tv = solve_bend_field_tgv2(u_raw, owner, alpha1=1.2, alpha0=2.4, n_iters=TGV2_DEFAULT_ITERS, enable_strain=False)

        self.assertEqual(res_tgv.card_form, "cells")
        self.assertTrue(res_tgv.diagnostics["colour_blind"])

        rmse_raw = float(((u_raw - u_true)[:, owner].pow(2).mean()).sqrt().item())
        rmse_tgv = float(((res_tgv.u - u_true)[:, owner].pow(2).mean()).sqrt().item())
        rmse_tv = float(((res_tv.u - u_true)[:, owner].pow(2).mean()).sqrt().item())

        # Measure staircasing via interior 2nd derivative energy ||d^2 u / dx^2|| (exact 0 for linear ramp!)
        inner = (yy >= 6) & (yy < H - 6) & (xx >= 6) & (xx < W - 6)
        d2_tgv = (res_tgv.u[:, :, 2:] - 2.0 * res_tgv.u[:, :, 1:-1] + res_tgv.u[:, :, :-2])
        d2_tv = (res_tv.u[:, :, 2:] - 2.0 * res_tv.u[:, :, 1:-1] + res_tv.u[:, :, :-2])
        stair_tgv = float(d2_tgv[:, inner[:, 1:-1]].abs().mean().item())
        stair_tv = float(d2_tv[:, inner[:, 1:-1]].abs().mean().item())

        # TGV^2 denoises well below raw noise AND beats TV negative control on both RMSE and staircasing!
        self.assertLess(rmse_tgv, 0.22, f"TGV^2 ramp RMSE too high: {rmse_tgv:.4f}")
        self.assertLess(rmse_tgv, rmse_raw * 0.55)
        self.assertGreater(rmse_tv, rmse_tgv * 2.0, f"TV negative control did not degrade enough: tv={rmse_tv:.4f} vs tgv={rmse_tgv:.4f}")
        self.assertLess(stair_tgv, 0.06, f"TGV^2 residual curvature too high: {stair_tgv:.4f}")
        self.assertGreater(stair_tv, stair_tgv * 2.0, f"TV negative control did not staircase: tv={stair_tv:.4f} vs tgv={stair_tgv:.4f}")

        # Verify affine strain E recovered the true slopes (dux/dx = 0.45, duy/dy = 0.35)
        est_dux_dx = float(res_tgv.strain[0, 0][inner].mean().item())
        est_duy_dy = float(res_tgv.strain[1, 1][inner].mean().item())
        self.assertAlmostEqual(est_dux_dx, 0.45, delta=0.05)
        self.assertAlmostEqual(est_duy_dy, 0.35, delta=0.05)

    def test_colour_blind_sharp_fold_discontinuity_and_tau_zero_hole(self):
        """TGV^2 preserves a sharp colour-blind internal fold jump while L2 Gaussian smears it."""
        H, W = 28, 36
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        owner = (yy >= 3) & (yy < H - 3) & (xx >= 3) & (xx < W - 3)
        fold_x = W // 2
        u_true = torch.zeros((2, H, W), dtype=torch.float32)
        u_true[0] = torch.where(xx < fold_x, torch.full((H, W), -4.0), torch.full((H, W), 6.0))
        u_true[1] = torch.where(xx < fold_x, torch.full((H, W), 1.0), torch.full((H, W), -3.0))

        g = torch.Generator().manual_seed(7)
        u_raw = u_true + torch.randn(u_true.shape, generator=g) * 0.25

        # Note: solve_bend_field_tgv2 takes NO image/colour input -> strictly colour-blind even on 0-contrast!
        res = solve_bend_field_tgv2(u_raw, owner, alpha1=0.5, alpha0=1.0, n_iters=TGV2_DEFAULT_ITERS)

        # Negative control: L2 isotropic diffusion (Gaussian blur sigma=2.5) on the exact same input
        r_k = 6
        kx = torch.exp(-0.5 * (torch.arange(-r_k, r_k + 1, dtype=torch.float32) / 2.5) ** 2)
        kx = kx / kx.sum()
        u_l2 = Fn.conv2d(
            Fn.conv2d(Fn.pad(u_raw[:, None], (r_k, r_k, r_k, r_k), mode="replicate"), kx[None, None, None, :]),
            kx[None, None, :, None],
        )[:, 0]

        mid_rows = (yy >= 6) & (yy < H - 6)
        jump_tgv = float((res.u[0, :, fold_x] - res.u[0, :, fold_x - 1])[mid_rows[:, fold_x]].mean().item())
        jump_l2 = float((u_l2[0, :, fold_x] - u_l2[0, :, fold_x - 1])[mid_rows[:, fold_x]].mean().item())
        near_fold = owner & ((xx - fold_x).abs() <= 2)
        err_tgv_near = float((res.u - u_true)[:, near_fold].abs().mean().item())
        err_l2_near = float((u_l2 - u_true)[:, near_fold].abs().mean().item())

        self.assertGreater(jump_tgv, 9.0, f"TGV^2 smeared sharp 10-px fold jump to {jump_tgv:.2f}")
        self.assertLess(jump_l2, 4.0, f"L2 negative control failed to smear fold: {jump_l2:.2f}")
        self.assertLess(err_tgv_near, 0.35)
        self.assertGreater(err_l2_near, 1.5, f"L2 negative control near-fold error too small: {err_l2_near:.2f}")

        # Test tau = 0 on unknown blur wipeout hole inside a linear bending ramp
        u_ramp = torch.stack([1.0 + 0.3 * xx, -0.5 + 0.2 * yy], dim=0)
        unk_hole = (yy >= 12) & (yy < 16) & (xx >= 16) & (xx < 20)
        u_corrupt = torch.where(unk_hole[None], torch.full_like(u_ramp, 99.0), u_ramp)
        res_hole = solve_bend_field_tgv2(u_corrupt, owner, unknown_mask=unk_hole, alpha1=0.6, alpha0=1.2, n_iters=24)
        self.assertEqual(float(res_hole.tau_effective[unk_hole].max().item()), 0.0)
        hole_err = float((res_hole.u - u_ramp)[:, unk_hole].abs().mean().item())
        self.assertLess(hole_err, 0.35, f"TGV^2 failed to bridge tau=0 hole cleanly: err={hole_err:.4f}")

    def test_multi_owner_zero_cross_owner_leakage(self):
        """Adjacent owners (incl. 1-cell neck/corner wrapped by Owner 2 ramp) have 0.0 ULP bleed in u & strain."""
        H, W = 20, 24
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        owners = torch.zeros((H, W), dtype=torch.long)
        # Owner 1 has a main body plus a 1-cell-wide protrusion wrapped on 2 sides by Owner 2
        owners[2:14, 2:11] = 1
        owners[4:16, 11:12] = 1
        owners[2:18, 12:22] = 2
        owners[14:18, 8:11] = 2

        u_both = torch.zeros((2, H, W), dtype=torch.float32)
        # Owner 1: constant velocity (zero strain)
        u_both[0, owners == 1] = 8.0
        u_both[1, owners == 1] = -2.0
        # Owner 2: strong non-constant velocity ramp immediately touching Owner 1 on multiple sides
        u_both[0] = torch.where(owners == 2, -14.0 + 3.5 * (xx - 12.0) + 2.0 * yy, u_both[0])
        u_both[1] = torch.where(owners == 2, 9.0 - 2.5 * (xx - 12.0) + 4.0 * yy, u_both[1])

        res_joint = solve_bend_field_tgv2(u_both, owners, n_iters=TGV2_DEFAULT_ITERS)
        res_only1 = solve_bend_field_tgv2(u_both, owners == 1, n_iters=TGV2_DEFAULT_ITERS)
        self.assertTrue(
            torch.equal(res_joint.u[:, owners == 1], res_only1.u[:, owners == 1]),
            "Owner 2 ramp leaked across boundary into Owner 1 velocity u!",
        )
        self.assertTrue(
            torch.equal(res_joint.strain[:, :, owners == 1], res_only1.strain[:, :, owners == 1]),
            "Owner 2 ramp leaked across boundary into Owner 1 affine strain!",
        )

    def test_bend_field_nonfinite_tau_u_raw_and_all_zero_tau(self):
        """NaN/+Inf in tau or u_raw and all-zero tau owners produce zero NaN/Inf propagation."""
        H, W = 16, 20
        owners = torch.zeros((H, W), dtype=torch.long)
        owners[2:14, 2:10] = 1
        owners[2:14, 12:18] = 2  # All-zero tau owner

        u_raw = torch.ones((2, H, W), dtype=torch.float32) * 3.0
        u_raw[0, 5, 5] = float("nan")
        u_raw[1, 6, 6] = float("-inf")
        u_raw[0, 9, 5] = float("inf")

        tau = torch.where(owners == 1, torch.ones((H, W)), torch.zeros((H, W)))
        tau[4, 4] = float("inf")
        tau[7, 7] = float("nan")
        tau[8, 8] = 1e38  # Extreme finite weight must not overflow float32 prox!

        res = solve_bend_field_tgv2(u_raw, owners, tau=tau, n_iters=TGV2_DEFAULT_ITERS)
        self.assertTrue(torch.isfinite(res.u).all(), "Non-finite u produced from +Inf/NaN tau or u_raw!")
        self.assertTrue(torch.isfinite(res.strain).all(), "Non-finite strain produced!")
        self.assertTrue(torch.isfinite(res.tau_effective).all(), "Non-finite tau_effective produced!")
        # Non-finite tau and non-finite u_raw slots MUST be zeroed in tau_effective
        self.assertEqual(float(res.tau_effective[4, 4].item()), 0.0)
        self.assertEqual(float(res.tau_effective[7, 7].item()), 0.0)
        self.assertEqual(float(res.tau_effective[5, 5].item()), 0.0)
        self.assertEqual(float(res.tau_effective[6, 6].item()), 0.0)
        self.assertEqual(float(res.tau_effective[9, 5].item()), 0.0)
        self.assertGreaterEqual(res.diagnostics.get("n_nonfinite_tau", 0), 2)
        self.assertGreaterEqual(res.diagnostics.get("n_nonfinite_u_raw", 0), 3)
        # All-zero tau owner stays finite 0.0 cleanly
        self.assertTrue(torch.equal(res.u[:, owners == 2], torch.zeros_like(res.u[:, owners == 2])))

        # Non-finite scalar hyperparams and mismatched mask shapes fail loudly
        with self.assertRaises(ValueError):
            solve_bend_field_tgv2(u_raw, owners, alpha1=float("nan"))
        with self.assertRaises(ValueError):
            solve_bend_field_tgv2(u_raw, owners, alpha0=float("inf"))
        with self.assertRaises(ValueError):
            solve_bend_field_tgv2(u_raw, owners, fold_mask=torch.zeros((H - 1, W), dtype=torch.bool))


class TestItem5ThinGuardSteger(unittest.TestCase):
    def test_2_3_4_px_bars_at_0_45_90_deg_tangent_and_width(self):
        """Detect 2, 3, and 4 px bright & dark bars at 0, 45, 90 deg with <5 deg angle error & unbiased width."""
        H, W = 72, 72
        g = torch.Generator().manual_seed(123)
        sigma_grain = 3.5

        for polarity in (+1.0, -1.0):
            widths_by_angle = {ang: [] for ang in (0.0, 45.0, 90.0)}
            for angle_deg in (0.0, 45.0, 90.0):
                rad = math.radians(angle_deg)
                true_tx, true_ty = math.cos(rad), math.sin(rad)
                for width_true in (2.0, 3.0, 4.0):
                    img_clean, cdist = _render_antialiased_bar(
                        H, W, angle_deg, width_true, amplitude=polarity * 140.0, base_luma=500.0
                    )
                    grain = torch.randn((H, W), generator=g) * sigma_grain
                    img = img_clean + grain
                    res = run_thin_guard(img, sigma_grain=sigma_grain)

                    self.assertFalse(res.creates_layer, "thin_guard must NEVER create a separate layer!")
                    # Restrict evaluation away from image frame border (margin 10 px)
                    inner = torch.zeros((H, W), dtype=torch.bool)
                    inner[10 : H - 10, 10 : W - 10] = True
                    det = res.thin_guard_mask & inner
                    on_center = det & (cdist <= 1.25)
                    off_bar = det & (cdist > 0.5 * width_true + 1.5)

                    n_on = int(on_center.sum().item())
                    self.assertGreaterEqual(
                        n_on, 35,
                        f"pol={polarity} ang={angle_deg} w={width_true}: too few ridge detections ({n_on})",
                    )
                    # Zero false shoulder/background ghosts outside the bar!
                    self.assertEqual(
                        int(off_bar.sum().item()), 0,
                        f"pol={polarity} ang={angle_deg} w={width_true}: false ghosts off bar!",
                    )

                    # Tangent angle error (unsigned mod 180 deg) MUST be < 5 deg!
                    tx_d = res.tangent[0][on_center]
                    ty_d = res.tangent[1][on_center]
                    cos_err = (tx_d * true_tx + ty_d * true_ty).abs().clamp(0.0, 1.0)
                    ang_err_deg = torch.rad2deg(torch.acos(cos_err))
                    med_err = float(torch.median(ang_err_deg).item())
                    max_err = float(ang_err_deg.max().item())
                    self.assertLess(
                        med_err, 2.0,
                        f"pol={polarity} ang={angle_deg} w={width_true}: median angle err {med_err:.2f} deg",
                    )
                    self.assertLess(
                        max_err, 5.0,
                        f"pol={polarity} ang={angle_deg} w={width_true}: max angle err {max_err:.2f} deg >= 5 deg",
                    )

                    # Unbiased width estimate
                    med_w = float(torch.median(res.width_px[on_center]).item())
                    widths_by_angle[angle_deg].append(med_w)
                    self.assertLess(
                        abs(med_w - width_true), 0.65,
                        f"pol={polarity} ang={angle_deg} w={width_true}: estimated width {med_w:.3f}",
                    )

            # Width estimates must scale strictly monotonically: w(2 px) < w(3 px) < w(4 px)
            for angle_deg, w_list in widths_by_angle.items():
                self.assertLess(w_list[0], w_list[1], f"Non-monotonic 2 vs 3 px at {angle_deg}: {w_list}")
                self.assertLess(w_list[1], w_list[2], f"Non-monotonic 3 vs 4 px at {angle_deg}: {w_list}")

    def test_pure_film_grain_produces_zero_false_ridges_with_negative_control(self):
        """Pure Gaussian film grain at sigma_grain produces 0 false ridges; un-gated control fires heavily."""
        H, W = 128, 128
        for seed, sig_g in ((101, 4.0), (202, 8.0), (303, 12.0)):
            g = torch.Generator().manual_seed(seed)
            grain_img = 512.0 + torch.randn((H, W), generator=g) * sig_g
            res_guarded = run_thin_guard(grain_img, sigma_grain=sig_g)
            self.assertEqual(
                int(res_guarded.thin_guard_mask.sum().item()),
                0,
                f"seed={seed} sigma_grain={sig_g}: false ridges detected on pure grain!",
            )
            # Negative controls on the EXACT same grain image:
            # 1) Disabling grain noise floor (sigma_grain=0) still fires >100 false ridges even with X-crossing guard
            res_unguarded = run_thin_guard(grain_img, sigma_grain=0.0)
            self.assertGreater(
                int(res_unguarded.thin_guard_mask.sum().item()),
                100,
                "Negative control without grain floor did not fire false ridges on pure grain!",
            )
            # 2) Disabling both grain floor and X-crossing guard explodes with >1000 false ridges
            res_raw = run_thin_guard(grain_img, sigma_grain=0.0, suppress_x_crossings=False)
            self.assertGreater(
                int(res_raw.thin_guard_mask.sum().item()),
                1000,
                "Raw unguarded negative control did not explode on pure grain!",
            )

    def test_x_crossing_suppression_with_negative_control(self):
        """90-deg and 60-deg X-crossings are marked in x_crossing_mask & suppressed from thin_guard_mask."""
        H, W = 80, 80
        cy, cx = (H - 1) * 0.5, (W - 1) * 0.5
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        r_from_center = torch.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
        junction_core = r_from_center <= 2.2
        arms_zone = (r_from_center >= 8.0) & (r_from_center <= 28.0)

        for cross_ang in (90.0, 60.0):
            bar1, _ = _render_antialiased_bar(H, W, 0.0, 3.0, amplitude=150.0, base_luma=0.0)
            bar2, _ = _render_antialiased_bar(H, W, cross_ang, 3.0, amplitude=150.0, base_luma=0.0)
            # Realistic optical union (max) of two crossing opaque bars
            img = 300.0 + torch.maximum(bar1, bar2)

            res = run_thin_guard(img, sigma_grain=2.0, suppress_x_crossings=True)
            res_nosup = run_thin_guard(img, sigma_grain=2.0, suppress_x_crossings=False)

            # Crossing core MUST be explicitly flagged in x_crossing_mask and suppressed from thin_guard_mask!
            self.assertGreater(
                int((res.x_crossing_mask & junction_core).sum().item()), 0,
                f"ang={cross_ang}: X-crossing junction not marked!",
            )
            self.assertEqual(
                int((res.thin_guard_mask & junction_core).sum().item()), 0,
                f"ang={cross_ang}: X-crossing junction leaked into thin_guard_mask!",
            )
            # Arms outside the junction MUST remain detected!
            self.assertGreaterEqual(
                int((res.thin_guard_mask & arms_zone).sum().item()), 60,
                f"ang={cross_ang}: arms outside crossing were lost!",
            )
            # Negative control: without X-crossing suppression, junction core fires false ridge detections!
            self.assertGreater(
                int((res_nosup.thin_guard_mask & junction_core).sum().item()), 0,
                f"ang={cross_ang}: negative control without suppression did not fire in junction!",
            )

    def test_tangent_strip_motion_guess_beats_square_block_negative_control(self):
        """3x17 tangent strip recovers thin whip velocity while naive square 8x8 block picks background."""
        H, W = 80, 80
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        v_cam = (-4.0, 2.0)
        v_whip = (5.0, -3.0)

        # Richly textured high-contrast background moving by v_cam vs thin 2-px bright whip moving by v_whip
        def _bg(x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
            return 340.0 + 180.0 * torch.sin(0.65 * x) * torch.cos(0.58 * y) + 120.0 * torch.cos(0.49 * (x - y))

        bar_a, cdist_a = _render_antialiased_bar(H, W, 45.0, 2.0, amplitude=1.0, base_luma=0.0, center=(0.0, 0.0))
        bar_b, _ = _render_antialiased_bar(H, W, 45.0, 2.0, amplitude=1.0, base_luma=0.0, center=v_whip)

        # Moderate-contrast whip with subtle texture along its tangent: square 9x9 block is overwhelmed
        # by the 78% high-contrast background, whereas the 3x17 oriented tangent strip locks onto the whip!
        whip_tex_a = 620.0 + 35.0 * torch.sin(0.35 * (xx + yy))
        whip_tex_b = 620.0 + 35.0 * torch.sin(0.35 * ((xx - v_whip[0]) + (yy - v_whip[1])))
        Ya = _bg(xx, yy) * (1.0 - bar_a) + whip_tex_a * bar_a
        Yb = _bg(xx - v_cam[0], yy - v_cam[1]) * (1.0 - bar_b) + whip_tex_b * bar_b

        ridge = run_thin_guard(Ya, sigma_grain=2.0)
        cand_cam = torch.stack([torch.full((H, W), v_cam[0]), torch.full((H, W), v_cam[1])], dim=0)
        cand_whip = torch.stack([torch.full((H, W), v_whip[0]), torch.full((H, W), v_whip[1])], dim=0)

        guess = thin_guard_tangent_strip_guess(Ya, Yb, ridge, [cand_cam, cand_whip])
        self.assertFalse(guess.creates_layer)

        inner = torch.zeros((H, W), dtype=torch.bool)
        inner[16 : H - 16, 16 : W - 16] = True
        eval_mask = ridge.thin_guard_mask & inner & (cdist_a <= 1.2) & guess.valid_mask
        self.assertGreaterEqual(int(eval_mask.sum().item()), 25)

        acc_strip = float((guess.best_candidate_idx[eval_mask] == 1).float().mean().item())
        self.assertGreater(acc_strip, 0.85, f"Tangent strip whip accuracy too low: {acc_strip:.3f}")

        # Negative control: naive isotropic 9x9 square block SAD on the EXACT same pixels
        # is dominated by background (78%+ of block area) and picks v_cam (idx 0)!
        ys, xs = torch.nonzero(eval_mask, as_tuple=True)
        sq_hits_whip = 0
        for y0, x0 in zip(ys.tolist(), xs.tolist()):
            pa = Ya[y0 - 4 : y0 + 5, x0 - 4 : x0 + 5]
            pb_cam = Yb[y0 + int(v_cam[1]) - 4 : y0 + int(v_cam[1]) + 5, x0 + int(v_cam[0]) - 4 : x0 + int(v_cam[0]) + 5]
            pb_whip = Yb[y0 + int(v_whip[1]) - 4 : y0 + int(v_whip[1]) + 5, x0 + int(v_whip[0]) - 4 : x0 + int(v_whip[0]) + 5]
            if float((pa - pb_whip).abs().mean()) < float((pa - pb_cam).abs().mean()):
                sq_hits_whip += 1
        acc_sq = sq_hits_whip / max(len(ys), 1)
        self.assertLess(acc_sq, 0.25, f"Square-block negative control should fail on thin whip, got {acc_sq:.3f}")

    def test_thin_guard_nonfinite_luma_135deg_scale_parity_and_odd_sizes(self):
        """Inf/NaN luma hygiene + 135 deg bars + [0,1] vs [0,1023] scale parity + odd non-square sizes."""
        # 1. Non-finite (+Inf, -Inf, NaN) hygiene in run_thin_guard and thin_guard_tangent_strip_guess
        H, W = 53, 71  # Odd non-square resolution
        img_bar, cdist = _render_antialiased_bar(H, W, 135.0, 3.0, amplitude=120.0, base_luma=400.0)
        img_bad = img_bar.clone()
        img_bad[10, 10] = float("inf")
        img_bad[10, 60] = float("-inf")
        img_bad[40, 12] = float("nan")

        res_bad = run_thin_guard(img_bad, sigma_grain=2.0)
        self.assertTrue(torch.isfinite(res_bad.response).all(), "Non-finite response leaked from Inf/NaN luma!")
        self.assertTrue(torch.isfinite(res_bad.width_px).all(), "Non-finite width_px leaked!")
        self.assertTrue(torch.isfinite(res_bad.tangent).all(), "Non-finite tangent leaked!")
        self.assertFalse(bool(res_bad.thin_guard_mask[10, 10].item()))
        self.assertFalse(bool(res_bad.thin_guard_mask[10, 60].item()))
        self.assertFalse(bool(res_bad.thin_guard_mask[40, 12].item()))
        self.assertEqual(res_bad.diagnostics.get("n_nonfinite_luma_px", 0), 3)

        # Tangent strip guess with NaN candidate flow MUST NOT claim valid_mask=True with NaN SAD
        nan_flow = torch.full((2, H, W), float("nan"), dtype=torch.float32)
        guess_nan = thin_guard_tangent_strip_guess(img_bad, img_bad, res_bad, [nan_flow])
        self.assertFalse(bool(guess_nan.valid_mask.any().item()), "NaN candidate flow marked valid!")
        self.assertFalse(bool(torch.isnan(guess_nan.best_sad).any().item()), "NaN SAD leaked!")

        # 2. 135-degree bar accuracy (<5 deg) on odd non-square image
        inner = torch.zeros((H, W), dtype=torch.bool)
        inner[8 : H - 8, 8 : W - 8] = True
        on_135 = res_bad.thin_guard_mask & inner & (cdist <= 1.25)
        self.assertGreaterEqual(int(on_135.sum().item()), 25)
        rad135 = math.radians(135.0)
        cos_err = (res_bad.tangent[0][on_135] * math.cos(rad135) + res_bad.tangent[1][on_135] * math.sin(rad135)).abs().clamp(0.0, 1.0)
        self.assertLess(float(torch.rad2deg(torch.acos(cos_err)).max().item()), 5.0)

        # 3. Linear intensity scale invariance: [0, 1023] vs [0, 1] gives identical ridge mask & widths
        res_10bit = run_thin_guard(img_bar, sigma_grain=3.0)
        res_unit = run_thin_guard(img_bar / 1023.0, sigma_grain=3.0 / 1023.0)
        self.assertTrue(torch.equal(res_10bit.thin_guard_mask, res_unit.thin_guard_mask))
        on_u = res_10bit.thin_guard_mask
        self.assertLess(float((res_10bit.width_px[on_u] - res_unit.width_px[on_u]).abs().max().item()), 1e-3)


class TestItem6PatchLockMidpoint(unittest.TestCase):
    def _build_moving_scene_pair(self, H: int = 32, W: int = 48):
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32) + 0.5,
            torch.arange(W, dtype=torch.float32) + 0.5,
            indexing="ij",
        )
        # Mildly bending fg motion + constant bg pan
        v_bg_ab = torch.stack([torch.full((H, W), -1.0), torch.zeros((H, W))], dim=0)
        v_bg_ba = torch.stack([torch.full((H, W), 1.0), torch.zeros((H, W))], dim=0)
        v_fg_ab = torch.stack([torch.full((H, W), 6.0), torch.full((H, W), 2.0)], dim=0)
        v_fg_ba = torch.stack([torch.full((H, W), -6.0), torch.full((H, W), -2.0)], dim=0)

        fg_a = (xx >= 14.0) & (xx <= 26.0) & (yy >= 10.0) & (yy <= 20.0)
        fg_b = (xx >= 20.0) & (xx <= 32.0) & (yy >= 12.0) & (yy <= 22.0)

        # Synthetic textured frames A and B
        def _bg_tex(x, y):
            return 250.0 + 60.0 * torch.sin(0.5 * x) + 45.0 * torch.cos(0.45 * y)

        def _fg_tex(x, y):
            return 760.0 + 70.0 * torch.cos(0.6 * x) * torch.sin(0.55 * y)

        frame_a = torch.where(fg_a, _fg_tex(xx, yy), _bg_tex(xx, yy))
        frame_b = torch.where(fg_b, _fg_tex(xx - 6.0, yy - 2.0), _bg_tex(xx + 1.0, yy))
        return v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b, frame_a, frame_b

    def test_max_one_flip_zero_blend_and_occlusion_classes(self):
        """Across s in {0.2, 0.4, 0.5, 0.6, 0.8}: <=1 flip per patch & pixel, 0 blends, locked wakes."""
        vfa, vfb, vba, vbb, fga, fgb, frame_a, frame_b = self._build_moving_scene_pair()
        pair = build_patch_lock_pair(vfa, vfb, vba, vbb, fga, fgb)

        self.assertEqual(pair.card_form, "cells")
        # Both leading occlusion (A_ONLY) and trailing wake (B_ONLY) MUST be present!
        self.assertGreater(pair.diagnostics["bg_a_only_cells"], 20)
        self.assertGreater(pair.diagnostics["bg_b_only_cells"], 20)
        self.assertGreater(pair.diagnostics["fg_both_cells"], 50)

        moments = (0.2, 0.4, 0.5, 0.6, 0.8)
        report = measure_patch_lock_flips(pair, moments=moments)
        self.assertTrue(report["strictly_binary_source"])
        self.assertEqual(report["multi_flip_cells"], 0, "Some pixel flipped > 1 time across 0.2..0.8!")
        self.assertEqual(report["max_flips_eulerian"], 1, "Expected exact 1 flip across s=0.5 on BOTH patches")
        self.assertEqual(report["max_flips_lagrangian_bg"], 1, "Expected exact 1 Lagrangian bg flip on BOTH patches")
        self.assertEqual(report["max_flips_lagrangian_fg"], 1, "Expected exact 1 Lagrangian fg flip on BOTH patches")

        # Verify A_ONLY (leading occlusion) always reads A (0) with 0 flips, B_ONLY (wake) always reads B (1)
        # with 0 flips, and BOTH patches (moving fg & persistent bg) transition A -> B exactly once at s = 0.5!
        always_both = torch.ones((pair.H, pair.W), dtype=torch.bool)
        always_a_only = torch.ones((pair.H, pair.W), dtype=torch.bool)
        always_b_only = torch.ones((pair.H, pair.W), dtype=torch.bool)
        for s_val in moments:
            m = resolve_patch_lock_at_s(pair, s_val)
            self.assertTrue(m.zero_blend)
            self.assertFalse(m.passthrough)
            self.assertTrue(((m.frame_choice == 0) | (m.frame_choice == 1)).all())
            self.assertGreater(int(m.fg_shown.sum().item()), 0, f"Moving fg vanished at s={s_val}")
            exp_fg_fr = 0 if s_val <= 0.5 else 1
            self.assertTrue(
                bool((m.frame_choice[m.fg_shown] == exp_fg_fr).all().item()),
                f"Moving PATCH_CLASS_BOTH fg must pick frame {exp_fg_fr} at s={s_val}",
            )
            a_only_m = m.layer_class == PATCH_CLASS_A_ONLY
            b_only_m = m.layer_class == PATCH_CLASS_B_ONLY
            self.assertTrue(bool(a_only_m.any().item()), f"Missing A_ONLY leading occlusion at s={s_val}")
            self.assertTrue(bool(b_only_m.any().item()), f"Missing B_ONLY trailing wake at s={s_val}")
            self.assertTrue((m.frame_choice[a_only_m] == 0).all())
            self.assertTrue((m.frame_choice[b_only_m] == 1).all())
            always_both &= m.layer_class == PATCH_CLASS_BOTH
            always_a_only &= a_only_m
            always_b_only &= b_only_m

            # Single-frame fetch produces exact values from one frame only (zero A+B averaging)
            img_s = fetch_patch_lock_single_frame(frame_a, frame_b, m)
            self.assertTrue(torch.isfinite(img_s).all())

        flips_per_cell = report["flips_per_cell"]
        self.assertGreater(int(always_both.sum().item()), 0)
        self.assertGreater(int(always_a_only.sum().item()), 0)
        self.assertGreater(int(always_b_only.sum().item()), 0)
        self.assertTrue(bool((flips_per_cell[always_both] == 1).all().item()))
        self.assertTrue(bool((flips_per_cell[always_a_only] == 0).all().item()))
        self.assertTrue(bool((flips_per_cell[always_b_only] == 0).all().item()))

        # Exact film frames s=0 and s=1 untouched bit-for-bit
        m0 = resolve_patch_lock_at_s(pair, 0.0)
        m1 = resolve_patch_lock_at_s(pair, 1.0)
        self.assertTrue(m0.passthrough)
        self.assertTrue(m1.passthrough)
        self.assertTrue(torch.equal(fetch_patch_lock_single_frame(frame_a, frame_b, m0), frame_a))
        self.assertTrue(torch.equal(fetch_patch_lock_single_frame(frame_a, frame_b, m1), frame_b))

        # Mandatory negative control: naive per-moment noisy frame selector flips >= 2 times!
        g = torch.Generator().manual_seed(99)
        naive_choices = []
        for s_val in (0.2, 0.4, 0.5, 0.6, 0.8):
            # Per-moment noisy photometric cost comparison without pair-lock
            err_a = (s_val * 2.0) + torch.randn((pair.H, pair.W), generator=g) * 1.5
            err_b = ((1.0 - s_val) * 2.0) + torch.randn((pair.H, pair.W), generator=g) * 1.5
            naive_choices.append((err_b < err_a).long())
        naive_stack = torch.stack(naive_choices, dim=0)
        naive_flips = (naive_stack[1:] != naive_stack[:-1]).long().sum(dim=0)
        self.assertGreater(
            int((naive_flips >= 2).sum().item()),
            100,
            "Negative control naive per-moment selector failed to exhibit multi-flip flicker!",
        )

    def test_exact_0_ulp_mirror_symmetry_point8_equals_point2(self):
        """Reversing (A <-> B) and (s <-> 1 - s) gives bit-identical (0.0 ULP) selection & pixels."""
        vfa, vfb, vba, vbb, fga, fgb, frame_a, frame_b = self._build_moving_scene_pair()
        pair_fwd = build_patch_lock_pair(vfa, vfb, vba, vbb, fga, fgb)
        pair_rev = build_patch_lock_pair(vfb, vfa, vbb, vba, fgb, fga)

        # Midpoint velocities MUST negate bit-for-bit (0.0 ULP)
        self.assertTrue(torch.equal(pair_rev.v_fg_mid, -pair_fwd.v_fg_mid))
        self.assertTrue(torch.equal(pair_rev.v_bg_mid, -pair_fwd.v_bg_mid))

        for s_fwd, s_rev in ((0.2, 0.8), (0.4, 0.6)):
            m_fwd = resolve_patch_lock_at_s(pair_fwd, s_fwd)
            m_rev = resolve_patch_lock_at_s(pair_rev, s_rev)
            # Frame 0 in fwd == Frame 1 in rev (physical film frame A) bit-for-bit!
            self.assertTrue(
                torch.equal(m_fwd.frame_choice, 1 - m_rev.frame_choice),
                f"Mirror symmetry failed on frame_choice for s={s_fwd} vs {s_rev}!",
            )
            self.assertTrue(
                torch.equal(m_fwd.src_coords, m_rev.src_coords),
                f"Mirror symmetry failed (>0 ULP) on src_coords for s={s_fwd} vs {s_rev}!",
            )
            img_fwd = fetch_patch_lock_single_frame(frame_a, frame_b, m_fwd)
            img_rev = fetch_patch_lock_single_frame(frame_b, frame_a, m_rev)
            self.assertTrue(
                torch.equal(img_fwd, img_rev),
                f"Mirror symmetry failed (>0 ULP) on fetched image for s={s_fwd} vs {s_rev}!",
            )

    def test_patch_lock_nonfinite_velocities_curved_fold_fallback_and_neither(self):
        """NaN/Inf velocities produce zero non-finite propagation; curved fold & NEITHER stay symmetric."""
        vfa, vfb, vba, vbb, fga, fgb, frame_a, frame_b = self._build_moving_scene_pair()
        # 1. Inject NaN and +/-Inf into ALL FOUR velocity fields (vfa, vfb, vba, vbb)
        vfa_bad = vfa.clone()
        vfb_bad = vfb.clone()
        vba_bad = vba.clone()
        vbb_bad = vbb.clone()
        vfa_bad[0, 14:17, 19:22] = float("nan")
        vfa_bad[1, 15:18, 20:23] = float("inf")
        vfb_bad[0, 15:18, 24:27] = float("nan")
        vfb_bad[1, 16:19, 25:28] = float("-inf")
        vba_bad[0, 2:5, 2:5] = float("inf")
        vbb_bad[0, 3:6, 3:6] = float("-inf")
        pair_bad = build_patch_lock_pair(vfa_bad, vfb_bad, vba_bad, vbb_bad, fga, fgb)
        self.assertTrue(torch.isfinite(pair_bad.v_fg_mid).all(), "Non-finite v_fg_mid leaked!")
        self.assertTrue(torch.isfinite(pair_bad.v_bg_mid).all(), "Non-finite v_bg_mid leaked!")
        self.assertGreaterEqual(pair_bad.diagnostics.get("n_nonfinite_v_fg_a", 0), 2)
        self.assertGreaterEqual(pair_bad.diagnostics.get("n_nonfinite_v_fg_b", 0), 2)
        self.assertGreaterEqual(pair_bad.diagnostics.get("n_nonfinite_v_bg_a", 0), 1)
        self.assertGreaterEqual(pair_bad.diagnostics.get("n_nonfinite_v_bg_b", 0), 1)
        for s_val in (0.2, 0.5, 0.8):
            m_b = resolve_patch_lock_at_s(pair_bad, s_val)
            self.assertTrue(torch.isfinite(m_b.src_coords).all(), f"Non-finite src_coords at s={s_val}!")

        # 2. Curved converging velocity field exercising Newton Jacobian + fold fallback (|det| < 0.25)
        #    AND large fg overlap creating PATCH_CLASS_NEITHER doubly-occluded bg cells!
        H, W = 28, 36
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32) + 0.5,
            torch.arange(W, dtype=torch.float32) + 0.5,
            indexing="ij",
        )
        # Converging fold step (dvx/dx = -2.0 -> det(I + 0.5*grad v) = 0.0 < 0.25 triggers damped fallback!)
        v_fold_ab = torch.stack([-2.0 * torch.tanh(0.4 * (xx - 18.0)) + 0.15 * (yy - 14.0), 0.1 * (xx - 18.0)], dim=0)
        v_fold_ba = -v_fold_ab.clone()
        v_bg_ab = torch.stack([0.05 * (xx - 18.0), -0.05 * (yy - 14.0)], dim=0)
        v_bg_ba = -v_bg_ab.clone()
        fg_big_a = (xx >= 10.0) & (xx <= 26.0) & (yy >= 8.0) & (yy <= 20.0)
        fg_big_b = fg_big_a.clone()

        pair_c_fwd = build_patch_lock_pair(v_fold_ab, v_fold_ba, v_bg_ab, v_bg_ba, fg_big_a, fg_big_b)
        pair_c_rev = build_patch_lock_pair(v_fold_ba, v_fold_ab, v_bg_ba, v_bg_ab, fg_big_b, fg_big_a)
        self.assertGreater(pair_c_fwd.diagnostics["bg_neither_cells"], 50, "Expected doubly-occluded bg NEITHER cells")
        # Velocity on PATCH_CLASS_NEITHER MUST be zeroed cleanly
        self.assertTrue(
            torch.equal(
                pair_c_fwd.v_bg_mid[:, pair_c_fwd.cls_bg == PATCH_CLASS_NEITHER],
                torch.zeros_like(pair_c_fwd.v_bg_mid[:, pair_c_fwd.cls_bg == PATCH_CLASS_NEITHER]),
            )
        )
        m2 = resolve_patch_lock_at_s(pair_c_fwd, 0.2)
        m8 = resolve_patch_lock_at_s(pair_c_rev, 0.8)
        self.assertTrue(torch.isfinite(m2.src_coords).all())
        self.assertTrue(torch.equal(m2.frame_choice, 1 - m8.frame_choice))
        self.assertTrue(torch.equal(m2.src_coords, m8.src_coords))


class TestItem7RimRamp(unittest.TestCase):
    def test_monotonic_width_with_normal_velocity_and_tangential_invariance(self):
        """Rim width scales monotonically with |dv . n| and stays narrow under pure tangential motion."""
        H, W = 64, 64
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        fg = xx >= 32.0  # Exact vertical outline -> normal n = (+1, 0)
        v_bg = torch.zeros((2, H, W), dtype=torch.float32)

        # Pure tangential motion (dv = (0, 20), so |dv . n| = 0) MUST stay narrow at w_psf!
        v_tan = torch.stack([torch.zeros((H, W)), torch.full((H, W), 20.0)], dim=0)
        res_tan = compute_rim_ramp(fg, v_tan, v_bg, tau=0.5, width_mode="compare_l12")
        self.assertEqual(res_tan.card_form, "outline tiles")
        w_tan = float(res_tan.effective_width[H // 2, 32].item())
        w_l12_tan = float(res_tan.l12_baseline_width[H // 2, 32].item())
        self.assertAlmostEqual(w_tan, RIM_DEFAULT_W_PSF_PX, delta=1e-4)
        # Verify outline normal points strictly INTO foreground (+x for fg = xx >= 32)
        self.assertGreater(float(res_tan.normal[0, H // 2, 32].item()), 0.99)
        self.assertLess(abs(float(res_tan.normal[1, H // 2, 32].item())), 1e-4)
        # Negative control: L12 uses ||v|| instead of |dv . n|, so L12 widens massively on tangential motion!
        self.assertGreater(w_l12_tan, 5.0, f"L12 baseline control unexpectedly small: {w_l12_tan}")

        # Monotonic scaling across normal velocities dv_x in {0, 4, 12, 24, 40}
        widths = []
        for dvx in (0.0, 4.0, 12.0, 24.0, 40.0):
            vf = torch.stack([torch.full((H, W), dvx), torch.zeros((H, W))], dim=0)
            res = compute_rim_ramp(fg, vf, v_bg, tau=0.5)
            w_edge = float(res.effective_width[H // 2, 32].item())
            expected_w = min(0.5 * 0.5 * dvx + RIM_DEFAULT_W_PSF_PX, 16.0)
            self.assertAlmostEqual(w_edge, expected_w, delta=1e-3)
            widths.append(w_edge)
            # Check exact analytic ramp symmetry at +/- 0.5 px across the vertical boundary (x=31 vs x=32)
            a_out = float(res.alpha_ramp[H // 2, 31].item())
            a_in = float(res.alpha_ramp[H // 2, 32].item())
            self.assertAlmostEqual(a_out + a_in, 1.0, delta=1e-4)
            self.assertGreater(a_in, a_out)

        for i in range(len(widths) - 1):
            self.assertLess(widths[i], widths[i + 1], f"Rim width not strictly monotonic: {widths}")

    def test_front_optical_blur_blurred_shoulder_vs_sharp_cheek(self):
        """w_opt_front widens rim cleanly for blurred foreground shoulder while staying narrow for sharp cheek."""
        H, W = 80, 64
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        fg = xx >= 32.0
        # Slow relative motion (dv = 2 px -> motion half-width = 0.5*0.5*2 + 0.75 = 1.25 px)
        vf = torch.stack([torch.full((H, W), 2.0), torch.zeros((H, W))], dim=0)
        vb = torch.zeros((2, H, W), dtype=torch.float32)

        # Top half = blurred foreground shoulder (w_opt_front = 6.0 px); bottom half = sharp cheek (0.0 px)
        w_opt = torch.where(yy < H // 2, torch.full((H, W), 6.0), torch.zeros((H, W)))
        res = compute_rim_ramp(fg, vf, vb, tau=0.5, w_opt_front=w_opt)

        w_shoulder = float(res.effective_width[H // 4, 32].item())
        w_cheek = float(res.effective_width[3 * H // 4, 32].item())
        self.assertAlmostEqual(w_shoulder, 6.0, delta=1e-3)
        self.assertAlmostEqual(w_cheek, 1.25, delta=1e-3)

        # Soft transition span (0 < alpha < 1) must be wider on blurred shoulder than sharp cheek!
        trans_shoulder = int(((res.alpha_ramp[H // 4] > 0.01) & (res.alpha_ramp[H // 4] < 0.99)).sum().item())
        trans_cheek = int(((res.alpha_ramp[3 * H // 4] > 0.01) & (res.alpha_ramp[3 * H // 4] < 0.99)).sum().item())
        self.assertGreaterEqual(trans_shoulder, 10)
        self.assertLessEqual(trans_cheek, 4)

    def test_fast_objects_shutter_calibration_and_non_doubling_vs_l12(self):
        """Shutter calibration from fast_objects streaks + non-doubling guarantee vs L12 baseline."""
        # Calibrate tau from fast_objects (streak_len_px, speed_px) tuples
        cal_quarter = calibrate_shutter_tau(fast_objects_streaks=[(3.0, 12.0), (4.0, 16.0), (2.5, 10.0)])
        self.assertFalse(cal_quarter.used_default_fallback)
        self.assertEqual(cal_quarter.source, "fast_objects_streaks")
        self.assertAlmostEqual(cal_quarter.tau, 0.25, places=6)

        cal_empty = calibrate_shutter_tau(fast_objects_streaks=[])
        self.assertTrue(cal_empty.used_default_fallback)
        self.assertEqual(cal_empty.source, "default_180deg")
        self.assertAlmostEqual(cal_empty.tau, 0.5, places=6)

        H, W = 64, 64
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        fg = ((xx - 32.0) ** 2 + (yy - 32.0) ** 2) <= 16.0 ** 2
        vf = torch.stack([torch.full((H, W), 16.0), torch.zeros((H, W))], dim=0)
        vb = torch.zeros((2, H, W), dtype=torch.float32)

        res_cal = compute_rim_ramp(fg, vf, vb, fast_objects_streaks=[(3.0, 12.0), (4.0, 16.0)], width_mode="compare_l12")
        res_hi = compute_rim_ramp(fg, vf, vb, fast_objects_streaks=[(9.0, 12.0), (12.0, 16.0)], width_mode="compare_l12")
        res_env = compute_rim_ramp(fg, vf, vb, tau=0.5, width_mode="envelope")

        self.assertEqual(res_cal.tau_source, "fast_objects_streaks")
        self.assertAlmostEqual(res_cal.tau_used, 0.25, places=5)
        self.assertAlmostEqual(res_hi.tau_used, 0.75, places=5)
        self.assertLess(
            res_cal.diagnostics["mean_effective_width_at_outline"],
            res_hi.diagnostics["mean_effective_width_at_outline"],
        )

        # Non-doubling check: effective_width NEVER stacks (strictly < w_rim + w_l12!)
        for r_item in (res_cal, res_hi, res_env):
            self.assertEqual(r_item.diagnostics["max_non_doubling_violation"], 0.0)
            self.assertLess(
                r_item.diagnostics["mean_effective_width_at_outline"],
                r_item.diagnostics["mean_naive_stacked_width"] * 0.75,
            )
        self.assertIsNotNone(res_cal.alpha_l12_box)
        self.assertTrue(torch.equal(res_cal.l12_baseline_width, compute_l12_baseline_rim_width(vf)))

    def test_rim_ramp_nonfinite_velocities_large_wmax_zero_boundary_and_odd_size(self):
        """NaN/Inf velocity sanitization, w_max > 16 tile dilation, zero-boundary fg, and odd sizes."""
        # 1. NaN/+Inf velocities & w_opt_front=+Inf must produce 100% finite outputs + visible diagnostics
        H, W = 37, 53  # Odd non-square size
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        fg = xx >= 26.0
        vf = torch.stack([torch.full((H, W), 8.0), torch.zeros((H, W))], dim=0)
        vb = torch.zeros((2, H, W), dtype=torch.float32)
        vf[0, 18, 26] = float("nan")
        vf[1, 19, 26] = float("inf")
        vb[0, 20, 26] = float("-inf")
        w_opt = torch.zeros((H, W), dtype=torch.float32)
        w_opt[17, 26] = float("inf")

        res_bad = compute_rim_ramp(fg, vf, vb, tau=0.5, w_opt_front=w_opt, width_mode="compare_l12")
        self.assertTrue(torch.isfinite(res_bad.effective_width).all(), "Non-finite effective_width!")
        self.assertTrue(torch.isfinite(res_bad.alpha_ramp).all(), "Non-finite alpha_ramp!")
        self.assertTrue(torch.isfinite(res_bad.l12_baseline_width).all(), "Non-finite l12_baseline_width!")
        self.assertTrue(math.isfinite(res_bad.diagnostics["mean_effective_width_at_outline"]))
        self.assertGreaterEqual(res_bad.diagnostics.get("n_nonfinite_motion_px", 0), 3)

        # 2. w_max > 16.0: outline_tile_mask MUST dilate enough tiles so ramp is never truncated at 16 px!
        H2, W2 = 64, 96
        _, xx2 = torch.meshgrid(torch.arange(H2, dtype=torch.float32), torch.arange(W2, dtype=torch.float32), indexing="ij")
        fg2 = xx2 >= 48.0  # Boundary right at x=47/48 (tile boundary 48 = 3*16!)
        vf2 = torch.stack([torch.full((H2, W2), 80.0), torch.zeros((H2, W2))], dim=0)
        vb2 = torch.zeros((2, H2, W2), dtype=torch.float32)
        # tau=0.5, dv_x=80 -> w = 0.5*0.5*80 + 0.75 = 20.75 px (spans x=28..68, crossing >1 tile!)
        res_wide = compute_rim_ramp(fg2, vf2, vb2, tau=0.5, w_max=24.0)
        # At x = 66 (d_n = 17.5 px < w = 20.75 px), alpha_ramp MUST still be soft (< 0.99), NOT snapped to 1.0!
        a_at_17_5 = float(res_wide.alpha_ramp[H2 // 2, 66].item())
        self.assertLess(a_at_17_5, 0.96, f"w_max=24 ramp was truncated by 1-tile outline mask: alpha={a_at_17_5:.4f}")
        self.assertGreater(a_at_17_5, 0.85)

        # 3. Zero-boundary fg (all False and all True)
        for const_fg in (torch.zeros((H, W), dtype=torch.bool), torch.ones((H, W), dtype=torch.bool)):
            res_z = compute_rim_ramp(const_fg, torch.zeros((2, H, W)), torch.zeros((2, H, W)), tau=0.5)
            self.assertEqual(res_z.outline_tile_share_pct, 0.0)
            self.assertTrue(torch.equal(res_z.alpha_ramp, const_fg.float()))


class TestEntry5Rounds(unittest.TestCase):
    def test_mode_1_never_invokes_round2(self):
        calls = {"r1": 0, "r2": 0}
        t1 = torch.arange(2 * 12 * 16, dtype=torch.float32).reshape(2, 12, 16)

        def r1_fn():
            calls["r1"] += 1
            return t1.clone()

        def r2_fn(_r1, _mask):
            calls["r2"] += 1
            return _r1 + 100.0

        mask = torch.ones((12, 16), dtype=torch.bool)
        for mode_in in ("1", 1):
            calls["r1"] = 0
            calls["r2"] = 0
            res = run_with_rounds(r1_fn, r2_fn, mask, mode_in)
            self.assertEqual(res.rounds_mode, "1")
            self.assertEqual(calls["r1"], 1)
            self.assertEqual(calls["r2"], 0, "Mode '1' MUST NEVER invoke round2_fn!")
            self.assertFalse(res.round2_invoked)
            self.assertEqual(res.doubt_share_pct, 0.0)
            self.assertTrue(torch.equal(res.output, t1))

    def test_mode_2_updates_full_frame_from_original_evidence(self):
        t1 = torch.zeros((2, 10, 14), dtype=torch.float32)
        orig_ev = torch.ones((2, 10, 14), dtype=torch.float32) * 7.5
        seen_evidence = {}

        def r1_fn():
            return t1.clone()

        def r2_fn(r1_guess, active_mask, evidence):
            seen_evidence["mask_all_true"] = bool(active_mask.all().item())
            seen_evidence["orig_exact"] = bool(torch.equal(evidence, orig_ev))
            return r1_guess + evidence

        dm = torch.zeros((10, 14), dtype=torch.bool)
        dm[0, 0] = True
        res = run_with_rounds(r1_fn, r2_fn, dm, "2", original_evidence=orig_ev)
        self.assertEqual(res.rounds_mode, "2")
        self.assertTrue(res.round2_invoked)
        self.assertEqual(res.doubt_share_pct, 100.0)
        self.assertTrue(seen_evidence["mask_all_true"])
        self.assertTrue(seen_evidence["orig_exact"])
        self.assertTrue(torch.equal(res.output, orig_ev))

    def test_mode_doubt_only_updates_strictly_doubt_mask_and_preserves_confident_0_ulp(self):
        """Even against a hostile round2_fn mutating every pixel in-place, ~doubt_mask is 0.0 ULP untouched."""
        H, W = 16, 20
        unsure = torch.zeros((H, W), dtype=torch.bool)
        contradict = torch.zeros((H, W), dtype=torch.bool)
        outline = torch.zeros((H, W), dtype=torch.bool)
        unsure[2:6, 3:7] = True       # 16 cells
        contradict[8:10, 10:14] = True  # 8 cells
        outline[12, 0:8] = True       # 8 cells
        doubt = build_doubt_mask(unsure, contradict, outline)  # 32 / 320 = 10.0%

        g = torch.Generator().manual_seed(55)
        r1_vec = torch.randn((2, H, W), generator=g)
        r1_full = torch.randn((2 * H, 2 * W), generator=g)  # 2x finer tensor also supported!
        r1_ref_vec = r1_vec.clone()
        r1_ref_full = r1_full.clone()

        def r1_fn():
            return {"vec": r1_vec.clone(), "full": r1_full.clone()}

        ev_d = {"vec": r1_ref_vec.clone()}

        # Hostile negative-control round2_fn: mutates input IN-PLACE AND modifies ALL pixels!
        def hostile_r2_fn(r1_in, active_mask, original_evidence):
            r1_in["vec"].add_(999.0)
            r1_in["full"].add_(-555.0)
            return {"vec": r1_in["vec"], "full": r1_in["full"]}

        # Negative control check: running hostile_r2_fn unguarded corrupts confident (~doubt) cells!
        unguarded = hostile_r2_fn(r1_fn(), doubt, ev_d)
        self.assertFalse(torch.equal(unguarded["vec"][:, ~doubt], r1_ref_vec[:, ~doubt]))

        # Guarded run_with_rounds("doubt_only") MUST keep ~doubt pixels 0.0 ULP identical & update doubt!
        res = run_with_rounds(r1_fn, hostile_r2_fn, doubt, "doubt_only", original_evidence=ev_d)
        self.assertEqual(res.rounds_mode, "doubt_only")
        self.assertTrue(res.round2_invoked)
        self.assertAlmostEqual(res.doubt_share_pct, 10.0, places=5)

        out_vec = res.output["vec"]
        out_full = res.output["full"]
        doubt_2x = doubt.repeat_interleave(2, dim=0).repeat_interleave(2, dim=1)

        # 0.0 ULP preservation on confident pixels!
        self.assertTrue(torch.equal(out_vec[:, ~doubt], r1_ref_vec[:, ~doubt]))
        self.assertTrue(torch.equal(out_full[~doubt_2x], r1_ref_full[~doubt_2x]))
        # Genuine update on active doubt pixels!
        self.assertTrue(torch.equal(out_vec[:, doubt], r1_ref_vec[:, doubt] + 999.0))
        self.assertTrue(torch.equal(out_full[doubt_2x], r1_ref_full[doubt_2x] - 555.0))

        # Empty doubt mask skips round 2 cleanly
        r2_called = {"n": 0}
        res_empty = run_with_rounds(
            r1_fn,
            lambda x, m, ev: (r2_called.__setitem__("n", r2_called["n"] + 1) or x),
            torch.zeros((H, W), dtype=torch.bool),
            "doubt",
            original_evidence=ev_d,
        )
        self.assertEqual(res_empty.rounds_mode, "doubt_only")
        self.assertFalse(res_empty.round2_invoked)
        self.assertEqual(r2_called["n"], 0)
        self.assertEqual(res_empty.doubt_share_pct, 0.0)

    def test_invalid_rounds_modes_fail_loudly(self):
        for bad_mode in (0, 3, "3", "infinite", True, False):
            with self.assertRaises(ValueError):
                normalize_rounds_mode(bad_mode)
        # Missing doubt_mask in doubt_only mode MUST raise ValueError (zero silent fallback!)
        with self.assertRaises(ValueError):
            run_with_rounds(lambda: torch.zeros((4, 4)), lambda x, m: x, None, "doubt_only")

    def test_rounds_dataclass_clone_merge_and_fail_closed_unknown_object(self):
        """@dataclass outputs (like contracts.py) are cloned & merged strictly on doubt_mask (0.0 ULP on ~doubt)."""
        @dataclass
        class _InnerState:
            fg: torch.Tensor
            tag: str

        @dataclass
        class _StationOut:
            flow: torch.Tensor
            inner: _InnerState
            frame_idx: int

        H, W = 12, 16
        g = torch.Generator().manual_seed(77)
        flow_orig = torch.randn((2, H, W), generator=g)
        fg_orig = torch.rand((H, W), generator=g) > 0.5
        ev_orig = torch.randn((2, H, W), generator=g)
        ev_ref = ev_orig.clone()
        doubt = torch.zeros((H, W), dtype=torch.bool)
        doubt[3:7, 4:9] = True

        def r1_fn() -> _StationOut:
            return _StationOut(
                flow=flow_orig.clone(),
                inner=_InnerState(fg=fg_orig.clone(), tag="r1"),
                frame_idx=1,
            )

        # Hostile round2_fn mutates dataclass tensors AND original_evidence IN-PLACE!
        def hostile_dc_r2(r1_guess: _StationOut, _mask: torch.Tensor, evidence: torch.Tensor) -> _StationOut:
            r1_guess.flow.add_(123.0)
            r1_guess.inner.fg.logical_not_()
            evidence.mul_(0.0)
            return _StationOut(
                flow=r1_guess.flow,
                inner=_InnerState(fg=r1_guess.inner.fg, tag="r2"),
                frame_idx=1,
            )

        res = run_with_rounds(r1_fn, hostile_dc_r2, doubt, "doubt_only", original_evidence=ev_orig)
        self.assertIsInstance(res.output, _StationOut)
        self.assertIsInstance(res.output.inner, _InnerState)
        # Confident (~doubt) cells inside @dataclass MUST be 0.0 ULP identical to round 1!
        self.assertTrue(
            torch.equal(res.output.flow[:, ~doubt], flow_orig[:, ~doubt]),
            "Hostile round2 corrupted confident cells inside @dataclass flow!",
        )
        self.assertTrue(
            torch.equal(res.output.inner.fg[~doubt], fg_orig[~doubt]),
            "Hostile round2 corrupted confident cells inside nested @dataclass fg!",
        )
        # Active doubt cells MUST reflect round 2 update!
        self.assertTrue(torch.equal(res.output.flow[:, doubt], flow_orig[:, doubt] + 123.0))
        self.assertTrue(torch.equal(res.output.inner.fg[doubt], ~fg_orig[doubt]))
        # Caller's original_evidence MUST stay 0.0 ULP untouched even if round2 mutates its arg!
        self.assertTrue(torch.equal(ev_orig, ev_ref), "original_evidence was mutated in place by round2!")

        # Fail closed with TypeError on unknown mutable custom objects BEFORE round2_fn can run,
        # leaving caller's r1_out AND original_evidence 0.0 ULP unmutated in BOTH 'doubt_only' AND '2'!
        class _UnknownMutable:
            def __init__(self, x: torch.Tensor):
                self.x = x

        for mode_chk in ("doubt_only", "2"):
            r1_mut_obj = _UnknownMutable(torch.ones((H, W)) * 5.0)
            r1_mut_ref = r1_mut_obj.x.clone()
            ev_mut_obj = _UnknownMutable(torch.ones((H, W)) * 9.0)
            ev_mut_ref = ev_mut_obj.x.clone()
            r2_ran = {"called": False}

            def _mutating_r2(u, _m, ev):
                r2_ran["called"] = True
                u.x.add_(77.0)
                ev.x.add_(-77.0)
                return u

            with self.assertRaises(TypeError):
                run_with_rounds(
                    lambda: r1_mut_obj,
                    _mutating_r2,
                    doubt,
                    mode_chk,
                    original_evidence=ev_mut_obj,
                )
            self.assertFalse(r2_ran["called"], f"mode={mode_chk}: round2_fn ran on unclonable mutable object!")
            self.assertTrue(torch.equal(r1_mut_obj.x, r1_mut_ref), f"mode={mode_chk}: caller r1_out mutated!")
            self.assertTrue(torch.equal(ev_mut_obj.x, ev_mut_ref), f"mode={mode_chk}: caller evidence mutated!")

        # Unexpected new tensor key in dict round2 output MUST fail closed with ValueError
        with self.assertRaises(ValueError):
            run_with_rounds(
                lambda: {"a": torch.zeros((H, W))},
                lambda d, _m, _ev: {"a": d["a"] + 1.0, "rogue_tensor": torch.ones((H, W))},
                doubt,
                "doubt_only",
                original_evidence=ev_orig,
            )

        # namedtuple container type preserved cleanly across clone & doubt_only merge
        _PairNT = namedtuple("_PairNT", ["v", "flag"])
        nt_orig = _PairNT(v=flow_orig.clone(), flag="ok")
        res_nt = run_with_rounds(
            lambda: nt_orig,
            lambda x, _m, _ev: _PairNT(v=x.v + 5.0, flag="r2"),
            doubt,
            "doubt_only",
            original_evidence=ev_orig,
        )
        self.assertIsInstance(res_nt.output, _PairNT)
        self.assertTrue(torch.equal(res_nt.output.v[:, ~doubt], flow_orig[:, ~doubt]))
        self.assertTrue(torch.equal(res_nt.output.v[:, doubt], flow_orig[:, doubt] + 5.0))

        # Empty (0, 0) doubt_mask raises clean ValueError (never ZeroDivisionError)
        from stations.lit_rim_thin_lock import _align_mask_to_tensor

        with self.assertRaises(ValueError):
            _align_mask_to_tensor(torch.zeros((0, 0), dtype=torch.bool), torch.zeros((4, 4)))


if __name__ == "__main__":
    unittest.main(verbosity=2)
