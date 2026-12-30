"""Cross-Model Independent Adversarial Red-Team Tests for stations.lit_front_see_through.

Strictly CPU-only, deterministic, zero GPU/CUDA, zero production imports executed
during authoring (blind Red-Team suite built strictly from public API contract
and upstream literature specs: Items 1, 3, and 3b).
"""

from __future__ import annotations

import os

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"

import math
import sys
import unittest
from typing import Tuple

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if REPO_ROOT not in sys.path:
    sys.path.insert(0, REPO_ROOT)

import torch
import torch.nn.functional as F

from stations.lit_front_see_through import (
    CARD_SPECS,
    FOLD_DET_SINGULARITY,
    FOLD_DIV_COLLAPSE,
    IMMERKAER_NORM,
    MIN_TWO_LAYER_SEP_HPX,
    SEE_THROUGH_ACTIVE_BASE_RULES,
    SEE_THROUGH_MODES,
    SEE_THROUGH_STEPPED_BACK_RULES,
    SIGMA_PAIR_FACTOR,
    VALID_CARD_FORMS,
    FoldDetectOutput,
    FrontFixedOutput,
    FrontFixedState,
    SeeThroughDetectOutput,
    SeeThroughDrawOutput,
    SeeThroughRuleStepBack,
    detect_fold,
    detect_front_fixed,
    detect_see_through,
    draw_see_through,
    draw_see_through_all_modes,
    estimate_noise_scale,
    step_back_strict_rules,
)

DEVICE = torch.device("cpu")


# ---------------------------------------------------------------------------
# Deterministic analytic synthetic scene generators (CPU, zero aliasing bias)
# ---------------------------------------------------------------------------


def _coord_grid(h: int, w: int, dtype: torch.dtype = torch.float32) -> Tuple[torch.Tensor, torch.Tensor]:
    ys = torch.arange(h, device=DEVICE, dtype=dtype)
    xs = torch.arange(w, device=DEVICE, dtype=dtype)
    yy, xx = torch.meshgrid(ys, xs, indexing="ij")
    return xx, yy


def _tex_scene(
    xx: torch.Tensor,
    yy: torch.Tensor,
    *,
    lo: float = 0.18,
    hi: float = 0.82,
    phase_x: float = 0.0,
    phase_y: float = 0.0,
) -> torch.Tensor:
    """Smooth rich non-separable 3-channel texture strictly inside [lo, hi]."""
    x = xx + phase_x
    y = yy + phase_y
    f0 = (
        0.38 * torch.sin(2.0 * math.pi * x / 17.0 + 0.4 * torch.cos(2.0 * math.pi * y / 23.0))
        + 0.34 * torch.cos(2.0 * math.pi * y / 15.0 - 0.3 * torch.sin(2.0 * math.pi * x / 19.0))
        + 0.28 * torch.sin(2.0 * math.pi * (x * 0.7 + y * 0.7) / 13.0)
    )
    f1 = (
        0.36 * torch.sin(2.0 * math.pi * (x * 0.8 - y * 0.6) / 16.0 + 0.7)
        + 0.36 * torch.cos(2.0 * math.pi * (x * 0.3 + y * 0.9) / 21.0 - 0.5)
        + 0.28 * torch.sin(2.0 * math.pi * x / 11.0)
    )
    f2 = (
        0.35 * torch.cos(2.0 * math.pi * (x * 0.5 + y * 0.85) / 14.0 + 1.1)
        + 0.35 * torch.sin(2.0 * math.pi * (x * 0.9 - y * 0.4) / 18.0 - 0.3)
        + 0.30 * torch.cos(2.0 * math.pi * y / 12.0 + 0.2)
    )
    raw = torch.stack([f0, f1, f2], dim=0)
    norm = 0.5 + 0.5 * raw.clamp(-1.0, 1.0)
    return lo + (hi - lo) * norm


def _tex_veil(
    xx: torch.Tensor,
    yy: torch.Tensor,
    *,
    lo: float = 0.20,
    hi: float = 0.80,
) -> torch.Tensor:
    """Distinct second-layer 3-channel texture (different frequencies/angles from _tex_scene)."""
    g0 = (
        0.42 * torch.cos(2.0 * math.pi * (xx * 0.95 + yy * 0.31) / 10.5 + 0.3)
        + 0.33 * torch.sin(2.0 * math.pi * (xx * -0.4 + yy * 0.92) / 13.0 - 0.9)
        + 0.25 * torch.cos(2.0 * math.pi * (xx - yy) / 9.5)
    )
    g1 = (
        0.40 * torch.sin(2.0 * math.pi * (xx * 0.25 - yy * 0.97) / 11.5 + 1.3)
        + 0.35 * torch.cos(2.0 * math.pi * (xx * 0.88 + yy * 0.47) / 14.5 - 0.2)
        + 0.25 * torch.sin(2.0 * math.pi * (xx + 0.6 * yy) / 10.0)
    )
    g2 = (
        0.38 * torch.cos(2.0 * math.pi * (xx * 0.6 - yy * 0.8) / 9.0 - 0.6)
        + 0.37 * torch.sin(2.0 * math.pi * (xx * 0.8 + yy * 0.6) / 12.5 + 0.8)
        + 0.25 * torch.cos(2.0 * math.pi * yy / 8.5 + 1.2)
    )
    raw = torch.stack([g0, g1, g2], dim=0)
    norm = 0.5 + 0.5 * raw.clamp(-1.0, 1.0)
    return lo + (hi - lo) * norm


def _tex_bar(xx: torch.Tensor, yy: torch.Tensor) -> torch.Tensor:
    """High-contrast textured camera-motion bar distinct from scene and mover."""
    b0 = 0.50 + 0.35 * torch.sin(2.0 * math.pi * yy / 9.0) * torch.cos(2.0 * math.pi * xx / 7.0)
    b1 = 0.32 + 0.30 * torch.cos(2.0 * math.pi * yy / 11.0 + 0.8)
    b2 = 0.20 + 0.24 * torch.sin(2.0 * math.pi * (xx + yy) / 8.0)
    return torch.stack([b0, b1, b2], dim=0).clamp(0.05, 0.95)


def _tex_mover(xx: torch.Tensor, yy: torch.Tensor) -> torch.Tensor:
    """High-contrast textured moving foreground body distinct from background and bar."""
    m0 = 0.22 + 0.25 * torch.cos(2.0 * math.pi * xx / 8.0 + 0.5)
    m1 = 0.72 + 0.22 * torch.sin(2.0 * math.pi * (xx - yy) / 9.0)
    m2 = 0.68 + 0.24 * torch.cos(2.0 * math.pi * yy / 7.0 - 0.4)
    return torch.stack([m0, m1, m2], dim=0).clamp(0.05, 0.95)


def _const_flow(h: int, w: int, vx: float, vy: float) -> torch.Tensor:
    flow = torch.empty((2, h, w), device=DEVICE, dtype=torch.float32)
    flow[0] = vx
    flow[1] = vy
    return flow


def _rigid_rotation_flow(
    h: int, w: int, angle_deg: float, cx: float | None = None, cy: float | None = None
) -> torch.Tensor:
    """Pure 2D rigid rotation displacement u(p) = (R(theta) - I)(p - c).

    Analytically: det(I + grad u) = det(R(theta)) = +1.0 for ALL angles,
    while div(u) = 2 * (cos(theta) - 1) < -1.0 whenever |theta| > 60 deg.
    """
    xx, yy = _coord_grid(h, w, dtype=torch.float64)
    if cx is None:
        cx = (w - 1) * 0.5
    if cy is None:
        cy = (h - 1) * 0.5
    rad = math.radians(angle_deg)
    c = math.cos(rad)
    s = math.sin(rad)
    dx = xx - cx
    dy = yy - cy
    ux = (c - 1.0) * dx - s * dy
    uy = s * dx + (c - 1.0) * dy
    return torch.stack([ux, uy], dim=0).to(torch.float32)


def _naive_divergence(flow: torch.Tensor, grid_spacing: float = 1.0) -> torch.Tensor:
    """Naive central-difference divergence (negative control for rigid rotations)."""
    ux = flow[0].to(torch.float64)
    uy = flow[1].to(torch.float64)
    dux_dx = torch.zeros_like(ux)
    duy_dy = torch.zeros_like(uy)
    dux_dx[:, 1:-1] = (ux[:, 2:] - ux[:, :-2]) / (2.0 * grid_spacing)
    duy_dy[1:-1, :] = (uy[2:, :] - uy[:-2, :]) / (2.0 * grid_spacing)
    return dux_dx + duy_dy


def _naive_unmasked_jacobian_det(flow: torch.Tensor, grid_spacing: float = 1.0) -> torch.Tensor:
    """Naive unmasked Jacobian determinant ignoring owner boundaries (negative control)."""
    ux = flow[0].to(torch.float64)
    uy = flow[1].to(torch.float64)
    dux_dx = torch.zeros_like(ux)
    dux_dy = torch.zeros_like(ux)
    duy_dx = torch.zeros_like(uy)
    duy_dy = torch.zeros_like(uy)
    dux_dx[:, 1:-1] = (ux[:, 2:] - ux[:, :-2]) / (2.0 * grid_spacing)
    dux_dy[1:-1, :] = (ux[2:, :] - ux[:-2, :]) / (2.0 * grid_spacing)
    duy_dx[:, 1:-1] = (uy[:, 2:] - uy[:, :-2]) / (2.0 * grid_spacing)
    duy_dy[1:-1, :] = (uy[2:, :] - uy[:-2, :]) / (2.0 * grid_spacing)
    return (1.0 + dux_dx) * (1.0 + duy_dy) - dux_dy * duy_dx


def _interior_mask(h: int, w: int, margin: int) -> torch.Tensor:
    m = torch.zeros((h, w), device=DEVICE, dtype=torch.bool)
    m[margin : h - margin, margin : w - margin] = True
    return m


def _rmse(a: torch.Tensor, b: torch.Tensor, mask: torch.Tensor) -> float:
    diff = (a - b)[:, mask]
    return float(torch.sqrt(torch.mean(diff * diff)).item())


def _warp_pull_bilinear(img_chw: torch.Tensor, disp_2hw: torch.Tensor) -> torch.Tensor:
    """Backward-pull warp helper: out(p) = img(p + disp(p))."""
    _, h, w = img_chw.shape
    xx, yy = _coord_grid(h, w, dtype=img_chw.dtype)
    sx = 2.0 * (xx + disp_2hw[0]) / max(w - 1, 1) - 1.0
    sy = 2.0 * (yy + disp_2hw[1]) / max(h - 1, 1) - 1.0
    grid = torch.stack([sx, sy], dim=-1).unsqueeze(0)
    return F.grid_sample(
        img_chw.unsqueeze(0), grid, mode="bilinear", padding_mode="border", align_corners=True
    ).squeeze(0)


def _make_front_fixed_scene(
    *,
    h: int = 64,
    w: int = 80,
    bar_in_front: bool,
    v_cam: Tuple[float, float] = (0.0, 0.0),
    v_rel_mover: Tuple[float, float] = (6.0, 0.0),
    bar_x0: float = 36.0,
    bar_x1: float = 44.0,
    mover_w: float = 32.0,
    mover_x0_at_k: float = 24.0,
    mover_y0_at_k: float = 16.0,
    mover_y1_at_k: float = 48.0,
    n_frames: int = 4,
    anchor_idx: int = 1,
):
    """Build synthetic camera-motion bar + moving foreground body sequence.

    When bar_in_front=True ("fence"): L_front_cam (bar) > M (mover) > L_back_cam (bg).
    When bar_in_front=False ("wall behind mover"): M (mover) > L_back_cam (wall + bg).
    """
    xx, yy = _coord_grid(h, w)
    v_cx, v_cy = v_cam
    v_mx = v_cx + v_rel_mover[0]
    v_my = v_cy + v_rel_mover[1]

    frames = []
    mover_masks = []
    bar_masks = []
    for t in range(n_frames):
        dt = float(t - anchor_idx)
        cx_shift = dt * v_cx
        cy_shift = dt * v_cy
        mx_shift = dt * v_mx
        my_shift = dt * v_my

        bg = _tex_scene(xx - cx_shift, yy - cy_shift, lo=0.14, hi=0.62)
        bar_tex = _tex_bar(xx - cx_shift, yy - cy_shift)
        mov_tex = _tex_mover(xx - mx_shift, yy - my_shift)

        bar_mask = (xx >= bar_x0 + cx_shift) & (xx < bar_x1 + cx_shift)
        mover_mask = (
            (xx >= mover_x0_at_k + mx_shift)
            & (xx < mover_x0_at_k + mover_w + mx_shift)
            & (yy >= mover_y0_at_k + my_shift)
            & (yy < mover_y1_at_k + my_shift)
        )

        img = bg.clone()
        if bar_in_front:
            img[:, mover_mask] = mov_tex[:, mover_mask]
            img[:, bar_mask] = bar_tex[:, bar_mask]
        else:
            img[:, bar_mask] = bar_tex[:, bar_mask]
            img[:, mover_mask] = mov_tex[:, mover_mask]

        frames.append(img)
        mover_masks.append(mover_mask)
        bar_masks.append(bar_mask)

    v_cam_fwd = _const_flow(h, w, v_cx, v_cy)
    v_cam_bwd = _const_flow(h, w, -v_cx, -v_cy)
    v_cam_next_fwd = _const_flow(h, w, v_cx, v_cy)

    v_fwd = v_cam_fwd.clone()
    v_bwd = v_cam_bwd.clone()
    mov_k = mover_masks[anchor_idx] & (~bar_masks[anchor_idx] if bar_in_front else torch.ones_like(mover_masks[anchor_idx]))
    v_fwd[0, mov_k] = v_mx
    v_fwd[1, mov_k] = v_my
    v_bwd[0, mov_k] = -v_mx
    v_bwd[1, mov_k] = -v_my

    return frames, v_fwd, v_bwd, v_cam_fwd, v_cam_bwd, v_cam_next_fwd, bar_masks[anchor_idx], mov_k


def _make_two_layer_sequence(
    *,
    h: int = 80,
    w: int = 80,
    alpha: float = 0.5,
    v_scene: Tuple[float, float] = (4.0, 0.0),
    v_veil: Tuple[float, float] = (-4.0, 0.0),
    n_frames: int = 4,
    anchor_idx: int = 1,
    grain_sigma: float = 0.0,
    seed: int = 123,
    scale: float = 1.0,
    patch_box: Tuple[int, int, int, int] | None = None,
    accel_scene: Tuple[float, float] = (0.0, 0.0),
    accel_veil: Tuple[float, float] = (0.0, 0.0),
):
    """Build analytic 2-layer semi-transparent sequence I(t) = (1-a)*L1(t) + a*L2(t).

    Exact positions at time tau = t - anchor_idx:
        p1(tau) = v_scene * tau + 0.5 * accel_scene * tau^2
        p2(tau) = v_veil  * tau + 0.5 * accel_veil  * tau^2
    Note v_fwd = p(1) - p(0), v_bwd = p(-1) - p(0), so v_bwd != -v_fwd when accel != 0.
    """
    xx, yy = _coord_grid(h, w)
    g = torch.Generator(device=DEVICE)
    g.manual_seed(seed)

    def _layer_pair(tau: float) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        p1x = v_scene[0] * tau + 0.5 * accel_scene[0] * tau * tau
        p1y = v_scene[1] * tau + 0.5 * accel_scene[1] * tau * tau
        p2x = v_veil[0] * tau + 0.5 * accel_veil[0] * tau * tau
        p2y = v_veil[1] * tau + 0.5 * accel_veil[1] * tau * tau
        l1 = _tex_scene(xx - p1x, yy - p1y)
        l2 = _tex_veil(xx - p2x, yy - p2y)
        if patch_box is None:
            a_map = torch.full((1, h, w), alpha, device=DEVICE, dtype=torch.float32)
        else:
            y0, y1, x0, x1 = patch_box
            a_map = torch.zeros((1, h, w), device=DEVICE, dtype=torch.float32)
            a_map[:, y0:y1, x0:x1] = alpha
        return l1, l2, a_map

    frames = []
    for t in range(n_frames):
        tau = float(t - anchor_idx)
        l1, l2, a_map = _layer_pair(tau)
        comp = (1.0 - a_map) * l1 + a_map * l2
        if grain_sigma > 0.0:
            noise = torch.randn(comp.shape, generator=g, device=DEVICE, dtype=comp.dtype) * grain_sigma
            comp = (comp + noise).clamp(0.0, 1.0)
        frames.append(comp * scale)

    v1_fwd = _const_flow(h, w, v_scene[0] + 0.5 * accel_scene[0], v_scene[1] + 0.5 * accel_scene[1])
    v1_bwd = _const_flow(h, w, -v_scene[0] + 0.5 * accel_scene[0], -v_scene[1] + 0.5 * accel_scene[1])
    v2_fwd = _const_flow(h, w, v_veil[0] + 0.5 * accel_veil[0], v_veil[1] + 0.5 * accel_veil[1])
    v2_bwd = _const_flow(h, w, -v_veil[0] + 0.5 * accel_veil[0], -v_veil[1] + 0.5 * accel_veil[1])

    def _gt_at(moment_s: float) -> torch.Tensor:
        l1, l2, a_map = _layer_pair(moment_s)
        return ((1.0 - a_map) * l1 + a_map * l2) * scale

    return frames, v1_fwd, v1_bwd, v2_fwd, v2_bwd, _gt_at


# ---------------------------------------------------------------------------
# Group 0: Contract Constants, Card Specs & estimate_noise_scale
# ---------------------------------------------------------------------------


class TestContractAndNoiseScale(unittest.TestCase):
    def test_contract_constants_and_card_specs(self):
        self.assertEqual(set(CARD_SPECS.keys()), {"front_fixed", "fold_detect", "see_through"})
        for key, spec in CARD_SPECS.items():
            self.assertEqual(spec.name, key)
            self.assertIn(spec.card_form, VALID_CARD_FORMS)
            self.assertTrue(math.isfinite(spec.card_ms_est) and spec.card_ms_est > 0.0)
            self.assertTrue(len(spec.card_ms_basis.strip()) > 0)

        self.assertEqual(SEE_THROUGH_MODES, ("scene", "veil", "bending_sheet", "separate"))
        self.assertEqual(
            set(SEE_THROUGH_STEPPED_BACK_RULES),
            {"cut_out", "owner_forcing", "fold_cut", "veto", "borrowing"},
        )
        self.assertGreaterEqual(len(SEE_THROUGH_ACTIVE_BASE_RULES), 1)
        self.assertGreater(MIN_TWO_LAYER_SEP_HPX, 0.0)
        self.assertAlmostEqual(SIGMA_PAIR_FACTOR, math.sqrt(2.0), places=12)
        self.assertAlmostEqual(IMMERKAER_NORM, 6.0, places=12)
        self.assertEqual(FOLD_DET_SINGULARITY, 0.0)
        self.assertEqual(FOLD_DIV_COLLAPSE, 1.0)

    def test_estimate_noise_scale_caller_clean_grainy_scaled_and_nan(self):
        torch.manual_seed(7)
        h, w = 80, 80

        # 1. Clean constant image floors at >= 2 equivalent LSBs and stays positive finite.
        flat_1 = torch.full((3, h, w), 0.5, device=DEVICE)
        s_flat = estimate_noise_scale(flat_1, intensity_range=1.0, bit_depth=10)
        self.assertTrue(math.isfinite(s_flat) and s_flat > 0.0)

        # 2. Finite caller-supplied noise_scale returned verbatim; non-finite ignored.
        self.assertAlmostEqual(estimate_noise_scale(flat_1, noise_scale=0.0123), 0.0123, places=7)
        for bad in (float("nan"), float("inf"), float("-inf")):
            s_bad = estimate_noise_scale(flat_1, noise_scale=bad, intensity_range=1.0)
            self.assertTrue(math.isfinite(s_bad) and s_bad > 0.0)

        # 3. Gaussian grain tracking across [0, 1], [0, 255], [0, 1023] scales.
        base_noise = torch.randn((3, h, w), device=DEVICE) * 0.02
        for full_range, bd in ((1.0, 10), (255.0, 8), (1023.0, 10)):
            true_sigma = 0.02 * full_range
            img = (torch.full((3, h, w), 0.5, device=DEVICE) + base_noise) * full_range
            est = estimate_noise_scale(img, intensity_range=full_range, bit_depth=bd)
            self.assertTrue(math.isfinite(est))
            self.assertGreater(est, 0.70 * true_sigma)
            self.assertLess(est, 1.35 * true_sigma)

        # 4. Edges/texture negative control: high-contrast step stripes + known Gaussian grain.
        xx, yy = _coord_grid(h, w)
        stripes = ((xx // 8) % 2).to(torch.float32) * 0.7 + 0.15
        stripes_3 = stripes.unsqueeze(0).expand(3, h, w).clone()
        true_sigma = 0.015
        noisy_edges = stripes_3 + torch.randn_like(stripes_3) * true_sigma
        # Negative control: naive global std wildly overestimates noise due to sharp edges.
        naive_global_std = float(noisy_edges.std().item())
        self.assertGreater(naive_global_std, 10.0 * true_sigma)
        # Protected estimator: gradient-gated Immerkaer rejects sharp edges.
        est_edges = estimate_noise_scale(noisy_edges, intensity_range=1.0)
        self.assertLess(est_edges, 2.0 * true_sigma)
        self.assertGreater(est_edges, 0.60 * true_sigma)

        # 5. NaN/Inf contamination resilience.
        tainted = noisy_edges.clone()
        tainted[:, :8, :8] = float("nan")
        tainted[:, 10:14, 10:14] = float("inf")
        tainted[:, 20:24, 20:24] = float("-inf")
        est_tainted = estimate_noise_scale(tainted, intensity_range=1.0)
        self.assertTrue(math.isfinite(est_tainted))
        self.assertGreater(est_tainted, 0.55 * true_sigma)
        self.assertLess(est_tainted, 2.2 * true_sigma)


# ---------------------------------------------------------------------------
# Group 1: Item 1 — front_fixed
# ---------------------------------------------------------------------------


class TestFrontFixedRedTeam(unittest.TestCase):
    def test_fence_static_camera_3_and_4_frames_and_static_negative_control(self):
        frames, v_fwd, v_bwd, v_cf, v_cb, v_cn, bar_mask, _ = _make_front_fixed_scene(
            bar_in_front=True, v_cam=(0.0, 0.0), v_rel_mover=(6.0, 0.0), n_frames=4, anchor_idx=1
        )
        out4 = detect_front_fixed(
            frames,
            v_fwd,
            v_bwd,
            v_cf,
            v_cb,
            anchor_idx=1,
            v_cam_next_fwd=v_cn,
            cell_size=4,
            frame_idx=10,
        )
        self.assertIsInstance(out4, FrontFixedOutput)
        self.assertEqual(out4.layer_order, "L_front_cam > M > L_back_cam")
        self.assertFalse(out4.was_cut_reset)
        self.assertTrue(torch.isfinite(out4.front_fixed_conf).all())
        self.assertTrue(torch.isfinite(out4.deletion_evidence).all())
        self.assertTrue(torch.isfinite(out4.accretion_evidence).all())
        self.assertEqual(out4.front_fixed_mask.shape, out4.wall_behind_veto.shape)
        self.assertEqual(out4.front_fixed_mask.shape, out4.cam_persistent_mask.shape)

        # Bar interior (y in [20, 44], x in [36, 44]) must be persistent and promoted.
        bar_core = bar_mask.clone()
        bar_core[:20, :] = False
        bar_core[44:, :] = False
        self.assertTrue(out4.cam_persistent_mask.any(), "Camera bar must persist across stencil frames")
        self.assertTrue(out4.front_fixed_mask.any(), "Fence bar in front of mover must be promoted")
        self.assertTrue(
            (out4.deletion_evidence.max() > 0.0) or (out4.accretion_evidence.max() > 0.0),
            "Mover deletion/accretion evidence must be non-zero",
        )
        # Unconditionally downsample bar_core / bar_mask to cell-grid shape so spatial localization ALWAYS executes!
        bar_core_cells = F.avg_pool2d(bar_core.float().unsqueeze(0).unsqueeze(0), 4, stride=4)[0, 0] > 0.5
        bar_dil_cells = (
            F.max_pool2d(
                F.avg_pool2d(bar_mask.float().unsqueeze(0).unsqueeze(0), 4, stride=4),
                3,
                stride=1,
                padding=1,
            )[0, 0]
            > 0.0
        )
        self.assertEqual(bar_core_cells.shape, out4.front_fixed_mask.shape)
        self.assertTrue(bar_core_cells.any())
        self.assertTrue(
            out4.front_fixed_mask[bar_core_cells].any(),
            "Fence bar promotion must land on the bar interior cells",
        )
        self.assertFalse(
            out4.wall_behind_veto[bar_core_cells].any(),
            "Foreground fence bar interior must not be vetoed as behind-mover wall",
        )
        self.assertFalse(
            out4.front_fixed_mask[~bar_dil_cells].any(),
            "Background cells outside the fence bar must NOT be falsely promoted",
        )
        self.assertTrue(
            out4.front_fixed_mask_half[bar_core].any(),
            "Upsampled half-res front_fixed_mask_half must promote the bar core",
        )

        # 3-frame stencil [k-1, k, k+1] must also promote the fence bar on the bar interior.
        out3 = detect_front_fixed(
            frames[:3], v_fwd, v_bwd, v_cf, v_cb, anchor_idx=1, cell_size=4, frame_idx=10
        )
        self.assertTrue(out3.front_fixed_mask.any(), "3-frame fence stencil must promote bar")
        self.assertTrue(
            out3.front_fixed_mask[bar_core_cells].any(),
            "3-frame fence stencil promotion must land on the bar interior cells",
        )

        # Mandatory negative control: static scene with NO mover crossing produces ZERO promotion.
        static_frames = [frames[1].clone() for _ in range(4)]
        zero_flow = _const_flow(frames[1].shape[1], frames[1].shape[2], 0.0, 0.0)
        out_static = detect_front_fixed(
            static_frames,
            zero_flow,
            zero_flow,
            zero_flow,
            zero_flow,
            anchor_idx=1,
            v_cam_next_fwd=zero_flow,
            cell_size=4,
            frame_idx=10,
        )
        self.assertTrue(out_static.cam_persistent_mask.any())
        self.assertFalse(
            out_static.front_fixed_mask.any(),
            "Persistence alone without mover deletion/accretion must NEVER promote front_fixed",
        )

    def test_fence_panning_camera_and_zero_cam_negative_control(self):
        frames, v_fwd, v_bwd, v_cf, v_cb, v_cn, bar_mask, _ = _make_front_fixed_scene(
            h=64,
            w=96,
            bar_in_front=True,
            v_cam=(-2.0, 1.0),
            v_rel_mover=(6.0, 0.0),
            bar_x0=44.0,
            bar_x1=52.0,
            mover_x0_at_k=32.0,
            mover_w=32.0,
            mover_y0_at_k=16.0,
            mover_y1_at_k=48.0,
            n_frames=4,
            anchor_idx=1,
        )
        out_pan = detect_front_fixed(
            frames,
            v_fwd,
            v_bwd,
            v_cf,
            v_cb,
            anchor_idx=1,
            v_cam_next_fwd=v_cn,
            cell_size=4,
            frame_idx=5,
        )
        self.assertTrue(out_pan.cam_persistent_mask.any())
        self.assertTrue(out_pan.front_fixed_mask.any(), "Panning-camera bar in front of mover must promote")
        # Unconditionally downsample bar_mask / bar_core to cell-grid shape so spatial localization ALWAYS executes!
        bar_core_pan = bar_mask.clone()
        bar_core_pan[:20, :] = False
        bar_core_pan[44:, :] = False
        bar_mask_cells = F.avg_pool2d(bar_mask.float().unsqueeze(0).unsqueeze(0), 4, stride=4)[0, 0] > 0.5
        bar_core_pan_cells = F.avg_pool2d(bar_core_pan.float().unsqueeze(0).unsqueeze(0), 4, stride=4)[0, 0] > 0.5
        bar_dil_pan_cells = (
            F.max_pool2d(
                F.avg_pool2d(bar_mask.float().unsqueeze(0).unsqueeze(0), 4, stride=4),
                3,
                stride=1,
                padding=1,
            )[0, 0]
            > 0.0
        )
        self.assertEqual(bar_mask_cells.shape, out_pan.front_fixed_mask.shape)
        self.assertTrue(bar_core_pan_cells.any())
        self.assertTrue(
            out_pan.front_fixed_mask[bar_mask_cells].any(),
            "Panning-camera bar promotion must land on the bar cells",
        )
        self.assertTrue(
            out_pan.front_fixed_mask[bar_core_pan_cells].any(),
            "Panning-camera bar promotion must land on the bar interior cells",
        )
        self.assertFalse(
            out_pan.wall_behind_veto[bar_core_pan_cells].any(),
            "Panning foreground bar interior must not be vetoed as behind-mover wall",
        )
        self.assertFalse(
            out_pan.front_fixed_mask[~bar_dil_pan_cells].any(),
            "Panning background outside the bar must NOT be falsely promoted",
        )
        self.assertTrue(out_pan.front_fixed_mask_half[bar_core_pan].any())

        # Negative control: ignoring camera motion (zero v_cam) breaks bar persistence.
        zero_flow = _const_flow(64, 96, 0.0, 0.0)
        out_wrong_cam = detect_front_fixed(
            frames,
            v_fwd,
            v_bwd,
            zero_flow,
            zero_flow,
            anchor_idx=1,
            v_cam_next_fwd=zero_flow,
            cell_size=4,
            frame_idx=5,
        )
        pan_bar_score = float(out_pan.front_fixed_conf.max().item())
        wrong_cam_score = float(out_wrong_cam.front_fixed_conf.max().item())
        self.assertGreater(
            pan_bar_score,
            wrong_cam_score,
            "Correct panning v_cam must outperform zero-v_cam negative control",
        )

    def test_wall_behind_mover_veto_guard(self):
        # Flipped occlusion physics: textured wall sits BEHIND a foreground mover crossing it.
        # Case A: narrow opaque mover (width 12 px) crosses wide textured wall [20, 60).
        frames_w, v_fwd_w, v_bwd_w, v_cf_w, v_cb_w, v_cn_w, _, _ = _make_front_fixed_scene(
            h=64,
            w=80,
            bar_in_front=False,
            v_cam=(0.0, 0.0),
            v_rel_mover=(6.0, 0.0),
            bar_x0=20.0,
            bar_x1=60.0,
            mover_w=12.0,
            mover_x0_at_k=28.0,
            mover_y0_at_k=16.0,
            mover_y1_at_k=48.0,
            n_frames=4,
            anchor_idx=1,
        )
        out_wall = detect_front_fixed(
            frames_w,
            v_fwd_w,
            v_bwd_w,
            v_cf_w,
            v_cb_w,
            anchor_idx=1,
            v_cam_next_fwd=v_cn_w,
            cell_size=4,
            frame_idx=2,
        )
        self.assertTrue(
            out_wall.wall_behind_veto.any(),
            "Stationary wall deleted/accreted behind a foreground mover MUST trigger wall_behind_veto",
        )
        self.assertFalse(
            out_wall.front_fixed_mask.any(),
            "Stationary wall behind mover MUST have front_fixed_mask == 0 everywhere",
        )

        # Case B: same narrow bar strip [36, 44) as fence test, flipped so mover passes IN FRONT.
        frames_b, v_fwd_b, v_bwd_b, v_cf_b, v_cb_b, v_cn_b, _, _ = _make_front_fixed_scene(
            h=64,
            w=80,
            bar_in_front=False,
            v_cam=(0.0, 0.0),
            v_rel_mover=(6.0, 0.0),
            bar_x0=36.0,
            bar_x1=44.0,
            mover_w=12.0,
            mover_x0_at_k=28.0,
            mover_y0_at_k=16.0,
            mover_y1_at_k=48.0,
            n_frames=4,
            anchor_idx=1,
        )
        out_wall_strip = detect_front_fixed(
            frames_b,
            v_fwd_b,
            v_bwd_b,
            v_cf_b,
            v_cb_b,
            anchor_idx=1,
            v_cam_next_fwd=v_cn_b,
            cell_size=4,
            frame_idx=2,
        )
        self.assertTrue(out_wall_strip.wall_behind_veto.any())
        self.assertFalse(out_wall_strip.front_fixed_mask.any())

        # Direct paired contrast against fence (bar IN FRONT).
        frames_f, v_fwd_f, v_bwd_f, v_cf_f, v_cb_f, v_cn_f, _, _ = _make_front_fixed_scene(
            bar_in_front=True, v_cam=(0.0, 0.0), v_rel_mover=(6.0, 0.0), n_frames=4, anchor_idx=1
        )
        out_fence = detect_front_fixed(
            frames_f, v_fwd_f, v_bwd_f, v_cf_f, v_cb_f, anchor_idx=1, v_cam_next_fwd=v_cn_f, cell_size=4
        )
        self.assertTrue(out_fence.front_fixed_mask.any())

    def test_cut_reset_and_unproven_decayed_prior_never_repromotes(self):
        frames, v_fwd, v_bwd, v_cf, v_cb, v_cn, _, _ = _make_front_fixed_scene(
            bar_in_front=True, v_cam=(0.0, 0.0), v_rel_mover=(6.0, 0.0), n_frames=4, anchor_idx=1
        )
        out_init = detect_front_fixed(
            frames, v_fwd, v_bwd, v_cf, v_cb, anchor_idx=1, v_cam_next_fwd=v_cn, cell_size=4, frame_idx=0
        )
        self.assertTrue(out_init.front_fixed_mask.any())
        high_prior = FrontFixedState(
            front_fixed_conf=torch.ones_like(out_init.state.front_fixed_conf),
            frame_idx=0,
        )

        # Static non-occluding frames: even WITH is_cut=False and saturated prior=1.0,
        # decayed prior without fresh physical evidence must NEVER re-promote front_fixed_mask.
        static_frames = [frames[1].clone() for _ in range(4)]
        zero_flow = _const_flow(64, 80, 0.0, 0.0)
        out_no_cut = detect_front_fixed(
            static_frames,
            zero_flow,
            zero_flow,
            zero_flow,
            zero_flow,
            anchor_idx=1,
            v_cam_next_fwd=zero_flow,
            cell_size=4,
            prev_state=high_prior,
            is_cut=False,
            frame_idx=1,
        )
        self.assertFalse(out_no_cut.was_cut_reset)
        self.assertFalse(
            out_no_cut.front_fixed_mask.any(),
            "Unproven decayed prior without new deletion/accretion MUST NOT re-promote",
        )
        self.assertLessEqual(float(out_no_cut.front_fixed_conf.max().item()), 0.5)

        # With is_cut=True: hard-zero carried state completely (no leaked prior confidence).
        out_cut = detect_front_fixed(
            static_frames,
            zero_flow,
            zero_flow,
            zero_flow,
            zero_flow,
            anchor_idx=1,
            v_cam_next_fwd=zero_flow,
            cell_size=4,
            prev_state=high_prior,
            is_cut=True,
            frame_idx=1,
        )
        self.assertTrue(out_cut.was_cut_reset)
        self.assertFalse(out_cut.front_fixed_mask.any())
        self.assertEqual(float(out_cut.front_fixed_conf.max().item()), 0.0)
        self.assertEqual(float(out_cut.state.front_fixed_conf.max().item()), 0.0)

    def test_nonfinite_input_sanitization(self):
        frames, v_fwd, v_bwd, v_cf, v_cb, v_cn, _, _ = _make_front_fixed_scene(
            bar_in_front=True, n_frames=4, anchor_idx=1
        )
        bad_frames = [f.clone() for f in frames]
        bad_frames[1][:, :3, :3] = float("nan")
        bad_frames[2][:, 4:7, 4:7] = float("inf")
        bad_vf = v_fwd.clone()
        bad_vf[:, 2:4, 2:4] = float("nan")
        out = detect_front_fixed(
            bad_frames, bad_vf, v_bwd, v_cf, v_cb, anchor_idx=1, v_cam_next_fwd=v_cn, cell_size=4
        )
        self.assertTrue(torch.isfinite(out.front_fixed_conf).all())
        self.assertTrue(torch.isfinite(out.deletion_evidence).all())
        self.assertTrue(torch.isfinite(out.accretion_evidence).all())


# ---------------------------------------------------------------------------
# Group 2: Item 3 — fold_detect
# ---------------------------------------------------------------------------


class TestFoldDetectRedTeam(unittest.TestCase):
    def test_compressive_self_fold_and_contract_and_colour_blindness(self):
        h, w = 48, 48
        xx, yy = _coord_grid(h, w)
        cx = (w - 1) * 0.5
        owner = torch.zeros((h, w), device=DEVICE, dtype=torch.int64)
        owner[6:42, 6:42] = 1

        # Strong compression: du_x/dx = -1.5, du_y/dy = 0 => det(I + grad u) = -0.5 <= 0.
        fold_motion = torch.stack([-1.5 * (xx - cx), torch.zeros_like(yy)], dim=0)
        out = detect_fold(fold_motion, owner)
        self.assertIsInstance(out, FoldDetectOutput)
        self.assertFalse(out.decides_order)
        self.assertEqual(out.order_owner, "opt6f_fold_rule")
        self.assertTrue(out.fold_trigger_mask.any(), "Genuine compressive fold must trigger")
        self.assertTrue(out.interior_mask.any())
        self.assertTrue(torch.isfinite(out.fold_conf).all())
        self.assertAlmostEqual(float(out.jacobian_det[out.interior_mask].median().item()), -0.5, delta=0.05)

        # Mild non-folding compression: du_x/dx = -0.4 => det = +0.6 > 0 => ZERO triggers.
        mild_motion = torch.stack([-0.4 * (xx - cx), torch.zeros_like(yy)], dim=0)
        out_mild = detect_fold(mild_motion, owner)
        self.assertFalse(out_mild.fold_trigger_mask.any(), "Mild compression (det=+0.6) must NOT trigger")
        self.assertAlmostEqual(
            float(out_mild.jacobian_det[out_mild.interior_mask].median().item()), 0.6, delta=0.05
        )

        # include_owner_zero=False excludes folds inside owner 0; True detects them.
        owner_zero = torch.zeros((h, w), device=DEVICE, dtype=torch.int64)
        out_excl = detect_fold(fold_motion, owner_zero, include_owner_zero=False)
        out_incl = detect_fold(fold_motion, owner_zero, include_owner_zero=True)
        self.assertFalse(out_excl.fold_trigger_mask.any())
        self.assertTrue(out_incl.fold_trigger_mask.any())

    def test_rigid_rotation_invariance_30_60_90_135_180_with_divergence_negative_control(self):
        h, w = 48, 48
        owner = torch.zeros((h, w), device=DEVICE, dtype=torch.int64)
        owner[6:42, 6:42] = 1
        interior = _interior_mask(h, w, 10)

        for angle in (30.0, 60.0, 90.0, 135.0, 180.0):
            rot_flow = _rigid_rotation_flow(h, w, angle)
            out = detect_fold(rot_flow, owner)
            self.assertFalse(
                out.fold_trigger_mask.any(),
                f"Pure rigid rotation at {angle} deg (det=+1.0) MUST produce zero fold triggers",
            )
            med_det = float(out.jacobian_det[out.interior_mask].median().item())
            self.assertAlmostEqual(med_det, 1.0, delta=1e-2)

            # Mandatory same-input negative control: naive divergence falsely flags > 60 deg!
            naive_div = _naive_divergence(rot_flow)
            expected_div = 2.0 * (math.cos(math.radians(angle)) - 1.0)
            self.assertAlmostEqual(float(naive_div[interior].median().item()), expected_div, delta=1e-2)
            if angle >= 90.0:
                naive_false_triggers = (naive_div[interior] < -FOLD_DIV_COLLAPSE)
                self.assertTrue(
                    naive_false_triggers.all(),
                    f"Negative control: naive divergence must falsely fire at {angle} deg",
                )

    def test_inter_owner_silhouette_isolation_with_unmasked_negative_control(self):
        h, w = 48, 48
        # Case A: owner 1 (left) and owner 2 (right) colliding violently at 40 px/frame relative speed.
        owner = torch.zeros((h, w), device=DEVICE, dtype=torch.int64)
        owner[4:44, 4:24] = 1
        owner[4:44, 24:44] = 2
        motion = torch.zeros((2, h, w), device=DEVICE, dtype=torch.float32)
        motion[0, owner == 1] = 20.0
        motion[0, owner == 2] = -20.0

        # Negative control: naive unmasked Jacobian triggers massive false fold at boundary x=23..24.
        naive_det = _naive_unmasked_jacobian_det(motion)
        seam = torch.zeros((h, w), device=DEVICE, dtype=torch.bool)
        seam[8:40, 23:25] = True
        self.assertTrue((naive_det[seam] <= 0.0).all(), "Negative control must flag inter-owner boundary")

        out = detect_fold(motion, owner)
        self.assertFalse(
            out.fold_trigger_mask.any(),
            "Violent opposing motions across owner 1 / owner 2 boundary must NEVER trigger fold",
        )

        # Case B: owner 1 vs owner 0 silhouette jump.
        owner_bg = torch.zeros((h, w), device=DEVICE, dtype=torch.int64)
        owner_bg[10:38, 10:38] = 1
        motion_bg = torch.zeros((2, h, w), device=DEVICE, dtype=torch.float32)
        motion_bg[0, owner_bg == 1] = -20.0
        naive_det_bg = _naive_unmasked_jacobian_det(motion_bg)
        self.assertTrue((naive_det_bg[12:36, 9:11] <= 0.0).any())

        out_bg = detect_fold(motion_bg, owner_bg)
        self.assertFalse(
            out_bg.fold_trigger_mask.any(),
            "Silhouette jump between owner 1 and owner 0 must NEVER trigger fold",
        )

    def test_grid_spacing_cell_size_and_nonfinite_resilience(self):
        h, w = 64, 64
        xx, yy = _coord_grid(h, w)
        cx = (w - 1) * 0.5
        owner = torch.zeros((h, w), device=DEVICE, dtype=torch.int64)
        owner[8:56, 8:56] = 1

        # grid_spacing = 2.0: true du/dx_phys = -0.6 => det = +0.4 (NOT a fold!).
        # Missing /grid_spacing would miscompute du/dx = -1.2 => det = -0.2 (FALSE fold!).
        mild_g2 = torch.stack([-0.6 * (xx - cx) * 2.0, torch.zeros_like(yy)], dim=0)
        out_g2_mild = detect_fold(mild_g2, owner, grid_spacing=2.0)
        self.assertFalse(
            out_g2_mild.fold_trigger_mask.any(),
            "Mild physical compression on grid_spacing=2.0 must NOT false-trigger",
        )
        self.assertAlmostEqual(
            float(out_g2_mild.jacobian_det[out_g2_mild.interior_mask].median().item()), 0.4, delta=0.05
        )

        # grid_spacing = 0.5: true du/dx_phys = -1.4 => det = -0.4 (IS a fold!).
        # Missing /grid_spacing would miscompute du/dx = -0.7 => det = +0.3 (MISSED fold!).
        fold_g05 = torch.stack([-1.4 * (xx - cx) * 0.5, torch.zeros_like(yy)], dim=0)
        out_g05_fold = detect_fold(fold_g05, owner, grid_spacing=0.5)
        self.assertTrue(
            out_g05_fold.fold_trigger_mask.any(),
            "True physical fold on grid_spacing=0.5 MUST trigger",
        )
        self.assertAlmostEqual(
            float(out_g05_fold.jacobian_det[out_g05_fold.interior_mask].median().item()), -0.4, delta=0.05
        )

        # cell_size = 4: mild compression stays clean; true fold triggers; shapes mutually consistent.
        mild_g1 = torch.stack([-0.5 * (xx - cx), torch.zeros_like(yy)], dim=0)
        fold_g1 = torch.stack([-1.5 * (xx - cx), torch.zeros_like(yy)], dim=0)
        out_c_mild = detect_fold(mild_g1, owner, grid_spacing=1.0, cell_size=4)
        out_c_fold = detect_fold(fold_g1, owner, grid_spacing=1.0, cell_size=4)
        self.assertEqual(out_c_fold.fold_trigger_mask.shape, out_c_fold.interior_mask.shape)
        self.assertEqual(out_c_fold.fold_trigger_mask.shape, out_c_fold.jacobian_det.shape)
        self.assertEqual(out_c_fold.fold_trigger_mask.shape, out_c_fold.divergence.shape)
        self.assertEqual(out_c_fold.fold_trigger_mask.shape, out_c_fold.fold_conf.shape)
        self.assertFalse(out_c_mild.fold_trigger_mask.any())
        self.assertTrue(out_c_fold.fold_trigger_mask.any())

        # NaN/Inf resilience: poison one corner, verify output remains safe and healthy fold detected.
        tainted = fold_g1.clone()
        tainted[:, 10:14, 10:14] = float("nan")
        tainted[:, 14:16, 14:16] = float("inf")
        out_nan = detect_fold(tainted, owner, grid_spacing=1.0, cell_size=1)
        self.assertTrue(torch.isfinite(out_nan.fold_conf).all())
        self.assertTrue(out_nan.fold_trigger_mask.any())


# ---------------------------------------------------------------------------
# Group 3: Item 3b Part A — detect_see_through
# ---------------------------------------------------------------------------


class TestSeeThroughDetectRedTeam(unittest.TestCase):
    def test_detect_shares_speeds_directions_local_patch_and_grain(self):
        cases = [
            ("20_opp_slow", 0.20, (3.0, 0.0), (-3.0, 0.0), 0.0, None),
            ("50_opp_fast", 0.50, (6.0, 0.0), (-6.0, 0.0), 0.0, None),
            ("80_same_dir", 0.80, (3.0, 0.0), (8.0, 0.0), 0.0, None),
            ("50_same_slow", 0.50, (2.0, 0.0), (6.0, 0.0), 0.0, None),
            ("50_opp_grain", 0.50, (4.0, 0.0), (-4.0, 1.0), 0.008, None),
            ("50_local_patch", 0.50, (4.0, 0.0), (-4.0, 0.0), 0.0, (20, 60, 20, 60)),
        ]
        # Single-motion control baseline on identical dominant texture/velocity.
        ctrl_frames, ctrl_v1f, ctrl_v1b, _, _, _ = _make_two_layer_sequence(
            alpha=0.0, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), n_frames=3, anchor_idx=1
        )
        ctrl_out = detect_see_through(
            ctrl_frames[0], ctrl_frames[1], ctrl_frames[2], ctrl_v1f, v1_bwd=ctrl_v1b
        )
        ctrl_deg_max = float(ctrl_out.degree.max().item())
        self.assertLess(ctrl_deg_max, 0.20, "Single-motion opaque scene must stay low degree")

        for name, alpha, v1, v2, grain, patch_box in cases:
            frames, v1f, v1b, _, _, _ = _make_two_layer_sequence(
                alpha=alpha,
                v_scene=v1,
                v_veil=v2,
                n_frames=3,
                anchor_idx=1,
                grain_sigma=grain,
                patch_box=patch_box,
            )
            out = detect_see_through(frames[0], frames[1], frames[2], v1f, v1_bwd=v1b)
            self.assertIsInstance(out, SeeThroughDetectOutput)
            self.assertTrue(torch.isfinite(out.degree).all(), f"{name}: NaN/Inf in degree")
            self.assertGreaterEqual(float(out.degree.min().item()), 0.0)
            self.assertLessEqual(float(out.degree.max().item()), 1.0)

            dh, dw = out.degree.shape
            if patch_box is None:
                interior = _interior_mask(dh, dw, max(4, min(dh, dw) // 6))
                mean_deg = float(out.degree[interior].mean().item())
                self.assertGreater(
                    mean_deg,
                    ctrl_deg_max + 0.15,
                    f"{name}: expected elevated degree vs single-motion control (got {mean_deg:.3f})",
                )
            else:
                # Patch is centered inside [0.25, 0.75] of frame; corner is pure single-motion.
                cy0, cy1 = int(0.35 * dh), int(0.65 * dh)
                cx0, cx1 = int(0.35 * dw), int(0.65 * dw)
                in_deg = float(out.degree[cy0:cy1, cx0:cx1].mean().item())
                corner = torch.zeros((dh, dw), dtype=torch.bool)
                corner[: max(2, dh // 8), : max(2, dw // 8)] = True
                out_deg = float(out.degree[corner].mean().item())
                self.assertGreater(
                    in_deg,
                    out_deg + 0.15,
                    f"{name}: local veil patch ({in_deg:.3f}) must exceed background ({out_deg:.3f})",
                )

    def test_smooth_non_binary_degree_ramp(self):
        h, w = 80, 96
        xx, yy = _coord_grid(h, w)
        v1 = (4.0, 0.0)
        v2 = (-4.0, 0.0)
        # Smooth horizontal alpha ramp from 0.0 (left) to 0.50 (right).
        ramp_alpha = torch.clamp((xx - 8.0) / (w - 16.0), 0.0, 1.0) * 0.50
        a_map = ramp_alpha.unsqueeze(0)
        frames = []
        for tau in (-1.0, 0.0, 1.0):
            l1 = _tex_scene(xx - v1[0] * tau, yy - v1[1] * tau)
            l2 = _tex_veil(xx - v2[0] * tau, yy - v2[1] * tau)
            frames.append((1.0 - a_map) * l1 + a_map * l2)
        v1f = _const_flow(h, w, v1[0], v1[1])
        v1b = _const_flow(h, w, -v1[0], -v1[1])
        out = detect_see_through(frames[0], frames[1], frames[2], v1f, v1_bwd=v1b)
        deg = out.degree
        dh, dw = deg.shape
        strip = deg[dh // 4 : (3 * dh) // 4, :]
        left_mean = float(strip[:, : max(2, dw // 6)].mean().item())
        right_mean = float(strip[:, -max(2, dw // 4) : -max(1, dw // 10)].mean().item())
        self.assertGreater(right_mean, left_mean + 0.15)
        intermediate = ((strip > 0.05) & (strip < 0.95)).any().item()
        self.assertTrue(intermediate, "Degree MUST have a smooth non-binary passage in (0.05, 0.95)")

    def test_scale_invariance_1_255_1023(self):
        # Both auto-detected intensity_range=None and explicit intensity_range must be scale-invariant.
        for use_explicit in (True, False):
            out_by_scale = {}
            for scale, bd in ((1.0, 10), (255.0, 8), (1023.0, 10)):
                frames, v1f, v1b, _, _, _ = _make_two_layer_sequence(
                    alpha=0.5, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), n_frames=3, anchor_idx=1, scale=scale
                )
                kwargs = {"intensity_range": scale, "bit_depth": bd} if use_explicit else {}
                out_by_scale[scale] = detect_see_through(
                    frames[0], frames[1], frames[2], v1f, v1_bwd=v1b, **kwargs
                )
            label = "explicit" if use_explicit else "auto"
            d1 = out_by_scale[1.0].degree
            d255 = out_by_scale[255.0].degree
            d1023 = out_by_scale[1023.0].degree
            self.assertLess(float((d1 - d255).abs().max().item()), 0.03, f"{label}: 1 vs 255 drift")
            self.assertLess(float((d1 - d1023).abs().max().item()), 0.03, f"{label}: 1 vs 1023 drift")
            self.assertLess(
                float((out_by_scale[1.0].coherence_ncc - out_by_scale[1023.0].coherence_ncc).abs().max().item()),
                0.03,
                f"{label}: coherence_ncc 1 vs 1023 drift",
            )

    def test_accelerating_dominant_layer_uses_exact_forward_warp(self):
        # Dominant layer accelerates: p(-1)=(-2,0), p(0)=(0,0), p(+1)=(+7,0)
        # => v1_bwd=(-2,0), v1_fwd=(+7,0), so v1_bwd != -v1_fwd!
        frames, v1f, v1b, _, _, _ = _make_two_layer_sequence(
            alpha=0.35,
            v_scene=(4.5, 0.0),
            accel_scene=(5.0, 0.0),  # p(-1)=-2, p(0)=0, p(+1)=+7
            v_veil=(0.0, 4.0),
            n_frames=3,
            anchor_idx=1,
        )
        self.assertNotAlmostEqual(float(v1b[0, 0, 0].item()), -float(v1f[0, 0, 0].item()), places=2)
        out_exact = detect_see_through(frames[0], frames[1], frames[2], v1f, v1_bwd=v1b)
        self.assertTrue(torch.isfinite(out_exact.degree).all())
        _, dh, dw = out_exact.D1.shape
        interior = _interior_mask(dh, dw, max(4, min(dh, dw) // 5))
        d1_exact_rms = float(torch.sqrt(torch.mean(out_exact.D1[:, interior] ** 2)).item())

        # Negative control: wrong forward velocity (-v1_bwd = +2 instead of +7) fails to null D1!
        wrong_v1f = -v1b
        out_wrong = detect_see_through(frames[0], frames[1], frames[2], wrong_v1f, v1_bwd=v1b)
        d1_wrong_rms = float(torch.sqrt(torch.mean(out_wrong.D1[:, interior] ** 2)).item())
        self.assertLess(
            d1_exact_rms * 1.5,
            d1_wrong_rms,
            "Exact accelerating v1_fwd must null D1 far better than assuming v1_fwd == -v1_bwd",
        )
        self.assertGreater(float(out_exact.degree[interior].mean().item()), 0.20)

    def test_guards_solid_opaque_rim_and_uncorrelated_fluid(self):
        h, w = 80, 80
        xx, yy = _coord_grid(h, w)

        # Positive reference: genuine 2-layer semi-transparent veil.
        gen_frames, gen_v1f, gen_v1b, _, _, _ = _make_two_layer_sequence(
            alpha=0.5, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), n_frames=3, anchor_idx=1
        )
        out_gen = detect_see_through(gen_frames[0], gen_frames[1], gen_frames[2], gen_v1f, v1_bwd=gen_v1b)
        dh, dw = out_gen.degree.shape
        interior = _interior_mask(dh, dw, max(4, min(dh, dw) // 5))
        gen_deg = float(out_gen.degree[interior].mean().item())

        # Guard A: opaque solid moving edge/object occluding background (sharp step, NOT see-through).
        bg_frames = []
        rim_masks = []
        for tau in (-1.0, 0.0, 1.0):
            bg = _tex_scene(xx - 0.0 * tau, yy)
            fg = _tex_mover(xx - 5.0 * tau, yy)
            fg_mask = (xx >= 24.0 + 5.0 * tau) & (xx < 56.0 + 5.0 * tau) & (yy >= 16.0) & (yy < 64.0)
            img = bg.clone()
            img[:, fg_mask] = fg[:, fg_mask]
            bg_frames.append(img)
            rim = (
                ((xx - (24.0 + 5.0 * tau)).abs() <= 2.5)
                | ((xx - (56.0 + 5.0 * tau)).abs() <= 2.5)
            ) & (yy >= 14.0) & (yy < 66.0)
            rim_masks.append(rim)
        v_zero = _const_flow(h, w, 0.0, 0.0)
        out_rim_auto = detect_see_through(bg_frames[0], bg_frames[1], bg_frames[2], v_zero, v1_bwd=v_zero)
        out_rim_hint = detect_see_through(
            bg_frames[0],
            bg_frames[1],
            bg_frames[2],
            v_zero,
            v1_bwd=v_zero,
            solid_rim_mask=rim_masks[1],
        )
        # Rim region itself must stay suppressed well below genuine 2-layer veil.
        rim_half = F.interpolate(
            rim_masks[1].to(torch.float32).unsqueeze(0).unsqueeze(0), size=(dh, dw), mode="nearest"
        ).squeeze() > 0.5
        self.assertLess(float(out_rim_hint.degree[rim_half].mean().item()), gen_deg * 0.5)
        self.assertLess(float(out_rim_auto.degree[rim_half].mean().item()), gen_deg * 0.75)

        # Guard B: uncorrelated random fluid / boiling texture (equal residual energy, zero steady motion).
        torch.manual_seed(99)
        fluid_frames = []
        for tau in (-1.0, 0.0, 1.0):
            bg = _tex_scene(xx - 4.0 * tau, yy)
            boiling = torch.rand((3, h, w), device=DEVICE) * 0.6 + 0.2
            fluid_frames.append(0.5 * bg + 0.5 * boiling)
        v1f = _const_flow(h, w, 4.0, 0.0)
        v1b = _const_flow(h, w, -4.0, 0.0)
        out_fluid = detect_see_through(fluid_frames[0], fluid_frames[1], fluid_frames[2], v1f, v1_bwd=v1b)
        fluid_deg = float(out_fluid.degree[interior].mean().item())
        self.assertLess(
            fluid_deg,
            gen_deg * 0.5,
            f"Uncorrelated boiling fluid ({fluid_deg:.3f}) must stay much lower than real veil ({gen_deg:.3f})",
        )

    def test_accelerating_grainy_and_accelerating_boiling_fluid_guard(self):
        h, w = 80, 80
        xx, yy = _coord_grid(h, w)

        # Positive control: genuine accelerating 2-layer veil with fractional velocities & moderate grain.
        pos_frames, pos_v1f, pos_v1b, _, _, _ = _make_two_layer_sequence(
            h=h,
            w=w,
            alpha=0.45,
            v_scene=(3.5, 0.5),
            accel_scene=(2.0, 0.0),
            v_veil=(-2.5, 3.5),
            grain_sigma=0.008,
            seed=3030,
            n_frames=3,
            anchor_idx=1,
        )
        out_pos = detect_see_through(pos_frames[0], pos_frames[1], pos_frames[2], pos_v1f, v1_bwd=pos_v1b)
        self.assertTrue(torch.isfinite(out_pos.degree).all())
        dh, dw = out_pos.degree.shape
        interior = _interior_mask(dh, dw, max(4, min(dh, dw) // 5))
        pos_deg = float(out_pos.degree[interior].mean().item())
        self.assertGreater(
            pos_deg,
            0.25,
            f"Positive control failed: genuine accelerating veil degree ({pos_deg:.3f}) must exceed 0.25",
        )

        # Guard A: accelerating boiling fluid (v_scene=(4.5,0), accel=(5.0,0) => v1_bwd=(-2,0), v1_fwd=(+7,0)).
        g_boil = torch.Generator(device=DEVICE)
        g_boil.manual_seed(3031)
        boil_frames = []
        for tau in (-1.0, 0.0, 1.0):
            p1x = 4.5 * tau + 0.5 * 5.0 * tau * tau
            bg = _tex_scene(xx - p1x, yy)
            boiling = torch.rand((3, h, w), generator=g_boil, device=DEVICE, dtype=torch.float32) * 0.6 + 0.2
            boil_frames.append(0.5 * bg + 0.5 * boiling)
        v1f_boil = _const_flow(h, w, 7.0, 0.0)
        v1b_boil = _const_flow(h, w, -2.0, 0.0)
        out_boil = detect_see_through(boil_frames[0], boil_frames[1], boil_frames[2], v1f_boil, v1_bwd=v1b_boil)
        self.assertTrue(torch.isfinite(out_boil.degree).all())
        boil_deg = float(out_boil.degree[interior].mean().item())
        self.assertLess(
            boil_deg,
            0.20,
            f"Accelerating boiling fluid ({boil_deg:.3f}) must stay < 0.20 (veil={pos_deg:.3f})",
        )
        self.assertLess(
            boil_deg,
            pos_deg * 0.8,
            f"Accelerating boiling fluid ({boil_deg:.3f}) must stay well below genuine veil ({pos_deg:.3f})",
        )

        # Guard B: pure-grain single-layer accelerating scene (grain_sigma=0.03, v=(3.5,0.5), accel=(2.0,0.0)).
        grain_frames, grain_v1f, grain_v1b, _, _, _ = _make_two_layer_sequence(
            h=h,
            w=w,
            alpha=0.0,
            v_scene=(3.5, 0.5),
            accel_scene=(2.0, 0.0),
            v_veil=(0.0, 0.0),
            grain_sigma=0.03,
            seed=3032,
            n_frames=3,
            anchor_idx=1,
        )
        out_grain = detect_see_through(
            grain_frames[0], grain_frames[1], grain_frames[2], grain_v1f, v1_bwd=grain_v1b
        )
        self.assertTrue(torch.isfinite(out_grain.degree).all())
        grain_deg = float(out_grain.degree[interior].mean().item())
        self.assertLess(
            grain_deg,
            0.20,
            f"Accelerating pure-grain single layer ({grain_deg:.3f}) must stay < 0.20 (veil={pos_deg:.3f})",
        )
        self.assertLess(
            grain_deg,
            pos_deg * 0.8,
            f"Accelerating pure-grain single layer ({grain_deg:.3f}) must stay well below genuine veil ({pos_deg:.3f})",
        )

    def test_detect_nonfinite_sanitization(self):
        frames, v1f, v1b, _, _, _ = _make_two_layer_sequence(alpha=0.5, n_frames=3, anchor_idx=1)
        f0, f1, f2 = [f.clone() for f in frames]
        f0[:, :4, :4] = float("nan")
        f1[:, 5:9, 5:9] = float("inf")
        f2[:, 10:14, 10:14] = float("-inf")
        bv1f = v1f.clone()
        bv1b = v1b.clone()
        bv1f[:, 2:5, 2:5] = float("nan")
        bv1b[:, 6:9, 6:9] = float("inf")
        out = detect_see_through(f0, f1, f2, bv1f, v1_bwd=bv1b)
        for name in ("degree", "coherence_ncc", "energy_balance", "min_layer_snr", "solid_rim_suppress"):
            t = getattr(out, name)
            self.assertTrue(torch.isfinite(t).all(), f"{name} must contain zero NaN/Inf")
        self.assertGreaterEqual(float(out.degree.min().item()), 0.0)
        self.assertLessEqual(float(out.degree.max().item()), 1.0)


# ---------------------------------------------------------------------------
# Group 4: Item 3b Part B — step_back_strict_rules
# ---------------------------------------------------------------------------


class TestStepBackStrictRulesRedTeam(unittest.TestCase):
    def test_exact_proportional_attenuation_and_active_base_rules(self):
        deg = torch.tensor([0.0, 0.25, 0.5, 0.75, 1.0], device=DEVICE, dtype=torch.float32)
        scores = {
            "cutout_score": torch.tensor([1.0, 0.8, 0.6, 0.4, 0.9], device=DEVICE),
            "owner_force_weight": torch.tensor([0.9, 0.7, 0.5, 0.3, 1.0], device=DEVICE),
            "fold_cut_score": torch.tensor([0.5, 0.5, 0.5, 0.5, 0.5], device=DEVICE),
            "veto_score": torch.tensor([1.0, 1.0, 1.0, 1.0, 1.0], device=DEVICE),
            "borrow_weight": torch.tensor([0.2, 0.4, 0.6, 0.8, 1.0], device=DEVICE),
        }
        res = step_back_strict_rules(deg, **scores)
        self.assertIsInstance(res, SeeThroughRuleStepBack)
        expected_retain = 1.0 - deg
        self.assertTrue(torch.allclose(res.retain_factor, expected_retain, atol=1e-6))
        for attr in (
            "cutout_factor",
            "owner_forcing_factor",
            "fold_cut_factor",
            "veto_factor",
            "borrowing_factor",
        ):
            self.assertTrue(torch.allclose(getattr(res, attr), expected_retain, atol=1e-6), f"{attr} mismatch")

        self.assertEqual(
            set(res.stepped_back_rules),
            {"cut_out", "owner_forcing", "fold_cut", "veto", "borrowing"},
        )
        self.assertEqual(tuple(res.active_base_rules), SEE_THROUGH_ACTIVE_BASE_RULES)
        for must_be_active in (
            "station1_time_clock_and_passthrough",
            "station2_camera_motion",
            "station6_single_moment_no_ab_blend",
            "station7_fallback_and_doubt_logging",
        ):
            self.assertIn(must_be_active, res.active_base_rules)

        # Every attenuated score must equal score * (1 - degree) exactly.
        self.assertEqual(len(res.attenuated), 5)
        for k, v in res.attenuated.items():
            matched = None
            for sname, stensor in scores.items():
                if k.startswith(sname.split("_")[0]) or sname.startswith(k.split("_")[0]):
                    matched = stensor
                    break
            self.assertIsNotNone(matched, f"Unexpected attenuated key: {k}")
            self.assertTrue(torch.allclose(v, matched * expected_retain, atol=1e-6), f"{k} not proportional")

    def test_nonfinite_sanitization_nan_pinf_ninf_and_clamp(self):
        deg = torch.tensor(
            [float("nan"), float("inf"), float("-inf"), -0.5, 1.5, 0.4],
            device=DEVICE,
            dtype=torch.float32,
        )
        expected_deg = torch.tensor([0.0, 1.0, 0.0, 0.0, 1.0, 0.4], device=DEVICE)
        expected_retain = 1.0 - expected_deg

        res = step_back_strict_rules(
            deg,
            cutout_score=torch.ones_like(deg),
            owner_force_weight=torch.ones_like(deg),
            fold_cut_score=torch.ones_like(deg),
            veto_score=torch.ones_like(deg),
            borrow_weight=torch.ones_like(deg),
        )
        self.assertTrue(torch.isfinite(res.degree).all())
        self.assertTrue(torch.isfinite(res.retain_factor).all())
        self.assertTrue(torch.allclose(res.degree, expected_deg, atol=1e-6))
        self.assertTrue(torch.allclose(res.retain_factor, expected_retain, atol=1e-6))
        for k, v in res.attenuated.items():
            self.assertTrue(torch.isfinite(v).all(), f"{k} leaked non-finite value")
            self.assertTrue(torch.allclose(v, expected_retain, atol=1e-6))


# ---------------------------------------------------------------------------
# Group 5: Item 3b Part C — draw_see_through & draw_see_through_all_modes
# ---------------------------------------------------------------------------


class TestSeeThroughDrawRedTeam(unittest.TestCase):
    def test_all_four_modes_never_ab_blend_and_invalid_mode_raises(self):
        frames, v1f, v1b, v2f, v2b, gt_at = _make_two_layer_sequence(
            alpha=0.5, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), n_frames=4, anchor_idx=1
        )
        outs = draw_see_through_all_modes(
            frames, 0.5, v1f, v2f, anchor_idx=1, v_scene_bwd=v1b, v_veil_bwd=v2b
        )
        self.assertEqual(set(outs.keys()), set(SEE_THROUGH_MODES))
        for mode_name, out in outs.items():
            self.assertIsInstance(out, SeeThroughDrawOutput)
            self.assertEqual(out.mode, mode_name)
            self.assertFalse(out.uses_ab_film_blend, f"Mode {mode_name} MUST NEVER blend two film frames")
            self.assertEqual(out.rendered.shape, frames[1].shape)
            self.assertTrue(torch.isfinite(out.rendered).all(), f"Mode {mode_name} emitted NaN/Inf")
            self.assertAlmostEqual(out.moment_s, 0.5, places=6)
            if mode_name in ("scene", "veil", "bending_sheet"):
                self.assertIsInstance(out.source_frame_idx, int)
                self.assertGreaterEqual(out.source_frame_idx, 0)
                self.assertLess(out.source_frame_idx, len(frames))

        # Verify naive A+B film blend genuinely differs from single-frame modes (non-vacuous scene).
        ab_blend = 0.5 * frames[1] + 0.5 * frames[2]
        interior = _interior_mask(80, 80, 14)
        self.assertGreater(_rmse(ab_blend, gt_at(0.5), interior), 0.02)

        # Invalid mode must fail loudly.
        with self.assertRaises(ValueError):
            draw_see_through(frames, 0.5, "invalid_mode_xyz", v1f, v2f, anchor_idx=1)

    def test_mode4_separate_beats_modes_1_2_3_across_shares_directions_grain_and_3frames(self):
        configs = [
            ("20_same_4f", 0.20, (3.0, 0.0), (8.0, 0.0), 4, 0.0, (0.0, 0.0), (0.0, 0.0)),
            ("50_opp_4f", 0.50, (4.0, 0.0), (-4.0, 0.0), 4, 0.0, (0.0, 0.0), (0.0, 0.0)),
            ("80_ortho_4f", 0.80, (4.0, 1.0), (-2.0, 4.0), 4, 0.0, (0.0, 0.0), (0.0, 0.0)),
            ("50_opp_grain_4f", 0.50, (4.0, 0.0), (-4.0, 0.0), 4, 0.006, (0.0, 0.0), (0.0, 0.0)),
            ("50_opp_3f", 0.50, (4.0, 0.0), (-4.0, 0.0), 3, 0.0, (0.0, 0.0), (0.0, 0.0)),
            ("50_accel_4f", 0.50, (3.0, 0.0), (-3.0, 0.0), 4, 0.0, (2.0, 0.0), (-2.0, 0.0)),
        ]
        interior = _interior_mask(80, 80, 16)
        for name, alpha, v1, v2, n_frames, grain, a1, a2 in configs:
            frames, v1f, v1b, v2f, v2b, gt_at = _make_two_layer_sequence(
                alpha=alpha,
                v_scene=v1,
                v_veil=v2,
                n_frames=n_frames,
                anchor_idx=1,
                grain_sigma=grain,
                accel_scene=a1,
                accel_veil=a2,
            )
            gt = gt_at(0.5)
            outs = draw_see_through_all_modes(
                frames, 0.5, v1f, v2f, anchor_idx=1, v_scene_bwd=v1b, v_veil_bwd=v2b
            )
            e_scene = _rmse(outs["scene"].rendered, gt, interior)
            e_veil = _rmse(outs["veil"].rendered, gt, interior)
            e_sheet = _rmse(outs["bending_sheet"].rendered, gt, interior)
            e_sep = _rmse(outs["separate"].rendered, gt, interior)

            # Separate must populate layer tensors and re-sum L1_at_s + L2_at_s at moment s.
            sep = outs["separate"]
            self.assertFalse(sep.uses_ab_film_blend)
            self.assertIsNotNone(sep.L1_anchor)
            self.assertIsNotNone(sep.L2_anchor)
            self.assertIsNotNone(sep.L1_at_s)
            self.assertIsNotNone(sep.L2_at_s)

            # On non-fallback interior pixels, rendered == L1_at_s + L2_at_s.
            ok_int = interior & (~sep.separate_fallback_mask)
            self.assertGreater(int(ok_int.sum().item()), 100, f"{name}: too few separated interior pixels")
            resum_err = _rmse(sep.L1_at_s + sep.L2_at_s, sep.rendered, ok_int)
            self.assertLess(resum_err, 0.02, f"{name}: rendered must equal L1_at_s + L2_at_s")

            # Mandatory same-input negative controls: Modes 1, 2, 3 must ALL be worse than Mode 4!
            self.assertLess(
                e_sep,
                e_scene,
                f"{name}: separate ({e_sep:.4f}) must beat scene ({e_scene:.4f})",
            )
            self.assertLess(
                e_sep,
                e_veil,
                f"{name}: separate ({e_sep:.4f}) must beat veil ({e_veil:.4f})",
            )
            self.assertLess(
                e_sep,
                e_sheet,
                f"{name}: separate ({e_sep:.4f}) must beat bending_sheet ({e_sheet:.4f})",
            )

    def _assert_fallback_handoff(
        self,
        out_sep: SeeThroughDrawOutput,
        out_sheet: SeeThroughDrawOutput,
        expected_reason: str,
        target_mask: torch.Tensor | None = None,
    ) -> None:
        self.assertFalse(out_sep.uses_ab_film_blend)
        self.assertEqual(out_sep.fallback_target_mode, "bending_sheet")
        self.assertTrue(torch.isfinite(out_sep.rendered).all())
        self.assertIn(expected_reason, out_sep.fallback_reasons)
        self.assertGreater(
            out_sep.fallback_reason_counts.get(expected_reason, 0),
            0,
            f"Expected fallback reason '{expected_reason}' to fire",
        )
        self.assertGreater(out_sep.fallback_pct, 0.0)
        reason_mask = out_sep.fallback_reasons[expected_reason]
        self.assertTrue(out_sep.separate_fallback_mask[reason_mask].all())
        if target_mask is not None:
            self.assertTrue(reason_mask[target_mask].any(), f"{expected_reason} must mark affected region")
        # Smooth handoff to Mode 3 (bending_sheet), NEVER a black hole or NaN.
        fb = out_sep.separate_fallback_mask
        self.assertTrue(fb.any())
        self.assertTrue(
            torch.allclose(out_sep.rendered[:, fb], out_sheet.rendered[:, fb], atol=1e-4),
            f"{expected_reason}: fallback pixels must hand off directly to Mode 3 bending_sheet",
        )

    def test_mode4_failure_equal_motions(self):
        frames, v1f, v1b, _, _, _ = _make_two_layer_sequence(
            alpha=0.5, v_scene=(4.0, 0.0), v_veil=(4.0, 0.0), n_frames=4, anchor_idx=1
        )
        near_v2f = v1f.clone()
        near_v2f[0] += 0.1 * MIN_TWO_LAYER_SEP_HPX
        near_v2b = -near_v2f
        outs = draw_see_through_all_modes(
            frames, 0.5, v1f, near_v2f, anchor_idx=1, v_scene_bwd=v1b, v_veil_bwd=near_v2b
        )
        self._assert_fallback_handoff(outs["separate"], outs["bending_sheet"], "equal_motions")

    def test_mode4_failure_clipped_highlights(self):
        frames, v1f, v1b, v2f, v2b, _ = _make_two_layer_sequence(
            alpha=0.5, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), n_frames=4, anchor_idx=1
        )
        clipped_frames = [f.clone() for f in frames]
        hot = torch.zeros((80, 80), device=DEVICE, dtype=torch.bool)
        hot[28:52, 28:52] = True
        for f in clipped_frames:
            f[:, hot] = 1.0  # saturated white highlight
        outs = draw_see_through_all_modes(
            clipped_frames,
            0.5,
            v1f,
            v2f,
            anchor_idx=1,
            v_scene_bwd=v1b,
            v_veil_bwd=v2b,
            intensity_range=1.0,
        )
        self._assert_fallback_handoff(
            outs["separate"], outs["bending_sheet"], "clipped_highlights", target_mask=hot
        )

    def test_mode4_failure_dark_smoke(self):
        frames, v1f, v1b, v2f, v2b, _ = _make_two_layer_sequence(
            alpha=0.5, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), n_frames=4, anchor_idx=1
        )
        dark_frames = [f.clone() for f in frames]
        dark = torch.zeros((80, 80), device=DEVICE, dtype=torch.bool)
        dark[28:52, 28:52] = True
        for f in dark_frames:
            f[:, dark] = 0.0  # crushed near-black smoke
        outs = draw_see_through_all_modes(
            dark_frames,
            0.5,
            v1f,
            v2f,
            anchor_idx=1,
            v_scene_bwd=v1b,
            v_veil_bwd=v2b,
            intensity_range=1.0,
        )
        self._assert_fallback_handoff(
            outs["separate"], outs["bending_sheet"], "dark_smoke", target_mask=dark
        )

    def test_mode4_failure_folds_nonrigid(self):
        frames, v1f, v1b, _, _, _ = _make_two_layer_sequence(
            alpha=0.5, v_scene=(0.0, 6.0), v_veil=(-4.0, 0.0), n_frames=4, anchor_idx=1
        )
        xx, _ = _coord_grid(80, 80)
        # Orthogonal scene motion (0, +6) keeps ||v_scene - v_veil|| >= 6.0 everywhere
        # while veil undergoes a true compressive self-fold (det = -0.5 <= 0)!
        fold_v2f = torch.zeros((2, 80, 80), device=DEVICE, dtype=torch.float32)
        fold_v2f[0] = -1.5 * (xx - 40.0)
        fold_v2b = -fold_v2f
        interior = _interior_mask(80, 80, 18)
        outs = draw_see_through_all_modes(
            frames, 0.5, v1f, fold_v2f, anchor_idx=1, v_scene_bwd=v1b, v_veil_bwd=fold_v2b
        )
        self._assert_fallback_handoff(
            outs["separate"], outs["bending_sheet"], "folds_nonrigid", target_mask=interior
        )

    def test_mode4_failure_nonfinite_input(self):
        frames, v1f, v1b, v2f, v2b, _ = _make_two_layer_sequence(
            alpha=0.5, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), n_frames=4, anchor_idx=1
        )
        bad_frames = [f.clone() for f in frames]
        bad_patch = torch.zeros((80, 80), device=DEVICE, dtype=torch.bool)
        bad_patch[30:44, 30:44] = True
        bad_frames[1][:, bad_patch] = float("nan")
        bad_frames[2][:, 34:40, 34:40] = float("inf")
        outs = draw_see_through_all_modes(
            bad_frames, 0.5, v1f, v2f, anchor_idx=1, v_scene_bwd=v1b, v_veil_bwd=v2b
        )
        self._assert_fallback_handoff(
            outs["separate"], outs["bending_sheet"], "nonfinite_input", target_mask=bad_patch
        )

        # Also test non-finite flow vector injection.
        bad_v2f = v2f.clone()
        bad_v2f[:, bad_patch] = float("nan")
        outs_flow = draw_see_through_all_modes(
            frames, 0.5, v1f, bad_v2f, anchor_idx=1, v_scene_bwd=v1b, v_veil_bwd=v2b
        )
        self._assert_fallback_handoff(
            outs_flow["separate"], outs_flow["bending_sheet"], "nonfinite_input", target_mask=bad_patch
        )

    def test_mode4_failure_unmix_residual_inconsistent_frame(self):
        frames, v1f, v1b, v2f, v2b, _ = _make_two_layer_sequence(
            alpha=0.5, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), n_frames=4, anchor_idx=1
        )
        corrupt = [f.clone() for f in frames]
        patch = torch.zeros((80, 80), device=DEVICE, dtype=torch.bool)
        patch[26:54, 26:54] = True
        torch.manual_seed(321)
        # Inject an unexplainable conflicting pattern in frame k+1 only (breaks 2-layer physics).
        corrupt[2][:, patch] = torch.rand((3, int(patch.sum().item())), device=DEVICE) * 0.6 + 0.2
        outs = draw_see_through_all_modes(
            corrupt, 0.5, v1f, v2f, anchor_idx=1, v_scene_bwd=v1b, v_veil_bwd=v2b
        )
        self._assert_fallback_handoff(
            outs["separate"], outs["bending_sheet"], "unmix_residual", target_mask=patch
        )


if __name__ == "__main__":
    unittest.main()
